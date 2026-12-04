/*
 * Start-up micro-benchmarks for the Vita build (DAH2_BENCH=0 skips them).
 *
 * The code-generation choices that matter now are a few cycles each, but
 * there are hundreds of thousands of them a frame; how much each costs on
 * the A9 is a measurement, not a guess. Each test runs a loop of N
 * operations and prints nanoseconds per operation; ~100 ms in all, on the
 * game thread's core before the game starts.
 *
 *   float load     the unaligned-safe load the generated code uses for a
 *                  float through a pointer (ldr + vmov) against a NEON lane
 *                  load (vld1.32 {dN[0]}) and an aligned vldr
 *   x87 rounding   an x87 multiply at 24-bit precision as generated (round,
 *                  move to the core to check the exponent, branch) against
 *                  a plain double->float->double round trip
 *   clock          clock_gettime and sceKernelGetProcessTimeWide
 *   locks          pthread mutex lock+unlock against a compare-and-swap
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <arm_neon.h>
#include <psp2/kernel/processmgr.h>
#include <malloc.h>

typedef float __attribute__((aligned(1))) bench_uf;

static uint64_t now_us(void) { return sceKernelGetProcessTimeWide(); }

#define N_LOAD 2000000u
static float s_buf[1024 + 8] __attribute__((aligned(16)));

static __attribute__((noinline)) float sum_ldr(const uint8_t *p, uint32_t n)
{
    float a = 0, b = 0;
    uint32_t i;
    for (i = 0; i < n; i += 2) {
        uint32_t k = (i & 1023u) * 4u;
        a += *(const bench_uf *)(p + k);
        b += *(const bench_uf *)(p + k + 4);
    }
    return a + b;
}
static __attribute__((noinline)) float sum_vld1(const uint8_t *p, uint32_t n)
{
    float a = 0, b = 0;
    uint32_t i;
    for (i = 0; i < n; i += 2) {
        uint32_t k = (i & 1023u) * 4u;
        float32x2_t z = vdup_n_f32(0);
        a += vget_lane_f32(vld1_lane_f32((const float *)(p + k), z, 0), 0);
        b += vget_lane_f32(vld1_lane_f32((const float *)(p + k + 4), z, 0), 0);
    }
    return a + b;
}
static __attribute__((noinline)) float sum_vldr(const uint8_t *p, uint32_t n)
{
    float a = 0, b = 0;
    uint32_t i;
    for (i = 0; i < n; i += 2) {
        uint32_t k = (i & 1023u) * 4u;
        a += *(const float *)(p + k);
        b += *(const float *)(p + k + 4);
    }
    return a + b;
}

static __attribute__((noinline)) double r24_slow(double x) { return (double)(float)x; }
static inline __attribute__((always_inline)) double r24_check(double x)
{
    float f = (float)x;
    uint32_t b;
    __builtin_memcpy(&b, &f, 4);
    if (__builtin_expect(((b >> 23) & 0xFFu) - 1u < 0xFEu, 1))
        return (double)f;
    return r24_slow(x);
}
/* PC=24 rounding as 64-bit integer arithmetic in the NEON unit: round the
 * double's significand to 24 bits (to nearest, ties to even) keeping its
 * exponent -- exactly what the x87 does at PC=24 -- with no transfer to
 * the core and no branch. */
static inline __attribute__((always_inline)) double r24_neon(double x)
{
    double t, r;
    const uint64_t one_b = 1, c_b = 0x0FFFFFFFull;
    double one, c;
    __builtin_memcpy(&one, &one_b, 8);
    __builtin_memcpy(&c, &c_b, 8);
    __asm__("vshr.u64 %P[t], %P[x], #29\n\t"
            "vand %P[t], %P[t], %P[one]\n\t"
            "vadd.i64 %P[t], %P[t], %P[c]\n\t"
            "vadd.i64 %P[r], %P[x], %P[t]\n\t"
            "vshr.u64 %P[r], %P[r], #29\n\t"
            "vshl.u64 %P[r], %P[r], #29"
            : [t] "=&w"(t), [r] "=&w"(r)
            : [x] "w"(x), [one] "w"(one), [c] "w"(c));
    return r;
}
#define N_FP 1000000u
static __attribute__((noinline)) double chain_neon(double x, double m, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) x = r24_neon(x * m + 0.25);
    return x;
}
static __attribute__((noinline)) double chain_check(double x, double m, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) x = r24_check(x * m + 0.25);
    return x;
}
/* as the generated code does it: every x87 operation rounded on its own,
 * operands loaded from float memory (b33 measures the float-domain gain) */
static __attribute__((noinline)) double chain_check2(double x, const float *m, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) x = r24_check(r24_check(x * (double)m[i & 7u]) + (double)m[8]);
    return x;
}
static __attribute__((noinline)) float chain_float2(float x, const float *m, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) x = x * m[i & 7u] + m[8];
    return x;
}
static __attribute__((noinline)) double chain_plain(double x, double m, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) x = (double)(float)(x * m + 0.25);
    return x;
}
static __attribute__((noinline)) double chain_none(double x, double m, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) x = x * m + 0.25;
    return x;
}
static __attribute__((noinline)) float chain_float(float x, float m, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) x = x * m + 0.25f;
    return x;
}

/* float stores of a just-computed value: the generated code's unaligned-safe
 * store (vmov to a core register, then str: the move waits for the VFP),
 * an aligned vstr, and a NEON lane store (vst1.32 {dN[0]}, any alignment) */
#define N_ST 1000000u
static float s_out[1024 + 8] __attribute__((aligned(16)));
static __attribute__((noinline)) void st_ldr(uint8_t *p, float m, uint32_t n)
{
    float x = 1.0f;
    uint32_t i;
    for (i = 0; i < n; i++) {
        x = x * m + 0.25f;
        *(bench_uf *)(p + ((i & 1023u) * 4u)) = x;
    }
}
static __attribute__((noinline)) void st_vstr(uint8_t *p, float m, uint32_t n)
{
    float x = 1.0f;
    uint32_t i;
    for (i = 0; i < n; i++) {
        x = x * m + 0.25f;
        *(float *)(p + ((i & 1023u) * 4u)) = x;
    }
}
static __attribute__((noinline)) void st_vst1(uint8_t *p, float m, uint32_t n)
{
    float x = 1.0f;
    uint32_t i;
    for (i = 0; i < n; i++) {
        x = x * m + 0.25f;
        vst1_lane_f32((float *)(p + ((i & 1023u) * 4u)), vdup_n_f32(x), 0);
    }
}

/* Guest pointer chasing (build 33): a walk down a linked list of guest
 * addresses, the way translated code follows object pointers. Each next
 * address goes through the per-16 MB bias table (as generated: shift,
 * table load, add -- the table load sits between one load and the next),
 * through a range check that takes the RAM bias for an address below
 * 64 MB (compare and branch beside the chain, not in it), or straight off
 * one bias (the floor). The list is shuffled, 4096 nodes 64 bytes apart:
 * 256 KB, in the L2. A second run uses 256 nodes (16 KB, in the L1). */
#define N_CHASE 2000000u
static uintptr_t s_tab[256];
static uint32_t *s_chase;
static __attribute__((noinline)) uint32_t chase_table(uint32_t v, uint32_t n)
{
    const volatile uintptr_t *tv = s_tab;
    const uintptr_t *tab = (const uintptr_t *)tv;
    uint32_t i;
    for (i = 0; i < n; i++) {
        __asm__("" : "+r"(tab));
        v = *(const uint32_t *)(tab[v >> 24] + v + 8u);
    }
    return v;
}
static __attribute__((noinline)) uint32_t chase_guard(uint32_t v, uint32_t n)
{
    const uintptr_t *tab = s_tab;
    uintptr_t ram = s_tab[0];
    uint32_t i;
    for (i = 0; i < n; i++) {
        uintptr_t b;
        __asm__("" : "+r"(tab), "+r"(ram));
        if (__builtin_expect(v < 0x04000000u, 1)) b = ram; else b = tab[v >> 24];
        v = *(const uint32_t *)(b + v + 8u);
    }
    return v;
}
static __attribute__((noinline)) uintptr_t chase_slow_bias(uint32_t v) { return s_tab[v >> 24]; }
static __attribute__((noinline)) uint32_t chase_branch(uint32_t v, uint32_t n)
{
    uintptr_t ram = s_tab[0];
    uint32_t i;
    for (i = 0; i < n; i++) {
        uintptr_t b;
        __asm__("" : "+r"(ram));
        if (__builtin_expect(v >= 0x04000000u, 0)) b = chase_slow_bias(v); else b = ram;
        v = *(const uint32_t *)(b + v + 8u);
    }
    return v;
}
static __attribute__((noinline)) uint32_t chase_plain(uint32_t v, uint32_t n)
{
    uintptr_t ram = s_tab[0];
    uint32_t i;
    for (i = 0; i < n; i++) {
        __asm__("" : "+r"(ram));
        v = *(const uint32_t *)(ram + v + 8u);
    }
    return v;
}
static void chase_setup(uint32_t nodes)
{
    uint32_t i, *perm = (uint32_t *)malloc(nodes * 4u);
    uintptr_t bias;
    for (i = 0; i < nodes; i++) perm[i] = i;
    for (i = nodes - 1; i > 0; i--) {                 /* fixed-seed shuffle */
        uint32_t j = (i * 2654435761u + 12345u) % (i + 1), t = perm[i];
        perm[i] = perm[j]; perm[j] = t;
    }
    /* guest address of node k = 0x00100000 + perm-order offset; host = bias + guest */
    bias = (uintptr_t)s_chase - 0x00100000u;
    for (i = 0; i < 256; i++) s_tab[i] = bias;
    for (i = 0; i < nodes; i++) {
        uint32_t a = perm[i], b = perm[(i + 1) % nodes];
        s_chase[a * 16u + 2u] = 0x00100000u + b * 64u;
    }
    free(perm);
}

void vita_bench_run(void)
{
    const char *e = getenv("DAH2_BENCH");
    uint64_t t0, t1;
    volatile float vf;
    volatile double vd;
    uint32_t i;
#if defined(DAH2_RELEASE)
    if (!e || e[0] == '0')                      /* off unless asked for */
        return;
#else
    if (e && e[0] == '0')
        return;
#endif
    {   /* the VFP mode the game thread runs in: FZ (bit 24) flushes float
         * subnormals to zero, DN (bit 25) gives the default NaN */
        uint32_t fpscr;
        __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
        fprintf(stderr, "[BENCH] FPSCR %08X (FZ %u, DN %u, rounding %u)\n", fpscr, (fpscr >> 24) & 1u, (fpscr >> 25) & 1u, (fpscr >> 22) & 3u);
    }
    for (i = 0; i < 1024 + 8; i++) s_buf[i] = (float)i * 0.5f;

    t0 = now_us(); vf = sum_ldr((const uint8_t *)s_buf + 1, N_LOAD); t1 = now_us();
    fprintf(stderr, "[BENCH] float load ldr+vmov (unaligned): %.2f ns\n", (t1 - t0) * 1000.0 / N_LOAD);
    t0 = now_us(); vf = sum_vld1((const uint8_t *)s_buf + 1, N_LOAD); t1 = now_us();
    fprintf(stderr, "[BENCH] float load vld1 lane (unaligned): %.2f ns\n", (t1 - t0) * 1000.0 / N_LOAD);
    t0 = now_us(); vf = sum_vld1((const uint8_t *)s_buf, N_LOAD); t1 = now_us();
    fprintf(stderr, "[BENCH] float load vld1 lane (aligned): %.2f ns\n", (t1 - t0) * 1000.0 / N_LOAD);
    t0 = now_us(); vf = sum_ldr((const uint8_t *)s_buf, N_LOAD); t1 = now_us();
    fprintf(stderr, "[BENCH] float load ldr+vmov (aligned): %.2f ns\n", (t1 - t0) * 1000.0 / N_LOAD);
    t0 = now_us(); vf = sum_vldr((const uint8_t *)s_buf, N_LOAD); t1 = now_us();
    fprintf(stderr, "[BENCH] float load vldr (aligned): %.2f ns\n", (t1 - t0) * 1000.0 / N_LOAD);

    t0 = now_us(); vd = chain_check(1.0, 0.999, N_FP); t1 = now_us();
    fprintf(stderr, "[BENCH] x87 op at 24-bit precision, as generated: %.2f ns\n", (t1 - t0) * 1000.0 / N_FP);
    t0 = now_us(); vd = chain_neon(1.0, 0.999, N_FP); t1 = now_us();
    fprintf(stderr, "[BENCH] x87 op at 24-bit precision, NEON integer rounding: %.2f ns\n", (t1 - t0) * 1000.0 / N_FP);
    t0 = now_us(); vd = chain_plain(1.0, 0.999, N_FP); t1 = now_us();
    fprintf(stderr, "[BENCH] x87 op, plain double->float->double: %.2f ns\n", (t1 - t0) * 1000.0 / N_FP);
    t0 = now_us(); vd = chain_none(1.0, 0.999, N_FP); t1 = now_us();
    fprintf(stderr, "[BENCH] x87 op, double, no rounding: %.2f ns\n", (t1 - t0) * 1000.0 / N_FP);
    t0 = now_us(); vf = chain_float(1.0f, 0.999f, N_FP); t1 = now_us();
    fprintf(stderr, "[BENCH] x87 op, single precision: %.2f ns\n", (t1 - t0) * 1000.0 / N_FP);

    {
        static float mm[9] = { 0.999f, 0.998f, 0.997f, 0.996f, 0.995f, 0.994f, 0.993f, 0.992f, 0.25f };
        t0 = now_us(); vd = chain_check2(1.0, mm, N_FP); t1 = now_us();
        fprintf(stderr, "[BENCH] x87 multiply-add, each rounded, as generated: %.2f ns\n", (t1 - t0) * 1000.0 / N_FP);
        t0 = now_us(); vf = chain_float2(1.0f, mm, N_FP); t1 = now_us();
        fprintf(stderr, "[BENCH] x87 multiply-add in single precision: %.2f ns\n", (t1 - t0) * 1000.0 / N_FP);
    }
    t0 = now_us(); st_ldr((uint8_t *)s_out + 1, 0.999f, N_ST); t1 = now_us();
    fprintf(stderr, "[BENCH] float store vmov+str (unaligned-safe, as generated): %.2f ns\n", (t1 - t0) * 1000.0 / N_ST);
    t0 = now_us(); st_vstr((uint8_t *)s_out, 0.999f, N_ST); t1 = now_us();
    fprintf(stderr, "[BENCH] float store vstr (aligned): %.2f ns\n", (t1 - t0) * 1000.0 / N_ST);
    t0 = now_us(); st_vst1((uint8_t *)s_out + 1, 0.999f, N_ST); t1 = now_us();
    fprintf(stderr, "[BENCH] float store vst1 lane (unaligned): %.2f ns\n", (t1 - t0) * 1000.0 / N_ST);

    s_chase = (uint32_t *)memalign(64, 4096u * 64u);
    if (s_chase) {
        static const uint32_t sizes[2] = { 4096u, 256u };
        int k;
        for (k = 0; k < 2; k++) {
            uint32_t v0 = 0x00100000u, r = 0;
            chase_setup(sizes[k]);
            t0 = now_us(); r += chase_table(v0, N_CHASE); t1 = now_us();
            fprintf(stderr, "[BENCH] pointer chase %u KB, bias table: %.2f ns\n", sizes[k] / 16u, (t1 - t0) * 1000.0 / N_CHASE);
            t0 = now_us(); r += chase_guard(v0, N_CHASE); t1 = now_us();
            fprintf(stderr, "[BENCH] pointer chase %u KB, RAM range check (select): %.2f ns\n", sizes[k] / 16u, (t1 - t0) * 1000.0 / N_CHASE);
            t0 = now_us(); r += chase_branch(v0, N_CHASE); t1 = now_us();
            fprintf(stderr, "[BENCH] pointer chase %u KB, RAM range check (branch): %.2f ns\n", sizes[k] / 16u, (t1 - t0) * 1000.0 / N_CHASE);
            t0 = now_us(); r += chase_plain(v0, N_CHASE); t1 = now_us();
            fprintf(stderr, "[BENCH] pointer chase %u KB, one bias: %.2f ns\n", sizes[k] / 16u, (t1 - t0) * 1000.0 / N_CHASE);
            vd = (double)r;
        }
        free(s_chase);
    }
    {
        struct timespec ts;
        uint64_t s = 0;
        t0 = now_us();
        for (i = 0; i < 20000; i++) { clock_gettime(CLOCK_MONOTONIC, &ts); s += (uint64_t)ts.tv_nsec; }
        t1 = now_us();
        fprintf(stderr, "[BENCH] clock_gettime: %.0f ns\n", (t1 - t0) * 1000.0 / 20000);
        t0 = now_us();
        for (i = 0; i < 20000; i++) s += sceKernelGetProcessTimeWide();
        t1 = now_us();
        fprintf(stderr, "[BENCH] sceKernelGetProcessTimeWide: %.0f ns\n", (t1 - t0) * 1000.0 / 20000);
        vd = (double)s;
    }
    {
        pthread_mutex_t m;
        pthread_mutexattr_t a;
        volatile uint32_t word = 0;
        pthread_mutexattr_init(&a);
        pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&m, &a);
        t0 = now_us();
        for (i = 0; i < 20000; i++) { pthread_mutex_lock(&m); pthread_mutex_unlock(&m); }
        t1 = now_us();
        fprintf(stderr, "[BENCH] recursive pthread mutex lock+unlock: %.0f ns\n", (t1 - t0) * 1000.0 / 20000);
        t0 = now_us();
        for (i = 0; i < 20000; i++) {
            uint32_t z = 0;
            __atomic_compare_exchange_n(&word, &z, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
            __atomic_store_n(&word, 0u, __ATOMIC_SEQ_CST);
        }
        t1 = now_us();
        fprintf(stderr, "[BENCH] compare-and-swap lock+unlock: %.0f ns\n", (t1 - t0) * 1000.0 / 20000);
        pthread_mutex_destroy(&m);
    }
    (void)vf; (void)vd;
}
