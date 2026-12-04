/* dah2_drawq.inc -- parallel drawing: the end of frame (the render queue's
 * flush and D3D's Swap) on a thread of its own, overlapped with the next
 * frame's logic. Included at the end of dah2_d3d.c.
 *
 * Session 29 design (builds 60-82), rebuilt Nov 12 after the workspace wipe
 * from what was recovered of it: the core of mode 2 (the copy of the render
 * queue, the texture touches made at the handoff, the joins, the guards), not
 * the later run-ahead parts (three renderer buffer sets, vertex-buffer
 * renaming, the bone-matrix snapshot), none of which ran on hardware.
 *
 * DAH2_DRAWQ (env.txt):
 *   0  in order, on the game thread (the default until a hardware run has
 *      shown mode 2 drawing);
 *   1  the end of frame on the draw thread, the game thread waiting for it
 *      (checks the thread and its guest context alone);
 *   2  overlapped: the game thread hands the frame over and goes on with
 *      the next one; it waits for the draw at the skeleton pass;
 *   3  (desktop) overlapped in form -- the copy, the texture touches, the
 *      late BeginFrame -- but the jobs run on the game thread when it joins.
 *      What mode 2 changes in order, without the threads.
 * DAH2_DRAWQ_AB=<s>: switch between modes 2 and 0 every s seconds (an A/B of
 * one run over the same route; [DRAWQ] A/B lines).
 * DAH2_DRAWQ_PRIO=<d>: added to the draw thread's priority (Vita; + is lower;
 * default +2 -- see dq_thread).
 * DAH2_DRAWQ_CORE=0|3: the draw thread's core on the Vita (default 3, the
 * helpers' fourth core). Build 87 tried core 0, next to the GL queue's thread:
 * 87-1 waited 22-29 ms a frame for the draw there (the GL thread spins between
 * batches above it), against 3-5 ms on core 3 in 87-2. 86-3's slow draws on
 * core 3 were the repeated-state pass (off since 87) and the in-game
 * profiler's sampler (keep DAH2_PROF_SECS out of timing runs).
 * DAH2_PHASES=1: the game thread's frame by part ([PHASES] lines).
 * Desktop only: DAH2_DQ_CHAOS=<n> sleeps up to n ms at random at the points
 * where the two threads meet (shakes out what the order hid).
 *
 * The frame (session 29): the main loop calls the renderer's EndFrame
 * (0x0015B250, vtable +0x18) and at once its BeginFrame (0x0015BD70, +0x14),
 * then the frame function 0x000F7C50: before the entities, the entity update
 * 0x00115460, Havok 0x00115520, the skeletons 0x00115560, ..., the scene draw
 * 0x00115120 (the traversal fills the render queue). EndFrame runs the
 * frame-end listener, flips the dynamic buffers' parity, flushes the render
 * queue (0x001708A0: sort keys, sort, a packet at a time 0x0016F100 -> D3D)
 * and calls Swap (0x00252260). That flush is most of the D3D work of a frame:
 * ~0.035 ms per draw on the Vita (55-2 / 58-1 / 59-1: game thread ms/frame
 * ~ 22.6 + 0.035 x draws). */
#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/stat.h>
#else
#include <semaphore.h>
#include <errno.h>
#endif

#ifndef DAH2_DRAWQ_DEFAULT
/* Build 89: overlapped on the Vita (87-2: 23.2 -> 27.1 fps, game thread 42-44 -> 34-38 ms/frame,
 * ~3-5 ms of it waiting for the draw at the skeletons; no hang). Desktop stays in order. */
#if defined(__vita__)
#define DAH2_DRAWQ_DEFAULT 2
#else
#define DAH2_DRAWQ_DEFAULT 0
#endif
#endif

extern int xbox_host_thread_start(void *(*fn)(void *), void *arg, int role, size_t stack);
extern int xbox_worker_stack_alloc(void);
extern uint32_t xbox_AllocThreadTib(void);
extern uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);
extern void guest_cpu_join(void);

/* the runtime's guest worker stacks (xbox_memory_layout.h: 16 slices of
 * 256 KB from 0x00780000) */
#define DQ_WSTACK_BASE 0x00780000u
#define DQ_STACK       0x00040000u
#define DQ_SENTINEL    0xD0D0D0D0u   /* the return address a job's ret pops */

/* ---- small platform layer ------------------------------------------------ */
static inline uint64_t dq_us(void)
{
#if defined(__vita__)
    return sceKernelGetProcessTimeWide();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)(t.tv_nsec / 1000);
#endif
}
static inline void dq_pause(void)
{
#if defined(__arm__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause");
#endif
}
#if defined(__vita__)
typedef SceUID dq_sem_t;
static void dq_sem_init(dq_sem_t *s, const char *name) { *s = sceKernelCreateSema(name, 0, 0, 1, NULL); }
static void dq_sem_post(dq_sem_t *s) { if (*s >= 0) sceKernelSignalSema(*s, 1); }   /* (already 1: refused, fine) */
static void dq_sem_wait(dq_sem_t *s, unsigned us)
{
    SceUInt t = us;
    if (*s >= 0) sceKernelWaitSema(*s, 1, &t);
    else sceKernelDelayThread(us / 4u + 1u);
}
#else
typedef sem_t dq_sem_t;
static void dq_sem_init(dq_sem_t *s, const char *name) { (void)name; sem_init(s, 0, 0); }
static void dq_sem_post(dq_sem_t *s) { int v = 0; sem_getvalue(s, &v); if (v < 1) sem_post(s); }
static void dq_sem_wait(dq_sem_t *s, unsigned us)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_nsec += (long)us * 1000L;
    while (t.tv_nsec >= 1000000000L) { t.tv_nsec -= 1000000000L; t.tv_sec++; }
    while (sem_timedwait(s, &t) != 0 && errno == EINTR) { }
}
#endif

/* ---- state ----------------------------------------------------------------- */
typedef struct { void (*fn)(void); uint32_t ecx; uint16_t fpcw; } DqJob;
static int s_dq_mode = -1;
static volatile int s_dq_state;              /* 0 not started, 2 starting, 1 up, -1 none */
static DqJob s_dq_job[8];
static volatile uint32_t s_dq_posted, s_dq_done;
static volatile int s_dq_draw_sleeps, s_dq_game_sleeps, s_dq_running;
static volatile uint64_t s_dq_run_t;        /* when the running job started (the hang watcher) */
static dq_sem_t s_dq_sem_job, s_dq_sem_done;
static uint32_t s_dq_lo, s_dq_top, s_dq_tib; /* the draw thread's guest stack [lo, top], TIB */
static volatile uint32_t s_dq_eax;
static volatile int s_dq_in_job;             /* mode 3: a job runs on the game thread */
static uint64_t s_dq_jobs, s_dq_busy_us, s_dq_wait_us, s_dq_t0, s_dq_post_t;
static volatile uint32_t s_dq_job_max_us;    /* build 102: the longest draw job since the game thread's last frame end */
#if defined(__vita__)
static volatile SceUID s_dq_uid = -1;         /* build 108: the draw thread, for its CPU time in the hitch report */
#endif
static uint32_t s_dq_guard_hit[6];
static int s_dq_ab_mode = -1;
/* the later join (build 90, below dq_endframe_overlap) */
#define PAL_MAXREC 512u
#define PAL_ARENA  0x20000u
typedef struct { uint32_t p, n; } PalRec;
typedef struct { uint32_t p, end, sh; } PalEnt;
static int s_late = -1, s_late_ab = -1;
static uint64_t s_late_ab_t;
static PalRec s_pal_pend[PAL_MAXREC];
static uint32_t s_pal_npend;
static int s_pal_over, s_pal_valid;
static PalEnt s_pal_tab[PAL_MAXREC];
static volatile uint32_t s_pal_n;
static uint32_t s_pal_lo, s_pal_hi, s_pal_arena;
static volatile int s_late_job;              /* the posted draw may run past the skeletons */
static volatile uint32_t s_pal_hits;         /* constant reads from the copies (draw thread) */
static uint64_t s_pal_bytes, s_pal_frames, s_pal_fail;
static int dq_late_on(void);
static void dq_late_ab(void);
static void pal_snapshot(void);

/* the draw thread is the caller (its guest stack is the draw's) */
int dah2_dq_on_draw(void)
{
    return s_dq_in_job || (s_dq_lo && g_esp - s_dq_lo <= DQ_STACK);
}
/* for the hang watcher (vita_hang.c): how long the running job has run, 0 if none */
uint32_t dah2_drawq_job_ms(void)
{
    if (!s_dq_running) return 0;
    return (uint32_t)((dq_us() - s_dq_run_t) / 1000u);
}
int dah2_drawq_pending(void) { return s_dq_done != s_dq_posted; }

/* desktop: DAH2_DQ_CHAOS=<ms> */
#if !defined(__vita__)
static int s_dq_chaos = -1;
static void dq_chaos(unsigned k)
{
    static uint32_t rng = 0x9E3779B9u;
    if (__builtin_expect(s_dq_chaos <= 0, 1)) {
        if (s_dq_chaos < 0) { const char *e = getenv("DAH2_DQ_CHAOS"); s_dq_chaos = e ? atoi(e) : 0; }
        if (s_dq_chaos <= 0) return;
    }
    rng = rng * 1664525u + 1013904223u + k;
    if ((rng >> 28) < 5u) {                  /* 5 in 16 */
        struct timespec t = { 0, (long)((rng >> 8) % ((uint32_t)s_dq_chaos * 1000u + 1u)) * 1000L };
        nanosleep(&t, NULL);
    }
}
#else
#define dq_chaos(k) ((void)0)
#endif

#if defined(__vita__)
static int dq_file_exists(const char *p) { SceIoStat st; return sceIoGetstat(p, &st) >= 0; }
#endif

int dah2_drawq_mode(void)
{
    if (__builtin_expect(s_dq_mode < 0, 0)) {
        const char *e = getenv("DAH2_DRAWQ");
        int m = e ? atoi(e) : DAH2_DRAWQ_DEFAULT;
#if defined(__vita__)
        if (m == 3) m = 2;
        /* build 149: without the fourth core (no CapUnlocker) the draw thread shares core 0 with the GL
         * queue's thread: 148-2 11-20 fps; in order (mode 0) 23-28 (148-4). With it, mode 2 (27-30). */
        {
            extern int vita_core3_available(void) __attribute__((weak));
            if (!e && m && vita_core3_available && !vita_core3_available()) {
                fprintf(stderr, "[DRAWQ] no fourth core: drawing in order at the end of the frame\n");
                m = 0;
            }
        }
        /* the hang watcher found a draw job stuck in an earlier run: start in
         * order unless env.txt asks for a mode */
        if (!e && m && dq_file_exists("ux0:data/dah2/drawq_off")) {
            fprintf(stderr, "[DRAWQ] ux0:data/dah2/drawq_off is there (a draw job hung before): in order\n");
            m = 0;
        }
#endif
        if (m < 0 || m > 3) m = 0;
        s_dq_mode = m;
        fprintf(stderr, "[DRAWQ] mode %d (%s)\n", m, m == 0 ? "end of frame in order" : m == 1 ? "draw thread, waited for" :
                m == 2 ? "draw thread, overlapped with the next frame" : "overlapped in form, jobs on the game thread");
    }
    return s_dq_mode;
}

/* ---- the draw thread ----------------------------------------------------- */
static int dq_role;     /* XBOX_THREAD_ROLE_OTHER (core 0) or _HELPER (DAH2_DRAWQ_CORE=3) */
#if !defined(__vita__)
static volatile uint32_t s_sp_draw_tid;   /* (dah2_sprof.inc) */
static void sp_tick(void);
#include <sys/syscall.h>
#endif
static void *dq_thread(void *arg)
{
    const uint32_t top = s_dq_top, tib = s_dq_tib;
    uint32_t seen = 0;
    (void)arg;
#if !defined(__vita__)
    s_sp_draw_tid = (uint32_t)syscall(SYS_gettid);
#endif
    RECOMP_CTX_ENTER();
    if (tib) g_fs_base = tib;
    guest_cpu_join();
#if defined(__vita__)
    {   /* Below whatever else runs on its core. The Vita never shares a core
         * between equal priorities by time, and the draw spins: D3D's
         * BlockOnTime (0x002552D7) busy-waits on the GPU's time word for short
         * waits. At the helpers' priority that spin kept the kernel timer
         * thread (GPU interrupts, same core) off it -- the GPU thread waited in
         * xbox_gr_irq_service_sync, the GPU time never moved: the black screen
         * of builds 60-71 (reproduced on the desktop with Vita-like
         * scheduling, gdb: draw thread in sub_002551A0_xbox, the timer thread
         * runnable but starved). Below them, everything on that core preempts
         * the spin. (The timer thread is also raised, kernel_bridge.c.) On core
         * 0 (no CapUnlocker) the GL queue's thread spins between batches and
         * the GPU waits on it: one below that too. */
        const SceUID self = sceKernelGetThreadId();
        const int mask = sceKernelGetThreadCpuAffinityMask(self);
        s_dq_uid = self;
        const int prio = sceKernelGetThreadCurrentPriority();
        const int core = (mask & 0x80000) ? 3 : (mask & 0x40000) ? 2 : (mask & 0x20000) ? 1 : 0;
        const char *pe = getenv("DAH2_DRAWQ_PRIO");
        const int d = pe ? atoi(pe) : 2;    /* below the helpers (core 3) / the GL queue and collector (core 0) */
        if (d) sceKernelChangeThreadPriority(self, prio + d);
        fprintf(stderr, "[DRAWQ] draw thread on core %d, priority %d -> %d\n", core, prio,
                sceKernelGetThreadCurrentPriority());
    }
#else
    {
        extern int xbox_vsched_on(void) __attribute__((weak));
        extern void xbox_vsched_prio(int vita_prio) __attribute__((weak));
        if (xbox_vsched_on && xbox_vsched_on() && xbox_vsched_prio) {
            const char *pe = getenv("DAH2_DRAWQ_PRIO");
            xbox_vsched_prio(160 + (pe ? atoi(pe) : 2));
            fprintf(stderr, "[DRAWQ] draw thread (Vita scheduling): the helpers' CPU, FIFO, %+d\n", pe ? atoi(pe) : 2);
        }
    }
#endif
    fprintf(stderr, "[DRAWQ] draw thread up (mode %d): guest stack %08X..%08X, TIB %08X\n",
            s_dq_mode, s_dq_lo, top, tib);
    __sync_synchronize();
    s_dq_state = 1;
    for (;;) {
        unsigned spins = 0;
        DqJob j;
        uint64_t t;
        while (s_dq_posted == seen) {
            if (++spins < 2000u) { dq_pause(); continue; }
            s_dq_draw_sleeps = 1;
            __sync_synchronize();
            if (s_dq_posted == seen) dq_sem_wait(&s_dq_sem_job, 4000u);
            s_dq_draw_sleeps = 0;
            __sync_synchronize();
        }
        __sync_synchronize();
        j = s_dq_job[seen & 7u];
        dq_chaos(1u);
        t = dq_us();
        s_dq_run_t = t;
        s_dq_running = 1;
        g_esp = top - 16u;
        g_esp -= 4u; MEM32(g_esp) = DQ_SENTINEL;
        g_seh_ebp = g_ebp = g_esp;
        g_ecx = j.ecx; g_edx = 0; g_eax = 0;
        g_fp_control_word = j.fpcw;
        j.fn();
        s_dq_eax = g_eax;
        {
            const uint32_t d = (uint32_t)(dq_us() - t);
            s_dq_busy_us += d;
            if (d > s_dq_job_max_us) s_dq_job_max_us = d;     /* build 102: hitch report */
        }
        s_dq_running = 0;
        dq_chaos(2u);
        __sync_synchronize();
        s_dq_done = ++seen;
        __sync_synchronize();
        if (s_dq_game_sleeps) dq_sem_post(&s_dq_sem_done);
    }
    return NULL;
}

/* on the game thread, at the first end of frame of a mode > 0 */
static int dq_start(void)
{
    if (__builtin_expect(s_dq_state == 1, 1)) return 1;
    if (s_dq_state < 0) return 0;
    s_dq_t0 = dq_us();
    if (s_dq_mode == 3) { s_dq_state = 1; return 1; }   /* no thread: the jobs run at the join */
    {
        const int slot = xbox_worker_stack_alloc();
        if (slot < 0) {
            fprintf(stderr, "[DRAWQ] no guest stack for the draw thread: the end of frame stays on the game thread\n");
            s_dq_state = -1; s_dq_mode = 0;
            return 0;
        }
        s_dq_lo = DQ_WSTACK_BASE + (uint32_t)slot * DQ_STACK;
        s_dq_top = s_dq_lo + DQ_STACK - 16u;
        s_dq_tib = xbox_AllocThreadTib();
    }
    dq_sem_init(&s_dq_sem_job, "dah2_dq_job");
    dq_sem_init(&s_dq_sem_done, "dah2_dq_done");
    s_dq_state = 2;
    __sync_synchronize();
    {
        const char *ce = getenv("DAH2_DRAWQ_CORE");
        dq_role = (ce && ce[0] == '0') ? 0 /* core 0 */ : 1 /* helpers' core */;
    }
    if (xbox_host_thread_start(dq_thread, NULL, dq_role, 2u << 20) != 0) {
        fprintf(stderr, "[DRAWQ] could not start the draw thread\n");
        s_dq_state = -1;
    } else {
        uint64_t t0 = dq_us();
        while (s_dq_state == 2 && dq_us() - t0 < 5000000u) {
#if defined(__vita__)
            sceKernelDelayThread(200);
#else
            struct timespec t = { 0, 200000 };
            nanosleep(&t, NULL);
#endif
        }
        if (s_dq_state == 2) s_dq_state = -1;
    }
    if (s_dq_state != 1) {
        fprintf(stderr, "[DRAWQ] no draw thread: the end of frame stays on the game thread\n");
        s_dq_lo = 0;
        s_dq_mode = 0;
    }
    s_dq_t0 = dq_us();
    return s_dq_state == 1;
}

/* mode 3: the posted jobs, here, in order */
static void dq_run_inline(void)
{
    const uint32_t eax = g_eax, ecx = g_ecx, edx = g_edx, ebx = g_ebx, esi = g_esi, edi = g_edi;
    const uint32_t ebp = g_ebp, esp = g_esp, seh = g_seh_ebp;
    const uint16_t fpcw = g_fp_control_word;
    s_dq_in_job = 1;
    while (s_dq_done != s_dq_posted) {
        const DqJob j = s_dq_job[s_dq_done & 7u];
        g_esp = (esp - 0x100u) & ~15u;
        g_esp -= 4u; MEM32(g_esp) = DQ_SENTINEL;
        g_seh_ebp = g_ebp = g_esp;
        g_ecx = j.ecx;
        g_fp_control_word = j.fpcw;
        j.fn();
        s_dq_done = s_dq_done + 1u;
    }
    s_dq_in_job = 0;
    g_eax = eax; g_ecx = ecx; g_edx = edx; g_ebx = ebx; g_esi = esi; g_edi = edi;
    g_ebp = ebp; g_esp = esp; g_seh_ebp = seh; g_fp_control_word = fpcw;
}

/* wait until the draw thread has finished everything posted */
void dah2_drawq_join(void)
{
    uint64_t t0, w;
    unsigned spins = 0;
    if (__builtin_expect(s_dq_done == s_dq_posted, 1)) return;
    if (s_dq_mode == 3 || s_dq_state != 1) {
        if (!s_dq_in_job) dq_run_inline();
        return;
    }
    if (dah2_dq_on_draw()) return;               /* (never waits for itself) */
    dq_chaos(3u);
    t0 = dq_us();
    while (s_dq_done != s_dq_posted) {
        /* the game thread has its core to itself: spin a while first */
        if (++spins < 20000u) { dq_pause(); continue; }
        s_dq_game_sleeps = 1;
        __sync_synchronize();
        if (s_dq_done != s_dq_posted) dq_sem_wait(&s_dq_sem_done, 2000u);
        s_dq_game_sleeps = 0;
        __sync_synchronize();
    }
    __sync_synchronize();
    w = dq_us() - t0;
    s_dq_wait_us += w;
    if (w > 250000u)
        fprintf(stderr, "[DRAWQ] the game thread waited %.0f ms for the draw\n", w / 1000.0);
}

static void dq_post(void (*fn)(void), uint32_t ecx)
{
    DqJob *j = &s_dq_job[s_dq_posted & 7u];
    j->fn = fn; j->ecx = ecx; j->fpcw = g_fp_control_word;
    if (s_dq_done == s_dq_posted) s_dq_post_t = dq_us();
    __sync_synchronize();
    s_dq_posted = s_dq_posted + 1u;
    __sync_synchronize();
    if (s_dq_draw_sleeps) dq_sem_post(&s_dq_sem_job);
    s_dq_jobs++;
    if ((s_dq_jobs & 1023u) == 0) {
        const double secs = (dq_us() - s_dq_t0) / 1e6;
        fprintf(stderr, "[DRAWQ] %llu jobs: draw thread busy %.1f ms/s, game thread waited %.1f ms/s;"
                " the game thread's D3D calls during a draw (waited for it): gpu waits %u, locks %u, releases %u, other %u\n",
                (unsigned long long)s_dq_jobs, s_dq_busy_us / 1000.0 / secs, s_dq_wait_us / 1000.0 / secs,
                s_dq_guard_hit[0], s_dq_guard_hit[1], s_dq_guard_hit[3], s_dq_guard_hit[5]);
        if (s_late > 0 || s_pal_frames)
            fprintf(stderr, "[DRAWQ]   later join: %llu frames with the skin buffers copied (%.1f KB a frame), %llu kept the join at"
                    " the skeletons; %u constant reads from the copies\n", (unsigned long long)s_pal_frames,
                    s_pal_frames ? s_pal_bytes / 1024.0 / s_pal_frames : 0.0, (unsigned long long)s_pal_fail, s_pal_hits);
        s_pal_bytes = s_pal_frames = s_pal_fail = 0; s_pal_hits = 0;
        memset(s_dq_guard_hit, 0, sizeof s_dq_guard_hit);
        s_dq_busy_us = s_dq_wait_us = 0;
        s_dq_t0 = dq_us();
    }
}

/* a thiscall with no arguments and a plain ret, on the draw thread */
static void dq_call(void (*fn)(void))
{
    const uint32_t ecx = g_ecx;
    dah2_drawq_join();                            /* in order, one at a time */
    dq_post(fn, ecx);
    if (s_dq_mode == 1) {
        dah2_drawq_join();
        g_eax = s_dq_eax;
    }
    g_esp += 4u;                                  /* ret */
}

/* the game thread is about to touch what the draw uses (D3D): wait for it.
 * Counted by site: 0 waits for the GPU (BlockOnTime), 1 locks, 3 Release,
 * 5 any other D3D entry point (dah2_dq_guards.inc) */
static void dq_guard_at(int k)
{
    if (__builtin_expect(s_dq_done == s_dq_posted, 1) || dah2_dq_on_draw()) return;
    s_dq_guard_hit[k]++;                          /* (counted on the game thread only) */
    dah2_drawq_join();
}
void dah2_drawq_guard(void) { dq_guard_at(0); }
void dah2_drawq_guard_d3d(void) { dq_guard_at(5); }

/* ---- the game thread's frame by phase (DAH2_PHASES=1) ---------------------
 * Wall time between marks, one line every 600 frames and at a mode switch.
 * What mode 2 moves off the game thread is "end of frame" + "begin"; what
 * it overlaps with is everything up to the skeleton pass. */
enum { PH_ENDFRAME, PH_BEGIN, PH_PRE, PH_ENTITY, PH_HAVOK, PH_SKEL, PH_MID, PH_SCENE, PH_REST, PH_JOIN, PH_JOIN2, PH_N };
static int s_ph_on = -1, s_ph_cur = -1, s_ph_mode = -1;
static int dq_ph_mode(void);   /* the mode, + 10 with the later join (build 90) */
static uint64_t s_ph_t, s_ph_sum[PH_N];
static uint32_t s_ph_frames;

/* ---- build 102: hitches ----------------------------------------------------
 * A frame the game thread took DAH2_HITCH_MS or longer over (default 60: four
 * refreshes or more at the 30 fps pace -- the dips a player sees) gets one
 * [HITCH] line: that frame's phases (timed every frame now: ten clock reads),
 * the game thread's waits for the GPU (BlockOnTime) and its kernel calls (the
 * longest by ordinal), the longest draw-thread job, and what the GPU thread did
 * meanwhile (nv2a_gpu_hitch_info: flips, the longest flip interval, draws,
 * texture uploads, shader compiles). 400 lines a run at most; every 1800 frames
 * a [FRAMES] line counts the frames by length. DAH2_HITCH_MS=0: off. */
static uint32_t s_hf[PH_N];
static uint64_t s_hf_t0;
static int s_hitch_ms = -1;
static uint32_t s_hitch_lines, s_fh_n, s_fh[8];
extern void xbox_kernel_frame_take(uint32_t *sum_us, uint32_t *max_us, int *max_ord);
extern void nv2a_gpu_hitch_info(uint32_t out[10]) __attribute__((weak));
static void hitch_frame_end(uint64_t now)
{
    uint32_t ks, km, g[10] = { 0 }, drun = 0;
    int ko, i;
    const uint32_t us = s_hf_t0 ? (uint32_t)(now - s_hf_t0) : 0;
    const uint32_t bot = s_hf_bot_us, job = s_dq_job_max_us, dbot = s_hf_dbot_us;
    xbox_kernel_frame_take(&ks, &km, &ko);
    if (nv2a_gpu_hitch_info) nv2a_gpu_hitch_info(g);
    s_hf_bot_us = 0; s_dq_job_max_us = 0; s_hf_dbot_us = 0;
#if defined(__vita__)
    if (s_dq_uid >= 0 && s_hitch_ms > 0) {
        /* build 108: the draw thread's own CPU time this frame (one system call a frame): a long draw
         * job that ran little was kept off its core (core 3: helpers, the log writer, the system) or
         * waited (the Swap pacing wait is counted apart) */
        static uint64_t prev;
        SceKernelThreadInfo ti;
        memset(&ti, 0, sizeof ti);
        ti.size = sizeof ti;
        if (sceKernelGetThreadInfo(s_dq_uid, &ti) >= 0) {
            const uint64_t c = (uint64_t)ti.runClocks;
            if (prev && c >= prev) drun = (uint32_t)(c - prev);
            prev = c;
        }
    }
#endif
    if (s_hf_t0) {
        static const uint32_t edge[7] = { 40000, 55000, 72000, 88000, 105000, 140000, 250000 };
        for (i = 0; i < 7 && us >= edge[i]; i++) { }
        s_fh[i]++;
        if (us >= (uint32_t)s_hitch_ms * 1000u && s_hitch_lines < 400u) {
            s_hitch_lines++;
            fprintf(stderr, "[HITCH] t %.1f s: frame %.1f ms | end %.1f begin %.1f pre %.1f entities %.1f physics %.1f "
                    "skeletons %.1f mid %.1f scene %.1f rest %.1f, draw joins %.1f/%.1f | waits for the GPU %.1f | "
                    "kernel %.1f (longest: ordinal %d, %.1f) | longest draw job %.1f (draw thread ran %.1f, waited for the GPU %.1f) "
                    "| GPU thread: %u flips (longest %.1f), "
                    "busy %.1f, %u draws, %u textures (%u KB), %u shaders (%.1f ms), reports %.1f\n",
                    now / 1e6, us / 1000.0, s_hf[PH_ENDFRAME] / 1000.0, s_hf[PH_BEGIN] / 1000.0, s_hf[PH_PRE] / 1000.0,
                    s_hf[PH_ENTITY] / 1000.0, s_hf[PH_HAVOK] / 1000.0, s_hf[PH_SKEL] / 1000.0, s_hf[PH_MID] / 1000.0,
                    s_hf[PH_SCENE] / 1000.0, s_hf[PH_REST] / 1000.0, s_hf[PH_JOIN] / 1000.0, s_hf[PH_JOIN2] / 1000.0,
                    bot / 1000.0, ks / 1000.0, ko, km / 1000.0, job / 1000.0, drun / 1000.0, dbot / 1000.0,
                    g[0], g[1] / 1000.0, g[7] / 1000.0,
                    g[2], g[3], g[4], g[5], g[6] / 1000.0, g[8] / 1000.0);
        }
        if (++s_fh_n >= 1800u) {
            fprintf(stderr, "[FRAMES] last %u game frames by length: <40 ms %u, 40-55 %u, 55-72 %u, 72-88 %u, 88-105 %u, "
                    "105-140 %u, 140-250 %u, 250+ %u\n", s_fh_n, s_fh[0], s_fh[1], s_fh[2], s_fh[3], s_fh[4], s_fh[5],
                    s_fh[6], s_fh[7]);
            memset(s_fh, 0, sizeof s_fh);
            s_fh_n = 0;
        }
    }
    memset(s_hf, 0, sizeof s_hf);
    s_hf_t0 = now;
}

static void ph_mark(int next)
{
    uint64_t now;
    if (__builtin_expect(s_hitch_ms < 0, 0)) {
        const char *e = getenv("DAH2_HITCH_MS"), *p = getenv("DAH2_PHASES");
        s_hitch_ms = e ? atoi(e) : 60;
        if (s_hitch_ms < 0) s_hitch_ms = 0;
        s_ph_on = p && p[0] == '1';
        if (s_hitch_ms) fprintf(stderr, "[HITCH] frames of %d ms or more are reported\n", s_hitch_ms);
    }
    if (!s_ph_on && !s_hitch_ms) return;
    now = dq_us();
    if (s_ph_cur >= 0) {
        const uint32_t d = (uint32_t)(now - s_ph_t);
        s_ph_sum[s_ph_cur] += d;
        s_hf[s_ph_cur] += d;
    }
    s_ph_cur = next; s_ph_t = now;
    if (next == PH_ENDFRAME && s_hitch_ms) hitch_frame_end(now);
    if (next == PH_ENDFRAME && s_ph_on) {
        if (s_ph_mode < 0) s_ph_mode = dq_ph_mode();
        if (++s_ph_frames >= 600u || s_ph_mode != dq_ph_mode()) {
            const double f = 1000.0 * (double)s_ph_frames;
            double tot = 0;
            int i;
            for (i = 0; i < PH_N; i++) tot += s_ph_sum[i];
            if (s_ph_frames >= 30u)
                fprintf(stderr, "[PHASES] mode %d, %u frames, game thread ms/frame %.2f: end of frame %.2f, begin %.2f, "
                        "before entities %.2f, entities %.2f, physics %.2f, skeletons %.2f, to scene %.2f, scene %.2f, "
                        "rest %.2f, waiting for the draw %.2f (at the skeletons %.2f, at the scene %.2f)\n",
                        s_ph_mode, s_ph_frames, tot / f,
                        s_ph_sum[PH_ENDFRAME] / f, s_ph_sum[PH_BEGIN] / f, s_ph_sum[PH_PRE] / f, s_ph_sum[PH_ENTITY] / f,
                        s_ph_sum[PH_HAVOK] / f, s_ph_sum[PH_SKEL] / f, s_ph_sum[PH_MID] / f, s_ph_sum[PH_SCENE] / f,
                        s_ph_sum[PH_REST] / f, (s_ph_sum[PH_JOIN] + s_ph_sum[PH_JOIN2]) / f,
                        s_ph_sum[PH_JOIN] / f, s_ph_sum[PH_JOIN2] / f);
            memset(s_ph_sum, 0, sizeof s_ph_sum);
            s_ph_frames = 0;
            s_ph_mode = dq_ph_mode();
        }
    }
}

/* ---- mode 2: the end of frame overlapped with the next frame's logic ------
 *
 * What the draw reads and the logic changes before the next frame's skeleton
 * pass (session 29's conflict tracer):
 *   - the render queue C = [0x002CB8DC] itself: its header (counts, the
 *     draw's state caches) and its tables, refilled from index 0 by the next
 *     frame's submissions. The draw gets a copy: C2, a guest copy of the
 *     header whose table pointers lead to private copies of the used part of
 *     each table (the counts at C+0x84..0x92). The live queue is reset on the
 *     game thread (0x001707B0, which also clears each listed material's slot
 *     [m+0x34]), and C2's material count is zeroed so that the draw's own
 *     reset of C2 leaves the materials alone. Nothing on the draw path reads
 *     [0x002CB8DC]: C arrives in ecx only;
 *   - the resource manager: the draw's texture touches (0x001574C0 from
 *     0x00166180) race its updates. They are made on the game thread at the
 *     handoff instead, for every texture of every listed material, and
 *     skipped on the draw thread;
 *   - D3D: the game thread's rare calls (locks of the renderer's dynamic
 *     buffers, the menus' state calls, waits for the GPU) join the draw
 *     first (dq_guard_at);
 *   - skin matrices and animated material values written by the entity
 *     update in a few frames: the draw may see the next frame's value (one
 *     frame early; no structure involved).
 * The game thread joins at the skeleton pass 0x00115560 (where most of the
 * logic's writes to what the draw reads start) and before the scene draw. */
#define RQ_C_PTR  0x002CB8DCu
/* RQ_HDR: what is copied from the live queue each frame. RQ_SIZE: the copy's allocation, the whole object
 * (0x0031B150 .. the next global 0x0031B260). Build 124: the draw itself keeps a viewport at +0x100..0x10F
 * (0, 0, 640, 480 as integers at +0xF8..+0x104, then 0.0 and 1.0) -- measured with DAH2_RQ_CANARY=1. Builds
 * 87-123 allocated 0x100 bytes, so those 16 bytes landed on the next allocation, the light table's first
 * entry, which is always the player's: his sun direction became (640, 480, 0) read as floats -- tiny values
 * the Vita's flush-to-zero turns into 0 -- with 1.0 after them. No direct sun on the player's body in mode 2
 * (the Vita's default since build 89): the dark player in the sunny street. */
#define RQ_HDR    0xF8u
#define RQ_SIZE   0x110u
#define RQ_NT     7
static const uint16_t k_rq_off[RQ_NT] = { 0x50, 0x54, 0x58, 0x5C, 0x60, 0x68, 0x6C };
static const uint16_t k_rq_cnt[RQ_NT] = { 0x84, 0x88, 0x8A, 0x8C, 0x8E, 0x90, 0x92 };
static const uint16_t k_rq_esz[RQ_NT] = { 0xCC, 0x50, 0xC0, 0x30, 0x40, 0x50, 4 };
static const uint32_t k_rq_cap[RQ_NT] = { 0x33000, 0x14000, 0x180, 0xC000, 0x10000, 0x3C000, 0x800 };
static uint32_t s_rq_c2, s_rq_tab[RQ_NT];
static int s_rq_ok = -1, s_rq_have;
extern void sub_001708A0(void), sub_001707B0(void), sub_00252260(void);
extern void sub_0015B250_xbox(void), sub_0015BD70_xbox(void), sub_001574C0_xbox(void);

static int rq_init(void)
{
    if (s_rq_ok < 0) {
        int t;
        s_rq_ok = 0;
        /* 0x200: the whole queue object (RQ_SIZE), and room past it for DAH2_RQ_CANARY's check */
        s_rq_c2 = xbox_HeapAlloc(0x200, 64);
        if (s_rq_c2) memset(XBOX_HOSTPTR(s_rq_c2 + RQ_HDR), 0, 0x200 - RQ_HDR);   /* as the live object starts */
#if !defined(__vita__)
        /* desktop DAH2_RQ_CANARY=1: which bytes past the copied header the draw writes ([RQ] lines) */
        if (s_rq_c2 && getenv("DAH2_RQ_CANARY")) memset(XBOX_HOSTPTR(s_rq_c2 + RQ_HDR), 0xCD, 0x200 - RQ_HDR);
#endif
        for (t = 0; t < RQ_NT && s_rq_c2; t++)
            if (!(s_rq_tab[t] = xbox_HeapAlloc(k_rq_cap[t], 64))) s_rq_c2 = 0;
        s_rq_ok = s_rq_c2 != 0;
        fprintf(stderr, "[DRAWQ] mode %d: draw copy of the render queue %08X%s\n", s_dq_mode, s_rq_c2,
                s_rq_ok ? "" : " -- could not allocate: the end of frame stays on the game thread");
        if (!s_rq_ok) s_dq_mode = 0;
    }
    return s_rq_ok;
}

static inline void gmemcpy(uint32_t dst, uint32_t src, uint32_t n)
{
    if (n) memcpy(XBOX_HOSTPTR(dst), XBOX_HOSTPTR(src), n);
}

/* the touches the draw would make: every texture of every listed material */
static void rq_pretouch(uint32_t C)
{
    const uint32_t list = MEM32(C + 0x6Cu), n = MEM16(C + 0x92u);
    uint32_t i, st;
    for (i = 0; i < n && i < 0x200u; i++) {
        const uint32_t m = MEM32(list + 4u * i);
        if (!m) continue;
        for (st = 0; st < 4u; st++) {
            const uint32_t id = MEM32(m + 0x1Cu + 4u * st) & 0xFFFFBFFFu;
            uint32_t touch;
            if ((int32_t)id < 0) continue;
            touch = MEM32(0x00316148u + id * 20u);
            if (!touch) continue;
            g_ecx = touch;
            g_esp -= 4u; MEM32(g_esp) = 0x001661CEu;   /* as from 0x00166180 */
            sub_001574C0_xbox();
        }
    }
}

#if !defined(__vita__)
/* desktop check: every index the packets use lies in the copied part */
static void rq_check(uint32_t C)
{
    static unsigned bad;
    const uint32_t np = MEM16(C + 0x90u);
    uint32_t i;
    for (i = 0; i < np; i++) {
        const uint32_t P = MEM32(C + 0x68u) + i * 0x50u;
        const int16_t vi = (int16_t)MEM16(P + 8u), mi = (int16_t)MEM16(P + 0xAu);
        const uint32_t li = MEM16(P + 0x3Cu);
        int b = 0;
        if (vi >= 0 && (uint32_t)vi >= MEM16(C + 0x8Eu)) b |= 1;
        if (li != 0xFFFFu && li >= MEM16(C + 0x92u)) b |= 2;
        if (mi >= 0) {
            const uint32_t f = MEM32(MEM32(C + 0x5Cu) + (uint32_t)mi * 48u + 0x24u);
            if ((uint32_t)mi >= MEM16(C + 0x8Cu)) b |= 4;
            if ((f & 0x400u) && (f & 0x3FFu) >= MEM16(C + 0x84u)) b |= 8;
            if ((f & 0x200000u) && ((f >> 11) & 0x3FFu) >= MEM16(C + 0x88u)) b |= 16;
            if ((f & 0x4000000u) && ((f >> 22) & 0xFu) >= MEM16(C + 0x8Au)) b |= 32;
        }
        if (b && bad++ < 20)
            fprintf(stderr, "[DRAWQ] packet %u uses an index past its table's count (mask %X)\n", i, b);
    }
}
#endif

/* the draw thread's job: the queue copy's flush (ecx = C2), then Swap(0) */
static void dq_job_end(void)
{
    const uint32_t c2 = g_ecx;
    g_ecx = c2;
    g_esp -= 4u; MEM32(g_esp) = 0x0015B270u;
    sub_001708A0();
    g_esp -= 4u; MEM32(g_esp) = 0;
    g_esp -= 4u; MEM32(g_esp) = 0x0015B277u;
    sub_00252260();
}

/* 0x0015B250 in mode 2 (ecx = the renderer; push esi ... ret) */
static void dq_endframe_overlap(void)
{
    const uint32_t R = g_ecx, esp0 = g_esp, esi0 = g_esi;
    uint32_t C, t;
    dah2_drawq_join();
    C = MEM32(RQ_C_PTR);
    dq_late_on();
    dq_late_ab();
    pal_snapshot();
    /* 0x0015B250 up to the flush, here: push esi; the frame-end listener
     * [0x0031B140]->vt[0xC]; the dynamic buffers' parity (0x00170C10) */
    g_esp = esp0 - 4u; MEM32(g_esp) = esi0;
    g_esi = R;
    {
        const uint32_t obj = MEM32(0x0031B140u);
        const uint32_t fn = MEM32(MEM32(obj) + 0xCu);
        recomp_func_t f = RECOMP_FLAT_FN(fn);
        if (!f) f = recomp_icall_slow(fn, 0x0015B25Bu, g_esp, 1);
        g_ecx = obj;
        if (f) { g_esp -= 4u; MEM32(g_esp) = 0x0015B25Eu; f(); }
    }
    MEM8(R + 0x668u) = (uint8_t)((MEM8(R + 0x668u) - 1u) & 1u);
    /* the last draw's values the queue keeps (fog colour, the type-8 fade) */
    if (s_rq_have) gmemcpy(C + 0xDCu, s_rq_c2 + 0xDCu, 0x18u);
#if !defined(__vita__)
    rq_check(C);
#endif
    rq_pretouch(C);
#if !defined(__vita__)
    if (s_rq_have && getenv("DAH2_RQ_CANARY")) {   /* which bytes past the copied header the draw wrote */
        static int n;
        const uint8_t *p = (const uint8_t *)XBOX_HOSTPTR(s_rq_c2);
        uint32_t o;
        if (n++ % 300 == 10)
            for (o = RQ_HDR; o < 0x200u; o += 4)
                if (p[o] != 0xCD || p[o + 1] != 0xCD || p[o + 2] != 0xCD || p[o + 3] != 0xCD) {
                    uint32_t w; float f; memcpy(&w, p + o, 4); memcpy(&f, &w, 4);
                    fprintf(stderr, "[RQ] draw wrote C2+0x%03X = %08X (%g); the live queue there %08X\n", o, w, (double)f, MEM32(C + o));
                }
    }
#endif
    /* the copy the draw reads */
    gmemcpy(s_rq_c2, C, RQ_HDR);
    for (t = 0; t < RQ_NT; t++) {
        uint32_t n = (uint32_t)MEM16(C + k_rq_cnt[t]) * k_rq_esz[t];
        if (n > k_rq_cap[t]) n = k_rq_cap[t];
        gmemcpy(s_rq_tab[t], MEM32(C + k_rq_off[t]), n);
        MEM32(s_rq_c2 + k_rq_off[t]) = s_rq_tab[t];
    }
    MEM16(s_rq_c2 + 0x92u) = 0;
    s_rq_have = 1;
    /* the live queue reset, as the flush's end does it */
    g_ecx = C;
    g_esp -= 4u; MEM32(g_esp) = 0x001708C0u;
    sub_001707B0();
    dq_post(dq_job_end, s_rq_c2);
    g_esi = esi0;
    g_esp = esp0 + 4u;                            /* ret */
}

/* ---- build 90: the later join (mode 2; DAH2_DQ_LATE) ----------------------
 * Build 89 joins the draw at the skeleton pass; 87-2 waited 3-5.5 ms a frame
 * there (the draw thread takes ~19-22 ms a frame, the overlap up to the
 * skeletons ~15.6). Joining at the scene draw instead gives the draw the
 * skeletons and the rest up to the scene (~7.5 ms more) -- the pipelined
 * draw with versioned state of Grarak's MH3 port.
 * The conflict tracer (dah2_dqtrace.inc, desktop: DAH2_DRAWQ=3
 * DAH2_DQ_TRACE=<n>) found one thing frame F+1 writes from the skeletons to
 * the scene that frame F's draw reads: the skin buffers. A skeleton's pose
 * (0x0016CAF0, ring of [this+0x1C] buffers at [this+0x24], all of one here)
 * writes 64 * node index into the buffer ([this+0x20] nodes, as the walk
 * finds them); the meshes' constant lists (static,
 * contiguous memory: 0xA73B0E2E register, pointer, 3) send each bone's rows
 * with SetVertexShaderConstantNotInline (0x0024FCA0) from those pointers.
 * Nothing the draw writes is read there (and the other words the two share
 * are other threads': the GPU's notifier, the vblank count).
 * So: the wrapper below notes each pose's buffer and size (the node count
 * from a walk of the skeleton, kept per skeleton) on the game thread; at the
 * handoff the buffers written this frame are copied into an arena (guest
 * heap, 128 KB) and the draw thread's constant setters read a buffer's copy
 * instead of the buffer (dah2_dq_pal_src). The skeletons then need no join
 * when the copy was made (frames whose skeletons were all noted; an arena
 * overflow or a pose list overflow keeps that frame's join at the skeletons).
 * DAH2_DQ_LATE=0/1 (Vita default 1), DAH2_DQ_LATE_AB=<s>: on and off every s
 * seconds in mode 2 ([PHASES] mode 12 = mode 2 with the later join). */
#ifndef DAH2_DQ_LATE_DEFAULT
#if defined(__vita__)
#define DAH2_DQ_LATE_DEFAULT 1
#else
#define DAH2_DQ_LATE_DEFAULT 0
#endif
#endif

static int dq_late_on(void)
{
    if (__builtin_expect(s_late < 0, 0)) {
        const char *e = getenv("DAH2_DQ_LATE"), *ab = getenv("DAH2_DQ_LATE_AB");
        s_late = e ? (e[0] == '1') : DAH2_DQ_LATE_DEFAULT;
        s_late_ab = ab ? atoi(ab) : 0;
        if (s_late_ab > 0) s_late = 1;
        if (!s_pal_arena) s_pal_arena = xbox_HeapAlloc(PAL_ARENA, 64);
        if (!s_pal_arena) s_late = 0;
        fprintf(stderr, "[DRAWQ] the later join (at the scene, skin buffers copied at the handoff): %s%s\n",
                s_late ? "on" : "off", s_late_ab > 0 ? " (A/B)" : "");
    }
    return s_late;
}
extern int dah2_eng_skel_state(void);
extern void dah2_eng_skel_ab_tick(uint64_t now_us);
/* [PHASES] mode: the drawing mode, + 10 with the later join, + 100 with the native skeleton pose */
static int dq_ph_mode(void) { return s_dq_mode + (s_dq_mode >= 2 && s_late > 0 ? 10 : 0) + (dah2_eng_skel_state() ? 100 : 0); }

/* a skeleton's node count: the walk 0x0016CAF0 makes (root [this+0x5C], first
 * child +0x0C, next sibling +0x40), the highest (node - [this+0x58]) / 96 */
static struct { uint32_t self, base, root, n; } s_skc[256];
static uint32_t pal_nodes(uint32_t self)
{
    const uint32_t base = MEM32(self + 0x58u), root = MEM32(self + 0x5Cu);
    uint32_t stk[96], sp = 0, seen = 0, maxi = 0, any = 0;
    const unsigned h = (self >> 4) & 255u;
    if (s_skc[h].self == self && s_skc[h].base == base && s_skc[h].root == root) return s_skc[h].n;
    stk[sp++] = root;
    while (sp && seen < 512u) {
        const uint32_t node = stk[--sp];
        if (!node) continue;
        if (!host_contig(node, 0x60u)) return 0;
        seen++;
        if (node >= base && (node - base) % 96u == 0 && (node - base) / 96u < 256u) {
            const uint32_t i = (node - base) / 96u;
            if (i > maxi) maxi = i;
            any = 1;
        }
        if (sp + 2u > 96u) return 0;
        stk[sp++] = MEM32(node + 0x40u);
        stk[sp++] = MEM32(node + 0x0Cu);
    }
    if (sp || !any) return 0;
    s_skc[h].self = self; s_skc[h].base = base; s_skc[h].root = root; s_skc[h].n = maxi + 1u;
    return maxi + 1u;
}
static void pal_record(uint32_t self)
{
    uint32_t cnt, idx, p, n;
    if (!host_contig(self, 0x60u)) return;
    cnt = MEM32(self + 0x1Cu);
    if (!cnt) return;                            /* no skin buffer: nothing written */
    idx = MEM32(self + 0x18u);
    if (cnt > 8u || idx >= cnt) { s_pal_over = 1; return; }
    p = MEM32(self + 0x24u + idx * 4u);
    if (!p) return;
    n = pal_nodes(self) * 64u;
    if (!n || !host_contig(p, n)) { s_pal_over = 1; return; }
    if (s_pal_npend >= PAL_MAXREC) { s_pal_over = 1; return; }
    s_pal_pend[s_pal_npend].p = p; s_pal_pend[s_pal_npend].n = n;
    s_pal_npend++;
#if !defined(__vita__)
    if (getenv("DAH2_DQ_LATE_DEBUG")) {   /* the first skeletons, whole */
        static uint32_t seen[12]; static int ns;
        int k;
        for (k = 0; k < ns && seen[k] != self; k++) ;
        if (k == ns && ns < 12) {
            seen[ns++] = self;
            fprintf(stderr, "[DRAWQ] skeleton %08X: ring %u/%u buffer %08X, %u nodes;", self, idx, cnt, p, n / 64u);
            for (k = 0; k < 40; k++) fprintf(stderr, "%s%08X", k % 8 ? " " : "\n[DRAWQ]   ", MEM32(self + 4u * (uint32_t)k));
            fprintf(stderr, "\n");
        }
    }
#endif
}
/* 0x0016CAF0: a skeleton's pose (thiscall, ret) */
extern void sub_0016CAF0_xbox(void);
extern int dah2_eng_skel_on(void);
extern void dah2_eng_skel_pose(void);
#if !defined(__vita__)
extern int dah2_eng_skel_check_on(void);
extern void dah2_eng_skel_check(void);
#endif
void sub_0016CAF0(void)
{
    const uint32_t self = g_ecx;
#if !defined(__vita__)
    if (dah2_eng_skel_check_on()) dah2_eng_skel_check(); else
#endif
    if (dah2_eng_skel_on()) dah2_eng_skel_pose();      /* build 91: the native pose (dah2_math.c) */
    else sub_0016CAF0_xbox();
    if (s_late > 0 && s_dq_mode >= 2) pal_record(self);
}

static int pal_cmp(const void *a, const void *b)
{
    const uint32_t x = ((const PalRec *)a)->p, y = ((const PalRec *)b)->p;
    return x < y ? -1 : x > y;
}
/* at the handoff (the draw of the frame before is done): this frame's skin
 * buffers into the arena; the posted draw may then run past the skeletons */
static void pal_snapshot(void)
{
    uint32_t i, m = 0, off = 0;
    s_late_job = 0;
    s_pal_n = 0;
    if (s_late > 0 && s_pal_valid && !s_pal_over) {
        PalRec *r = s_pal_pend;
        qsort(r, s_pal_npend, sizeof *r, pal_cmp);
        for (i = 0; i < s_pal_npend; i++) {          /* merged where they overlap */
            if (m && r[i].p <= s_pal_tab[m - 1].end) {
                if (r[i].p + r[i].n > s_pal_tab[m - 1].end) s_pal_tab[m - 1].end = r[i].p + r[i].n;
            } else {
                s_pal_tab[m].p = r[i].p; s_pal_tab[m].end = r[i].p + r[i].n;
                m++;
            }
        }
        for (i = 0; i < m; i++) {
            const uint32_t n = s_pal_tab[i].end - s_pal_tab[i].p;
            if (off + n > PAL_ARENA) break;
            s_pal_tab[i].sh = s_pal_arena + off;
            gmemcpy(s_pal_arena + off, s_pal_tab[i].p, n);
            off = (off + n + 15u) & ~15u;
        }
        if (i == m) {
            if (m) { s_pal_lo = s_pal_tab[0].p; s_pal_hi = s_pal_tab[m - 1].end; }
            s_pal_n = m;
            s_late_job = 1;
            s_pal_bytes += off; s_pal_frames++;
        } else s_pal_fail++;
    } else if (s_late > 0) s_pal_fail++;
    s_pal_npend = 0; s_pal_over = 0; s_pal_valid = 0;
}
/* the draw thread's constant setters: a skin buffer's copy for [src, src + bytes) */
uint32_t dah2_dq_pal_src(uint32_t src, uint32_t bytes)
{
    uint32_t lo = 0, hi;
    if (__builtin_expect(!s_pal_n, 1) || src < s_pal_lo || src >= s_pal_hi || !dah2_dq_on_draw()) return src;
    hi = s_pal_n;
    while (lo < hi) {
        const uint32_t mid = (lo + hi) >> 1;
        if (s_pal_tab[mid].p <= src) lo = mid + 1u; else hi = mid;
    }
    if (lo && src + bytes <= s_pal_tab[lo - 1u].end) {
        s_pal_hits++;
        return s_pal_tab[lo - 1u].sh + (src - s_pal_tab[lo - 1u].p);
    }
#if !defined(__vita__)
    if (lo && src < s_pal_tab[lo - 1u].end + 0x1000u && getenv("DAH2_DQ_LATE_DEBUG"))
        fprintf(stderr, "[DRAWQ] constant read %08X+%u past the copy %08X..%08X\n", src, bytes, s_pal_tab[lo - 1u].p, s_pal_tab[lo - 1u].end);
#endif
    return src;
}
/* DAH2_DQ_LATE_AB: switched at the handoff (the draw is done there) */
static void dq_late_ab(void)
{
    const uint64_t t = dq_us();
    if (s_late_ab <= 0) return;
    if (!s_late_ab_t) { s_late_ab_t = t; return; }
    if (t - s_late_ab_t < (uint64_t)s_late_ab * 1000000u) return;
    s_late_ab_t = t;
    s_late = !s_late;
    fprintf(stderr, "[DRAWQ] late A/B: the later join %s from now (t=%.1f s)\n", s_late ? "on" : "off", t / 1e6);
}

/* leaving mode 2: the copy's values (fog, the type-8 fade) back into the
 * queue, so the in-order frames go on from them */
static void dq_leave2(void)
{
    dah2_drawq_join();
    if (s_rq_have) {
        const uint32_t C = MEM32(RQ_C_PTR);
        gmemcpy(C + 0xDCu, s_rq_c2 + 0xDCu, 0x18u);
    }
    s_rq_have = 0;
}

/* DAH2_DRAWQ_AB=<s> (with mode 2): every s seconds the end of frame switches
 * between overlapped (2) and in order (0) */
static void dq_ab(void)
{
    static int ab = -1;
    static uint64_t t0;
    uint64_t t;
    if (ab < 0) {
        const char *e = getenv("DAH2_DRAWQ_AB");
        ab = e ? atoi(e) : 0;
        t0 = dq_us();
        if (ab > 0) fprintf(stderr, "[DRAWQ] A/B: the end of frame switches between modes 2 and 0 every %d s\n", ab);
        s_dq_ab_mode = ab > 0 ? s_dq_mode : -1;
    }
    if (ab <= 0 || (s_dq_mode != 2 && s_dq_mode != 0) || s_rq_ok <= 0) return;
    t = dq_us();
    if (t - t0 < (uint64_t)ab * 1000000u) return;
    t0 = t;
    if (s_dq_mode == 2) dq_leave2();
    s_dq_mode = s_dq_mode == 2 ? 0 : 2;
    fprintf(stderr, "[DRAWQ] A/B: mode %d from now (t=%.1f s)\n", s_dq_mode, t / 1e6);
}

/* a switch asked for from elsewhere (a settings menu): 0 or 2 from the next
 * end of frame */
static volatile int s_dq_req = -1;
void dah2_drawq_request(int mode) { s_dq_req = mode; }
static void dq_take_request(void)
{
    const int m = s_dq_req;
    s_dq_req = -1;
    if ((m != 0 && m != 2) || dah2_drawq_mode() == m) return;
    if (s_dq_mode == 2) dq_leave2();
    s_dq_mode = m;
    fprintf(stderr, "[DRAWQ] mode %d from now (asked)\n", m);
}

/* 0x0015B250: the renderer's EndFrame (vtable +0x18, thiscall, ret) */
void sub_0015B250(void)
{
    dah2_eng_skel_ab_tick(dq_us());
    ph_mark(PH_ENDFRAME);
#if !defined(__vita__)
    sp_tick();
#endif
    if (__builtin_expect(s_dq_req >= 0, 0)) dq_take_request();
    if (s_rq_ok > 0) dq_ab();
    if (dah2_drawq_mode() == 0 || !dq_start()) {
        if (s_dq_done != s_dq_posted) dah2_drawq_join();
        sub_0015B250_xbox();
        return;
    }
    if (s_dq_mode >= 2 && rq_init()) { dq_endframe_overlap(); return; }
    if (s_dq_mode == 0) { sub_0015B250_xbox(); return; }
    dq_call(sub_0015B250_xbox);
}

/* 0x0015BD70: BeginFrame (vtable +0x14, thiscall, ret): in mode 2 a job
 * after the end of frame's, in order */
void sub_0015BD70(void)
{
    ph_mark(PH_BEGIN);
    if (s_dq_mode <= 0 || s_dq_state != 1) {
        if (s_dq_done != s_dq_posted) dah2_drawq_join();
        sub_0015BD70_xbox();
    } else if (s_dq_mode >= 2 && s_rq_ok > 0) {
        dq_post(sub_0015BD70_xbox, g_ecx);
        g_esp += 4u;
    } else
        dq_call(sub_0015BD70_xbox);
    ph_mark(PH_PRE);
}

/* 0x001574C0: a texture's touch (the resource manager's use stamp; thiscall,
 * ret). On the draw thread (modes 2 and 3) it was made at the handoff. */
void sub_001574C0(void)
{
    if (s_rq_have && MEM32(g_esp) == 0x001661CEu && dah2_dq_on_draw()) { g_esp += 4u; return; }
    sub_001574C0_xbox();
}

/* D3D's vertex / index buffer locks (0x00253300 / 0x00253350) and Release
 * (0x00253020): own guard slots, for the stats line */
extern void sub_00253300_xbox(void), sub_00253350_xbox(void), sub_00253020_xbox(void);
#if !defined(__vita__)
#include <execinfo.h>
/* desktop DAH2_LOCKTRACE=1 (with DAH2_RA=1): each vertex-buffer lock's resource, range, flags, whether
 * the GPU still had it (the wait BlockOnResource would make) and the guest return addresses on the stack,
 * for the first 6 locks of each (resource, caller) pair */
static void vb_lock_trace(void)
{
    static int on = -1;
    static struct { uint32_t res, ret; uint32_t n; } seen[256];
    static int ns;
    uint32_t res, ret, i, k, shown = 0, busy;
    extern uint32_t g_xbox_code_lo, g_xbox_code_hi;
    if (on < 0) on = getenv("DAH2_LOCKTRACE") != NULL;
    if (!on) return;
    ret = MEM32(g_esp); res = MEM32(g_esp + 4);
    for (i = 0; i < (uint32_t)ns; i++) if (seen[i].res == res && seen[i].ret == ret) break;
    if (i == (uint32_t)ns) { if (ns >= 256) return; seen[ns].res = res; seen[ns].ret = ret; seen[ns].n = 0; ns++; }
    if (seen[i].n++ >= 6) return;
    {
        const uint32_t dev = MEM32(0x0025E5A8u), lockt = res ? MEM32(res + 8) : 0;
        const uint32_t gpu = dev ? MEM32(MEM32(dev + 0x30u)) : 0;
        busy = lockt && (int32_t)(lockt - gpu) > 0;
    }
    fprintf(stderr, "[VBLOCK] %s res %08X (data %08X) flags %X%s | host:",
            dah2_dq_on_draw() ? "draw" : "game", res, res ? MEM32(res + 4) : 0, MEM32(g_esp + 8), busy ? " BUSY" : "");
    {   /* the host call chain: the translated functions that led here (DAH2_RA can not write guest return
         * addresses in a RECOMP_VITA_SHAPE build) */
        void *bt[12];
        int nb = backtrace(bt, 12), j;
        char **sy = backtrace_symbols(bt, nb);
        for (j = 2; sy && j < nb; j++) {
            const char *o = strchr(sy[j], '('), *e = o ? strchr(o, '+') : NULL;
            if (o && e && e > o + 1) fprintf(stderr, " %.*s", (int)(e - o - 1), o + 1);
        }
        free(sy);
    }
    (void)k; (void)shown; (void)ret;
    fprintf(stderr, "\n");
}
#endif
void sub_00253300(void)
{
    dq_guard_at(1);
    if (s_b3_cur && !dah2_dq_on_draw()) db2_at_lock();     /* build 103 (dah2_d3d.c) */
#if !defined(__vita__)
    vb_lock_trace();
#endif
    sub_00253300_xbox();
}
void sub_00253350(void) { dq_guard_at(1); sub_00253350_xbox(); }
void sub_00253020(void) { dq_guard_at(3); sub_00253020_xbox(); }

#if !defined(__vita__)
#include "dah2_dqtrace.inc"
#include "dah2_sprof.inc"
#endif

/* ---- the frame function's parts: joins and phase marks ------------------- */
extern void sub_00115120_xbox(void), sub_00115460_xbox(void), sub_00115520_xbox(void), sub_00115560_xbox(void);
/* 0x00115460: the entity update */
void sub_00115460(void)
{
    if (s_dq_mode == 2) dq_chaos(7u);
    ph_mark(PH_ENTITY);
    sub_00115460_xbox();
}
/* 0x00115520: Havok's step */
void sub_00115520(void)
{
#if !defined(__vita__)
    if (s_dq_mode == 0) pt_at_havok();
#endif
    ph_mark(PH_HAVOK);
    sub_00115520_xbox();
}
/* 0x00115560: the skeletons -- the draw of the frame before must be done */
void sub_00115560(void)
{
#if !defined(__vita__)
    const int tr = s_dq_mode == 3 && s_late <= 0 && s_dq_done != s_dq_posted ? tr_before_join() : 0;
#endif
    if (s_dq_done != s_dq_posted && !(s_late_job && s_late > 0 && s_dq_mode >= 2)) { ph_mark(PH_JOIN); dah2_drawq_join(); }
    s_pal_valid = s_late > 0 && s_dq_mode >= 2;    /* this frame's poses are noted from here */
#if !defined(__vita__)
    if (s_dq_mode == 0) pt_at_skel();
    tr_after_join(tr);
    if (s_dq_mode == 3) { if (s_late > 0) { if (s_late_job && s_dq_done != s_dq_posted) tr_late_skel(); } else tr_at_skel(); }
#endif
    ph_mark(PH_SKEL);
    sub_00115560_xbox();
    ph_mark(PH_MID);
}
/* 0x00115120: the scene draw (ret 4) */
void sub_00115120(void)
{
#if !defined(__vita__)
    int trl = 0;
    if (s_dq_mode == 3) { if (s_late <= 0) tr_at_scene(); else if (s_dq_done != s_dq_posted) trl = tr_late_scene_before(); }
    if (s_dq_mode == 3 && s_late > 0) st_before_join();
#endif
    if (s_dq_done != s_dq_posted) { ph_mark(PH_JOIN2); dah2_drawq_join(); }
#if !defined(__vita__)
    tr_late_scene_after(trl);
#endif
    ph_mark(PH_SCENE);
#if !defined(__vita__)
    if (s_dq_mode == 3 && s_late > 0) st_at_scene_start();
#endif
    sub_00115120_xbox();
#if !defined(__vita__)
    if (s_dq_mode == 0) pt_at_scene_end();
    if (s_dq_mode == 3 && s_late > 0) st_at_scene_end();
#endif
    ph_mark(PH_REST);
}

#include "dah2_dq_guards.inc"
