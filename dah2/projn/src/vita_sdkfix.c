/* vita_sdkfix.c -- fixes to VitaSDK's C runtime, by link wrap (rebuilt
 * Nov 12; first written in session 30 from what Grarak's MH3 Vita port found,
 * as our own code). DAH2_SDKFIX=<bits> chooses them (default all):
 *   1  waits: pthread-embedded's cancellable wait (every pthread_cond_wait,
 *      sem_wait and pthread_join) polls its semaphore every 0.5 ms to see
 *      whether the thread was cancelled -- 2000 wake-ups a second for each
 *      thread that sleeps, on the cores the GL queue, the audio and the
 *      helpers share. Nothing here cancels threads: the wait blocks in the
 *      kernel instead.
 *   2  post cap: a semaphore post never takes the count past its maximum
 *      (pthread-embedded's mutex semaphores leak counts; the failed post
 *      makes the kernel print a backtrace each time).
 *   4  clocks: clock_gettime / gettimeofday from the process time (one cheap
 *      call) instead of the C library's path, plus a wall time read once.
 */
#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <sys/time.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/error.h>
#include <psp2/rtc.h>

static int s_fix = -1;
static inline int fix_on(int bit)
{
    if (__builtin_expect(s_fix < 0, 0)) {
        const char *e = getenv("DAH2_SDKFIX");
        s_fix = e ? (int)strtol(e, NULL, 0) : 7;
    }
    return (s_fix & bit) != 0;
}
int dah2_sdkfix_bits(void) { (void)fix_on(1); return s_fix; }

/* ---- 1: blocking waits ---------------------------------------------------- */
extern int __real_pte_cancellable_wait(int sem, unsigned int *timeout_ms);
int __wrap_pte_cancellable_wait(int sem, unsigned int *timeout_ms)
{
    SceUInt us, *pt = NULL;
    int r;
    if (!fix_on(1))
        return __real_pte_cancellable_wait(sem, timeout_ms);
    if (timeout_ms) {
        us = *timeout_ms >= 4000000u ? 0xFFFFFFFFu : *timeout_ms * 1000u;
        pt = &us;
    }
    r = sceKernelWaitSema(sem, 1, pt);
    if (r >= 0)
        return 0;
    return r == (int)SCE_KERNEL_ERROR_WAIT_TIMEOUT ? ETIMEDOUT : EINVAL;
}

/* ---- 2: capped posts ----------------------------------------------------- */
extern int __real_pte_osSemaphorePost(int sem, int count);
int __wrap_pte_osSemaphorePost(int sem, int count)
{
    SceKernelSemaInfo info;
    if (!fix_on(2))
        return __real_pte_osSemaphorePost(sem, count);
    info.size = sizeof info;
    if (sceKernelGetSemaInfo(sem, &info) >= 0) {
        const int room = info.maxCount - info.currentCount;
        if (count > room) count = room;
        if (count <= 0) return 0;
    }
    sceKernelSignalSema(sem, count);
    return 0;
}

/* ---- 4: clocks ----------------------------------------------------------- */
extern int __real_clock_gettime(clockid_t id, struct timespec *tp);
extern int __real_gettimeofday(struct timeval *tv, void *tz);
static uint64_t s_wall0_us, s_proc0_us;
static void wall_base(void)
{
    if (!s_wall0_us) {
        struct timeval tv;
        __real_gettimeofday(&tv, NULL);
        s_proc0_us = sceKernelGetProcessTimeWide();
        s_wall0_us = (uint64_t)tv.tv_sec * 1000000u + (uint64_t)tv.tv_usec;
    }
}
int __wrap_clock_gettime(clockid_t id, struct timespec *tp)
{
    uint64_t us;
    if (!fix_on(4) || !tp)
        return __real_clock_gettime(id, tp);
    us = sceKernelGetProcessTimeWide();
    if (id != CLOCK_MONOTONIC) {
        if (id != CLOCK_REALTIME)
            return __real_clock_gettime(id, tp);
        wall_base();
        us = s_wall0_us + (us - s_proc0_us);
    }
    tp->tv_sec = (time_t)(us / 1000000u);
    tp->tv_nsec = (long)(us % 1000000u) * 1000L;
    return 0;
}
int __wrap_gettimeofday(struct timeval *tv, void *tz)
{
    uint64_t us;
    if (!fix_on(4) || !tv)
        return __real_gettimeofday(tv, tz);
    wall_base();
    us = s_wall0_us + (sceKernelGetProcessTimeWide() - s_proc0_us);
    tv->tv_sec = (time_t)(us / 1000000u);
    tv->tv_usec = (suseconds_t)(us % 1000000u);
    return 0;
}
