/* dah2_dqtrace.inc -- desktop only (included by dah2_drawq.inc): the conflict
 * tracer for a later join. Mode 2 joins the draw at the skeleton pass
 * (0x00115560); a join at the scene draw (0x00115120) would let the draw of
 * frame N run on beside frame N+1's skeletons and the rest up to the scene.
 * What would then race: words the logic writes in [skeletons, scene) that the
 * draw job reads or writes, and words the draw writes that the logic reads in
 * [skeletons, scene).
 *
 * DAH2_DQ_TRACE=<n> (with DAH2_DRAWQ=3: the job runs on the game thread at the
 * join, in mode 2's order) samples every n frames. The draw job that runs at
 * frame F+1's join is frame F's; with a later join it would run beside frame
 * F+1's skeletons, so the race is (what draw F reads) x (what F+1 writes):
 *   frames F-1, F: guest RAM and the contiguous window copied at the skeletons
 *              and compared at the scene: WA, WB (the words written from the
 *              skeletons to the scene -- by any thread);
 *   frame F+1: at the join, the pages holding WA | WB are protected (PROT_NONE)
 *              while the job runs: each access the job makes there faults, is
 *              noted (host pc -- and the caller's for a library pc --, guest
 *              address, read/write) and let through by single-stepping (TF)
 *              with the page open; copies around the job give WJ; from the
 *              skeletons to the scene WJ's pages are watched for the logic's
 *              accesses, and the compare at the scene gives WC (F+1's writes);
 *              the job's accesses to WC words are the races;
 *   frame F+2: the race words' pages are watched for the writers (host pcs).
 * [DQTRACE] lines: counts; the guest ranges and host pcs (as offsets into the
 * executable: addr2line -f -e dah2 0x...) of the conflicting accesses.
 * The guest stacks around the game thread's esp are left out. */
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
extern char __executable_start[];
/* x86-64 glibc's gregs indices (the names need _GNU_SOURCE before the first include) */
#ifndef REG_RIP
#define REG_RIP 16
#define REG_EFL 17
#define REG_ERR 19
#endif
#include <pthread.h>

#define TR_REG_MB   64u
#define TR_WORDS    (TR_REG_MB * 1024u * 1024u / 4u)
#define TR_PAGES    (TR_REG_MB * 1024u * 1024u / 4096u)
#define TR_MAXREC   (1u << 20)

typedef struct { uint32_t gva; uint8_t write, inset, phase, pad; uintptr_t pc, caller; } TrRec;

static int s_tr_every = -1;
static unsigned s_tr_count;               /* frames since the last sample */
static int s_tr_stage;                    /* 0 idle, 1 collecting WL (skeletons -> scene), 2 WL ready */
static uint8_t *s_tr_host[2];             /* region bases: guest 0 and 0x80000000 */
static uint32_t s_tr_gbase[2] = { 0x00000000u, 0x80000000u };
static uint8_t *s_tr_snap[2];
static uint32_t *s_tr_wa[2], *s_tr_wb[2], *s_tr_wj[2], *s_tr_wc[2], *s_tr_wx[2]; /* word bitmaps */
extern char _end[];
static uint8_t s_tr_prot[2][TR_PAGES];    /* 1: protected by the tracer */
static const uint32_t *s_tr_set[2];       /* the bitmap the current window checks against */
static TrRec *s_tr_rec;
static volatile uint32_t s_tr_nrec, s_tr_lost;
static volatile int s_tr_phase;           /* 1 the job, 2 the logic, 3 the logic's writes to the race words */
static pthread_t s_tr_thread;
static uint32_t s_tr_ex_lo, s_tr_ex_hi;  /* guest stack window left out */
static uintptr_t s_tr_exe;                /* the executable's load base */
static struct sigaction s_tr_old_segv, s_tr_old_trap;
static __thread uint8_t *tl_tr_step[2];
/* write collection (s_tr_prot 2: the page is read-only and each store to it is noted in s_tr_wcol, the
 * game thread's only): every store, also those that leave the value as it was -- which the snapshot
 * compare cannot see (a cleared-then-refilled array, a matrix recomputed to the same numbers) */
static uint32_t **s_tr_wcol;   /* the pages opened for the instruction being stepped (two: an access across pages) */
static uint64_t s_tr_samples;

static int tr_region(uintptr_t a, uint32_t *pg)
{
    int r;
    for (r = 0; r < 2; r++)
        if (a >= (uintptr_t)s_tr_host[r] && a < (uintptr_t)s_tr_host[r] + TR_REG_MB * 1024u * 1024u) {
            *pg = (uint32_t)((a - (uintptr_t)s_tr_host[r]) >> 12);
            return r;
        }
    return -1;
}

static void tr_chain(struct sigaction *o, int sig, siginfo_t *si, void *uc)
{
    if (o->sa_flags & SA_SIGINFO) { if (o->sa_sigaction) o->sa_sigaction(sig, si, uc); }
    else if (o->sa_handler != SIG_DFL && o->sa_handler != SIG_IGN) o->sa_handler(sig);
    else { signal(sig, SIG_DFL); raise(sig); }
}

static void tr_segv(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    const uintptr_t a = (uintptr_t)si->si_addr;
    uint32_t pg;
    const int r = tr_region(a, &pg);
    if (r < 0) { tr_chain(&s_tr_old_segv, sig, si, ucv); return; }
    if (!s_tr_prot[r][pg]) {
        /* a page left closed by a step that ended as its window did: open it and retry */
        if (mprotect(s_tr_host[r] + ((size_t)pg << 12), 4096, PROT_READ | PROT_WRITE) != 0) tr_chain(&s_tr_old_segv, sig, si, ucv);
        return;
    }
    if (s_tr_prot[r][pg] == 2) {      /* write collection: a store (reads do not fault on a read-only page) */
        if (pthread_equal(pthread_self(), s_tr_thread) && s_tr_wcol) {
            const uint32_t off = (uint32_t)(a - (uintptr_t)s_tr_host[r]);
            uint32_t w;
            for (w = off >> 2; w <= ((off + 15u) >> 2) && w < TR_WORDS; w++) s_tr_wcol[r][w >> 5] |= 1u << (w & 31u);
        }
    } else if (pthread_equal(pthread_self(), s_tr_thread)) {
        const uint32_t off = (uint32_t)(a - (uintptr_t)s_tr_host[r]);
        uint32_t w, inset = 0;
        for (w = off >> 2; w <= ((off + 15u) >> 2) && w < TR_WORDS; w++)
            if (s_tr_set[r] && (s_tr_set[r][w >> 5] >> (w & 31u) & 1u)) inset = 1;
        if (s_tr_nrec < TR_MAXREC) {
            TrRec *q = &s_tr_rec[s_tr_nrec++];
            q->gva = s_tr_gbase[r] + off;
            q->write = (uc->uc_mcontext.gregs[REG_ERR] & 2) ? 1 : 0;
            q->inset = (uint8_t)inset;
            q->phase = (uint8_t)s_tr_phase;
            q->pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
            q->caller = 0;
            if (q->pc < (uintptr_t)__executable_start || q->pc >= (uintptr_t)_end)   /* a library leaf: its caller */
                q->caller = *(const uintptr_t *)(uintptr_t)uc->uc_mcontext.gregs[15 /* REG_RSP */];
        } else s_tr_lost++;
    }
    {
        uint8_t *p = s_tr_host[r] + ((size_t)pg << 12);
        mprotect(p, 4096, PROT_READ | PROT_WRITE);
        tl_tr_step[tl_tr_step[0] ? 1 : 0] = p;
        uc->uc_mcontext.gregs[REG_EFL] |= 0x100;
    }
}

static void tr_trap(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    if (tl_tr_step[0]) {
        int k;
        for (k = 0; k < 2; k++) {
            uint32_t pg;
            int r;
            if (!tl_tr_step[k]) continue;
            r = tr_region((uintptr_t)tl_tr_step[k], &pg);
            if (r >= 0 && s_tr_prot[r][pg]) mprotect(tl_tr_step[k], 4096, s_tr_prot[r][pg] == 2 ? PROT_READ : PROT_NONE);
            tl_tr_step[k] = NULL;
        }
        uc->uc_mcontext.gregs[REG_EFL] &= ~0x100;
        return;
    }
    tr_chain(&s_tr_old_trap, sig, si, ucv);
}

static int tr_init(void)
{
    if (s_tr_every < 0) {
        const char *e = getenv("DAH2_DQ_TRACE");
        s_tr_every = e ? atoi(e) : 0;
        if (s_tr_every > 0) {
            int r;
            for (r = 0; r < 2; r++) {
                s_tr_host[r] = XBOX_HOSTPTR(s_tr_gbase[r]);
                s_tr_snap[r] = (uint8_t *)malloc(TR_REG_MB * 1024u * 1024u);
                s_tr_wa[r] = (uint32_t *)calloc(TR_WORDS / 32u, 4);
                s_tr_wb[r] = (uint32_t *)calloc(TR_WORDS / 32u, 4);
                s_tr_wj[r] = (uint32_t *)calloc(TR_WORDS / 32u, 4);
                s_tr_wc[r] = (uint32_t *)calloc(TR_WORDS / 32u, 4);
                s_tr_wx[r] = (uint32_t *)calloc(TR_WORDS / 32u, 4);
                if (((uintptr_t)s_tr_host[r] & 4095u) || !s_tr_snap[r] || !s_tr_wa[r] || !s_tr_wb[r] || !s_tr_wj[r]
                    || !s_tr_wc[r] || !s_tr_wx[r]) s_tr_every = 0;
            }
            s_tr_rec = (TrRec *)malloc(sizeof(TrRec) * TR_MAXREC);
            if (!s_tr_rec) s_tr_every = 0;
            s_tr_exe = (uintptr_t)__executable_start;
            fprintf(stderr, "[DQTRACE] %s: every %d frames; regions %p %p, executable at %p\n",
                    s_tr_every > 0 ? "on" : "could not start", s_tr_every, (void *)s_tr_host[0], (void *)s_tr_host[1],
                    (void *)s_tr_exe);
        }
    }
    return s_tr_every > 0;
}

static void tr_snapshot(void)
{
    int r;
    for (r = 0; r < 2; r++) memcpy(s_tr_snap[r], s_tr_host[r], TR_REG_MB * 1024u * 1024u);
}

/* the words changed since the snapshot -> bm (guest stacks left out); returns the count */
static uint32_t tr_diff(uint32_t **bm)
{
    uint32_t n = 0;
    int r;
    for (r = 0; r < 2; r++) {
        const uint32_t *a = (const uint32_t *)s_tr_host[r], *b = (const uint32_t *)s_tr_snap[r];
        uint32_t w;
        memset(bm[r], 0, TR_WORDS / 8u);
        for (w = 0; w < TR_WORDS; w++) {
            if (a[w] == b[w]) continue;
            {
                const uint32_t g = s_tr_gbase[r] + w * 4u;
                if (g >= s_tr_ex_lo && g < s_tr_ex_hi) continue;
                if (g >= DQ_WSTACK_BASE && g < DQ_WSTACK_BASE + 16u * DQ_STACK) continue;
            }
            bm[r][w >> 5] |= 1u << (w & 31u);
            n++;
        }
    }
    return n;
}

static void tr_protect(uint32_t **bm)
{
    static int installed;
    int r;
    if (!installed) {   /* installed once and kept: a thread may still be stepping when a window ends */
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sa.sa_sigaction = tr_segv;
        sigaction(SIGSEGV, &sa, &s_tr_old_segv);
        sa.sa_sigaction = tr_trap;
        sigaction(SIGTRAP, &sa, &s_tr_old_trap);
        installed = 1;
    }
    s_tr_thread = pthread_self();
    for (r = 0; r < 2; r++) {
        uint32_t pg;
        s_tr_set[r] = bm[r];
        for (pg = 0; pg < TR_PAGES; pg++) {
            const uint32_t *b = bm[r] + pg * (1024u / 32u);
            uint32_t k, any = 0;
            for (k = 0; k < 32u; k++) any |= b[k];
            s_tr_prot[r][pg] = any ? 1 : 0;
        }
    }
    __sync_synchronize();
    for (r = 0; r < 2; r++) {
        uint32_t pg;
        for (pg = 0; pg < TR_PAGES; pg++)
            if (s_tr_prot[r][pg]) mprotect(s_tr_host[r] + ((size_t)pg << 12), 4096, PROT_NONE);
    }
}

static void tr_unprotect(void)
{
    int r;
    for (r = 0; r < 2; r++) {
        uint32_t pg;
        for (pg = 0; pg < TR_PAGES; pg++)
            if (s_tr_prot[r][pg]) { mprotect(s_tr_host[r] + ((size_t)pg << 12), 4096, PROT_READ | PROT_WRITE); s_tr_prot[r][pg] = 0; }
    }
    __sync_synchronize();
    /* (a thread still single-stepping finds its page open and leaves it so; the handlers stay) */
}

/* write collection over both regions (the guest stacks left out): stores land in bm */
static void tr_wcollect_begin(uint32_t **bm)
{
    int r;
    tr_protect(bm);                         /* (installs the handlers; bm is clear: protects nothing) */
    for (r = 0; r < 2; r++) memset(bm[r], 0, TR_WORDS / 8u);
    s_tr_wcol = bm;
    s_tr_thread = pthread_self();
    for (r = 0; r < 2; r++) {
        uint32_t pg;
        for (pg = 0; pg < TR_PAGES; pg++) {
            const uint32_t g = s_tr_gbase[r] + (pg << 12);
            if (g + 4096u > s_tr_ex_lo && g < s_tr_ex_hi) continue;
            if (g + 4096u > DQ_WSTACK_BASE && g < DQ_WSTACK_BASE + 16u * DQ_STACK) continue;
            s_tr_prot[r][pg] = 2;
        }
    }
    __sync_synchronize();
    for (r = 0; r < 2; r++) {
        uint32_t pg = 0;
        while (pg < TR_PAGES) {             /* runs of pages, one mprotect each */
            uint32_t e;
            if (s_tr_prot[r][pg] != 2) { pg++; continue; }
            for (e = pg; e < TR_PAGES && s_tr_prot[r][e] == 2; e++) ;
            mprotect(s_tr_host[r] + ((size_t)pg << 12), (size_t)(e - pg) << 12, PROT_READ);
            pg = e;
        }
    }
}
static uint32_t tr_wcollect_end(void)
{
    uint32_t n = 0;
    int r;
    for (r = 0; r < 2; r++) {
        uint32_t pg = 0, i;
        while (pg < TR_PAGES) {
            uint32_t e;
            if (s_tr_prot[r][pg] != 2) { pg++; continue; }
            for (e = pg; e < TR_PAGES && s_tr_prot[r][e] == 2; e++) ;
            mprotect(s_tr_host[r] + ((size_t)pg << 12), (size_t)(e - pg) << 12, PROT_READ | PROT_WRITE);
            for (i = pg; i < e; i++) s_tr_prot[r][i] = 0;
            pg = e;
        }
        for (i = 0; i < TR_WORDS / 32u; i++) n += (uint32_t)__builtin_popcount(s_tr_wcol[r][i]);
    }
    __sync_synchronize();
    s_tr_wcol = NULL;
    return n;
}

static int tr_cmp_pc(const void *a, const void *b)
{
    const TrRec *x = (const TrRec *)a, *y = (const TrRec *)b;
    if (x->phase != y->phase) return x->phase - y->phase;
    if (x->pc != y->pc) return x->pc < y->pc ? -1 : 1;
    if (x->caller != y->caller) return x->caller < y->caller ? -1 : 1;
    return (int)x->gva - (int)y->gva;
}

/* the records of one phase: totals, then the conflicting ones by host pc with their guest ranges */
static void tr_report(int phase, const char *what)
{
    uint32_t i, nall = 0, nin = 0, nw = 0;
    qsort(s_tr_rec, s_tr_nrec, sizeof(TrRec), tr_cmp_pc);
    for (i = 0; i < s_tr_nrec; i++) {
        const TrRec *q = &s_tr_rec[i];
        if (q->phase != phase) continue;
        nall++;
        if (q->inset) { nin++; if (q->write) nw++; }
    }
    fprintf(stderr, "[DQTRACE] sample %llu, %s: %u accesses on watched pages, %u on watched words (%u writes)%s\n",
            (unsigned long long)s_tr_samples, what, nall, nin, nw, s_tr_lost ? " -- records lost" : "");
    for (i = 0; i < s_tr_nrec;) {
        const TrRec *q = &s_tr_rec[i];
        uint32_t j = i, n = 0, nwr = 0, lo = 0xFFFFFFFFu, hi = 0;
        while (j < s_tr_nrec && s_tr_rec[j].phase == q->phase && s_tr_rec[j].pc == q->pc && s_tr_rec[j].caller == q->caller) {
            const TrRec *z = &s_tr_rec[j];
            if (z->inset) {
                n++; nwr += z->write;
                if (z->gva < lo) lo = z->gva;
                if (z->gva > hi) hi = z->gva;
            }
            j++;
        }
        if (q->phase == phase && n)
            fprintf(stderr, q->caller ? "[DQTRACE]   pc +0x%lx from +0x%lx: %u (%u writes) at %08X..%08X\n"
                                     : "[DQTRACE]   pc +0x%lx%.0lu: %u (%u writes) at %08X..%08X\n",
                    (unsigned long)(q->pc - s_tr_exe), q->caller ? (unsigned long)(q->caller - s_tr_exe) : 0ul,
                    n, nwr, lo, hi);
        i = j;
    }
}

/* the watched words' guest ranges (runs of set bits, merged across gaps < 64 bytes) */
static void tr_ranges(uint32_t **bm, const char *what)
{
    int r, shown = 0;
    uint32_t runs = 0;
    for (r = 0; r < 2; r++) {
        uint32_t w = 0;
        while (w < TR_WORDS) {
            uint32_t s, e;
            if (!(bm[r][w >> 5] >> (w & 31u) & 1u)) { w++; continue; }
            s = e = w;
            while (++w < TR_WORDS) {
                if (bm[r][w >> 5] >> (w & 31u) & 1u) e = w;
                else if (w - e > 16u) break;
            }
            runs++;
            if (shown++ < 400)
                fprintf(stderr, "[DQTRACE]   %s %08X..%08X (%u bytes)\n", what,
                        s_tr_gbase[r] + s * 4u, s_tr_gbase[r] + e * 4u + 3u, (e - s + 1u) * 4u);
        }
    }
    fprintf(stderr, "[DQTRACE]   %s: %u ranges\n", what, runs);
}

/* does bitmap bm hold a word of [gva, gva + 15]? */
static int tr_in(uint32_t **bm, uint32_t gva)
{
    const int r = gva >= 0x80000000u ? 1 : 0;
    const uint32_t off = gva - s_tr_gbase[r];
    uint32_t w;
    if (off >= TR_REG_MB * 1024u * 1024u) return 0;
    for (w = off >> 2; w <= ((off + 15u) >> 2) && w < TR_WORDS; w++)
        if (bm[r][w >> 5] >> (w & 31u) & 1u) return 1;
    return 0;
}
static void tr_or(uint32_t **dst, uint32_t **src)
{
    int r;
    uint32_t i;
    for (r = 0; r < 2; r++) for (i = 0; i < TR_WORDS / 32u; i++) dst[r][i] |= src[r][i];
}
static void tr_mark(uint32_t **bm, uint32_t gva, uint32_t len)
{
    const int r = gva >= 0x80000000u ? 1 : 0;
    const uint32_t off = gva - s_tr_gbase[r];
    uint32_t w;
    for (w = off >> 2; w <= ((off + len - 1u) >> 2) && w < TR_WORDS; w++) bm[r][w >> 5] |= 1u << (w & 31u);
}
static int s_tr_job;  /* a job ran traced at this frame's join */

/* the skeletons' join (before dah2_drawq_join runs the job, mode 3) */
static int tr_before_join(void)
{
    if (!tr_init() || s_tr_stage != 4) return 0;
    s_tr_nrec = 0; s_tr_lost = 0;
    tr_or(s_tr_wa, s_tr_wb);                     /* both parities */
    tr_snapshot();
    s_tr_phase = 1;
    tr_protect(s_tr_wa);
    s_tr_set[0] = s_tr_set[1] = NULL;            /* (matched against WC later) */
    return 1;
}
static void tr_after_join(int traced)
{
    if (traced) {
        uint32_t n;
        tr_unprotect();
        s_tr_phase = 0;
        n = tr_diff(s_tr_wj);
        fprintf(stderr, "[DQTRACE] sample %llu: the job wrote %u words; %u accesses on the watched pages\n",
                (unsigned long long)s_tr_samples, n, s_tr_nrec);
        s_tr_job = 1;
    }
}
/* the skeletons start (after the join) */
static void tr_at_skel(void)
{
    if (!tr_init()) return;
    switch (s_tr_stage) {
    case 0:
        if (++s_tr_count < (unsigned)s_tr_every) return;
        s_tr_count = 0;
        s_tr_ex_lo = (g_esp - 0x40000u) & ~3u;
        s_tr_ex_hi = g_esp + 0x4000u;
        tr_snapshot();
        s_tr_stage = 1;
        break;
    case 2:
        tr_snapshot();
        s_tr_stage = 3;
        break;
    case 4:
        if (!s_tr_job) return;                   /* (no job at this join: the next frame's) */
        s_tr_job = 0;
        tr_snapshot();
        s_tr_phase = 2;
        tr_protect(s_tr_wj);
        s_tr_stage = 5;
        break;
    case 6:
        s_tr_phase = 3;
        tr_protect(s_tr_wx);
        s_tr_stage = 7;
        break;
    }
}
/* the scene draw starts */
static void tr_at_scene(void)
{
    if (s_tr_every <= 0) return;
    switch (s_tr_stage) {
    case 1:
        tr_diff(s_tr_wa);
        s_tr_stage = 2;
        break;
    case 3:
        tr_diff(s_tr_wb);
        s_tr_stage = 4;
        break;
    case 5: {
        uint32_t i, n, races = 0;
        int r;
        tr_unprotect();
        s_tr_phase = 0;
        n = tr_diff(s_tr_wc);
        s_tr_samples++;
        fprintf(stderr, "[DQTRACE] sample %llu: from the skeletons to the scene the next frame wrote %u words\n",
                (unsigned long long)s_tr_samples, n);
        if (s_tr_samples == 1 || getenv("DAH2_DQ_TRACE_RANGES")) tr_ranges(s_tr_wc, "next frame wrote");
        for (r = 0; r < 2; r++) memset(s_tr_wx[r], 0, TR_WORDS / 8u);
        for (i = 0; i < s_tr_nrec; i++) {
            TrRec *q = &s_tr_rec[i];
            if (q->phase != 1) continue;
            q->inset = (uint8_t)tr_in(s_tr_wc, q->gva);
            if (q->inset) { races++; tr_mark(s_tr_wx, q->gva & ~3u, 16u); }
        }
        tr_report(1, "the draw job's accesses to what the next frame wrote (races)");
        tr_report(2, "the next frame's accesses (skeletons -> scene) to what the draw job wrote");
        if (s_tr_samples == 1 || getenv("DAH2_DQ_TRACE_RANGES")) tr_ranges(s_tr_wj, "job wrote");
        if (races) {
            for (r = 0; r < 2; r++) { uint32_t k; for (k = 0; k < TR_WORDS / 32u; k++) s_tr_wx[r][k] &= s_tr_wc[r][k]; }
            s_tr_nrec = 0;
            s_tr_stage = 6;
        } else s_tr_stage = 0;
        break; }
    case 7:
        tr_unprotect();
        s_tr_phase = 0;
        {   /* phase 3 records: in-set = writes to the race words */
            uint32_t i;
            for (i = 0; i < s_tr_nrec; i++) { TrRec *q = &s_tr_rec[i]; if (q->phase == 3) q->inset = (uint8_t)(q->write && tr_in(s_tr_wx, q->gva)); }
        }
        tr_report(3, "the writers (skeletons -> scene, the frame after) of the race words");
        {   /* the pointers into the race words' span: guest RAM words whose value lies in it (rings, packets) */
            uint32_t lo = 0xFFFFFFFFu, hi = 0, w, shown = 0, i;
            for (i = 0; i < s_tr_nrec; i++) {
                const TrRec *q = &s_tr_rec[i];
                if (q->phase == 3 && q->inset && q->gva >= 0x80000000u) { if (q->gva < lo) lo = q->gva; if (q->gva > hi) hi = q->gva; }
            }
            if (lo < hi && getenv("DAH2_DQ_TRACE_PTRS")) {
                int rr;
                lo = (lo - 0x400u) & ~15u; hi += 0x40u;
                fprintf(stderr, "[DQTRACE]   pointers into %08X..%08X in guest RAM and the contiguous window:\n", lo, hi);
                for (rr = 0; rr < 2; rr++) {
                const uint32_t *m = (const uint32_t *)s_tr_host[rr];
                for (w = 16; w < TR_WORDS - 1 && shown < 160u; w++) {
                    if (m[w] < lo || m[w] > hi) continue;
                    shown++;
                    fprintf(stderr, "[DQTRACE]     [%08X] = %08X | -24: %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X\n", s_tr_gbase[rr] + w * 4u, m[w],
                            w >= 9 ? m[w - 9] : 0, w >= 8 ? m[w - 8] : 0, w >= 7 ? m[w - 7] : 0, w >= 6 ? m[w - 6] : 0, w >= 5 ? m[w - 5] : 0,
                            w >= 4 ? m[w - 4] : 0, w >= 3 ? m[w - 3] : 0, w >= 2 ? m[w - 2] : 0, w >= 1 ? m[w - 1] : 0, m[w + 1]);
                }
                }
            }
        }
        s_tr_stage = 0;
        break;
    }
}

/* ---- the check of the later join (DAH2_DQ_LATE=1 with DAH2_DRAWQ=3 and
 * DAH2_DQ_TRACE=<n>): the draw job then runs at the scene's join, after the
 * next frame's skeletons. The words written from the skeletons to the scene
 * (by any thread) are watched while the job runs; the job's accesses to them
 * are what the copies do not cover (the skin buffers' reads go to the copies
 * and do not show). */
static int s_trl_stage;
static void tr_late_skel(void)
{
    if (!tr_init() || s_tr_stage != 0) return;
    if (s_trl_stage == 2) {          /* the writers of what the last sample found */
        s_tr_nrec = 0; s_tr_lost = 0;
        s_tr_phase = 3;
        tr_protect(s_tr_wx);
        s_trl_stage = 3;
        return;
    }
    if (s_trl_stage == 0 && ++s_tr_count >= (unsigned)s_tr_every) {
        s_tr_count = 0;
        s_tr_ex_lo = (g_esp - 0x40000u) & ~3u;
        s_tr_ex_hi = g_esp + 0x4000u;
        tr_snapshot();
        s_trl_stage = 1;
    }
}
static int tr_late_scene_before(void)
{
    uint32_t n;
    if (s_tr_every > 0 && s_trl_stage == 3) {
        uint32_t i;
        tr_unprotect();
        s_tr_phase = 0;
        for (i = 0; i < s_tr_nrec; i++) { TrRec *q = &s_tr_rec[i]; if (q->phase == 3) q->inset = (uint8_t)(q->write && tr_in(s_tr_wx, q->gva)); }
        tr_report(3, "later join: who wrote them (skeletons -> scene, the frame after)");
        s_trl_stage = 0;
        return 0;
    }
    if (s_tr_every <= 0 || s_trl_stage != 1) return 0;
    s_trl_stage = 0;
    n = tr_diff(s_tr_wc);
    s_tr_nrec = 0; s_tr_lost = 0;
    s_tr_samples++;
    fprintf(stderr, "[DQTRACE] late sample %llu: %u words written from the skeletons to the scene\n",
            (unsigned long long)s_tr_samples, n);
    s_tr_phase = 1;
    tr_protect(s_tr_wc);
    return 1;
}
static void tr_late_scene_after(int traced)
{
    if (!traced) return;
    tr_unprotect();
    s_tr_phase = 0;
    tr_report(1, "later join: the draw job's accesses to them (not covered by the copies)");
    {   /* the uncovered words (the other threads' notifier and vblank words left out) -> their writers next */
        uint32_t i, any = 0;
        int r;
        for (r = 0; r < 2; r++) memset(s_tr_wx[r], 0, TR_WORDS / 8u);
        for (i = 0; i < s_tr_nrec; i++) {
            const TrRec *q = &s_tr_rec[i];
            if (q->phase != 1 || !q->inset) continue;
            if (q->gva == 0x82DE0000u || (q->gva >= 0x00260000u && q->gva < 0x00261000u)) continue;
            tr_mark(s_tr_wx, q->gva & ~3u, 16u);
            any = 1;
        }
        if (any) {
            for (r = 0; r < 2; r++) { uint32_t k; for (k = 0; k < TR_WORDS / 32u; k++) s_tr_wx[r][k] &= s_tr_wc[r][k]; }
            s_trl_stage = 2;
        }
    }
}

/* ---- the phase-pair tracer (DAH2_PT_TRACE=<n>, desktop, mode 0): could
 * Havok's step (window A: 0x00115520 up to the skeletons) run beside the
 * skeletons, the rest and the scene draw (window B: the skeletons up to the
 * scene draw's end)? Found: B's accesses to the words A wrote (B reading
 * Havok's results: a dependency), and A's accesses to the words B wrote the
 * frame before (Havok reading what B changes). Same machinery as above. */
static int s_pt_every = -1, s_pt_stage;
static unsigned s_pt_count;
static int pt_init(void)
{
    if (s_pt_every < 0) {
        const char *e = getenv("DAH2_PT_TRACE");
        s_pt_every = e ? atoi(e) : 0;
        if (s_pt_every > 0) {
            /* the tracer's buffers (tr_init needs DAH2_DQ_TRACE: borrow it) */
            if (s_tr_every < 0) { s_tr_every = -1; setenv("DAH2_DQ_TRACE", "1000000", 0); }
            if (!tr_init()) s_pt_every = 0;
        }
    }
    return s_pt_every > 0;
}
static void pt_at_havok(void)
{
    if (!pt_init()) return;
    if (s_pt_stage == 0 && ++s_pt_count >= (unsigned)s_pt_every) {
        s_pt_count = 0;
        s_tr_ex_lo = (g_esp - 0x40000u) & ~3u;
        s_tr_ex_hi = g_esp + 0x4000u;
        if (getenv("DAH2_PT_TRUEW")) tr_wcollect_begin(s_tr_wa); else tr_snapshot();
        s_pt_stage = 1;
    } else if (s_pt_stage == 5) {
        s_tr_nrec = 0; s_tr_lost = 0;
        s_tr_phase = 5;
        tr_protect(s_tr_wb);
        s_pt_stage = 6;
    }
}
static void pt_at_skel(void)
{
    if (s_pt_every <= 0) return;
    if (s_pt_stage == 1) {
        const uint32_t n = getenv("DAH2_PT_TRUEW") ? tr_wcollect_end() : tr_diff(s_tr_wa);
        s_tr_samples++;
        fprintf(stderr, "[PTRACE] sample %llu: Havok's step wrote %u words\n", (unsigned long long)s_tr_samples, n);
        if (getenv("DAH2_DQ_TRACE_RANGES")) tr_ranges(s_tr_wa, "Havok wrote");
        s_tr_nrec = 0; s_tr_lost = 0;
        s_tr_phase = 4;
        tr_protect(s_tr_wa);
        s_pt_stage = 2;
    } else if (s_pt_stage == 3) {
        if (getenv("DAH2_PT_TRUEW")) tr_wcollect_begin(s_tr_wb); else tr_snapshot();
        s_pt_stage = 4;
    } else if (s_pt_stage == 6) {
        tr_unprotect();
        s_tr_phase = 0;
        tr_report(5, "Havok's accesses to what the skeletons..scene wrote the frame before");
        s_pt_stage = 0;
    }
}
static void pt_at_scene_end(void)
{
    if (s_pt_every <= 0) return;
    if (s_pt_stage == 2) {
        tr_unprotect();
        s_tr_phase = 0;
        tr_report(4, "the skeletons..scene's accesses to what Havok wrote");
        s_pt_stage = 3;
    } else if (s_pt_stage == 4) {
        const uint32_t n = getenv("DAH2_PT_TRUEW") ? tr_wcollect_end() : tr_diff(s_tr_wb);
        fprintf(stderr, "[PTRACE] sample %llu: the skeletons..scene wrote %u words\n", (unsigned long long)s_tr_samples, n);
        s_pt_stage = 5;
    }
}

/* ---- the scene-vs-rest tracer (DAH2_ST_TRACE=<n>, desktop, DAH2_DRAWQ=3 with
 * DAH2_DQ_LATE=1: the draw job runs at the scene's join): could the scene
 * draw of frame F (window A: 0x00115120's body) run on the draw thread beside
 * the rest of the frame and the next frame's logic (window B: from the
 * scene's end up to the next scene's join)? Found: B's accesses to the words
 * A wrote (the logic reading what the scene leaves), and A's accesses to the
 * words B wrote the frame before (the scene reading what the logic changes). */
static int s_st_every = -1, s_st_stage;
static unsigned s_st_count;
static int st_init(void)
{
    if (s_st_every < 0) {
        const char *e = getenv("DAH2_ST_TRACE");
        s_st_every = e ? atoi(e) : 0;
        if (s_st_every > 0) {
            if (!getenv("DAH2_DQ_TRACE")) setenv("DAH2_DQ_TRACE", "1000000", 0);
            if (!tr_init()) s_st_every = 0;
        }
    }
    return s_st_every > 0;
}
/* the scene's join is next (B ends) */
static void st_before_join(void)
{
    if (s_st_every <= 0) return;
    if (s_st_stage == 2) {
        tr_unprotect();
        s_tr_phase = 0;
        tr_report(6, "after the scene, the logic's accesses to what the scene wrote");
        s_st_stage = 3;
    } else if (s_st_stage == 4) {
        const uint32_t n = tr_diff(s_tr_wb);
        fprintf(stderr, "[STRACE] sample %llu: from the scene's end to the next scene, %u words written\n",
                (unsigned long long)s_tr_samples, n);
        if (getenv("DAH2_DQ_TRACE_RANGES")) tr_ranges(s_tr_wb, "after the scene wrote");
        s_st_stage = 5;
    }
}
/* the scene starts (after the join) */
static void st_at_scene_start(void)
{
    if (!st_init()) return;
    if (s_st_stage == 0 && ++s_st_count >= (unsigned)s_st_every) {
        s_st_count = 0;
        s_tr_ex_lo = (g_esp - 0x40000u) & ~3u;
        s_tr_ex_hi = g_esp + 0x4000u;
        tr_snapshot();
        s_st_stage = 1;
    } else if (s_st_stage == 5) {
        s_tr_nrec = 0; s_tr_lost = 0;
        s_tr_phase = 7;
        tr_protect(s_tr_wb);
        s_st_stage = 6;
    }
}
/* the scene ends */
static void st_at_scene_end(void)
{
    if (s_st_every <= 0) return;
    if (s_st_stage == 1) {
        const uint32_t n = tr_diff(s_tr_wa);
        s_tr_samples++;
        fprintf(stderr, "[STRACE] sample %llu: the scene wrote %u words\n", (unsigned long long)s_tr_samples, n);
        if (getenv("DAH2_DQ_TRACE_RANGES")) tr_ranges(s_tr_wa, "the scene wrote");
        s_tr_nrec = 0; s_tr_lost = 0;
        s_tr_phase = 6;
        tr_protect(s_tr_wa);
        s_st_stage = 2;
    } else if (s_st_stage == 3) {
        tr_snapshot();
        s_st_stage = 4;
    } else if (s_st_stage == 6) {
        tr_unprotect();
        s_tr_phase = 0;
        tr_report(7, "the scene's accesses to what the logic wrote since the scene before");
        s_st_stage = 0;
    }
}
