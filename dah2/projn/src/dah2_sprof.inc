/* dah2_sprof.inc -- desktop only (included by dah2_drawq.inc): a sampling
 * profiler of the process's CPU time. ITIMER_PROF at DAH2_SPROF_HZ (default
 * 2000) from DAH2_SPROF_START seconds (default 170) for DAH2_SPROF_SECS
 * (default 90); each SIGPROF lands on the thread that was running and notes
 * its tid, host pc, the game thread's phase (ph_mark) and the 4 return
 * addresses above the frame (rbp chain is not kept by -O2, so the stack's
 * words are scanned for executable addresses instead -- the first is usually
 * the caller). Written to DAH2_SPROF_OUT (default sprof.bin) with
 * /proc/self/maps; tools/sprof.py turns it into per-thread, per-phase lists.
 * Phases are marked only with DAH2_PHASES=1. */
#include <sys/time.h>
#include <sys/syscall.h>
#include <dirent.h>
extern char etext[];
#include <time.h>
/* Each thread gets its own timer on its own CPU clock (Linux: the clock of
 * tid is (~tid << 3) | 6; SIGEV_THREAD_ID sends the signal to that thread),
 * so a sample is a slice of that thread's CPU time: ITIMER_PROF's signal can
 * land on a sleeping thread. Threads that start later are not sampled. */
#define SP_MAXT 64
static timer_t s_sp_timers[SP_MAXT];
static int s_sp_nt;

#define SP_UP 14
typedef struct { uint64_t pc, up[SP_UP]; uint32_t tid; int8_t ph, role, pad[2]; } SpRec;
static int s_sp_on = -1;
static SpRec *s_sp_buf;
static volatile uint32_t s_sp_n;
static uint32_t s_sp_cap;
static uint64_t s_sp_t0, s_sp_start, s_sp_secs;
static int s_sp_state;              /* 0 waiting, 1 sampling, 2 written */
static volatile uint32_t s_sp_game_tid, s_sp_draw_tid;

static void sp_handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    const uint32_t i = __sync_fetch_and_add(&s_sp_n, 1u);
    (void)sig; (void)si;
    if (i < s_sp_cap) {
        SpRec *q = &s_sp_buf[i];
        const uint32_t tid = (uint32_t)syscall(SYS_gettid);
        const uintptr_t lo = (uintptr_t)__executable_start, hi = (uintptr_t)etext;   /* text only: data pointers on the stack are not return addresses */
        const uintptr_t *sp = (const uintptr_t *)(uintptr_t)uc->uc_mcontext.gregs[15];
        int k, n = 0;
        q->pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
        for (k = 0; k < SP_UP; k++) q->up[k] = 0;
        for (k = 0; k < 512 && n < SP_UP; k++) {    /* stack words that point into the executable's text */
            const uintptr_t w = sp[k];
            if (w > lo && w < hi) q->up[n++] = w;
        }
        q->tid = tid;
        q->ph = (int8_t)(tid == s_sp_game_tid ? s_ph_cur : -1);
        q->role = (int8_t)(tid == s_sp_game_tid ? 1 : tid == s_sp_draw_tid ? 2 : 0);
    }
}

static void sp_write(void)
{
    const char *out = getenv("DAH2_SPROF_OUT");
    FILE *f = fopen(out ? out : "sprof.bin", "wb");
    FILE *m;
    char line[512];
    uint32_t n = s_sp_n < s_sp_cap ? s_sp_n : s_sp_cap, hdr[4];
    if (!f) return;
    hdr[0] = 0x53505246u; hdr[1] = n; hdr[2] = (uint32_t)sizeof(SpRec); hdr[3] = SP_UP;
    fwrite(hdr, 4, 4, f);
    {
        const uint64_t exe = (uint64_t)(uintptr_t)__executable_start;
        fwrite(&exe, 8, 1, f);
    }
    fwrite(s_sp_buf, sizeof(SpRec), n, f);
    m = fopen("/proc/self/maps", "r");
    if (m) { while (fgets(line, sizeof line, m)) fputs(line, f); fclose(m); }
    fclose(f);
    fprintf(stderr, "[SPROF] %u samples written to %s\n", n, out ? out : "sprof.bin");
}

/* called once a frame from the game thread (the end of frame) */
static void sp_tick(void)
{
    if (__builtin_expect(s_sp_on == 0, 1)) return;
    if (s_sp_on < 0) {
        const char *e = getenv("DAH2_SPROF");
        s_sp_on = e && e[0] == '1';
        if (!s_sp_on) return;
        s_sp_start = (uint64_t)(getenv("DAH2_SPROF_START") ? atof(getenv("DAH2_SPROF_START")) : 170.0) * 1000000u;
        s_sp_secs = (uint64_t)(getenv("DAH2_SPROF_SECS") ? atof(getenv("DAH2_SPROF_SECS")) : 90.0) * 1000000u;
        s_sp_cap = 1u << 21;
        s_sp_buf = (SpRec *)calloc(s_sp_cap, sizeof(SpRec));
        s_sp_t0 = dq_us();
        if (!s_sp_buf) { s_sp_on = 0; return; }
    }
    s_sp_game_tid = (uint32_t)syscall(SYS_gettid);
    if (s_sp_state == 0 && dq_us() - s_sp_t0 >= s_sp_start) {
        struct sigaction sa;
        const char *hz = getenv("DAH2_SPROF_HZ");
        const long us = 1000000L / (hz ? atol(hz) : 2000L);
        DIR *d = opendir("/proc/self/task");
        struct dirent *de;
        memset(&sa, 0, sizeof sa);
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sa.sa_sigaction = sp_handler;
        sigaction(SIGPROF, &sa, NULL);
        while (d && (de = readdir(d)) && s_sp_nt < SP_MAXT) {
            const int tid = atoi(de->d_name);
            struct sigevent sev;
            struct itimerspec its;
            if (tid <= 0) continue;
            memset(&sev, 0, sizeof sev);
            sev.sigev_notify = 4;                 /* SIGEV_THREAD_ID */
            sev.sigev_signo = SIGPROF;
            sev._sigev_un._tid = tid;
            if (timer_create((clockid_t)((~(unsigned)tid << 3) | 6u), &sev, &s_sp_timers[s_sp_nt]) != 0) continue;
            its.it_interval.tv_sec = 0; its.it_interval.tv_nsec = us * 1000L;
            its.it_value = its.it_interval;
            timer_settime(s_sp_timers[s_sp_nt], 0, &its, NULL);
            s_sp_nt++;
        }
        if (d) closedir(d);
        s_sp_state = 1;
        s_sp_t0 = dq_us();
        fprintf(stderr, "[SPROF] sampling every %ld us of each of %d threads' CPU time for %.0f s\n", us, s_sp_nt, s_sp_secs / 1e6);
    } else if (s_sp_state == 1 && (dq_us() - s_sp_t0 >= s_sp_secs || s_sp_n >= s_sp_cap)) {
        int k;
        for (k = 0; k < s_sp_nt; k++) timer_delete(s_sp_timers[k]);
        s_sp_state = 2;
        sp_write();
    }
}
