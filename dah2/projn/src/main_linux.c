/*
 * DAH2 recomp - Linux host entry point (PC bring-up harness).
 *
 * Mirrors the toolkit template's boot order, but with a sigaction-based
 * crash reporter instead of the Win32 VEH/dbghelp path.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdbool.h>
#include <ucontext.h>
#include <execinfo.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>

#include <xbox/xboxrecomp.h>

#define DAH2_ENTRY_POINT 0x000FAF3Bu

extern void xbe_entry_point(void);
extern int recomp_dispatch_init(void);
extern ptrdiff_t g_xbox_mem_offset;
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;

extern __thread uint32_t g_eax, g_ecx, g_edx, g_esp;
extern __thread uint32_t g_ebx, g_esi, g_edi, g_ebp;

static void crash_handler(int sig, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = (ucontext_t *)uc_;
    uintptr_t fault = (uintptr_t)si->si_addr;
    uint32_t va = (uint32_t)(fault - (uintptr_t)g_xbox_mem_offset);
    void *rip = (void *)uc->uc_mcontext.gregs[REG_RIP];
    Dl_info di;

    fprintf(stderr, "\n[CRASH] signal %d at host RIP=%p fault=%p (guest VA 0x%08X)\n",
            sig, rip, (void *)fault, va);
    if (dladdr(rip, &di) && di.dli_sname)
        fprintf(stderr, "  in %s+0x%lx\n", di.dli_sname,
                (unsigned long)((uintptr_t)rip - (uintptr_t)di.dli_saddr));
    fprintf(stderr, "  guest eax=%08X ecx=%08X edx=%08X ebx=%08X\n",
            g_eax, g_ecx, g_edx, g_ebx);
    fprintf(stderr, "  guest esp=%08X ebp=%08X esi=%08X edi=%08X\n",
            g_esp, g_ebp, g_esi, g_edi);
    fprintf(stderr, "  recent ICALL targets:");
    for (int k = 0; k < 16; k++)
        fprintf(stderr, " %08X", g_icall_trace[(g_icall_trace_idx + k) & 15]);
    fprintf(stderr, "\n  guest stack code addrs:");
    if (g_esp) {
        const uint32_t *sp = (const uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp);
        int shown = 0;
        for (int i = 0; i < 512 && shown < 24; i++) {
            uint32_t v = sp[i];
            if (v >= 0x11000 && v < 0x29b500) { fprintf(stderr, " %08X", v); shown++; }
        }
    }
    fprintf(stderr, "\n  host backtrace:\n");
    {
        void *bt[32];
        int n = backtrace(bt, 32);
        backtrace_symbols_fd(bt, n, 2);
    }
    fflush(stderr);
    _exit(128 + sig);
}

static void *load_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *p = malloc((size_t)n);
    if (p && fread(p, 1, (size_t)n, f) != (size_t)n) { free(p); p = NULL; }
    fclose(f);
    *size = (size_t)n;
    return p;
}

static void *prof_exit_thread(void *arg)
{
    extern void thread_prof_dump_now(void);
    sleep(*(int *)arg);
    thread_prof_dump_now();
    fprintf(stderr, "[TPROF] written, exiting\n");
    _exit(0);
    return NULL;
}

/* Every 5 s: how often the x86-only behaviours (shift counts of 32+, float
 * conversions out of range) came up -- each one is a place the Vita went a
 * different way before they were made explicit. */
/* RECOMP_GPU_PHASES=<secs>: the GPU thread's stages, sampled every
 * millisecond (the Vita's profiler does the same in vita_prof.c). */
extern volatile uint32_t g_gpu_phase;
extern const char *nv2a_gpu_phase_name(uint32_t p);
static void *gpu_phase_thread(void *arg)
{
    int secs = *(int *)arg;
    static uint32_t n[32], meth[2048];
    uint32_t total = 0, i, j, k = 0;
    for (;;) {
        struct timespec ts = { 0, 1000000L };
        uint32_t ph;
        nanosleep(&ts, NULL);
        ph = g_gpu_phase;
        if (ph >= 0x10000u) { n[31]++; meth[ph & 0x7FFu]++; }
        else if (ph < 31) n[ph]++;
        total++;
        if (++k >= (uint32_t)secs * 1000u) {
            uint32_t order[32];
            for (i = 0; i < 32; i++) order[i] = i;
            for (i = 0; i < 32; i++)
                for (j = i + 1; j < 32; j++)
                    if (n[order[j]] > n[order[i]]) { uint32_t x = order[i]; order[i] = order[j]; order[j] = x; }
            fprintf(stderr, "[PHASE] GPU thread by stage (%u samples):\n", total);
            for (i = 0; i < 32 && n[order[i]]; i++)
                fprintf(stderr, "[PHASE]   %5.1f%%  %s\n", 100.0 * n[order[i]] / total,
                        order[i] == 31 ? "pushbuffer methods (below)" : nv2a_gpu_phase_name(order[i]));
            for (i = 0; i < 12; i++) {
                uint32_t best = 0, bi = 0, q;
                for (q = 0; q < 2048; q++) if (meth[q] > best) { best = meth[q]; bi = q; }
                if (!best) break;
                fprintf(stderr, "[PHASE]     %5.1f%%  method 0x%04X\n", 100.0 * best / total, bi << 2);
                meth[bi] = 0;
            }
            memset(meth, 0, sizeof meth);
            memset(n, 0, sizeof n);
            total = 0;
            k = 0;
        }
    }
    return NULL;
}

static void *diverge_thread(void *arg)
{
    extern uint32_t g_recomp_div_shift, g_recomp_div_cvt;
    extern const char *g_recomp_div_shift_fn, *g_recomp_div_cvt_fn;
    uint32_t ls = 0, lc = 0;
    (void)arg;
    for (;;) {
        sleep(5);
        if (g_recomp_div_shift != ls || g_recomp_div_cvt != lc) {
            fprintf(stderr, "[DIVERGE] shift>=32: %u (last in %s)  cvt out of range: %u (last in %s)\n",
                    g_recomp_div_shift, g_recomp_div_shift_fn ? g_recomp_div_shift_fn : "-",
                    g_recomp_div_cvt, g_recomp_div_cvt_fn ? g_recomp_div_cvt_fn : "-");
            ls = g_recomp_div_shift; lc = g_recomp_div_cvt;
        }
    }
    return NULL;
}

/* CPU time the game thread has used, for the renderer's [FPS] line. */
static pthread_t g_game_thread;
static volatile int g_have_game_thread;
uint64_t host_game_thread_cpu_us(void)
{
    clockid_t cid;
    struct timespec ts;
    if (!g_have_game_thread || pthread_getcpuclockid(g_game_thread, &cid) || clock_gettime(cid, &ts))
        return 0;
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

int main(int argc, char **argv)
{
    const char *game_dir = argc > 1 ? argv[1] : "game";
    char xbe_path[1024];
    size_t xbe_size = 0;
    void *xbe;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (getenv("DAH2_FTZ")) {   /* debugging: the Vita's flush-to-zero (ARM RunFast FZ) on the desktop: MXCSR FTZ | DAZ */
        unsigned int m;
        __asm__ volatile("stmxcsr %0" : "=m"(m));
        m |= 0x8040u;
        __asm__ volatile("ldmxcsr %0" : : "m"(m));
        fprintf(stderr, "[FTZ] MXCSR %08X\n", m);
    }
    {   /* RECOMP_VITA_SCHED=1: the game thread on CPU 0 (win32_compat.c) */
        extern int xbox_vsched_on(void);
        extern void xbox_vsched_role(int role);
        if (xbox_vsched_on()) xbox_vsched_role(3 /* XBOX_THREAD_ROLE_GAME */);
    }

    if (!getenv("DAH2_NO_CRASH_HANDLER")) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = crash_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        static char altstack[1 << 16];
        stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack) };
        sigaltstack(&ss, NULL);
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
        sigaction(SIGILL, &sa, NULL);
        sigaction(SIGFPE, &sa, NULL);
    }

    printf("=== Destroy All Humans! 2 - recomp host build ===\n");
    { extern void dah2_settings_load(void); dah2_settings_load(); }   /* build 105: the settings screen's choices */
    snprintf(xbe_path, sizeof(xbe_path), "%s/default.xbe", game_dir);
    xbe = load_file(xbe_path, &xbe_size);
    if (!xbe) { fprintf(stderr, "cannot load %s\n", xbe_path); return 1; }

    if (!xbox_MemoryLayoutInit(xbe, xbe_size)) {
        fprintf(stderr, "xbox_MemoryLayoutInit failed\n");
        return 1;
    }
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    printf("guest memory offset: %p\n", (void *)g_xbox_mem_offset);

    xbox_kernel_init();
    xbox_path_init(game_dir, NULL);
    xbox_kernel_bridge_init();

    if (!recomp_dispatch_init())
        fprintf(stderr, "[BOOT] flat dispatch unavailable\n");
    xbox_WatchdogStart();

    {   /* RECOMP_THREAD_PROF=main:<secs> -- sample the game thread for <secs>,
         * write the samples and exit (boot-time profiling) */
        const char *tp = getenv("RECOMP_THREAD_PROF");
        const char *colon = tp ? strchr(tp, ':') : NULL;
        if (tp && !strncmp(tp, "main", 4)) {
            extern void thread_prof_start_here(void);
            thread_prof_start_here();
        }
        if (colon) {        /* "<thread>:<secs>": stop the run after <secs> */
            static int secs;
            static pthread_t th;
            secs = atoi(colon + 1);
            pthread_create(&th, NULL, prof_exit_thread, &secs);
        }
    }
    {
        static pthread_t dth;
        pthread_create(&dth, NULL, diverge_thread, NULL);
    }
    if (getenv("RECOMP_GPU_PHASES")) {
        static pthread_t pth;
        static int psecs;
        psecs = atoi(getenv("RECOMP_GPU_PHASES"));
        if (psecs <= 0) psecs = 10;
        pthread_create(&pth, NULL, gpu_phase_thread, &psecs);
    }
    g_game_thread = pthread_self();
    g_have_game_thread = 1;
    printf("entry 0x%08X esp 0x%08X\n", DAH2_ENTRY_POINT, g_esp);
    xbe_entry_point();
    printf("game returned\n");
    return 0;
}

/* recomp_types.h (RECOMP_ABI_CHECK): a STK* access -- one postgen.py moved
 * to the stack fast path -- that fell outside guest RAM's first 64 MB. On
 * the Vita that access would have read the wrong memory. */
void recomp_stk_violation(uint32_t va)
{
    static int n;
    if (n++ < 20) {
        fprintf(stderr, "[STK] fast-path access at 0x%08X is outside the first 64 MB\n", va);
        fflush(stderr);
    }
}

/* recomp_types.h (RECOMP_ABI_CHECK): a MEMB* access whose base register and
 * final address lie in differently-mapped regions -- on the Vita it would
 * have used the base's bias and missed. */
void recomp_membase_violation(uint32_t reg, int32_t off)
{
    static int n;
    if (n++ < 20) {
        fprintf(stderr, "[MEMB] base 0x%08X offset %d crosses a mapping boundary\n", reg, off);
        fflush(stderr);
    }
}

/* recomp_types.h (RECOMP_ABI_CHECK, b34): a folded read-only constant whose
 * memory no longer holds the value folded in -- something wrote .rdata, and
 * the Vita build, which uses the literal, would differ. */
void recomp_rd_mismatch(uint32_t va, uint64_t lit, uint64_t mem)
{
    static int n;
    if (n++ < 20) {
        fprintf(stderr, "[RDC] constant at 0x%08X folded as 0x%llX, memory has 0x%llX\n", va,
                (unsigned long long)lit, (unsigned long long)mem);
        fflush(stderr);
    }
}

/* recomp_types.h (RECOMP_ABI_CHECK, b37): a register b37_patch.py left out
 * of a write-back (it should have been unchanged since the function's entry
 * or last call) differed from the register file -- on the Vita the callee
 * or the caller would have read a stale value. */
void recomp_spill_check(const char *fn, uint32_t bit)
{
    static int n;
    if (n++ < 40) {
        fprintf(stderr, "[SPILL] %s: register bit %03X written back though b37 found it unchanged\n", fn, bit);
        fflush(stderr);
    }
}

/* recomp_types.h (RECOMP_ABI_CHECK, b39): a value going into a float x87
 * local (fild, fld qword, a callee's st(0)) that was not exactly a float --
 * that function's x87 locals have to stay double (x87f_exclude.txt). */
void recomp_x87f_note(const char *fn, double x)
{
    static char seen[64][24];
    static int n;
    int i;
    for (i = 0; i < n; i++) if (!strcmp(seen[i], fn)) return;
    if (n < 64) { snprintf(seen[n], sizeof seen[n], "%s", fn); n++; }
    fprintf(stderr, "[X87F] %s: %.17g is not a float\n", fn, x);
    fflush(stderr);
}

/* DAH2_SWAP_TRACE: who presents each frame (debug). */
void dah2_swap_trace(uint32_t sp, uint32_t bp)
{
    static int on = -1;
    static unsigned n;
    const uint8_t *m = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t i, k = 0;
    char buf[512];
    int len;
    if (on < 0) on = getenv("DAH2_SWAP_TRACE") != NULL;
    if (!on) return;
    len = snprintf(buf, sizeof buf, "[SWAP] %u fn %08X tid %lu:", n++, bp, (unsigned long)pthread_self() % 100000);
    for (i = 0; i < 400 && k < 14; i++) {      /* code-looking words on the guest stack */
        uint32_t w = *(const uint32_t *)(m + sp + 4 * i);
        if (w >= 0x00011000u && w < 0x002A0000u) { len += snprintf(buf + len, sizeof buf - len, " %08X", w); k++; }
    }
    fprintf(stderr, "%s\n", buf);
}
