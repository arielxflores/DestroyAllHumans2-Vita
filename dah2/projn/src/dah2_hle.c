/*
 * DAH2 hand-written replacements for recompiled functions.
 *
 * Each function here takes the place of the generated body at the same
 * guest address (the recompiler is run with --exclude-manual on this file).
 * Calling convention reminder: on entry g_esp points at the guest return
 * address; stdcall callees pop return address + args before returning.
 */
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <stdio.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include "recomp_types.h"

/* XAPILIB XMountUtilityDrive(BOOL bFormatClean) @ 0x000FA4FF, stdcall.
 *
 * The XBE's init flags ask XAPI to mount (and format) the utility drive
 * before main(). On hardware that means picking one of the three cache
 * partitions, formatting it as FATX and linking Z: to it. The host has no
 * partitions to format; Z: is already routed to a host "Cache" directory by
 * the path layer, so all that matters is that the call reports success --
 * a FALSE here makes XapiInitProcess boot to the dashboard with
 * XLD_ERROR_INVALID_HARD_DISK, which is exactly the exit the first run hit. */
void sub_000FA4FF(void)
{
    uint32_t format_clean = MEM32(g_esp + 4);
    fprintf(stderr, "[DAH2] XMountUtilityDrive(bFormatClean=%u) -> TRUE (host Cache dir)\n",
            format_clean);
    g_eax = 1;
    g_esp += 8;   /* return address + 1 stdcall arg */
}

/* cpuid leaf-1 EDX. Default: the console's Pentium III (MMX+FXSR+SSE).
 * DAH2_CPU_FEATURES overrides it -- a bring-up switch for steering
 * middleware (Bink) onto its scalar paths while SIMD lifting is verified. */
#include <stdlib.h>
uint32_t dah2_cpu_features(void)
{
    static int init;
    static uint32_t v = 0x0383F9FFu;
    if (!init) {
        const char *e = getenv("DAH2_CPU_FEATURES");
        if (e && *e) v = (uint32_t)strtoul(e, NULL, 0);
        init = 1;
        fprintf(stderr, "[DAH2] cpuid features EDX=0x%08X\n", v);
    }
    return v;
}

#include <time.h>
volatile uint32_t g_dah2_watch_slot;
double dah2_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9; }

/* Bink entry points, passed straight through. DAH2_SNAP=<va>:<k> (PC only)
 * snapshots guest memory and registers around the k-th call of that one,
 * for checking the recompiled code against the original x86 in an emulator
 * (tools/bink_diff.py). */
#if !defined(__vita__)
static void snap_write(const char *tag)
{
    char path[128];
    FILE *f;
    snprintf(path, sizeof path, "/tmp/snap_%s_low.bin", tag);
    if ((f = fopen(path, "wb"))) { fwrite((void *)XBOX_PTR(0x00000000u), 1, 64u << 20, f); fclose(f); }
    snprintf(path, sizeof path, "/tmp/snap_%s_contig.bin", tag);
    if ((f = fopen(path, "wb"))) { fwrite((void *)XBOX_PTR(0x80000000u), 1, 64u << 20, f); fclose(f); }
    snprintf(path, sizeof path, "/tmp/snap_%s_regs.txt", tag);
    if ((f = fopen(path, "w"))) {
        fprintf(f, "eax %u\necx %u\nedx %u\nebx %u\nesp %u\nebp %u\nesi %u\nedi %u\n",
                g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi);
        fclose(f);
    }
}
static FILE *s_trace;
static uint32_t s_post_dst, s_post_pitch;
static uint32_t snap_hash(uint32_t va, uint32_t n)
{
    uint32_t h = 2166136261u, i;
    for (i = 0; i < n; i++) h = (h ^ MEM8(va + i)) * 16777619u;
    return h;
}
static void snap_trace(uint32_t va)
{
    if (s_trace && va == 0x0028BC70u) {
        uint32_t dst = MEM32(g_esp + 4), pitch = MEM32(g_esp + 8), co = MEM32(g_esp + 12), y, hd = 2166136261u;
        s_post_dst = dst; s_post_pitch = pitch;
        for (y = 0; y < 8; y++) hd = (hd ^ snap_hash(dst + y * pitch, 8)) * 16777619u;
        fprintf(s_trace, "H %08X coef %08X dst %08X\n", va, snap_hash(co, 256), hd);
    }
    if (s_trace)
        fprintf(s_trace, "%08X esp %08X a %08X %08X %08X %08X %08X %08X r %08X %08X %08X %08X %08X %08X\n", va, g_esp,
                MEM32(g_esp + 4), MEM32(g_esp + 8), MEM32(g_esp + 12), MEM32(g_esp + 16), MEM32(g_esp + 20), MEM32(g_esp + 24),
                g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi);
}
static void snap_post(uint32_t va)
{
    if (s_trace && va == 0x0028BC70u) {
        uint32_t y, hd = 2166136261u;
        for (y = 0; y < 8; y++) hd = (hd ^ snap_hash(s_post_dst + y * s_post_pitch, 8)) * 16777619u;
        fprintf(s_trace, "P %08X dst %08X\n", va, hd);
    }
}
static int snap_want(uint32_t va, int *n)
{
    static uint32_t want_va = 1;
    static int want_k;
    if (want_va == 1) {
        const char *e = getenv("DAH2_SNAP");
        want_va = 0;
        if (e) { want_va = (uint32_t)strtoul(e, NULL, 0); { const char *c = strchr(e, ':'); want_k = c ? atoi(c + 1) : 0; } }
    }
    return want_va == va && (*n)++ == want_k;
}
#define SNAP_WRAP(VA)                                                        \
    extern void sub_##VA##_xbox(void);                                       \
    void sub_##VA(void) {                                                    \
        static int n;                                                        \
        snap_trace(0x##VA##u);                                               \
        if (snap_want(0x##VA##u, &n)) {                                      \
            snap_write("before");                                            \
            s_trace = fopen("/tmp/rec_trace.txt", "w");                      \
            sub_##VA##_xbox();                                               \
            fclose(s_trace); s_trace = NULL;                                 \
            snap_write("after");                                             \
            fprintf(stderr, "[SNAP] 0x%s call captured\n", #VA);            \
            fflush(stderr);                                                  \
            _exit(0);                                                        \
        }                                                                    \
        sub_##VA##_xbox();                                                   \
        snap_post(0x##VA##u);                                                \
    }
#else
#define SNAP_WRAP(VA) extern void sub_##VA##_xbox(void); void sub_##VA(void) { sub_##VA##_xbox(); }
#endif
/* BinkOpen, BinkDoFrame and BinkCopyToBuffer: dah2_movie.c */
SNAP_WRAP(00288B20)
SNAP_WRAP(0028C000)
SNAP_WRAP(0028BC70)
SNAP_WRAP(0028CDF0)
SNAP_WRAP(00286890)
SNAP_WRAP(00286610)
SNAP_WRAP(002859F0)
SNAP_WRAP(00286200)
SNAP_WRAP(00286410)
SNAP_WRAP(002852F0)
SNAP_WRAP(00286C50)
SNAP_WRAP(00285980)
SNAP_WRAP(0028BC10)
SNAP_WRAP(0028BC40)

/* ---- hot library routines, native ----------------------------------------
 *
 * The game thread's profile on the Vita is flat except for a few library
 * routines it calls constantly; their translated bodies drag every operand
 * through the emulated x87 stack or the SSE register file. postgen renames
 * the generated bodies to *_xbox. */

/* _ftol2 @ 0x001C55FC (MSVC CRT): st(0) -> int64 in edx:eax, truncated
 * toward zero, st(0) popped. Out of range or NaN gives the x87 "integer
 * indefinite", as fistp does. Called with no stack arguments (cdecl). */
static int hle_check(void)
{
    static int c = -1;
    if (c < 0) c = getenv("DAH2_HLE_CHECK") != NULL;
    return c;
}
#if defined(DAH2_RELEASE)
#define hle_check() 0
#endif
extern void sub_001C55FC_xbox(void), sub_001CEC1B_xbox(void);
void sub_001C55FC(void)
{
    double v = g_fp_stack[g_fp_top];
    int64_t r;
    if (hle_check()) {                        /* compare with the translated body */
        static int n, bad;
        uint32_t esp0 = g_esp; int top0 = g_fp_top;
        uint32_t ea, ed; int topx;
        sub_001C55FC_xbox();
        ea = g_eax; ed = g_edx; topx = g_fp_top;
        g_esp = esp0; g_fp_top = top0;
        if (v > -9223372036854775808.0 && v < 9223372036854775808.0) r = (int64_t)v; else r = INT64_MIN;
        if ((uint32_t)r != ea || (uint32_t)((uint64_t)r >> 32) != ed || topx != ((top0 + 1) & 7)) {
            if (bad++ < 20) fprintf(stderr, "[HLE] _ftol2(%.17g): native %08X:%08X, translated %08X:%08X top %d/%d\n",
                                    v, (uint32_t)((uint64_t)r >> 32), (uint32_t)r, ed, ea, (top0 + 1) & 7, topx);
        } else if (n++ == 100000) fprintf(stderr, "[HLE] _ftol2: 100000 calls agree\n");
    }
    g_fp_top = (g_fp_top + 1) & 7;
    if (v > -2147483649.0 && v < 2147483648.0) {
        /* the usual case, one VFP conversion: a 64-bit one is a libgcc
         * call on the Vita */
        int32_t i = (int32_t)v;
        g_eax = (uint32_t)i;
        g_edx = (uint32_t)(i >> 31);
        g_esp += 4;
        return;
    }
    if (v > -9223372036854775808.0 && v < 9223372036854775808.0)
        r = (int64_t)v;
    else
        r = INT64_MIN;
    g_eax = (uint32_t)r;
    g_edx = (uint32_t)((uint64_t)r >> 32);
    g_esp += 4;
}

/* memmove @ 0x001C5270 (MSVC CRT, cdecl): dst, src, n -> dst. */
void sub_001C5270(void)
{
    uint32_t dst = MEM32(g_esp + 4), src = MEM32(g_esp + 8), n = MEM32(g_esp + 12);
    if (n) {
        if ((dst >> 24) == ((dst + n - 1) >> 24) && (src >> 24) == ((src + n - 1) >> 24)
                && dst + n > dst && src + n > src)
            memmove(XBOX_HOSTPTR(dst), XBOX_HOSTPTR(src), n);
        else if (dst <= src) {                 /* crosses a mapping: byte by byte */
            uint32_t i;
            for (i = 0; i < n; i++) MEM8(dst + i) = MEM8(src + i);
        } else {
            uint32_t i;
            for (i = n; i-- > 0; ) MEM8(dst + i) = MEM8(src + i);
        }
    }
    g_eax = dst;
    g_esp += 4;
}

/* D3DXMatrixMultiply, SSE build @ 0x001CEC1B (stdcall): out = m1 * m2,
 * row-major 4x4 floats, summed in the same order as the SSE code.
 * dah2_d3dx_matmul is the multiply itself, also called directly by the
 * engine's two wrappers around it (dah2_math.c). */
void dah2_d3dx_matmul(uint32_t out, uint32_t pa, uint32_t pb)
{
    float a[16], b[16], r[16];
    int i;
    memcpy(a, XBOX_HOSTPTR(pa), 64);
    memcpy(b, XBOX_HOSTPTR(pb), 64);
#if defined(__ARM_NEON)
    {
        float32x4_t b0 = vld1q_f32(b), b1 = vld1q_f32(b + 4), b2 = vld1q_f32(b + 8), b3 = vld1q_f32(b + 12);
        for (i = 0; i < 4; i++) {
            float32x4_t q = vmulq_n_f32(b0, a[i * 4 + 0]);
            q = vmlaq_n_f32(q, b1, a[i * 4 + 1]);
            q = vmlaq_n_f32(q, b2, a[i * 4 + 2]);
            q = vmlaq_n_f32(q, b3, a[i * 4 + 3]);
            vst1q_f32(r + i * 4, q);
        }
    }
#else
    {
        int j;
        for (i = 0; i < 4; i++)
            for (j = 0; j < 4; j++)
                r[i * 4 + j] = ((a[i * 4 + 0] * b[j] + a[i * 4 + 1] * b[4 + j])
                                + a[i * 4 + 2] * b[8 + j]) + a[i * 4 + 3] * b[12 + j];
    }
#endif
    memcpy(XBOX_HOSTPTR(out), r, 64);
}

void sub_001CEC1B(void)
{
    uint32_t out = MEM32(g_esp + 4), pa = MEM32(g_esp + 8), pb = MEM32(g_esp + 12);
    float a[16], b[16], r[16];
    int i;
    memcpy(a, XBOX_HOSTPTR(pa), 64);
    memcpy(b, XBOX_HOSTPTR(pb), 64);
#if defined(__ARM_NEON)
    {   /* four columns at a time; VMLA is not fused, so each lane rounds
         * exactly as the scalar sum below does (denormals aside) */
        float32x4_t b0 = vld1q_f32(b), b1 = vld1q_f32(b + 4), b2 = vld1q_f32(b + 8), b3 = vld1q_f32(b + 12);
        for (i = 0; i < 4; i++) {
            float32x4_t q = vmulq_n_f32(b0, a[i * 4 + 0]);
            q = vmlaq_n_f32(q, b1, a[i * 4 + 1]);
            q = vmlaq_n_f32(q, b2, a[i * 4 + 2]);
            q = vmlaq_n_f32(q, b3, a[i * 4 + 3]);
            vst1q_f32(r + i * 4, q);
        }
    }
#else
    {
        int j;
        for (i = 0; i < 4; i++)
            for (j = 0; j < 4; j++)
                r[i * 4 + j] = ((a[i * 4 + 0] * b[j] + a[i * 4 + 1] * b[4 + j])
                                + a[i * 4 + 2] * b[8 + j]) + a[i * 4 + 3] * b[12 + j];
    }
#endif
    if (hle_check()) {
        static int n, bad;
        uint32_t esp0 = g_esp;
        sub_001CEC1B_xbox();
        g_esp = esp0;
        if (memcmp(XBOX_HOSTPTR(out), r, 64)) {
            if (bad++ < 20) fprintf(stderr, "[HLE] matrix multiply differs from the translated body\n");
        } else if (n++ == 20000) fprintf(stderr, "[HLE] matrix multiply: 20000 calls agree\n");
    }
    memcpy(XBOX_HOSTPTR(out), r, 64);
    g_eax = out;
    g_esp += 16;
}

/* Counters for the x86-vs-ARM divergence sites (recomp_types.h: SHCNT,
 * CVTTSS2SI); only the desktop build counts. */
uint32_t g_recomp_div_shift, g_recomp_div_cvt;
const char *g_recomp_div_shift_fn, *g_recomp_div_cvt_fn;


/* D3DDevice_GetVisibilityTestResult(Index, pResult, pTimeStamp), stdcall.
 *
 * The render command list asks for a visibility test's pixel count right
 * after issuing it and spins (calling this) until the GPU has written the
 * report -- so the game thread waited for the GPU thread to work through
 * everything queued before it, every frame. The count the executor reports
 * is an estimate anyway (it does not rasterise), so a test that is not done
 * yet is answered at once with the last result that index produced (or
 * "visible" before it has one), and the title carries on. */
extern void sub_002504C0_xbox(void);
extern void dah2_drawq_guard_d3d(void);      /* dah2_drawq.inc */
static uint32_t s_vis_last[1024];
static uint8_t  s_vis_have[1024];
void sub_002504C0(void)
{
    uint32_t idx = MEM32(g_esp + 4), pres = MEM32(g_esp + 8), pts = MEM32(g_esp + 12);
    uint32_t slot = (idx ^ (idx >> 8)) & 1023u;
    dah2_drawq_guard_d3d();
    sub_002504C0_xbox();
    if (!pres)
        return;
    if (g_eax == 0x88760828u) {              /* D3DERR_TESTINCOMPLETE */
        MEM32(pres) = s_vis_have[slot] ? s_vis_last[slot] : 0x00FFFFFFu;
        if (pts) { MEM32(pts) = 0; MEM32(pts + 4) = 0; }
        g_eax = 0;
    } else if (g_eax == 0) {
        s_vis_last[slot] = MEM32(pres);
        s_vis_have[slot] = 1;
    }
}

/* b19: x87 results are kept as doubles (RECOMP_FP_PC); say so if the title
 * ever selects 24-bit precision, which it has not been seen to do. */
void recomp_fpcw_pc24(uint16_t cw)
{
    static int n;
    if (!n++)
        fprintf(stderr, "[X87] control word %04X selects 24-bit precision; x87 results are kept as doubles\n", cw);
}
