/* dah2_dedup.inc -- included by dah2_d3d.c. Repeated state left out of the
 * pushbuffer before the GPU thread reads it (Nov 12).
 *
 * D3D re-sends state with every draw whether or not it changed: the final
 * combiner and fog with each draw, a material's combiner stages, factors and
 * clip plane mode with each material, ~65% of a frame's state words carrying
 * the value the method already holds (desktop survey, RECOMP_PB_REDUND). The
 * GPU thread decodes every one of them -- reading the pushbuffer and the
 * method dispatch were a third of its time on the Vita (59-1 capture) -- for
 * stores that change nothing.
 *
 * At each KickOff (0x00254FC0, D3D handing the GPU everything up to its put
 * pointer), the words written since the last one are walked in the order the
 * GPU thread will run them (jumps, calls and returns followed; calls are
 * read, never changed), keeping the value each state method was last given.
 * A run of writes that repeat those values, in methods the GPU thread only
 * stores (nv2a_pb_method_pure: its fast table's plain stores and ignored
 * methods), is covered in place by a private command -- subchannel 7, method
 * 0x1FFC, count n: skip the next n words -- with the command's header split
 * around it where needed. Nothing moves: D3D's own addresses into its
 * pushbuffer (fence slots) stay valid, and the words skipped are still there.
 * Only runs where that saves decoding are taken (2+ words at either end of a
 * command, 3+ inside it).
 *
 * The walk costs the thread that kicks off -- the draw thread with parallel
 * drawing, else the game thread -- about a fifth of what the GPU thread saves
 * per word on the desktop. DAH2_DEDUP=1 / 0: on / off; by default it is on
 * while the end of frame runs on the draw thread (DAH2_DRAWQ 1-3).
 * DAH2_DEDUP_AB=<s>: on and off every s seconds. Desktop: DAH2_DEDUP_CHECK=1 has the GPU thread
 * check every skipped write against its own state as it passes the skip
 * (a FIFO of what each skip covered) and report any that would have changed
 * something. [DEDUP] lines: words walked, state words, words skipped. */
#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
#endif
#define DD_SKIP_HDR(n) (((uint32_t)(n) << 18) | (7u << 13) | 0x1FFCu)
extern int nv2a_pb_method_pure(uint32_t method);
static int s_dd_on = -1;
static uint32_t s_dd_pos;                 /* where the next walk starts (guest VA) */
/* build 95: one entry per method -- its last value, whether it is known and pure (a repeat of it can
 * be left out), whether it is pure at all -- so the walk's per-word test is one line, not three tables */
typedef struct { uint32_t val; uint8_t kp, pure, pad[2]; } DdEnt;
static DdEnt s_dd_ent[2048];
static void dd_forget(void) { uint32_t m; for (m = 0; m < 2048u; m++) s_dd_ent[m].kp = 0; }
static uint64_t s_dd_words, s_dd_state, s_dd_skipped, s_dd_kicks, s_dd_lost;
static volatile int s_dd_lock;
static uint64_t s_dd_us, s_dd_t0;               /* time in the walks; since the last report */
static inline uint64_t dd_now(void)
{
#if defined(__vita__)
    return sceKernelGetProcessTimeWide();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)(t.tv_nsec / 1000);
#endif
}

#if !defined(__vita__)
/* DAH2_DEDUP_CHECK: what each skip covered, for the GPU thread to verify */
static int s_dd_check = -1;
#define DD_CQ 65536
static struct { uint32_t method, value; } s_dd_cq[DD_CQ];
static volatile uint32_t s_dd_cq_w, s_dd_cq_r;
static uint32_t s_dd_cq_bad, s_dd_cq_ok;
static inline void dd_cq_push(uint32_t method, uint32_t value, int last)
{
    const uint32_t w = s_dd_cq_w;
    if (w - s_dd_cq_r >= DD_CQ - 1u) return;    /* (full: the check falls behind, no harm) */
    s_dd_cq[w & (DD_CQ - 1u)].method = method | (last ? 0x80000000u : 0u);
    s_dd_cq[w & (DD_CQ - 1u)].value = value;
    __sync_synchronize();
    s_dd_cq_w = w + 1u;
}
/* the GPU thread, at a skip: each covered write against its state */
void dah2_dedup_check_skip(void)
{
    extern int nv2a_pb_method_value(uint32_t method, uint32_t *out);
    for (;;) {
        uint32_t r = s_dd_cq_r, m, v, cur;
        if (r == s_dd_cq_w) return;
        __sync_synchronize();
        m = s_dd_cq[r & (DD_CQ - 1u)].method; v = s_dd_cq[r & (DD_CQ - 1u)].value;
        s_dd_cq_r = r + 1u;
        if (nv2a_pb_method_value(m & 0x1FFCu, &cur)) {
            if (cur != v) {
                if (s_dd_cq_bad++ < 40)
                    fprintf(stderr, "[DEDUP] check: skipped %04X = %08X, but the GPU thread has %08X\n", m & 0x1FFCu, v, cur);
            } else
                s_dd_cq_ok++;
        }
        if (m & 0x80000000u) return;           /* the last of this skip */
    }
}
#endif

/* the GPU thread's answer per method, copied once its table is ready */
static uint8_t s_dd_puret[2048];
static int s_dd_pure_ready;
static void dd_pure_init(void)
{
    uint32_t m;
    if (!nv2a_pb_method_pure(0x0288u)) return;          /* (not ready yet: nothing is pure) */
    for (m = 0; m < 2048u; m++) { s_dd_puret[m] = (uint8_t)nv2a_pb_method_pure(m << 2); s_dd_ent[m].pure = s_dd_puret[m]; }
    __sync_synchronize();
    s_dd_pure_ready = 1;
}
static inline int dd_pure(uint32_t method) { return s_dd_puret[(method >> 2) & 0x7FFu]; }

/* one increasing command at a (header h, n values): the shadow updated, and
 * runs of repeats covered */
static void dd_command(uint32_t a, uint32_t h, uint32_t method, uint32_t n)
{
    uint32_t *p = (uint32_t *)XBOX_HOSTPTR(a);
    uint8_t rem[2048];
    uint32_t i, s, e, kept_hdr = 0;              /* the slot index of the header of the current kept run (0 = H) */
    uint32_t any = 0;
    const uint32_t m0 = (method >> 2) & 0x7FFu;
    (void)h;
    if (__builtin_expect(m0 + n <= 2048u, 1)) {  /* (always: the walk checked method + 4 * count) */
        DdEnt *en = &s_dd_ent[m0];
        for (i = 0; i < n; i++) {
            const uint32_t v = p[1 + i];
            const uint32_t r = en[i].kp & (uint32_t)(en[i].val == v);
            rem[i] = (uint8_t)r;
            any |= r;
            en[i].val = v; en[i].kp = en[i].pure;
        }
    } else
        for (i = 0; i < n; i++) {
            DdEnt *en = &s_dd_ent[(m0 + i) & 0x7FFu];
            const uint32_t v = p[1 + i];
            const uint32_t r = en->kp & (uint32_t)(en->val == v);
            rem[i] = (uint8_t)r;
            any |= r;
            en->val = v; en->kp = en->pure;
        }
    s_dd_state += n;
    if (!any) return;
    /* runs: slots are p[0] = header, p[1 + i] = value i */
    i = 0;
    while (i < n) {
        if (!rem[i]) { i++; continue; }
        s = i;
        while (i < n && rem[i]) i++;
        e = i;
        if (s == 0 && e == n) {                  /* the whole command */
#if !defined(__vita__)
            if (s_dd_check > 0) { uint32_t k; for (k = 0; k < n; k++) dd_cq_push(method + 4u * k, p[1 + k], k + 1 == n); }
#endif
            p[0] = DD_SKIP_HDR(n);
            s_dd_skipped += n;
            return;
        }
        if (s == 0) {                            /* leading: skip at H, a new header in the last repeat's slot */
            if (e < 2) continue;
#if !defined(__vita__)
            if (s_dd_check > 0) { uint32_t k; for (k = 0; k < e; k++) dd_cq_push(method + 4u * k, p[1 + k], k + 1 == e); }
#endif
            p[0] = DD_SKIP_HDR(e - 1);
            p[e] = ((n - e) << 18) | (method + 4u * e);       /* subchannel 0, increasing */
            kept_hdr = e;
            s_dd_skipped += e - 1;
            continue;
        }
        /* the kept run before it ends at s: its header's count */
        {
            /* (a kept run's header sits in slot k and its first value is value k: H for value 0, or the
             * slot of the repeat just before the run) */
            const uint32_t first = kept_hdr, hm = method + 4u * first;
            if (e == n) {                        /* trailing: the kept run shortened, a skip in the first repeat's slot */
                if (e - s < 2) continue;
#if !defined(__vita__)
                if (s_dd_check > 0) { uint32_t k; for (k = s; k < n; k++) dd_cq_push(method + 4u * k, p[1 + k], k + 1 == n); }
#endif
                p[kept_hdr] = ((s - first) << 18) | hm;
                p[1 + s] = DD_SKIP_HDR(n - s - 1);
                s_dd_skipped += n - s - 1;
                return;
            }
            if (e - s < 3) continue;              /* inside: a skip and a header both come out of it */
#if !defined(__vita__)
            if (s_dd_check > 0) { uint32_t k; for (k = s; k < e; k++) dd_cq_push(method + 4u * k, p[1 + k], k + 1 == e); }
#endif
            p[kept_hdr] = ((s - first) << 18) | hm;
            p[1 + s] = DD_SKIP_HDR(e - s - 2);
            p[e] = ((n - e) << 18) | (method + 4u * e);
            kept_hdr = e;
            s_dd_skipped += e - s - 2;
        }
    }
}

/* walk [from, to): returns 0 if the walk lost its way (the shadow is dropped) */
static int dd_walk(uint32_t from, uint32_t to)
{
    uint32_t va = from, ret = 0, guard = 0, seg = 0xFFFFFFFFu;
    uintptr_t hb = 0;
    int in_call = 0;
#define DD_RD(x) (*(const uint32_t *)(hb + (uintptr_t)(x)))
    while (va != to || in_call) {
        uint32_t w;
        if (++guard > (2u << 20) || !(va >= 0x80000000u && va < 0x84000000u))
            return 0;
        if ((va >> 24) != seg) {                 /* build 95: the 16 MB region's host address, once */
            seg = va >> 24;
            hb = (uintptr_t)XBOX_HOSTPTR(seg << 24) - (uintptr_t)(seg << 24);
        }
        w = DD_RD(va);
        s_dd_words++;
        if ((w & 3u) == 1u || (w & 0xE0000003u) == 0x20000000u) {           /* jump */
            const uint32_t t = 0x80000000u | (((w & 3u) == 1u ? (w & 0xFFFFFFFCu) : (w & 0x1FFFFFFCu)) & 0x0FFFFFFFu);
            va = t;
            continue;
        }
        if ((w & 3u) == 2u) {                                                /* call (read only) */
            if (in_call) return 0;
            ret = va + 4u;
            in_call = 1;
            va = 0x80000000u | ((w & 0xFFFFFFFCu) & 0x0FFFFFFFu);
            continue;
        }
        if ((w & 0xFFFF0003u) == 0x00020000u) {                              /* return */
            if (!in_call) return 0;
            in_call = 0;
            va = ret;
            continue;
        }
        if ((w & 0x00030003u) == 0u) {
            const uint32_t count = (w >> 18) & 0x7FFu, subch = (w >> 13) & 7u, method = w & 0x1FFCu;
            const int noninc = (w & 0xE0000000u) == 0x40000000u;
            if ((w & 0xE0000000u) != 0u && !noninc) return 0;
            if (subch == 0u && count && !in_call) {
                if (!noninc && (method - 0x1800u) >= 0x200u && (method - 0x0B00u) >= 0x100u
                        && method + 4u * count <= 0x2000u && va + 4u + 4u * count <= (to > va ? to : va + 4u + 4u * count))
                    dd_command(va, w, method, count);
                else if (noninc && (method - 0x1800u) >= 0x200u && (method - 0x0B00u) >= 0x100u) {
                    const uint32_t m = (method >> 2) & 0x7FFu;
                    s_dd_ent[m].val = DD_RD(va + 4u * count); s_dd_ent[m].kp = s_dd_ent[m].pure;
                }
            } else if (subch == 0u && count && in_call) {                    /* a call's state: kept as values only */
                uint32_t i;
                if ((method - 0x1800u) >= 0x200u && (method - 0x0B00u) >= 0x100u)
                    for (i = 0; i < count; i++) {
                        const uint32_t m = (((noninc ? method : method + 4u * i)) >> 2) & 0x7FFu;
                        s_dd_ent[m].val = DD_RD(va + 4u + 4u * i); s_dd_ent[m].kp = s_dd_ent[m].pure;
                    }
            }
            va += 4u + 4u * count;
            continue;
        }
        return 0;
    }
#undef DD_RD
    return 1;
}

extern void sub_00254FC0_xbox(void);
/* 0x00254FC0: D3D's KickOff (ecx = device; thiscall, ret) */
void sub_00254FC0(void)
{
    const uint32_t dev = g_ecx;
    static int want = -1, ab = -1, was = -1;
    static uint64_t ab_t0;
    int on;
    if (__builtin_expect(want < 0, 0)) {
        const char *e = getenv("DAH2_DEDUP"), *a = getenv("DAH2_DEDUP_AB");
        /* Off unless asked for (86-3 on the Vita: the walk took 240-270 ms/s -- 12-14 ms
         * a frame on the kicking thread, against ~0.3 ms/frame on the desktop -- for a GPU
         * thread that was not the limit). DAH2_DEDUP=2: only while the draw thread draws. */
        want = e ? (e[0] == '1' ? 1 : e[0] == '2' ? 2 : 0) : 0;
        ab = a ? atoi(a) : 0;
        ab_t0 = dd_now();
#if !defined(__vita__)
        { const char *c = getenv("DAH2_DEDUP_CHECK"); s_dd_check = c && c[0] == '1'; }
#endif
        fprintf(stderr, "[DEDUP] repeated state left out of the pushbuffer at each kick-off: %s%s\n",
                want == 2 ? "while the draw thread draws" : want ? "on" : "off", ab > 0 ? " (A/B: on and off every few seconds)" : "");
    }
    {
        extern int dah2_drawq_mode(void);
        on = want == 2 ? dah2_drawq_mode() > 0 : want;
        if (ab > 0) on = (((dd_now() - ab_t0) / 1000000u / (uint64_t)ab) & 1u) == 0;
    }
    if (on != was) {
        if (was >= 0 || on)
            fprintf(stderr, "[DEDUP] %s from now (t=%.1f s)\n", on ? "on" : "off", dd_now() / 1e6);
        was = on;
        dd_forget();                                    /* (words went by unwalked) */
        s_dd_pos = 0;
    }
    s_dd_on = on;
    if (s_dd_on && dev && dev < 0x04000000u - 0x800u) {
        const uint32_t flags = MEM32(dev + 8u);
        const uint32_t put = (flags & 4u) ? 0u : MEM32(dev);
        while (__sync_lock_test_and_set(&s_dd_lock, 1)) { }
        if (__builtin_expect(!s_dd_pure_ready, 0)) dd_pure_init();
        if (put && put >= 0x80000000u && put < 0x84000000u) {
            const uint64_t t0 = dd_now();
            if (!s_dd_t0) s_dd_t0 = t0;
            if (s_dd_pos && !dd_walk(s_dd_pos, put)) {
                dd_forget();
                s_dd_lost++;
            }
            s_dd_pos = put;
            s_dd_us += dd_now() - t0;
        } else {
            dd_forget();
            s_dd_pos = 0;
        }
#if !defined(__vita__)
        if (s_dd_check > 0 && (s_dd_kicks & 4095u) == 4095u)
            fprintf(stderr, "[DEDUP] check: %u skipped writes matched the GPU thread's state, %u did not\n", s_dd_cq_ok, s_dd_cq_bad);
#endif
        if ((++s_dd_kicks & 4095u) == 0)
        {
            const uint64_t now = dd_now();
            fprintf(stderr, "[DEDUP] %llu kick-offs: %llu commands walked, %llu state words, %llu skipped (%.1f%% of state); "
                    "walking took %.1f ms/s%s\n",
                    (unsigned long long)s_dd_kicks, (unsigned long long)s_dd_words, (unsigned long long)s_dd_state,
                    (unsigned long long)s_dd_skipped, s_dd_state ? 100.0 * s_dd_skipped / s_dd_state : 0.0,
                    now > s_dd_t0 ? s_dd_us * 1000.0 / (double)(now - s_dd_t0) : 0.0,
                    s_dd_lost ? " (walks lost their way: some)" : "");
            s_dd_us = 0; s_dd_t0 = now;
            s_dd_words = s_dd_state = s_dd_skipped = 0;
        }
        __sync_lock_release(&s_dd_lock);
    }
    sub_00254FC0_xbox();
}
