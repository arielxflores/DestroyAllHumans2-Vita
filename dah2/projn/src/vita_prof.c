/*
 * Sampling profiler for the Vita build.
 *
 * Every generated function stores its own guest address into its thread's
 * register file on entry (RECOMP_PROF_ENTER); kernel calls store 0xFE00xxxx
 * for their duration. This thread looks at every register file once a
 * millisecond and counts what it sees, then every DAH2_PROF_SECS (default 20)
 * writes the busiest functions per guest thread to the log, together with how
 * busy the software GPU (pushbuffer executor) was. Attribution is to the
 * function most recently entered, so a caller's own work after a callee
 * returns is charged to the callee -- good enough to find hot spots.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include "platform/recomp_hostctx.h"

extern volatile uint64_t g_pb_busy_us;
extern volatile uint32_t g_gpu_phase;              /* nv2a_pb_scan.c */
extern const char *nv2a_gpu_phase_name(uint32_t p);
static uint32_t s_ph[32], s_ph_total, s_meth[2048];   /* s_ph[31]: inside a pushbuffer method (s_meth: which) */

#define HBITS 15
#define HSIZE (1u << HBITS)
typedef struct { uint32_t key; uint32_t va; uint32_t n; } Slot;
static Slot s_tab[HSIZE];
static uint32_t s_thread_total[128];
/* the game thread by 64 KB of guest code (engine / D3D / sound / CRT split);
 * [64] the kernel */
static uint32_t s_t0_bucket[65];

static void count(uint32_t thread, uint32_t va)
{
    uint32_t key = (thread << 24) ^ va ^ 0x9E3779B9u;
    uint32_t h = (key * 2654435761u) >> (32 - HBITS);
    for (unsigned probe = 0; probe < 64; probe++, h = (h + 1) & (HSIZE - 1)) {
        if (s_tab[h].n == 0) { s_tab[h].key = key; s_tab[h].va = va; s_tab[h].n = 1; return; }
        if (s_tab[h].key == key && s_tab[h].va == va) { s_tab[h].n++; return; }
    }
}

static int cmp_n(const void *a, const void *b)
{
    const Slot *x = a, *y = b;
    return (x->n < y->n) - (x->n > y->n);
}

static void dump(double secs, double busy_pct)
{
    static Slot sorted[HSIZE];
    int nctx = recomp_ctx_count();
    fprintf(stderr, "[PROF] ---- last %.0f s: GPU thread busy %.0f%% ----\n", secs, busy_pct);
    {   /* once, when memory is set up: where the guest regions are in host
         * memory (host = bias + va) */
        static int shown;
        extern uintptr_t g_xbox_bias[256];
        if (!shown++)
            fprintf(stderr, "[MEM] host bias: RAM %08X (host %08X)  contiguous %08X (host %08X)  tiled %08X  NV2A %08X\n",
                    (unsigned)g_xbox_bias[0x00], (unsigned)(g_xbox_bias[0x00] + 0x00000000u),
                    (unsigned)g_xbox_bias[0x80], (unsigned)(g_xbox_bias[0x80] + 0x80000000u),
                    (unsigned)g_xbox_bias[0xF0], (unsigned)g_xbox_bias[0xFD]);
    }
    {
        extern int g_vita_gl_ready;
        extern void vita_mem_report(const char *when);
        if (g_vita_gl_ready)
            vita_mem_report("now");
    }
    if (s_ph_total) {     /* the GPU thread, by stage of its work */
        uint32_t order[32], i, j;
        for (i = 0; i < 32; i++) order[i] = i;
        for (i = 0; i < 32; i++)
            for (j = i + 1; j < 32; j++)
                if (s_ph[order[j]] > s_ph[order[i]]) { uint32_t x = order[i]; order[i] = order[j]; order[j] = x; }
        fprintf(stderr, "[PROF] GPU thread by stage (%u samples):\n", s_ph_total);
        for (i = 0; i < 32 && s_ph[order[i]]; i++)
            if (s_ph[order[i]] * 200u >= s_ph_total)          /* 0.5% and up */
                fprintf(stderr, "[PROF]   %5.1f%%  %s\n", 100.0 * s_ph[order[i]] / s_ph_total,
                        order[i] == 31 ? "pushbuffer methods (below)" : nv2a_gpu_phase_name(order[i]));
        for (i = 0; i < 10; i++) {                         /* the ten costliest methods */
            uint32_t best = 0, bi = 0, k;
            for (k = 0; k < 2048; k++) if (s_meth[k] > best) { best = s_meth[k]; bi = k; }
            if (!best || best * 200u < s_ph_total) break;
            fprintf(stderr, "[PROF]     %5.1f%%  method 0x%04X\n", 100.0 * best / s_ph_total, bi << 2);
            s_meth[bi] = 0;
        }
        memset(s_meth, 0, sizeof s_meth);
        memset(s_ph, 0, sizeof s_ph);
        s_ph_total = 0;
    }
    {
        extern void xbox_cs_wait_report(double secs);
        extern void xbox_kernel_time_report(double secs);
        xbox_cs_wait_report(secs);
        xbox_kernel_time_report(secs);
    }
    for (int t = 0; t < nctx && t < 128; t++) {
        uint32_t total = s_thread_total[t];
        int n = 0;
        if (!total) continue;
        for (unsigned i = 0; i < HSIZE; i++)
            if (s_tab[i].n && ((s_tab[i].key ^ s_tab[i].va ^ 0x9E3779B9u) >> 24) == (uint32_t)t)
                sorted[n++] = s_tab[i];
        qsort(sorted, (size_t)n, sizeof sorted[0], cmp_n);
        fprintf(stderr, "[PROF] thread %d: %u samples\n", t, total);
        if (t == 0) {
            uint32_t b, d3d = 0, snd = 0, k = s_t0_bucket[64], eng = 0, oth = 0;
            for (b = 0; b < 64; b++) {
                if (b >= 0x20 && b <= 0x25) d3d += s_t0_bucket[b];
                else if (b == 0x26) snd += s_t0_bucket[b];
                else if (b < 0x1C) eng += s_t0_bucket[b];
                else oth += s_t0_bucket[b];
            }
            fprintf(stderr, "[PROF]   by area: engine %.1f%%  D3D %.1f%%  sound %.1f%%  libraries %.1f%%  kernel %.1f%%\n",
                    100.0 * eng / total, 100.0 * d3d / total, 100.0 * snd / total, 100.0 * oth / total, 100.0 * k / total);
            fprintf(stderr, "[PROF]   by 64 KB:");
            for (b = 0; b < 64; b++)
                if (s_t0_bucket[b] * 50u >= total)       /* 2% and up */
                    fprintf(stderr, " %02X:%.1f", b, 100.0 * s_t0_bucket[b] / total);
            fprintf(stderr, "\n");
            memset(s_t0_bucket, 0, sizeof s_t0_bucket);
        }
        for (int i = 0; i < n && i < (t == 0 ? 120 : 12); i++) {   /* the game thread in depth (and for laying out hot code) */
            uint32_t va = sorted[i].va;
            fprintf(stderr, "[PROF]   %5.1f%%  %s%08X\n", 100.0 * sorted[i].n / total,
                    (va & 0xFF000000u) == 0xFE000000u ? "kernel#" : "sub_",
                    (va & 0xFF000000u) == 0xFE000000u ? (va & 0xFFFFu) : va);
        }
    }
    memset(s_tab, 0, sizeof s_tab);
    memset(s_thread_total, 0, sizeof s_thread_total);
}

/* Build 40: the sampler runs on the helper core (the fourth, with
 * CapUnlocker) above the helpers' priority. Before, it was an ordinary thread
 * on core 0 next to the GL thread and got 1000-2700 of its 10000 samples in
 * 10 s -- and mostly when the GL thread had nothing to do, which skewed the
 * GPU thread's stages towards "waiting". The report itself (sorting, printing)
 * is written at the ordinary priority. */
static int s_prof_prio_hi, s_prof_prio_lo;
static void prof_prio(int hi)
{
    if (s_prof_prio_hi)
        sceKernelChangeThreadPriority(sceKernelGetThreadId(), hi ? s_prof_prio_hi : s_prof_prio_lo);
}

static void *prof_thread(void *arg)
{
    int period = (int)(intptr_t)arg;
    uint64_t t0 = sceKernelGetProcessTimeWide();
    uint64_t busy0 = g_pb_busy_us;
    {
        int cur = sceKernelGetThreadCurrentPriority();
        if (cur > 0) {
            s_prof_prio_lo = cur;
            s_prof_prio_hi = cur - 32 < 64 ? 64 : cur - 32;
            if (sceKernelChangeThreadPriority(sceKernelGetThreadId(), s_prof_prio_hi) < 0)
                s_prof_prio_hi = 0;
        }
        fprintf(stderr, "[PROF] sampler: affinity 0x%05X, priority %d (was %d)\n",
                (unsigned)sceKernelGetThreadCpuAffinityMask(sceKernelGetThreadId()),
                sceKernelGetThreadCurrentPriority(), cur);
    }
    for (;;) {
        sceKernelDelayThread(1000);
        {
            uint32_t ph = g_gpu_phase;
            if (ph >= 0x10000u) { s_ph[31]++; s_meth[ph & 0x7FFu]++; }
            else if (ph < 31) s_ph[ph]++;
            s_ph_total++;
        }
        int nctx = recomp_ctx_count();
        for (int t = 0; t < nctx && t < 128; t++) {
            RecompCtx *c = recomp_ctx_get(t);
            uint32_t va;
            if (!c) continue;
            va = c->r_cur;
            if (!va) continue;
            s_thread_total[t]++;
            count((uint32_t)t, va);
            if (t == 0)
                s_t0_bucket[(va & 0xFF000000u) == 0xFE000000u ? 64 : ((va >> 16) < 64 ? (va >> 16) : 63)]++;
        }
        uint64_t now = sceKernelGetProcessTimeWide();
        if (now - t0 >= (uint64_t)period * 1000000u) {
            uint64_t busy = g_pb_busy_us;
            prof_prio(0);
            dump((now - t0) / 1e6, 100.0 * (double)(busy - busy0) / (double)(now - t0));
            prof_prio(1);
            t0 = now;
            busy0 = busy;
        }
    }
    return NULL;
}

/* ---- The processor's own event counters (libperf) ------------------------
 *
 * libperf (https://github.com/shoui520/libperf, MIT) gives retail Vitas the
 * Cortex-A9 performance monitor: a kernel plugin (libperf.skprx, under *KERNEL
 * in tai config) and a user module packaged in the VPK (app0:libperf.suprx).
 * Without the plugin the module does not start and nothing here runs.
 *
 * Each thread's counters are its own (the kernel saves them on a context
 * switch). This thread looks at every thread the port made, plus the game
 * thread, every DAH2_PMU seconds (default 2): stops its counters, reads the
 * six events and the cycle counter, selects the next bank of events, resets
 * and restarts them. Four banks rotate, so a full picture takes four windows.
 * Values are per 1000 counted cycles of that thread ("/kc"); every fourth
 * window a summary per thread combines the banks. */
#include <psp2/kernel/modulemgr.h>
#include <psp2/io/stat.h>
#include <psp2/power.h>
int scePerfArmPmonReset(SceUID threadId);
int scePerfArmPmonSelectEvent(SceUID threadId, SceUInt32 counter, SceUInt8 eventCode);
int scePerfArmPmonStart(SceUID threadId);
int scePerfArmPmonStop(SceUID threadId);
int scePerfArmPmonGetCounterValue(SceUID threadId, SceUInt32 counter, SceUInt32 *value);
extern int vita_thread_list(SceUID *ids, const char **names, int *roles, int *masks, int max);
extern SceUID vita_game_thread_uid(void);
extern uint32_t vita_present_flips(void);

#define PMU_T 24
static const struct { char tag; uint8_t ev[6]; const char *nm[6]; } s_bank[4] = {
    { 'A', { 0x68, 0x60, 0x61, 0x62, 0x66, 0x10 },
      { "instr", "istall", "dstall", "tlbstall", "nodisp", "mispred" } },
    { 'B', { 0x01, 0x03, 0x04, 0x02, 0x05, 0x81 },
      { "imiss", "dmiss", "daccess", "iutlb", "dutlb", "wstall" } },
    { 'C', { 0x70, 0x71, 0x72, 0x73, 0x74, 0x0C },
      { "pipe0", "pipe1", "ldst", "vfp", "neon", "swpc" } },
    { 'D', { 0x67, 0x80, 0x82, 0x83, 0x86, 0x12 },
      { "empty", "pldstall", "itlbstall", "dtlbstall", "dmbstall", "brpred" } },
};
typedef struct {
    SceUID id;
    char name[40];
    int bank;                   /* the bank counting now */
    uint64_t t0;                /* when it started */
    float rate[256];            /* last value per event code, per 1000 cycles */
    float cpu;                  /* last share of the window it ran */
    int seen, dead, self;
} PmuThr;
static PmuThr s_pt[PMU_T];
static int s_npt;

static PmuThr *pmu_find(SceUID id, const char *name, int role, int mask)
{
    for (int i = 0; i < s_npt; i++)
        if (s_pt[i].id == id) return &s_pt[i];
    if (s_npt >= PMU_T) return NULL;
    PmuThr *t = &s_pt[s_npt++];
    memset(t, 0, sizeof *t);
    t->id = id;
    t->bank = -1;
    if (role == -2) snprintf(t->name, sizeof t->name, "%s", name);
    else snprintf(t->name, sizeof t->name, "%.24s/r%d/c%X", name, role, (unsigned)(mask >> 16));
    return t;
}

static void pmu_arm(PmuThr *t, int bank)
{
    scePerfArmPmonStop(t->id);
    for (int c = 0; c < 6; c++)
        scePerfArmPmonSelectEvent(t->id, (SceUInt32)c, s_bank[bank].ev[c]);
    scePerfArmPmonReset(t->id);
    t->bank = bank;
    t->t0 = sceKernelGetProcessTimeWide();
    scePerfArmPmonStart(t->id);
}

static void pmu_summary(void)
{
    for (int i = 0; i < s_npt; i++) {
        PmuThr *t = &s_pt[i];
        const float *r = t->rate;
        float ipc = r[0x68] / 1000.f;
        if (t->seen < 4 || t->cpu < 0.02f) continue;
        fprintf(stderr, "[PMU] sum %-22s cpu %3.0f%% ipc %.2f | stall: icache %4.1f%% dcache %4.1f%% tlb %4.1f%% "
                "write %4.1f%% pld %4.1f%% dmb %4.1f%% | nodispatch %4.1f%% empty %4.1f%% | per 1000 instr: "
                "imiss %.1f dmiss %.1f (of %.0f accesses) mispred %.1f swpc %.1f ldst %.0f vfp %.0f neon %.0f\n",
                t->name, 100.f * t->cpu, ipc,
                r[0x60] / 10.f, r[0x61] / 10.f, r[0x62] / 10.f, r[0x81] / 10.f, r[0x80] / 10.f, r[0x86] / 10.f,
                r[0x66] / 10.f, r[0x67] / 10.f,
                ipc > 0 ? r[0x01] / ipc : 0, ipc > 0 ? r[0x03] / ipc : 0, ipc > 0 ? r[0x04] / ipc : 0,
                ipc > 0 ? r[0x10] / ipc : 0, ipc > 0 ? r[0x0C] / ipc : 0,
                ipc > 0 ? r[0x72] / ipc : 0, ipc > 0 ? r[0x73] / ipc : 0, ipc > 0 ? r[0x74] / ipc : 0);
    }
}

/* The game thread counts for itself. A thread's counters are saved only when
 * it is switched out, and the game thread almost never is, so another thread
 * reading them gets stale values (build 48p's game-thread numbers were
 * nonsense: 57% to 105% of a core). XInputGetState calls this once a frame on
 * the game thread; every DAH2_PMU seconds it reads its own counters, starts
 * the next bank and hands the reading to the reporter. */
typedef struct { int bank; SceUInt32 cyc, v[6]; uint32_t frames; uint64_t us; } SelfSample;
static SelfSample s_self_ring[8];
static volatile uint32_t s_self_seq;
static int s_pmu_ok, s_pmu_secs = 2;

void vita_pmu_self_tick(void)
{
    static uint32_t calls, flips0;
    static int bank = -1;
    static uint64_t t0;
    static SceUID me;
    uint64_t now;
    if (!s_pmu_ok || (++calls & 7u)) return;
    now = sceKernelGetProcessTimeWide();
    if (bank >= 0 && now - t0 < (uint64_t)s_pmu_secs * 1000000u) return;
    if (me <= 0) me = vita_game_thread_uid();
    if (me <= 0 || sceKernelGetThreadId() != me) return;
    scePerfArmPmonStop(0);
    if (bank >= 0) {
        SelfSample *o = &s_self_ring[s_self_seq & 7u];
        scePerfArmPmonGetCounterValue(0, 31, &o->cyc);
        for (int c = 0; c < 6; c++)
            scePerfArmPmonGetCounterValue(0, (SceUInt32)c, &o->v[c]);
        o->bank = bank;
        o->us = now - t0;
        o->frames = vita_present_flips() - flips0;
        __sync_synchronize();
        s_self_seq++;
    }
    bank = (bank + 1) & 3;
    for (int c = 0; c < 6; c++)
        scePerfArmPmonSelectEvent(0, (SceUInt32)c, s_bank[bank].ev[c]);
    scePerfArmPmonReset(0);
    flips0 = vita_present_flips();
    t0 = sceKernelGetProcessTimeWide();
    scePerfArmPmonStart(0);
}

static void pmu_self_report(uint32_t *last, int mhz)
{
    while (*last != s_self_seq) {
        SelfSample o = s_self_ring[*last & 7u];
        int tb = o.bank;
        double secs = o.us / 1e6;
        PmuThr *t = pmu_find(vita_game_thread_uid(), "game(self)", -2, 0);
        (*last)++;
        if (!t || o.cyc == 0 || secs <= 0) continue;
        t->self = 1;
        for (int c = 0; c < 6; c++)
            t->rate[s_bank[tb].ev[c]] = 1000.f * (float)o.v[c] / (float)o.cyc;
        t->cpu = mhz > 0 ? (float)(o.cyc / (secs * mhz * 1e6)) : 0.f;
        t->seen++;
        fprintf(stderr, "[PMU] %c %-22s cpu %3.0f%% %6.1fM cyc | %s %.1f  %s %.1f  %s %.1f  "
                "%s %.1f  %s %.1f  %s %.1f  (/kc) | %.1f fps, %.2fM cyc/frame\n",
                s_bank[tb].tag, t->name, 100.f * t->cpu, o.cyc / 1e6,
                s_bank[tb].nm[0], t->rate[s_bank[tb].ev[0]], s_bank[tb].nm[1], t->rate[s_bank[tb].ev[1]],
                s_bank[tb].nm[2], t->rate[s_bank[tb].ev[2]], s_bank[tb].nm[3], t->rate[s_bank[tb].ev[3]],
                s_bank[tb].nm[4], t->rate[s_bank[tb].ev[4]], s_bank[tb].nm[5], t->rate[s_bank[tb].ev[5]],
                o.frames / secs, o.frames ? o.cyc / 1e6 / o.frames : 0.0);
    }
}

static void *pmu_thread(void *arg)
{
    uint32_t self_last = 0;
    int period = (int)(intptr_t)arg, win = 0;
    uint32_t flips0 = vita_present_flips();
    uint64_t w0 = sceKernelGetProcessTimeWide();
    sceKernelDelayThread(500 * 1000);
    for (;;) {
        SceUID ids[PMU_T];
        const char *names[PMU_T];
        int roles[PMU_T], masks[PMU_T], n;
        n = vita_thread_list(ids, names, roles, masks, PMU_T - 1);
        for (int i = 0; i < n; i++) {
            PmuThr *t;
            if (ids[i] == sceKernelGetThreadId()) continue;
            t = pmu_find(ids[i], names[i], roles[i], masks[i]);
            if (t && !t->dead && t->bank < 0) pmu_arm(t, win & 3);   /* new: start it on this window's bank */
        }
        sceKernelDelayThread((SceUInt)period * 1000000u);
        {
            uint64_t now = sceKernelGetProcessTimeWide();
            uint32_t fl = vita_present_flips();
            double secs = (now - w0) / 1e6;
            int mhz = scePowerGetArmClockFrequency();
            int b = win & 3;
            fprintf(stderr, "[PMU] ---- window %d bank %c: %.2f s, %.1f fps, CPU %d MHz ----\n",
                    win, s_bank[b].tag, secs, secs > 0 ? (fl - flips0) / secs : 0.0, mhz);
            for (int i = 0; i < s_npt; i++) {
                PmuThr *t = &s_pt[i];
                SceUInt32 cyc = 0, v[6] = { 0 };
                int bad = 0;
                if (t->dead || t->bank < 0) continue;
                if (scePerfArmPmonStop(t->id) < 0) { t->dead = 1; continue; }   /* gone */
                bad |= scePerfArmPmonGetCounterValue(t->id, 31, &cyc) < 0;
                for (int c = 0; c < 6; c++)
                    bad |= scePerfArmPmonGetCounterValue(t->id, (SceUInt32)c, &v[c]) < 0;
                {
                    double tw = (sceKernelGetProcessTimeWide() - t->t0) / 1e6;
                    int tb = t->bank;
                    float cpu = (tw > 0 && mhz > 0) ? (float)(cyc / (tw * mhz * 1e6)) : 0.f;
                    if (!bad && cyc > 0) {
                        for (int c = 0; c < 6; c++)
                            t->rate[s_bank[tb].ev[c]] = 1000.f * (float)v[c] / (float)cyc;
                        t->cpu = cpu;
                        t->seen++;
                        if (cpu >= 0.02f)
                            fprintf(stderr, "[PMU] %c %-22s cpu %3.0f%% %6.1fM cyc | %s %.1f  %s %.1f  %s %.1f  "
                                    "%s %.1f  %s %.1f  %s %.1f  (/kc)\n",
                                    s_bank[tb].tag, t->name, 100.f * cpu, cyc / 1e6,
                                    s_bank[tb].nm[0], t->rate[s_bank[tb].ev[0]], s_bank[tb].nm[1], t->rate[s_bank[tb].ev[1]],
                                    s_bank[tb].nm[2], t->rate[s_bank[tb].ev[2]], s_bank[tb].nm[3], t->rate[s_bank[tb].ev[3]],
                                    s_bank[tb].nm[4], t->rate[s_bank[tb].ev[4]], s_bank[tb].nm[5], t->rate[s_bank[tb].ev[5]]);
                    }
                }
                pmu_arm(t, (win + 1) & 3);
            }
            pmu_self_report(&self_last, mhz);
            if ((win & 3) == 3) pmu_summary();
            w0 = now; flips0 = fl; win++;
        }
    }
    return NULL;
}

static void vita_pmu_start(void)
{
    const char *e = getenv("DAH2_PMU");
    int secs = e ? atoi(e) : 2, status = 0;
    SceIoStat st;
    SceUID m;
    extern int xbox_host_thread_start(void *(*fn)(void *), void *arg, int role, size_t stack);
    if (secs <= 0 || sceIoGetstat("app0:libperf.suprx", &st) < 0) return;
    m = sceKernelLoadStartModule("app0:libperf.suprx", 0, NULL, 0, NULL, &status);
    if (m < 0 || status != 0) {
        fprintf(stderr, "[PMU] libperf did not start (module 0x%08X, status 0x%08X): is libperf.skprx under *KERNEL?\n",
                (unsigned)m, (unsigned)status);
        return;
    }
    fprintf(stderr, "[PMU] libperf loaded: counting every thread, a %d s window per bank of events\n", secs);
    s_pmu_secs = secs;
    s_pmu_ok = 1;
    xbox_host_thread_start(pmu_thread, (void *)(intptr_t)secs, 1 /* helper core */, 64 * 1024);
}

/* ---- Where the game thread is, by the guest's own call stack -------------
 *
 * DAH2_GSTACK=1 (env.txt): a helper thread looks at the game thread's guest
 * stack 500 times a second and counts every return address it finds there
 * (a word inside the title's code that follows a call instruction). Each
 * count is a sample during which that call was in progress: the inclusive
 * time of the calling function's subtree, the callers above the hot leaves.
 * The guest stack pointer read from the game thread's register file is the
 * one its code last spilled, so the deepest frames can be stale; the
 * outer ones, which this is for, are not. Every DAH2_GSTACK_SECS (30) the
 * busiest call sites go to the log; tools/gstack.py names their functions. */
#define GS_HBITS 14
static struct { uint32_t ret, n; } s_gs[1u << GS_HBITS];
static uint32_t s_gs_samples, s_gs_top[1u << GS_HBITS];

static int gs_is_ret(uint32_t ra)
{
    const uint8_t *c;
    if (ra < 0x00011006u || ra >= 0x0029B000u) return 0;
    c = XBOX_HOSTPTR(ra);
    if (c[-5] == 0xE8) return 1;                                  /* call rel32 */
    if (c[-2] == 0xFF && ((c[-1] & 0xF8) == 0xD0 || ((c[-1] & 0xF8) == 0x10 && (c[-1] & 7) != 4 && (c[-1] & 7) != 5))) return 1;
    if (c[-3] == 0xFF && (c[-2] & 0xF8) == 0x50 && (c[-2] & 7) != 4) return 1;   /* call [r+d8] */
    if (c[-6] == 0xFF && (c[-5] == 0x15 || ((c[-5] & 0xF8) == 0x90 && (c[-5] & 7) != 4))) return 1;
    if (c[-4] == 0xFF && c[-3] == 0x54) return 1;                 /* call [sib+d8] */
    if (c[-3] == 0xFF && c[-2] == 0x14) return 1;                 /* call [sib] */
    if (c[-7] == 0xFF && c[-6] == 0x94) return 1;                 /* call [sib+d32] */
    return 0;
}

static void gs_count(uint32_t ra, int top)
{
    uint32_t h = (ra * 2654435761u) >> (32 - GS_HBITS);
    for (unsigned k = 0; k < 32; k++, h = (h + 1) & ((1u << GS_HBITS) - 1)) {
        if (s_gs[h].ret == ra) { s_gs[h].n++; if (top) s_gs_top[h]++; return; }
        if (!s_gs[h].ret) { s_gs[h].ret = ra; s_gs[h].n = 1; s_gs_top[h] = top ? 1u : 0u; return; }
    }
}

static int gs_cmp(const void *a, const void *b)
{
    const uint32_t *x = a, *y = b;
    return (x[1] < y[1]) - (x[1] > y[1]);
}

static void *gs_thread(void *arg)
{
    int secs = (int)(intptr_t)arg;
    uint64_t t0 = sceKernelGetProcessTimeWide();
    static uint32_t seen[512];
    static uint32_t list[1u << GS_HBITS][2];
    for (;;) {
        RecompCtx *c;
        sceKernelDelayThread(2000);
        c = recomp_ctx_count() > 0 ? recomp_ctx_get(0) : NULL;
        if (c) {
            uint32_t esp = c->r_esp & ~3u, end, a;
            int nseen = 0, first = 1;
            if (esp >= 0x00780000u && esp < 0x00F80000u) {
                end = esp + 0x4000u < 0x00F80000u ? esp + 0x4000u : 0x00F80000u;
                for (a = esp; a < end; a += 4) {
                    uint32_t v = *(const uint32_t *)XBOX_HOSTPTR(a);
                    if (gs_is_ret(v)) {
                        int k;
                        for (k = 0; k < nseen && seen[k] != v; k++) {}
                        if (k < nseen) continue;            /* recursion: once a sample */
                        if (nseen < 512) seen[nseen++] = v;
                        gs_count(v, first);
                        first = 0;
                    }
                }
                s_gs_samples++;
            }
        }
        if (sceKernelGetProcessTimeWide() - t0 >= (uint64_t)secs * 1000000u) {
            uint32_t n = 0, i;
            for (i = 0; i < (1u << GS_HBITS); i++)
                if (s_gs[i].ret) { list[n][0] = s_gs[i].ret; list[n][1] = s_gs[i].n; n++; }
            qsort(list, n, sizeof list[0], gs_cmp);
            fprintf(stderr, "[GSTACK] %u samples of the game thread's guest stack (inclusive counts by call site):\n", s_gs_samples);
            for (i = 0; i < n && i < 400; i++) {
                uint32_t h = (list[i][0] * 2654435761u) >> (32 - GS_HBITS), top = 0;
                for (unsigned k = 0; k < 32; k++, h = (h + 1) & ((1u << GS_HBITS) - 1))
                    if (s_gs[h].ret == list[i][0]) { top = s_gs_top[h]; break; }
                fprintf(stderr, "[GSTACK] %08X %u %u\n", list[i][0], list[i][1], top);
            }
            fprintf(stderr, "[GSTACK] end\n");
            memset(s_gs, 0, sizeof s_gs); memset(s_gs_top, 0, sizeof s_gs_top);
            s_gs_samples = 0;
            t0 = sceKernelGetProcessTimeWide();
        }
    }
    return NULL;
}

static void vita_gstack_start(void)
{
    const char *e = getenv("DAH2_GSTACK"), *t = getenv("DAH2_GSTACK_SECS");
    extern int xbox_host_thread_start(void *(*fn)(void *), void *arg, int role, size_t stack);
    if (!e || e[0] != '1') return;
    xbox_host_thread_start(gs_thread, (void *)(intptr_t)(t ? atoi(t) : 30), 1 /* helper core */, 64 * 1024);
    fprintf(stderr, "[GSTACK] sampling the game thread's guest stack 500 times a second\n");
#if !(defined(RECOMP_RA_KEEP) && RECOMP_RA_KEEP)
    fprintf(stderr, "[GSTACK] note: this build's calls do not write return addresses (b92 PUSHRA); "
                    "build with RECOMP_RA_KEEP=1 for meaningful callers\n");
#endif
}

#include "vita_hang.c"

void vita_prof_start(void)
{
    const char *e = getenv("DAH2_PROF_SECS");
#if defined(DAH2_RELEASE)
    int secs = e ? atoi(e) : 0;                 /* off unless asked for */
#else
    int secs = e ? atoi(e) : 20;
#endif
    extern int xbox_host_thread_start(void *(*fn)(void *), void *arg, int role, size_t stack);
    vita_hang_start();
    vita_pmu_start();
    vita_gstack_start();
    if (secs <= 0) return;
    xbox_host_thread_start(prof_thread, (void *)(intptr_t)secs, 1 /* helper core */, 256 * 1024);
    fprintf(stderr, "[PROF] sampling every 1 ms, report every %d s\n", secs);
}
