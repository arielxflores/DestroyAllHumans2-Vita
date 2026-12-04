/*
 * DAH2 recomp - PS Vita entry point.
 *
 * Same boot order as the Linux harness. Differences that matter:
 *   - the guest register file lives behind r9 (RECOMP_CTX_REG), so the main
 *     thread gets one before anything touches a guest register;
 *   - guest memory is split per region (no fixed addresses on the Vita);
 *   - configuration that the desktop build takes from the environment is set
 *     here, since a Vita app has none;
 *   - logs go to ux0:data/dah2/boot.log.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>
#include <time.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/io/stat.h>

#include "platform/recomp_hostctx.h"
/* Runtime entry points (the umbrella header drags in the D3D8 layer). */

extern int xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size);
extern ptrdiff_t xbox_GetMemoryOffset(void);
extern void xbox_kernel_init(void);
extern void xbox_path_init(const char *game_dir, const char *save_dir);
extern void xbox_kernel_bridge_init(void);
extern void xbox_WatchdogStart(void);

#define DAH2_DIR "ux0:data/dah2"

/* ---- The log, off the game's threads -------------------------------------
 * stderr and stdout (fds 2 and 1) are files on the memory card, and a write
 * there can take hundreds of milliseconds: a psp2prof capture of build 47
 * (prof-48p-1) caught the game thread 1.3 s inside sceIoWrite printing a
 * [PROF] report, while the GPU thread sat behind its own log lines -- a
 * six-second freeze. Writes to fds 1 and 2 are copied into a ring here
 * (-Wl,--wrap=_write_r) and a helper thread puts them on the card; _exit and
 * abort (the watchdog's report, fatal errors) wait for it first. */
#include <pthread.h>
#include <reent.h>
/* Build 110: no lock and no system call on the writing side any more. 109-1 timed it: a log line cost its
 * writer 1.2 ms at boot ([LOGTEST]: 10 lines 12 ms) and 3-5 ms in play -- the GPU thread's [FPS] report
 * took 50-80 ms, the [PB] report 100-140 ms, each a frame of 100+ ms for the player every 5 and 10 s.
 * Each write took a pthread mutex (a kernel object here) and woke the writer thread on core 3 with
 * sceKernelSignalSema; a writer on core 3 preempted while holding the mutex held up every other.
 * Now: a spin lock around the copy alone (a microsecond; a holder preempted inside it is waited for with
 * short sleeps), and the writer thread looks for new text every 20 ms on its own. */
#define LOGR_SIZE (512u * 1024u)                 /* a power of two */
typedef struct { char buf[LOGR_SIZE]; volatile uint32_t w, r; uint32_t dropped; } LogRing;
static LogRing s_logr[2];                        /* [0] stdout (fd 1), [1] stderr (fd 2) */
static volatile uint32_t s_log_spin;
static pthread_mutex_t s_log_drain_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int s_log_async;
/* Build 114: the descriptors stdout and stderr really write to. freopen() gives boot.log and boot_stdout.log
 * descriptors of their own (not 1 and 2), so from build 48 on the ring only ever caught fds 1/2 -- which
 * nothing wrote to -- and every log line went to the memory card synchronously, 1-5 ms each, on whatever
 * thread printed it (113-1: [LOGTEST] "10 straight into the ring" never reached boot.log). */
static int s_log_fd[2] = { 1, 2 };
static inline int log_ring_of(int fd) { return fd == s_log_fd[1] ? 2 : fd == s_log_fd[0] ? 1 : 0; }
extern _ssize_t __real__write_r(struct _reent *r, int fd, const void *buf, size_t n);
extern void __real__exit(int code) __attribute__((noreturn));
extern void __real_abort(void) __attribute__((noreturn));

static inline void log_lock(void)
{
    unsigned spins = 0;
    while (__atomic_exchange_n(&s_log_spin, 1u, __ATOMIC_ACQUIRE)) {
        if (++spins > 200u) { sceKernelDelayThread(50); spins = 0; }   /* the holder was preempted */
    }
}
static inline void log_unlock(void) { __atomic_store_n(&s_log_spin, 0u, __ATOMIC_RELEASE); }

static void log_push(int fd, const void *buf, size_t n)
{
    LogRing *L = &s_logr[fd - 1];
    uint32_t w, room, k, i;
    log_lock();
    w = L->w;
    room = LOGR_SIZE - (w - L->r);
    k = n < room ? (uint32_t)n : room;
    for (i = 0; i < k; ) {
        uint32_t at = (w + i) % LOGR_SIZE, len = k - i;
        if (len > LOGR_SIZE - at) len = LOGR_SIZE - at;
        memcpy(L->buf + at, (const char *)buf + i, len);
        i += len;
    }
    __atomic_store_n(&L->w, w + k, __ATOMIC_RELEASE);
    L->dropped += (uint32_t)n - k;
    log_unlock();
}

_ssize_t __wrap__write_r(struct _reent *r, int fd, const void *buf, size_t n)
{
    const int ring = s_log_async ? log_ring_of(fd) : 0;
    if (!ring)
        return __real__write_r(r, fd, buf, n);
    log_push(ring, buf, n);
    return (_ssize_t)n;
}

/* Build 112: printing to stderr / stdout no longer goes through newlib's stdio at all. 111-1: with the
 * writing side of the ring free of locks and system calls, a log line still cost 1.1 ms at boot and
 * ~4.6 ms in play ([FPS] report 73-82 ms, [PB] 110-128 ms) -- the time is in newlib's FILE path on the
 * way to the ring, not in the ring. fprintf & co. on fds 1/2 are formatted here with vsnprintf (no FILE)
 * and copied into the ring (-Wl,--wrap=fprintf,vfprintf,printf,vprintf,fputs,puts,fwrite,fputc,putchar);
 * every other stream goes to newlib as before. [LOGTEST] at boot times both ways. */
#include <stdarg.h>
extern int __real_vfprintf(FILE *f, const char *fmt, va_list ap);
extern int __real_fprintf(FILE *f, const char *fmt, ...);
extern int __real_fputs(const char *s, FILE *f);
extern int __real_puts(const char *s);
extern size_t __real_fwrite(const void *p, size_t sz, size_t n, FILE *f);
extern int __real_fputc(int c, FILE *f);
extern int __real_putchar(int c);
/* (kept visible: under LTO the linker's --wrap references reach these only after the IR is optimised) */
#define WRAPFN __attribute__((used, externally_visible))
static inline int log_fd(FILE *f)
{
    int fd;
    if (!s_log_async || !f) return 0;
    fd = f->_file;
    return log_ring_of(fd);
}
WRAPFN int __wrap_vfprintf(FILE *f, const char *fmt, va_list ap)
{
    const int fd = log_fd(f);
    char b[768];
    va_list ap2;
    int n;
    if (!fd) return __real_vfprintf(f, fmt, ap);
    va_copy(ap2, ap);
    n = vsnprintf(b, sizeof b, fmt, ap);
    if (n >= 0) {
        if ((size_t)n < sizeof b) log_push(fd, b, (size_t)n);
        else {
            char *h = (char *)malloc((size_t)n + 1);
            if (h) { vsnprintf(h, (size_t)n + 1, fmt, ap2); log_push(fd, h, (size_t)n); free(h); }
            else log_push(fd, b, sizeof b - 1);
        }
    }
    va_end(ap2);
    return n;
}
WRAPFN int __wrap_fprintf(FILE *f, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = __wrap_vfprintf(f, fmt, ap);
    va_end(ap);
    return r;
}
WRAPFN int __wrap_vprintf(const char *fmt, va_list ap) { return __wrap_vfprintf(stdout, fmt, ap); }
WRAPFN int __wrap_printf(const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = __wrap_vfprintf(stdout, fmt, ap);
    va_end(ap);
    return r;
}
WRAPFN int __wrap_fputs(const char *str, FILE *f)
{
    const int fd = log_fd(f);
    if (!fd) return __real_fputs(str, f);
    log_push(fd, str, strlen(str));
    return 1;
}
WRAPFN int __wrap_puts(const char *str)
{
    const int fd = log_fd(stdout);
    if (!fd) return __real_puts(str);
    log_push(fd, str, strlen(str));
    log_push(fd, "\n", 1);
    return 1;
}
WRAPFN size_t __wrap_fwrite(const void *p, size_t sz, size_t n, FILE *f)
{
    const int fd = log_fd(f);
    if (!fd) return __real_fwrite(p, sz, n, f);
    log_push(fd, p, sz * n);
    return n;
}
WRAPFN int __wrap_fputc(int c, FILE *f)
{
    const int fd = log_fd(f);
    char ch = (char)c;
    if (!fd) return __real_fputc(c, f);
    log_push(fd, &ch, 1);
    return (unsigned char)c;
}
WRAPFN int __wrap_putchar(int c)
{
    const int fd = log_fd(stdout);
    char ch = (char)c;
    if (!fd) return __real_putchar(c);
    log_push(fd, &ch, 1);
    return (unsigned char)c;
}

static void log_drain(void)
{
    pthread_mutex_lock(&s_log_drain_lock);
    for (int f = 0; f < 2; f++) {
        LogRing *L = &s_logr[f];
        uint32_t w = __atomic_load_n(&L->w, __ATOMIC_ACQUIRE), r = L->r, d;
        while (r != w) {
            uint32_t at = r % LOGR_SIZE, len = w - r;
            if (len > LOGR_SIZE - at) len = LOGR_SIZE - at;
            __real__write_r(_REENT, s_log_fd[f], L->buf + at, len);
            r += len;
            __atomic_store_n(&L->r, r, __ATOMIC_RELEASE);
        }
        if (L->dropped) {
            char m[80];
            log_lock();
            d = L->dropped; L->dropped = 0;
            log_unlock();
            int k = snprintf(m, sizeof m, "[LOG] %u bytes of log dropped (the memory card was slow)\n", (unsigned)d);
            __real__write_r(_REENT, s_log_fd[f], m, (size_t)k);
        }
    }
    pthread_mutex_unlock(&s_log_drain_lock);
}

/* The writer runs on the helpers' core (3) at its default priority, as before build 108. (108 put it on
 * core 0 at the lowest priority: there the GL queue's thread and vitaGL's collector kept it off the CPU
 * from the moment vitaGL started, and 108-2's log stopped at "[MEM] before vitaGL" when the Vita fell
 * off Wi-Fi a few seconds later -- the last lines a run has are the ones that matter most.)
 * It also keeps the system from dimming the screen or suspending (sceKernelPowerTick every 5 s; the
 * GPU thread did that inside its [FPS] report until build 108). */
static void *log_thread(void *arg)
{
    uint64_t tick = 0;
    (void)arg;
    for (;;) {
        sceKernelDelayThread(20 * 1000);
        if (s_logr[0].w != s_logr[0].r || s_logr[1].w != s_logr[1].r || s_logr[0].dropped || s_logr[1].dropped)
            log_drain();
        {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now - tick >= 5000000u) {
                tick = now;
                sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
            }
        }
    }
    return NULL;
}

/* everything logged so far, on the card (the calling thread writes it) */
void vita_log_sync(void)
{
    if (s_log_async) log_drain();
}
void __wrap__exit(int code) { vita_log_sync(); __real__exit(code); }
void __wrap_abort(void) { vita_log_sync(); __real_abort(); }

static void vita_log_start(void)
{
    extern int xbox_host_thread_start(void *(*fn)(void *), void *arg, int role, size_t stack);
    s_log_fd[0] = fileno(stdout);    /* (build 114: freopen's descriptors) */
    s_log_fd[1] = fileno(stderr);
    if (s_log_fd[0] == s_log_fd[1]) s_log_fd[0] = -1;
    s_log_async = 1;                 /* before the thread: its own first lines are queued */
    if (xbox_host_thread_start(log_thread, NULL, 1 /* helper core */, 16 * 1024) != 0) {
        s_log_async = 0;
        return;
    }
    atexit(vita_log_sync);
}

/* These are read by name by the SDK's startup code, which link-time
 * optimisation cannot see: `used` keeps them (build 30 lost the first two,
 * and the game thread ran with the default stack on any of three cores). */
/* Guest code recurses on the host stack. */
__attribute__((used)) int sceUserMainThreadStackSize = 8 * 1024 * 1024;
/* The game thread runs alone on core 2; see the core layout in win32_compat.c. */
__attribute__((used)) int sceUserMainThreadCpuAffinityMask = 0x00040000;   /* SCE_KERNEL_CPU_MASK_USER_2 */
/* Guest memory comes from memblocks (see win32_compat.c); this heap is the
 * runtime's own -- file buffers, the rasteriser's caches, the log. */
__attribute__((used)) int _newlib_heap_size_user = 53 * 1024 * 1024;   /* b91: the flat dispatch table (10.6 MB) moved from the heap to .bss */

extern void xbe_entry_point(void);
extern int recomp_dispatch_init(void);
extern ptrdiff_t g_xbox_mem_offset;
extern void vita_present_init(void);
extern void vita_prof_start(void);

/* libgcc's emulated TLS (every __thread here) only keeps one copy per thread
 * when it can see pthread_cancel and friends -- it references them weakly and
 * otherwise assumes a single-threaded program, so every thread shared one
 * copy and the second thread to start crashed in its mutex. Linking them in
 * is the whole fix. */
#include <pthread.h>
__attribute__((used)) void *const dah2_link_pthread_for_tls[] = {
    (void *)&pthread_cancel, (void *)&pthread_once, (void *)&pthread_key_create,
    (void *)&pthread_getspecific, (void *)&pthread_setspecific,
};

/* KEY=VALUE lines from ux0:data/dah2/env.txt override the defaults below, so
 * a test can change the runtime's settings without a new build. */
static void load_env_file(const char *path)
{
    static char line[4096];
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *eq, *end = line + strlen(line);
        while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ')) *--end = 0;
        if (!line[0] || line[0] == '#' || !(eq = strchr(line, '='))) continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        fprintf(stderr, "[ENV] %s=%s\n", line, eq + 1);
    }
    fclose(f);
}

static int file_exists(const char *path)
{
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0;
}

static void *load_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    long n;
    void *p;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    p = malloc((size_t)n);
    if (p && fread(p, 1, (size_t)n, f) != (size_t)n) { free(p); p = NULL; }
    fclose(f);
    *size = (size_t)n;
    return p;
}

/* CPU time the game thread has used, for the renderer's [FPS] line: how busy
 * the guest's own code keeps its core. */
static SceUID g_game_thread_uid = -1;
SceUID vita_game_thread_uid(void) { return g_game_thread_uid; }
uint64_t host_game_thread_cpu_us(void)
{
    SceKernelThreadInfo info;
    if (g_game_thread_uid < 0)
        return 0;
    memset(&info, 0, sizeof info);
    info.size = sizeof info;
    if (sceKernelGetThreadInfo(g_game_thread_uid, &info) < 0)
        return 0;
    return (uint64_t)info.runClocks;
}

int main(int argc, char **argv)
{
    size_t xbe_size = 0;
    void *xbe;
    (void)argc; (void)argv;

    RECOMP_CTX_ENTER();          /* before any guest register is touched */

    sceIoMkdir(DAH2_DIR, 0777);
    freopen(DAH2_DIR "/boot.log", "w", stderr);
    freopen(DAH2_DIR "/boot_stdout.log", "w", stdout);
    setvbuf(stderr, NULL, _IOLBF, 0);
    setvbuf(stdout, NULL, _IOLBF, 0);
    vita_log_start();
    sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);

    /* The desktop build's run configuration. */
    setenv("RECOMP_PB_EXEC", "1", 0);
    setenv("RECOMP_TITLE_KEVENTS", "1", 0);
    setenv("RECOMP_VBLANK", "1", 0);
    setenv("RECOMP_HEAP_RECLAIM", "1", 0);
    setenv("RECOMP_GPU", "1", 0);              /* hardware renderer (vitaGL) */
    setenv("RECOMP_GPU_FENCE_EVENT", "0x26037C", 0);   /* D3D's fence event (miniport+0x1A4) */
    setenv("RECOMP_TEX_REPLACE", DAH2_DIR "/ps2glyphs.bin", 0);  /* PS2 button pictures */
    { void *volatile keep = (void *)dah2_link_pthread_for_tls; (void)keep; }

    fprintf(stderr, "=== Destroy All Humans! 2 - PS Vita recomp build ===\n");
    fprintf(stderr, "[CPU] game thread: affinity mask 0x%05X\n",
            (unsigned)sceKernelGetThreadCpuAffinityMask(sceKernelGetThreadId()));
    load_env_file(DAH2_DIR "/env.txt");
    {   /* build 108: what a log line costs here (106-1: the GPU thread's reports -- a few dozen lines with
         * floats -- were followed by a long frame; the kernel's integer-only summary was not) */
        char b[96];
        volatile int sink = 0;
        uint64_t t0 = sceKernelGetProcessTimeWide(), t1, t2, t3, t4;
        int i;
        for (i = 0; i < 200; i++) sink += snprintf(b, sizeof b, "x %.1f..%.1f y %.2f (%.4f)", i * 0.37, i * 1.5, i / 7.0, i * 0.001);
        t1 = sceKernelGetProcessTimeWide();
        for (i = 0; i < 200; i++) sink += snprintf(b, sizeof b, "x %d..%d y %u (%08X)", i * 37, i * 15, (unsigned)i / 7u, (unsigned)i * 1001u);
        t2 = sceKernelGetProcessTimeWide();
        for (i = 0; i < 10; i++) fprintf(stderr, "[LOGTEST] %d\n", i);
        t3 = sceKernelGetProcessTimeWide();
        {   /* (build 112: the same through newlib's stdio, and straight into the ring) */
            uint64_t a0, a1, a2;
            a0 = sceKernelGetProcessTimeWide();
            for (i = 0; i < 10; i++) __real_fprintf(stderr, "[LOGTEST] stdio %d\n", i);
            a1 = sceKernelGetProcessTimeWide();
            for (i = 0; i < 10; i++) log_push(2, "[LOGTEST] ring\n", 15);
            a2 = sceKernelGetProcessTimeWide();
            fprintf(stderr, "[LOGTEST] 10 lines through newlib's stdio %.2f ms, 10 straight into the ring %.3f ms\n",
                    (a1 - a0) / 1000.0, (a2 - a1) / 1000.0);
        }
        { struct tm tm; time_t tt = time(NULL); for (i = 0; i < 20; i++) localtime_r(&tt, &tm); }
        t4 = sceKernelGetProcessTimeWide();
        fprintf(stderr, "[LOGTEST] log descriptors: stdout %d, stderr %d\n", s_log_fd[0], s_log_fd[1]);
    fprintf(stderr, "[LOGTEST] 200 lines of floats formatted in %.2f ms, 200 of integers in %.2f ms; 10 log lines "
                "%.2f ms; 20 localtime_r %.2f ms (%d)\n", (t1 - t0) / 1000.0, (t2 - t1) / 1000.0, (t3 - t2) / 1000.0,
                (t4 - t3) / 1000.0, sink & 1);
    }
    { extern void dah2_settings_load(void); dah2_settings_load(); }   /* build 105: the settings screen's choices */
    {
        extern int dah2_sdkfix_bits(void);
        const int f = dah2_sdkfix_bits();
        fprintf(stderr, "[FIX] SDK fixes 0x%X (DAH2_SDKFIX): blocking waits %s, post cap %s, clocks %s\n", f,
                (f & 1) ? "on" : "off", (f & 2) ? "on" : "off", (f & 4) ? "on" : "off");
    }
    /* Sony's standard top speeds, the ones retail games may ask for (CPU 444,
     * bus 222, GPU 222, GPU crossbar 166 MHz) -- not an overclock; apps start
     * at 333 MHz. DAH2_CLOCKS=0 leaves the system's choice alone. */
    fprintf(stderr, "[CLOCK] at start: CPU %d MHz, bus %d MHz, GPU %d MHz, GPU crossbar %d MHz\n",
            scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
            scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
    {
        const char *e = getenv("DAH2_CLOCKS");
        if (!e || e[0] != '0') {
            /* only raised: a faster clock the player set (PSVshell's 500 MHz)
             * stays */
            if (scePowerGetArmClockFrequency() < 444) scePowerSetArmClockFrequency(444);
            if (scePowerGetBusClockFrequency() < 222) scePowerSetBusClockFrequency(222);
            if (scePowerGetGpuClockFrequency() < 222) scePowerSetGpuClockFrequency(222);
            if (scePowerGetGpuXbarClockFrequency() < 166) scePowerSetGpuXbarClockFrequency(166);
            fprintf(stderr, "[CLOCK] now: CPU %d MHz, bus %d MHz, GPU %d MHz, GPU crossbar %d MHz\n",
                    scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
                    scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
        }
    }
    {
        extern void vita_bench_run(void);
        vita_bench_run();
    }
    vita_prof_start();
    {
        extern void vita_pgo_start(void);   /* a training build's profile writer (vita_pgo.c) */
        vita_pgo_start();
    }
    xbe = load_file(DAH2_DIR "/default.xbe", &xbe_size);
    if (!xbe || !file_exists(DAH2_DIR "/blocks/system/shell/resident.pkg")) {
        extern void vita_message_screen(const char *title, const char *body);
        fprintf(stderr, "cannot load " DAH2_DIR "/default.xbe -- copy the game files first\n");
        fflush(stderr);
        vita_log_sync();
        vita_message_screen("Destroy All Humans! 2: the game files are missing",
            "This port needs the files from your own Xbox disc of the game.\n"
            "\n"
            "On a PC, make them with dah2_extract.py (see the README):\n"
            "    python3 dah2_extract.py \"Destroy All Humans 2.iso\" dah2 --movies\n"
            "then copy the dah2 folder to the Vita as  ux0:data/dah2\n"
            "\n"
            "ux0:data/dah2/default.xbe or the blocks folder was not found.");
        sceKernelExitProcess(1);
        return 1;
    }
    {   /* the USA/Europe disc's executable (FNV-1a 64) */
        const unsigned char *b = (const unsigned char *)xbe;
        uint64_t h = 0xCBF29CE484222325ull;
        size_t i;
        for (i = 0; i < xbe_size; i++) h = (h ^ b[i]) * 0x100000001B3ull;
        fprintf(stderr, "default.xbe: %u bytes, fnv64 %016llX\n", (unsigned)xbe_size, (unsigned long long)h);
        if (h != 0x7920611E913EB3BDull && !getenv("DAH2_ANY_XBE")) {
            extern void vita_message_screen(const char *title, const char *body);
            vita_log_sync();
            vita_message_screen("Destroy All Humans! 2: a different version of the game",
                "ux0:data/dah2/default.xbe is not the one this port was made for:\n"
                "Destroy All Humans! 2 for the Xbox, USA / Europe disc (2006).\n"
                "\n"
                "Make the game folder again from that disc with dah2_extract.py.\n"
                "(To try anyway, put the line DAH2_ANY_XBE=1 in ux0:data/dah2/env.txt.)");
            sceKernelExitProcess(1);
            return 1;
        }
    }
    if (!file_exists("ur0:data/libshacccg.suprx") && !file_exists("ur0:data/external/libshacccg.suprx")) {
        extern void vita_message_screen(const char *title, const char *body);
        fprintf(stderr, "libshacccg.suprx not found\n");
        vita_log_sync();
        vita_message_screen("Destroy All Humans! 2: the shader compiler is missing",
            "The game's graphics need libshacccg.suprx, the shader compiler that every\n"
            "vitaGL port uses, in ur0:data/ (or ur0:data/external/).\n"
            "\n"
            "Install it once with ShaRKBR33D (from VitaDB), then start the game again.");
        sceKernelExitProcess(1);
        return 1;
    }

    if (!getenv("RECOMP_GPU") || atoi(getenv("RECOMP_GPU")) == 0)
        vita_present_init();                   /* CPU renderer: blit to the display */

    if (!xbox_MemoryLayoutInit(xbe, xbe_size)) {
        fprintf(stderr, "xbox_MemoryLayoutInit failed\n");
        fflush(stderr);
        vita_log_sync();
        sceKernelExitProcess(1);
        return 1;
    }
    g_xbox_mem_offset = xbox_GetMemoryOffset();

    xbox_kernel_init();
    xbox_path_init(DAH2_DIR, NULL);
    xbox_kernel_bridge_init();
    if (!recomp_dispatch_init())
        fprintf(stderr, "[BOOT] flat dispatch unavailable\n");
    xbox_WatchdogStart();

    fprintf(stderr, "[BOOT] entering the title (esp 0x%08X)\n", g_esp);
    g_game_thread_uid = sceKernelGetThreadId();
    xbe_entry_point();
    fprintf(stderr, "game returned\n");
    fflush(stderr);
    vita_log_sync();
    sceKernelExitProcess(0);
    return 0;
}

/* vita-elf-create puts the module's SCE data after the code segment, inside
 * the gap before the data segment (aligned to 64 KB). When the code happens
 * to end just short of that boundary the gap is too small and the build
 * fails ("segment 1 overlaps"); this pads the read-only segment when that
 * happens (DAH2_SEG_PAD in the CMake file sizes it). */
#ifndef DAH2_SEG_PAD
#define DAH2_SEG_PAD 12288   /* 8192 until build 48p: its code then ended 3.2 KB short of the 64 KB boundary */
#endif
__attribute__((used)) const unsigned char dah2_seg_pad[DAH2_SEG_PAD] = { 1 };
