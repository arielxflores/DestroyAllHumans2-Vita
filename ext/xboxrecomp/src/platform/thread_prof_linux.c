/* Linux-only CPU sampler for one thread (RECOMP_THREAD_PROF=seconds).
 *
 * The Vita build times its GPU thread by stage; this finds what is inside a
 * stage. A POSIX timer on the calling thread's own CPU clock delivers SIGPROF
 * only while that thread runs, and the handler records the interrupted PC.
 * At the end the PCs are written out for addr2line. */
#if defined(__linux__)
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>

#define TP_MAX (1 << 20)
static uintptr_t *s_pcs;
static volatile unsigned s_n;
static uintptr_t s_base;

static void tp_handler(int sig, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = (ucontext_t *)uc_;
    (void)sig; (void)si;
    if (s_n < TP_MAX)
        s_pcs[s_n++] = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
}

static void tp_dump(void)
{
    const char *path = getenv("RECOMP_THREAD_PROF_OUT");
    FILE *f = fopen(path ? path : "/tmp/thread_prof.txt", "w");
    unsigned i;
    if (!f) return;
    fprintf(f, "base %lx\n", (unsigned long)s_base);
    for (i = 0; i < s_n; i++)
        fprintf(f, "%lx\n", (unsigned long)(s_pcs[i] - s_base));
    fclose(f);
}

void thread_prof_start_here(void)
{
    const char *e = getenv("RECOMP_THREAD_PROF");
    struct sigaction sa;
    struct sigevent sev;
    timer_t t;
    struct itimerspec its;
    clockid_t cid;
    Dl_info di;
    if (!e) return;
    s_pcs = (uintptr_t *)calloc(TP_MAX, sizeof *s_pcs);
    if (dladdr((void *)thread_prof_start_here, &di)) s_base = (uintptr_t)di.dli_fbase;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = tp_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, NULL);
    pthread_getcpuclockid(pthread_self(), &cid);
    memset(&sev, 0, sizeof sev);
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev.sigev_signo = SIGPROF;
    sev._sigev_un._tid = (pid_t)syscall(SYS_gettid);
    if (timer_create(cid, &sev, &t) != 0) { perror("timer_create"); return; }
    its.it_interval.tv_sec = 0; its.it_interval.tv_nsec = 1000000;   /* 1 ms of this thread's CPU */
    its.it_value = its.it_interval;
    timer_settime(t, 0, &its, NULL);
    atexit(tp_dump);
    fprintf(stderr, "[TPROF] sampling this thread every 1 ms of its CPU time\n");
}

/* Each report covers the samples since the previous one. */
void thread_prof_dump_now(void) { tp_dump(); if (!getenv("RECOMP_THREAD_PROF_ACC")) s_n = 0; }
#endif
