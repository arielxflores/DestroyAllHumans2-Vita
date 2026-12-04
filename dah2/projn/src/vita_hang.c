/* vita_hang.c -- the hang watcher (build 71, rebuilt Nov 12). #included at
 * the end of vita_prof.c (it uses gs_is_ret).
 *
 * A thread at a high priority (96) that sleeps 0.5 s at a time and writes
 * ux0:data/dah2/hang.txt (then hang2.txt ... up to four a run) through sceIo
 * when
 *   - a parallel-drawing job has run longer than DAH2_HANG_MS (3000) ms, or
 *   - no frame has been shown for 15 s, once the game has run 40 s.
 * The file names every thread of the process (priority, status, what it
 * waits on, the core, and the CPU it used over the next 300 ms) and every
 * guest register file (the guest function it last entered, sampled 20 times,
 * and the return addresses on its guest stack). tools/hang_report.py names
 * the guest addresses. A draw job stuck 10 s also leaves
 * ux0:data/dah2/drawq_off: the next start runs the end of frame in order
 * unless env.txt sets DAH2_DRAWQ. DAH2_HANG=0 turns the watcher off. */
#include <stdarg.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

extern uint32_t dah2_drawq_job_ms(void) __attribute__((weak));
extern int recomp_ctx_count(void);
extern RecompCtx *recomp_ctx_get(int i);

static char s_hang_buf[24 * 1024];
static int s_hang_len;
static void hp(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void hp(const char *fmt, ...)
{
    va_list ap;
    int n;
    if (s_hang_len >= (int)sizeof s_hang_buf - 1) return;
    va_start(ap, fmt);
    n = vsnprintf(s_hang_buf + s_hang_len, sizeof s_hang_buf - (size_t)s_hang_len, fmt, ap);
    va_end(ap);
    if (n > 0) s_hang_len += n;
    if (s_hang_len > (int)sizeof s_hang_buf - 1) s_hang_len = (int)sizeof s_hang_buf - 1;
}

static const char *hang_status(unsigned s)
{
    switch (s) {
    case 1: return "running"; case 2: return "ready"; case 4: return "standby";
    case 8: return "waiting"; case 16: return "suspended"; case 32: return "dormant";
    case 64: return "deleted"; case 128: return "dead";
    default: return "?";
    }
}

static void hang_write(int n, const char *why)
{
    enum { HT = 64 };
    static SceUID ids[HT];
    static const char *names[HT];
    static int roles[HT], masks[HT];
    static SceKernelThreadInfo ti[HT];
    static uint64_t clk0[HT];
    char path[64];
    int k, nt, nc;
    SceUID fd;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    s_hang_len = 0;
    hp("dah2 hang report %d: %s\n", n, why);
    hp("uptime %.1f s, frames shown %u, draw job running %u ms\n", t0 / 1e6, vita_present_flips(),
       dah2_drawq_job_ms ? dah2_drawq_job_ms() : 0u);
    nt = vita_thread_list(ids, names, roles, masks, HT);
    for (k = 0; k < nt; k++) {
        memset(&ti[k], 0, sizeof ti[k]);
        ti[k].size = sizeof ti[k];
        if (sceKernelGetThreadInfo(ids[k], &ti[k]) < 0) ti[k].size = 0;
        clk0[k] = ti[k].runClocks;
    }
    /* the guest register files, sampled while the threads' CPU is measured */
    nc = recomp_ctx_count();
    if (nc > 16) nc = 16;
    {
        static uint32_t cur[16][20];
        int s, i;
        for (s = 0; s < 20; s++) {
            for (i = 0; i < nc; i++) {
                RecompCtx *c = recomp_ctx_get(i);
                cur[i][s] = c ? c->r_cur : 0;
            }
            sceKernelDelayThread(15000);
        }
        hp("\nthreads (%d):\n", nt);
        for (k = 0; k < nt; k++) {
            SceKernelThreadInfo t1;
            uint64_t dt = sceKernelGetProcessTimeWide() - t0;
            memset(&t1, 0, sizeof t1);
            t1.size = sizeof t1;
            if (!ti[k].size || sceKernelGetThreadInfo(ids[k], &t1) < 0) {
                hp("  %08X %-28s (gone)\n", (unsigned)ids[k], names[k]);
                continue;
            }
            hp("  %08X %-28s role %2d prio %3d (init %3d) %-9s wait type %08X id %08X core %d mask %05X cpu %3.0f%%\n",
               (unsigned)ids[k], t1.name, roles[k], (int)t1.currentPriority, (int)t1.initPriority,
               hang_status(t1.status), (unsigned)t1.waitType, (unsigned)t1.waitId, (int)t1.currentCpuId,
               (unsigned)t1.currentCpuAffinityMask,
               dt ? 100.0 * (double)(t1.runClocks - clk0[k]) / (double)dt : 0.0);
        }
        hp("\nguest register files (%d):\n", recomp_ctx_count());
        for (i = 0; i < nc; i++) {
            RecompCtx *c = recomp_ctx_get(i);
            uint32_t esp, a, end;
            int m = 0;
            if (!c) continue;
            esp = c->r_esp & ~3u;
            hp("  ctx %d: eax %08X ecx %08X edx %08X ebx %08X esp %08X ebp %08X esi %08X edi %08X fs %08X\n",
               i, c->r_eax, c->r_ecx, c->r_edx, c->r_ebx, c->r_esp, c->r_ebp, c->r_esi, c->r_edi, c->r_fs_base);
            hp("    last entered:");
            for (s = 0; s < 20; s++) hp(" %08X", cur[i][s]);
#if defined(RECOMP_RA_KEEP) && RECOMP_RA_KEEP
            hp("\n    return addresses on its stack:");
#else
            /* b92: translated calls no longer write their return address (PUSHRA): what looks
             * like one here is a stale word or one the natives wrote (build with RECOMP_RA_KEEP=1) */
            hp("\n    return-address-like words on its stack (b92+: calls do not write them; stale):");
#endif
            if (esp >= 0x00010000u && esp < 0x04000000u) {
                end = esp + 0x4000u;
                if (end > 0x04000000u) end = 0x04000000u;
                for (a = esp; a < end && m < 32; a += 4) {
                    const uint32_t v = *(const uint32_t *)XBOX_HOSTPTR(a);
                    if (gs_is_ret(v)) { hp(" %08X", v); m++; }
                }
            }
            hp("\n");
        }
    }
    sceIoMkdir("ux0:data/dah2", 0777);
    if (n <= 1) snprintf(path, sizeof path, "ux0:data/dah2/hang.txt");
    else snprintf(path, sizeof path, "ux0:data/dah2/hang%d.txt", n);
    fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, s_hang_buf, (SceSize)s_hang_len);
        sceIoClose(fd);
    }
    fprintf(stderr, "[HANG] %s -> %s (%d bytes)\n", why, fd >= 0 ? path : "(could not write)", s_hang_len);
}

static void *hang_thread(void *arg)
{
    const char *e = getenv("DAH2_HANG_MS");
    const uint32_t lim = e ? (uint32_t)atoi(e) : 3000u;
    uint32_t flips = vita_present_flips();
    uint64_t last = sceKernelGetProcessTimeWide();
    int n = 0, job_told = 0, frame_told = 0, off_told = 0;
    (void)arg;
    sceKernelChangeThreadPriority(0, 96);
    for (;;) {
        const uint64_t now = sceKernelGetProcessTimeWide();
        const uint32_t f = vita_present_flips(), jm = dah2_drawq_job_ms ? dah2_drawq_job_ms() : 0u;
        char why[96];
        sceKernelDelayThread(500 * 1000);
        if (jm == 0) job_told = 0;
        if (jm > lim && !job_told && n < 4) {
            snprintf(why, sizeof why, "a parallel-drawing job has run for %u ms", jm);
            hang_write(++n, why);
            job_told = 1;
        }
        if (jm > 10000u && !off_told) {
            SceUID fd;
            sceIoMkdir("ux0:data/dah2", 0777);
            fd = sceIoOpen("ux0:data/dah2/drawq_off", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
            if (fd >= 0) { sceIoWrite(fd, "1\n", 2); sceIoClose(fd); }
            fprintf(stderr, "[HANG] a draw job stuck 10 s: ux0:data/dah2/drawq_off written (the next start draws in order)\n");
            off_told = 1;
        }
        if (f != flips) { flips = f; last = now; frame_told = 0; }
        else if (now > 40000000u && now - last > 15000000u && !frame_told && n < 4) {
            snprintf(why, sizeof why, "no frame shown for %.0f s", (now - last) / 1e6);
            hang_write(++n, why);
            frame_told = 1;
        }
    }
    return NULL;
}

static void vita_hang_start(void)
{
    const char *e = getenv("DAH2_HANG");
    extern int xbox_host_thread_start(void *(*fn)(void *), void *arg, int role, size_t stack);
    if (e && e[0] == '0') return;
    if (xbox_host_thread_start(hang_thread, NULL, 1 /* helper core */, 64 * 1024) == 0)
        fprintf(stderr, "[HANG] watcher on (a draw job over %s ms, or no frame for 15 s)\n",
                getenv("DAH2_HANG_MS") ? getenv("DAH2_HANG_MS") : "3000");
}
