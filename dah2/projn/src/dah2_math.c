/*
 * Native versions of the engine's vector and matrix helpers (build 29).
 *
 * The game's math library (0x139000-0x13DFFF: lengths, dot products,
 * distances, quaternion to matrix, 4x4 multiplies) is about a tenth of the
 * game thread, in small functions called hundreds of thousands of times a
 * second. Translated, each one pays for the guest memory model on every
 * operand, moves every float through an integer register (the generated
 * code cannot assume alignment), and rounds every x87 result to 24 bits
 * with a check. Natively the same operations, in the same order, stay in
 * VFP registers.
 *
 * Most bodies here are lifted mechanically from the translated code
 * (tools/sse_lift.py -> dah2_math_lifted.inc): the same scalar float
 * operations in the same order give the same bits (an x87 operation at
 * 24-bit precision on float operands is exactly the float operation). Each
 * entry point checks what the lift assumes -- 4-byte aligned operands in
 * contiguous guest memory, an output that does not overlap an input, the
 * x87 at 24-bit precision -- and runs the translated body otherwise.
 *
 * DAH2_PORTCHECK=1 (desktop) runs both on every call and compares the
 * registers, the x87 stack, the operands and the argument slots.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include "recomp_types.h"

/* An operand the lifted code may read or write directly: aligned, and all
 * of [va, va+n) in host-contiguous guest memory (RAM, or the contiguous
 * window over it). */
static inline int math_ok(uint32_t va, uint32_t n)
{
    uint32_t end = va + n - 1u;
    if (va & 3u) return 0;
    if (end < va || (va >> 26) != (end >> 26)) return 0;
    return va < 0x04000000u || (va >= 0x80000000u && va < 0x84000000u);
}
static inline int math_apart(uint32_t a, uint32_t na, uint32_t b, uint32_t nb)
{
    return a + na <= b || b + nb <= a;
}

/* what lifted bodies read besides their operands: a float constant in the
 * title's data (G), and a float argument on the guest stack (ARGF; the
 * lifted body runs before the entry point moves esp) */
#define G(va)     (*(const float *)XBOX_HOSTPTR(va))
#define ARGF(off) (*(const float *)XBOX_HOSTPTR(g_esp + (uint32_t)(off)))

#include "dah2_math_lifted.inc"

/* ---- port check -------------------------------------------------------- */

static int s_mpc_depth;
static int mpc_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("DAH2_PORTCHECK"); on = e && (!strcmp(e, "1") || strstr(e, "math")); }
    return on && !s_mpc_depth;
}

/* b32: the fast paths inlined at the call sites (recomp_math_inline.h) stay
 * off until the first native call has read the environment, and for good
 * when the port check or DAH2_NATIVE_MATH=0 is on, so those still see
 * every call. (With the port check on, math_on is never reached.) */
#if defined(DAH2_RELEASE)
int g_rmi_off = 0;      /* never written: link-time optimisation folds it */
#else
int g_rmi_off = 1;
#endif

/* DAH2_NATIVE_MATH=0 (env.txt) runs the translated bodies instead */
static int math_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("DAH2_NATIVE_MATH"), *p = getenv("DAH2_PORTCHECK");
        on = !(e && e[0] == '0');
        g_rmi_off = !on || (p && (!strcmp(p, "1") || strstr(p, "math")));
    }
    return on;
}

/* Release builds (build 47 on): no port check and no switching the natives
 * off, so every entry point is a straight call into its native body (the
 * checks cost a call and a few loads on every one of these very frequent
 * calls). */
#if defined(DAH2_RELEASE)
#define mpc_enabled() 0
#define math_on() 1
#endif

typedef struct {
    uint32_t r[8];      /* eax ecx edx ebx esp ebp esi edi */
    int top;
    double st[8];
    float xmm[8][4];
} MathRegs;

static void mregs_get(MathRegs *m)
{
    m->r[0] = g_eax; m->r[1] = g_ecx; m->r[2] = g_edx; m->r[3] = g_ebx;
    m->r[4] = g_esp; m->r[5] = g_ebp; m->r[6] = g_esi; m->r[7] = g_edi;
    m->top = g_fp_top;
    memcpy(m->st, (const void *)g_fp_stack, sizeof m->st);
    memcpy(m->xmm[0], &g_xmm0, 16); memcpy(m->xmm[1], &g_xmm1, 16);
    memcpy(m->xmm[2], &g_xmm2, 16); memcpy(m->xmm[3], &g_xmm3, 16);
    memcpy(m->xmm[4], &g_xmm4, 16); memcpy(m->xmm[5], &g_xmm5, 16);
    memcpy(m->xmm[6], &g_xmm6, 16); memcpy(m->xmm[7], &g_xmm7, 16);
}
static void mregs_set(const MathRegs *m)
{
    g_eax = m->r[0]; g_ecx = m->r[1]; g_edx = m->r[2]; g_ebx = m->r[3];
    g_esp = m->r[4]; g_ebp = m->r[5]; g_esi = m->r[6]; g_edi = m->r[7];
    g_fp_top = m->top;
    memcpy((void *)g_fp_stack, m->st, sizeof m->st);
    memcpy(&g_xmm0, m->xmm[0], 16); memcpy(&g_xmm1, m->xmm[1], 16);
    memcpy(&g_xmm2, m->xmm[2], 16); memcpy(&g_xmm3, m->xmm[3], 16);
    memcpy(&g_xmm4, m->xmm[4], 16); memcpy(&g_xmm5, m->xmm[5], 16);
    memcpy(&g_xmm6, m->xmm[6], 16); memcpy(&g_xmm7, m->xmm[7], 16);
}

typedef struct { const char *name; uint32_t checked, differ; } MathStat;

/* The memory a call may touch: each pointer register's operand (up to
 * 64 bytes), the pointer in the first argument slot's, and the argument
 * slots themselves. */
#define MPC_N 5
static void mpc_regions(uint32_t va[MPC_N])
{
    va[0] = g_ecx; va[1] = g_edx; va[2] = g_eax;
    va[3] = MEM32(g_esp + 4);
    va[4] = g_esp;
}
static int mpc_region_ok(uint32_t va)
{
    return va >= 0x1000u && math_ok(va & ~3u, 0x80);
}

/* ignore: registers (bit i = r[i]) the comparison leaves out -- scratch a
 * translated library routine leaves behind and no caller reads */
static void math_check_m(MathStat *st, void (*native)(void), void (*xlat)(void), unsigned ignore)
{
    uint8_t m0[MPC_N][0x80], mx[MPC_N][0x80];
    uint32_t va[MPC_N];
    MathRegs r0, rx, rn;
    int i, bad = 0;
    s_mpc_depth++;
    mpc_regions(va);
    for (i = 0; i < MPC_N; i++)
        if (mpc_region_ok(va[i])) memcpy(m0[i], XBOX_HOSTPTR(va[i] & ~3u), 0x80);
    mregs_get(&r0);
    xlat();
    mregs_get(&rx);
    for (i = 0; i < MPC_N; i++)               /* every region first: they can overlap */
        if (mpc_region_ok(va[i])) memcpy(mx[i], XBOX_HOSTPTR(va[i] & ~3u), 0x80);
    for (i = MPC_N - 1; i >= 0; i--)
        if (mpc_region_ok(va[i])) memcpy(XBOX_HOSTPTR(va[i] & ~3u), m0[i], 0x80);
    mregs_set(&r0);
    native();
    mregs_get(&rn);
    s_mpc_depth--;
    st->checked++;
    for (i = 0; i < 8; i++)
        if (rx.r[i] != rn.r[i] && !(ignore & (1u << i))) {
            static const char *const nm[8] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
            if (st->differ < 20) fprintf(stderr, "[PORTCHECK] %s: %s translated %08X native %08X\n", st->name, nm[i], rx.r[i], rn.r[i]);
            bad = 1;
        }
    if (rx.top != rn.top || memcmp(&rx.st[rx.top & 7], &rn.st[rn.top & 7], 8)) {
        if (st->differ < 20) fprintf(stderr, "[PORTCHECK] %s: x87 top %d/%d st0 %.9g / %.9g\n", st->name, rx.top, rn.top,
                                     rx.st[rx.top & 7], rn.st[rn.top & 7]);
        bad = 1;
    }
    if (memcmp(rx.xmm, rn.xmm, sizeof rx.xmm)) {
        if (st->differ < 20) fprintf(stderr, "[PORTCHECK] %s: xmm registers differ\n", st->name);
        bad = 1;
    }
    for (i = 0; i < MPC_N; i++)
        if (mpc_region_ok(va[i]) && memcmp(mx[i], XBOX_HOSTPTR(va[i] & ~3u), 0x80)) {
            /* the guest stack below the entry esp is the callee's scratch
             * (the x86 code pushes there, a native port need not): dead
             * once it returns, so not compared */
            uint32_t k, base = va[i] & ~3u;
            const uint8_t *n = XBOX_HOSTPTR(base);
            for (k = 0; k < 0x80; k += 4) {
                uint32_t a = base + k;
                if (a < r0.r[4] && a >= r0.r[4] - 0x400u) continue;
                if (memcmp(mx[i] + k, n + k, 4)) break;
            }
            if (k >= 0x80) continue;
            if (st->differ < 20) fprintf(stderr, "[PORTCHECK] %s: memory %08X+%X translated %08X native %08X\n", st->name,
                                         va[i] & ~3u, k, *(uint32_t *)(mx[i] + k), *(const uint32_t *)(n + k));
            bad = 1;
        }
    if (bad) st->differ++;
    if ((st->checked & 0x3FFFFu) == 0 || (bad && st->differ <= 3))
        fprintf(stderr, "[PORTCHECK] %s: %u calls compared, %u differ\n", st->name, st->checked, st->differ);
}

static void math_check(MathStat *st, void (*native)(void), void (*xlat)(void))
{
    math_check_m(st, native, xlat, 0);
}

#if defined(RECOMP_CTX_REG) && !defined(RECOMP_NO_PROF_HOOKS)
#define NPROF(va) (g_recomp_ctx->r_cur = (uint32_t)(va))
#else
#define NPROF(va) ((void)0)
#endif
#define MATH_ENTRY(addr) \
    void sub_##addr(void) \
    { \
        NPROF(0x##addr##u); \
        if (mpc_enabled()) { static MathStat st = { "math " #addr }; math_check(&st, math_##addr, sub_##addr##_xbox); return; } \
        if (!math_on()) { sub_##addr##_xbox(); return; } \
        math_##addr(); \
    }

MATH_ENTRY(0013BC90)
MATH_ENTRY(0013A0F0)
MATH_ENTRY(0013A8B0)
MATH_ENTRY(0013A200)
MATH_ENTRY(0013A140)
MATH_ENTRY(00139E40)
MATH_ENTRY(0013A090)
MATH_ENTRY(0013C0B0)
MATH_ENTRY(0013A1B0)
MATH_ENTRY(00139E90)
MATH_ENTRY(00139D10)
/* build 35: more of the helpers, lifted the same way (tools/sse_lift.py) */
MATH_ENTRY(00139B20)
MATH_ENTRY(00139A20)
MATH_ENTRY(00139DC0)
MATH_ENTRY(0013A330)
MATH_ENTRY(00139A80)
MATH_ENTRY(00139BC0)
MATH_ENTRY(0013C020)
MATH_ENTRY(00139F40)
MATH_ENTRY(0013B890)
MATH_ENTRY(0013E140)
MATH_ENTRY(00139D50)
MATH_ENTRY(0013B900)
MATH_ENTRY(001399F0)
MATH_ENTRY(00139CA0)
MATH_ENTRY(00139CE0)
MATH_ENTRY(00139D90)
MATH_ENTRY(00139AF0)
MATH_ENTRY(00139BF0)
MATH_ENTRY(0013E210)

/* ---- the two D3DXMatrixMultiply wrappers --------------------------------
 * 0x0013BC70: out = ecx, a = edx, b = [esp+4]; ret 4.
 * 0x0013BC80: out = ecx, a = ecx, b = edx (in place); ret.
 * Both push the arguments and call D3DXMatrixMultiply (native already,
 * dah2_hle.c); here they call it without the trip through the guest stack
 * and the call boundary: the same multiply, the same registers after
 * (eax = out from D3DX; the wrapper's own eax = [esp+4] load is
 * overwritten by it). */
extern void sub_0013BC70_xbox(void), sub_0013BC80_xbox(void);
extern void dah2_d3dx_matmul(uint32_t out, uint32_t pa, uint32_t pb);   /* dah2_hle.c */
static void math_0013BC70(void)
{
    uint32_t esp0 = g_esp;
    dah2_d3dx_matmul(g_ecx, g_edx, MEM32(esp0 + 4));
    g_eax = g_ecx;
    g_esp = esp0 + 8;
}
static void math_0013BC80(void)
{
    uint32_t esp0 = g_esp;
    dah2_d3dx_matmul(g_ecx, g_ecx, g_edx);
    g_eax = g_ecx;
    g_esp = esp0 + 4;
}
MATH_ENTRY(0013BC70)
MATH_ENTRY(0013BC80)

/* ---- build 40: three box and frame helpers that call the lifted ones -----
 * Straight-line SSE like the lifted helpers, but each calls one of them
 * (vector length, identity, scale), so tools/sse_lift.py does not take them;
 * written out by hand from the translated bodies, the same operations in the
 * same order (the port check compares them bit for bit). */

/* 0x0013CB90, thiscall: o = ecx (centre xyz, radius), box = [esp+4] (min xyz,
 * max xyz). o[0..2] = (min + max) * k, o[3] = |max - min| * k (k = 0.5 at
 * 0x29B720; the length through 0x0013A0F0 on the x87 stack, the multiply by
 * k an x87 fmul at 24-bit precision); ret 4. Leaves eax = box, ecx = the
 * extent vector's stack slot. */
extern void sub_0013CB90_xbox(void);
static void math_0013CB90(void)
{
    uint32_t esp0 = g_esp, va_o = g_ecx, va_b = MEM32(esp0 + 4);
    if (!((g_fp_control_word & 0x300u) == 0 && math_ok(va_o, 16) && math_ok(va_b, 24)
          && math_apart(va_o, 16, va_b, 24))) { sub_0013CB90_xbox(); return; }
    const float *b = (const float *)XBOX_HOSTPTR(va_b);
    float *o = (float *)XBOX_HOSTPTR(va_o);
    const float k = G(0x29B720);
    const float c0 = (b[0] + b[3]) * k, c1 = (b[4] + b[1]) * k, c2 = (b[5] + b[2]) * k;
    const float e[3] = { b[3] - b[0], b[4] - b[1], b[5] - b[2] };
    float len;
    lift_0013A0F0(e, &len);
    o[0] = c0; o[1] = c1; o[2] = c2;
    o[3] = len * k;
    g_eax = va_b;
    g_ecx = esp0 - 0xCu;
    g_esp = esp0 + 8;
}

/* 0x0013CC90, thiscall: o = ecx (a 3x4 frame + half extents), box = [esp+4].
 * Identity rotation (0x0013E140), then o[12..14] = (max - min) * k and the
 * translation column o[3], o[7], o[11] = min + o[12..14]; ret 4. Leaves
 * eax = box. */
extern void sub_0013CC90_xbox(void);
static void math_0013CC90(void)
{
    uint32_t esp0 = g_esp, va_o = g_ecx, va_b = MEM32(esp0 + 4);
    if (!(math_ok(va_o, 60) && math_ok(va_b, 24) && math_apart(va_o, 60, va_b, 24))) { sub_0013CC90_xbox(); return; }
    const float *b = (const float *)XBOX_HOSTPTR(va_b);
    float *o = (float *)XBOX_HOSTPTR(va_o);
    lift_0013E140(o);
    const float k = G(0x29B720);
    const float e0 = (b[3] - b[0]) * k, e1 = (b[4] - b[1]) * k, e2 = (b[5] - b[2]) * k;
    o[12] = e0; o[13] = e1; o[14] = e2;
    o[3] = b[0] + e0;
    o[7] = e1 + b[1];
    o[11] = e2 + b[2];
    g_eax = va_b;
    g_esp = esp0 + 8;
}

/* 0x0013CD90, o = ecx, b = edx, a = [esp+4] (3x4 frames, 15 floats used):
 * s = 1 / |a row 0| (0x0013A0F0, stored over the argument slot as a float),
 * o's rotation = (a's rows applied to b's) * s, o's translation column = the
 * same products + a[12..14] (unscaled), o[12..14] = b[12..14] * |a row 0|
 * (0x00139D10 with the stored length as its argument); ret 4. Leaves eax =
 * the length's bits, ecx = o + 0x30, edx = b + 0x30. */
extern void sub_0013CD90_xbox(void);
static void math_0013CD90(void)
{
    uint32_t esp0 = g_esp, va_o = g_ecx, va_b = g_edx, va_a = MEM32(esp0 + 4);
    if (!((g_fp_control_word & 0x300u) == 0 && math_ok(va_a, 60) && math_ok(va_b, 60) && math_ok(va_o, 60)
          && math_apart(va_o, 60, va_a, 60) && math_apart(va_o, 60, va_b, 60))) { sub_0013CD90_xbox(); return; }
    const float *A = (const float *)XBOX_HOSTPTR(va_a), *B = (const float *)XBOX_HOSTPTR(va_b);
    float *O = (float *)XBOX_HOSTPTR(va_o);
    float len, s, x;
    uint32_t lenbits;
    lift_0013A0F0(A, &len);
    s = G(0x29B7A8) / len;
    x = B[2] * A[8];  x = x + B[0] * A[0]; x = x + A[4] * B[1];  O[0] = x * s;
    x = B[2] * A[9];  x = x + B[1] * A[5]; x = x + A[1] * B[0];  O[1] = x * s;
    x = A[6] * B[1];  x = x + A[2] * B[0]; x = x + B[2] * A[10]; O[2] = x * s;
    x = B[6] * A[8];  x = x + B[5] * A[4]; x = x + B[4] * A[0];  O[4] = x * s;
    x = B[4] * A[1];  x = x + B[6] * A[9]; x = x + B[5] * A[5];  O[5] = x * s;
    x = B[4] * A[2];  x = x + B[6] * A[10]; x = x + B[5] * A[6]; O[6] = x * s;
    x = B[10] * A[8]; x = x + B[9] * A[4]; x = x + B[8] * A[0];  O[8] = x * s;
    x = B[8] * A[1];  x = x + B[10] * A[9]; x = x + B[9] * A[5]; O[9] = x * s;
    x = B[8] * A[2];  x = x + B[10] * A[10]; x = x + B[9] * A[6]; O[10] = x * s;
    x = B[11] * A[8]; x = x + B[7] * A[4]; x = x + B[3] * A[0];  O[3] = x + A[12];
    x = B[3] * A[1];  x = x + B[11] * A[9]; x = x + B[7] * A[5]; O[7] = x + A[13];
    x = B[3] * A[2];  x = x + B[11] * A[10]; x = x + B[7] * A[6]; O[11] = x + A[14];
    O[12] = B[12] * len; O[13] = B[13] * len; O[14] = B[14] * len;
    memcpy(&lenbits, &len, 4);
    MEM32(esp0 + 4) = lenbits;
    g_eax = lenbits;
    g_ecx = va_o + 0x30u;
    g_edx = va_b + 0x30u;
    g_esp = esp0 + 8;
}
MATH_ENTRY(0013CB90)
MATH_ENTRY(0013CC90)
MATH_ENTRY(0013CD90)

/* ---- small helpers with branches, ported by hand ------------------------ */

static inline int32_t cvtt_f2i(float v)          /* cvttss2si */
{
    if (!(v >= -2147483648.0f && v < 2147483648.0f)) return (int32_t)0x80000000u;
    return (int32_t)v;
}
static inline float f_of(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t u_of(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline void x87_push(float v)
{
    g_fp_top = (g_fp_top + 7u) & 7u;
    g_fp_stack[g_fp_top] = (double)v;
}

/* 0x0013C3C0 (cdecl, a, b): a / sqrt(b), or a constant when b equals
 * another (zero); x87 at 24-bit precision. ucomiss + lahf leave the
 * compare's flags in ah. */
extern void sub_0013C3C0_xbox(void);
static void math_0013C3C0(void)
{
    uint32_t esp0 = g_esp;
    float a = ARGF(4), b = ARGF(8), c = G(0x0029B7B0u), r;
    int un = (b != b) || (c != c);
    uint32_t ah = ((b == c || un) ? 0x40u : 0u) | (un ? 0x04u : 0u) | ((b < c || un) ? 0x01u : 0u) | 0x02u;
    if ((g_fp_control_word & 0x300u) != 0) { sub_0013C3C0_xbox(); return; }
    g_eax = (g_eax & 0xFFFF00FFu) | (ah << 8);
    if (b == c)                                 /* ordered and equal: jp not taken */
        r = G(0x002B1BACu);
    else
        r = a / sqrtf(b);
    x87_push(r);
    g_esp = esp0 + 12;
}
MATH_ENTRY(0013C3C0)

/* 0x0013B480 (cdecl, x): a table cosine. |x| scaled to table steps, the
 * two neighbouring entries blended by the fraction (from the far end of
 * the table in odd quarters), the sign from bits 5 and 6 of the step. The
 * result is also left in the argument slot, as the x86 code does. */
extern void sub_0013B480_xbox(void);
static void math_0013B480(void)
{
    uint32_t esp0 = g_esp, ecx, edx, eax;
    float x1 = ARGF(4) * G(0x002B1B80u), x0, x2, xr;
    x0 = (0.0f > x1) ? (0.0f - x1) : x1;
    ecx = (uint32_t)cvtt_f2i(x0);
    x0 = x0 - (float)(int32_t)ecx;
    x2 = x0;
    x1 = G(0x0029B7A8u) - x2;
    edx = ecx & 0x1Fu;
    if (!(ecx & 0x20u)) {
        x0 = G(edx * 4u + 0x003102F8u) * x1;
        x1 = G(edx * 4u + 0x003102FCu) * x2;
    } else {
        eax = 0x20u - edx;
        x1 = x1 * G(eax * 4u + 0x003102F8u);
        x0 = G(eax * 4u + 0x003102F4u) * x2;
    }
    eax = (uint32_t)((int32_t)ecx >> 1) ^ ecx;
    xr = x0 + x1;
    if (eax & 0x20u)
        xr = 0.0f - xr;
    MEM32(esp0 + 4) = u_of(xr);
    g_eax = eax; g_ecx = ecx; g_edx = edx;
    x87_push(xr);
    g_esp = esp0 + 8;
}
MATH_ENTRY(0013B480)

/* 0x0013A460 (ecx = out, edx = b, [esp+4] = a): out = (a > b ? a : b) per
 * component (comiss/ja: an unordered pair gives b). 0x0013A3D0: the same
 * with (b > a ? a : b). eax keeps the a pointer. */
extern void sub_0013A460_xbox(void), sub_0013A3D0_xbox(void);
static void math_0013A460(void)
{
    uint32_t esp0 = g_esp, pa = MEM32(esp0 + 4), pb = g_edx, po = g_ecx;
    int i;
    /* any overlap: one component at a time, read then written, as the x86
     * code does (the skeleton update passes out == b) */
    if (!(math_ok(pa, 12) && math_ok(pb, 12) && math_ok(po, 12))) { sub_0013A460_xbox(); return; }
    {
        const float *a = (const float *)XBOX_HOSTPTR(pa), *b = (const float *)XBOX_HOSTPTR(pb);
        float *o = (float *)XBOX_HOSTPTR(po);
        for (i = 0; i < 3; i++) o[i] = a[i] > b[i] ? a[i] : b[i];
    }
    g_eax = pa;
    g_esp = esp0 + 8;
}
static void math_0013A3D0(void)
{
    uint32_t esp0 = g_esp, pa = MEM32(esp0 + 4), pb = g_edx, po = g_ecx;
    int i;
    if (!(math_ok(pa, 12) && math_ok(pb, 12) && math_ok(po, 12))) { sub_0013A3D0_xbox(); return; }
    {
        const float *a = (const float *)XBOX_HOSTPTR(pa), *b = (const float *)XBOX_HOSTPTR(pb);
        float *o = (float *)XBOX_HOSTPTR(po);
        for (i = 0; i < 3; i++) o[i] = b[i] > a[i] ? a[i] : b[i];
    }
    g_eax = pa;
    g_esp = esp0 + 8;
}
MATH_ENTRY(0013A460)
MATH_ENTRY(0013A3D0)

/* 0x00098A90 (thiscall: ecx = out, four floats on the stack; ret 16): each
 * float times the scale at 0x0029C004 (255), truncated (_ftol2) and clamped
 * to 0..255, stored as a byte. x87 at 24-bit precision: the product rounded
 * to float is the float multiply, and where they could differ (overflow,
 * underflow) the truncation gives the same integer either way. eax = out,
 * edx = the high half of the last truncation, as the x86 code leaves them. */
extern void sub_00098A90_xbox(void);
static void math_00098A90(void)
{
    uint32_t esp0 = g_esp, out = g_ecx;
    float k = G(0x0029C004u);
    int64_t t = 0;
    int i;
    if ((g_fp_control_word & 0x300u) != 0) { sub_00098A90_xbox(); return; }
    for (i = 0; i < 4; i++) {
        float v = ARGF(4 + 4 * i) * k;
        int32_t e;
        t = recomp_ftol2((double)v);
        e = (int32_t)(uint32_t)t;
        MEM8(out + (uint32_t)i) = (uint8_t)(e < 0 ? 0 : e > 255 ? 255 : e);
    }
    g_eax = out;
    g_edx = (uint32_t)((uint64_t)t >> 32);
    g_esp = esp0 + 20;
}
MATH_ENTRY(00098A90)

/* 0x001A7540 (ecx = 8-byte records, edx = key bytes; returns ax = head): a
 * stable LSD radix sort of the singly linked list of records starting at
 * record 0 (the 16-bit link at +6, 0xFFFF ends it), one pass per key byte
 * from byte 0: deal each record onto the end of the bucket of its byte, then
 * chain the buckets 0..255 back into one list. The same reads and writes in
 * the same order as the x86 code (a key byte could share the link's bytes),
 * on host pointers, with the bucket tables in host memory instead of the
 * guest stack below esp (dead once it returns). Leaves eax = 0xFFFF0000 |
 * head, ecx = bucket 0's head in the last pass, ebp/seh frame as the x86
 * prologue publishes it. */
extern void sub_001A7540_xbox(void);
static void math_001A7540(void)
{
    uint32_t esp0 = g_esp, base = g_ecx, passes = g_edx, head = 0, ecx = 0, p;
    uint16_t heads[256], tails[256];
    uint8_t *r;
    if (!(base < 0x04000000u - 0x80000u)) { sub_001A7540_xbox(); return; }
    r = (uint8_t *)XBOX_HOSTPTR(base);
    memset(heads, 0xFF, sizeof heads);
    for (p = 0; p < passes; p++) {
        uint32_t i = head, b;
        while (i != 0xFFFFu) {
            uint8_t *rec = r + i * 8u;
            uint32_t k = rec[p];
            if (heads[k] == 0xFFFFu) heads[k] = (uint16_t)i;
            else { uint16_t v = (uint16_t)i; memcpy(r + tails[k] * 8u + 6u, &v, 2); }
            tails[k] = (uint16_t)i;
            { uint16_t nx; memcpy(&nx, rec + 6, 2); i = nx; }
        }
        head = 0xFFFFu;
        for (b = 256; b-- > 0; ) {
            ecx = heads[b];
            if (ecx != 0xFFFFu) {
                uint16_t h = (uint16_t)head;
                memcpy(r + tails[b] * 8u + 6u, &h, 2);
                head = ecx;
                heads[b] = 0xFFFFu;
            }
        }
    }
    g_eax = 0xFFFF0000u | head;
    g_ecx = ecx;
    g_ebp = g_seh_ebp = esp0 - 4u;
    g_esp = esp0 + 4u;
}
/* its port check compares every record the input list reaches, not only
 * the first 0x80 bytes the generic one looks at */
void sub_001A7540(void)
{
    NPROF(0x001A7540u);
    if (mpc_enabled() && g_ecx < 0x04000000u - 0x80000u) {
        static MathStat st = { "sort 001A7540" };
        static uint8_t r0[0x80000], rx[0x80000];
        uint32_t base = g_ecx, i = 0, n = 0, steps = 0, bytes;
        MathRegs m0, mx, mn;
        uint8_t *r = (uint8_t *)XBOX_HOSTPTR(base);
        while (i != 0xFFFFu && steps++ < 0x10000u) {
            uint16_t nx;
            if (i + 1 > n) n = i + 1;
            memcpy(&nx, r + i * 8u + 6u, 2);
            i = nx;
        }
        bytes = n * 8u;
        s_mpc_depth++;
        memcpy(r0, r, bytes);
        mregs_get(&m0);
        sub_001A7540_xbox();
        mregs_get(&mx);
        memcpy(rx, r, bytes);
        memcpy(r, r0, bytes);
        mregs_set(&m0);
        math_001A7540();
        mregs_get(&mn);
        s_mpc_depth--;
        st.checked++;
        if (memcmp(mx.r, mn.r, sizeof mx.r) || memcmp(rx, r, bytes)) {
            uint32_t k;
            for (k = 0; k < 8; k++)
                if (mx.r[k] != mn.r[k] && st.differ < 20)
                    fprintf(stderr, "[PORTCHECK] %s: register %u translated %08X native %08X\n", st.name, k, mx.r[k], mn.r[k]);
            for (k = 0; k < bytes; k++)
                if (rx[k] != r[k]) {
                    if (st.differ < 20) fprintf(stderr, "[PORTCHECK] %s: record byte +%X translated %02X native %02X\n", st.name, k, rx[k], r[k]);
                    break;
                }
            st.differ++;
        }
        if ((st.checked & (st.checked - 1u)) == 0 || (st.checked & 0xFFFFu) == 0)
            fprintf(stderr, "[PORTCHECK] %s: %u calls compared, %u differ (%u records last)\n", st.name, st.checked, st.differ, n);
        return;
    }
    if (!math_on()) { sub_001A7540_xbox(); return; }
    math_001A7540();
}

/* ---- _CIfmod (0x001C6BDA) -----------------------------------------------
 * st(1) rem st(0): both popped, the remainder pushed -- fprem's exact
 * remainder with the dividend's sign, which is C's fmod, at any precision
 * setting. The CRT gets there through _cintrindisp2 and _trandisp2: the
 * control word saved and set to 0x133F, both operands classified with fxam,
 * a table jump to the fprem loop (which the translation runs as one fmod),
 * the result checked for math errors, the control word put back -- some 250
 * x86 instructions around that one fmod, 1.5% of the game thread. Finite
 * operands and a non-zero divisor need none of it; a zero divisor, an
 * infinity or a NaN (where the CRT raises a math error) and a zero result
 * (signed differently) take the translated path. eax/ecx/edx keep the caller's values where the CRT leaves its
 * scratch, and ebp keeps the caller's published frame where the CRT's
 * prologue leaves its own: no caller of an intrinsic reads either. */
extern void sub_001C6BDA_xbox(void);
static void math_001C6BDA(void)
{
    int top = g_fp_top & 7;
    double y = g_fp_stack[top], x = g_fp_stack[(top + 1) & 7];
    double r;
    if (!isfinite(x) || !isfinite(y) || y == 0.0) { sub_001C6BDA_xbox(); return; }
    /* a zero remainder: the CRT answers +0 for a negative dividend where
     * fmod keeps the sign (-0); rare, so its own path */
    r = fmod(x, y);
    if (r == 0.0) { sub_001C6BDA_xbox(); return; }
    top = (top + 1) & 7;
    g_fp_stack[top] = r;
    g_fp_top = top;
    g_esp += 4;
}
void sub_001C6BDA(void)
{
    NPROF(0x001C6BDAu);
    if (mpc_enabled()) { static MathStat st = { "fmod 001C6BDA" }; math_check_m(&st, math_001C6BDA, sub_001C6BDA_xbox, 0x27u); return; }
    if (!math_on()) { sub_001C6BDA_xbox(); return; }
    math_001C6BDA();
}

/* ---- the grid query (0x00176E70) -----------------------------------------
 * thiscall: ecx = a grid of 16-bit cell heads, [esp+4] = out, [esp+8] = max;
 * ret 8, eax = the number of objects written. The objects linked from every
 * cell of the grid's current rectangle, each once, in id order:
 *   - a bitset of (([G+4] & 0x1FFFFFF) * 16) bytes is taken from the frame
 *     allocator at [0x2C9CD0] + [0x2C9CC8] (G = [0x3155F0]) and cleared;
 *   - for y in [grid+0x28, grid+0x30), x in [grid+0x24, grid+0x2C): the
 *     cell head at [grid+4] + 2 * (y * [grid+8] + x) starts a chain of
 *     10-byte entries at [grid+0] (+0 next, 0xFFFF ends it; +8 object id),
 *     and each entry sets bit id;
 *   - every set bit, in order, appends [[G+0xC] + 4 * (id >> 7)] +
 *     240 * (id & 127) to out, stopping once max - 1 are written;
 *   - the allocator pointer is put back.
 * 3% of the game thread translated: the chains are walked through the bias
 * table and the guest stack. Natively on host pointers, once every range it
 * walks is checked to be in RAM, aligned, and clear of the bitset it writes
 * (the translated body runs otherwise). Leaves ecx/edx as the x86 code does:
 * ecx = bits scanned and edx = the allocator pointer at the end, or ecx =
 * the allocator pointer and edx = the dword being scanned when out fills. */
extern void sub_00176E70_xbox(void);
/* Guest memory a native may walk: the 64 MB at 0, and the 64 MB contiguous
 * window at 0x80000000 (a block of its own here, each contiguous in host
 * memory). Build 48t: the profile of 48r showed this native running on 1%
 * of its calls, the rest in the translated body -- its object grid comes
 * from the contiguous window, which the old check turned away. */
static int ram_range(uint32_t va, uint32_t n)
{
    if (va >= 0x80000000u) va -= 0x80000000u;
    return va < 0x04000000u && n <= 0x04000000u - va;
}
static int ranges_apart(uint32_t a, uint32_t na, uint32_t b, uint32_t nb)
{
    a &= 0x03FFFFFFu; b &= 0x03FFFFFFu;        /* (both windows as one: never apart by mistake) */
    return (uint64_t)a + na <= b || (uint64_t)b + nb <= a;
}
static void grid_skip(int why, uint32_t grid, uint32_t bits, uint32_t ents, uint32_t cells)
{
    static unsigned n[8], total;
    total++;
    if (why >= 0 && why < 8 && n[why]++ < 2)
        fprintf(stderr, "[GRID] 00176E70 translated (reason %d): grid %08X bitset %08X entries %08X cells %08X df %d\n",
                why, grid, bits, ents, cells, g_df);
    if ((total & 0xFFFFu) == 0)
        fprintf(stderr, "[GRID] %u calls translated (reasons %u %u %u %u %u)\n", total, n[0], n[1], n[2], n[3], n[4]);
}
static void math_00176E70(void)
{
    uint32_t esp0 = g_esp, grid = g_ecx;
    uint32_t alloc = MEM32(0x2C9CD0u), bits = alloc + MEM32(0x2C9CC8u), gp = MEM32(0x3155F0u);
    uint32_t clear = (MEM32(gp + 4u) << 7) >> 3;
    uint32_t ents, cells, stride, n = 0, ecx = 0, edx;
    int32_t y, y0, y1, x0, x1;
    uint32_t *bs;
    const uint16_t *cp;
    const uint8_t *ep;
    if (g_df || (bits & 3u) || !ram_range(bits, clear > 0x2000u ? clear : 0x2000u) || !ram_range(grid, 0x34)) {
        grid_skip(0, grid, bits, 0, 0);
        sub_00176E70_xbox(); return;
    }
    ents = MEM32(grid + 0u); cells = MEM32(grid + 4u); stride = MEM32(grid + 8u);
    x0 = (int32_t)MEM32(grid + 0x24u); y0 = (int32_t)MEM32(grid + 0x28u);
    x1 = (int32_t)MEM32(grid + 0x2Cu); y1 = (int32_t)MEM32(grid + 0x30u);
    if ((ents & 1u) || (cells & 1u) || !ram_range(ents, 0xFFFFu * 10u)
        || !ranges_apart(bits, 0x2000u, ents, 0xFFFFu * 10u) || !ranges_apart(bits, 0x2000u, grid, 0x34u)
        || !ranges_apart(bits, 0x2000u, 0x2C9CC8u, 0xC) || !ranges_apart(bits, 0x2000u, 0x3155F0u, 4)
        || !ranges_apart(bits, 0x2000u, gp, 0x10u) || (int32_t)stride < 0) {
        grid_skip(1, grid, bits, ents, cells);
        sub_00176E70_xbox(); return;
    }
    if (y0 < y1 && x0 < x1) {
        /* every cell the rectangle reads, as a byte range off cells */
        int64_t lo = ((int64_t)y0 * (int32_t)stride + x0) * 2, hi = ((int64_t)(y1 - 1) * (int32_t)stride + (x1 - 1)) * 2;
        int64_t a = lo < hi ? lo : hi, b = (lo < hi ? hi : lo) + 2;
        if (a < 0 || b - a > 0x04000000ll || !ram_range((uint32_t)((int64_t)cells + a), (uint32_t)(b - a))
            || !ranges_apart(bits, 0x2000u, (uint32_t)((int64_t)cells + a), (uint32_t)(b - a))) {
            grid_skip(2, grid, bits, ents, cells);
            sub_00176E70_xbox(); return;
        }
    }
    bs = (uint32_t *)XBOX_HOSTPTR(bits);
    cp = (const uint16_t *)XBOX_HOSTPTR(cells);
    ep = (const uint8_t *)XBOX_HOSTPTR(ents);
    memset(bs, 0, clear);
    {
        uint32_t row = (uint32_t)((int32_t)stride * y0);
        for (y = y0; y < y1; y++, row += stride) {
            int32_t x;
            for (x = x0; x < x1; x++) {
                uint32_t i = cp[(int32_t)(row + (uint32_t)x)];
                while (i != 0xFFFFu) {
                    const uint8_t *e = ep + i * 10u;
                    uint16_t nx, id;
                    memcpy(&nx, e, 2); memcpy(&id, e + 8, 2);
                    bs[id >> 5] |= 1u << (id & 31u);
                    i = nx;
                }
            }
        }
    }
    {
        uint32_t w, nd = (MEM32(gp + 4u) << 7) >> 5;
        for (w = 0; w < nd; w = w + 1, nd = (MEM32(gp + 4u) << 7) >> 5) {
            uint32_t d = bs[w], rest, base = ecx;
            if (d == 0) { ecx += 32u; continue; }
            /* the set bits only (the x86 code shifts through all 32): bit b
             * is object ecx = base + b, and the dword it would be holding
             * there is d >> b */
            for (rest = d; rest; rest &= rest - 1u) {
                uint32_t b = (uint32_t)__builtin_ctz(rest), id = base + b;
                uint32_t obj = MEM32(MEM32(gp + 0xCu) + (id >> 7) * 4u) + (id & 0x7Fu) * 0xF0u;
                MEM32(MEM32(esp0 + 4u) + n * 4u) = obj;
                n++;
                if ((int32_t)n >= (int32_t)(MEM32(esp0 + 8u) - 1u)) {
                    g_eax = n; g_ecx = alloc; g_edx = d >> b; g_esp = esp0 + 12u;
                    return;
                }
                gp = MEM32(0x3155F0u);
            }
            ecx = base + 32u;
        }
    }
    edx = alloc;
    g_eax = n; g_ecx = ecx; g_edx = edx; g_esp = esp0 + 12u;
}
/* its port check compares the whole bitset and the out array as well */
void sub_00176E70(void)
{
    NPROF(0x00176E70u);
    if (mpc_enabled()) {
        static MathStat st = { "grid 00176E70" };
        static uint8_t b0[0x10000], bx[0x10000], o0[0x4000], ox[0x4000];
        uint32_t alloc = MEM32(0x2C9CD0u), bits = alloc + MEM32(0x2C9CC8u), gp = MEM32(0x3155F0u);
        uint32_t clear = (MEM32(gp + 4u) << 7) >> 3, nb = clear > 0x2000u ? clear : 0x2000u;
        uint32_t out = MEM32(g_esp + 4u), max = MEM32(g_esp + 8u), no = max * 4u;
        MathRegs m0, mx, mn;
        if (nb > sizeof b0) nb = sizeof b0;
        if (no > sizeof o0) no = sizeof o0;
        if (!ram_range(bits, nb) || !ram_range(out, no)) { sub_00176E70_xbox(); return; }
        s_mpc_depth++;
        memcpy(b0, XBOX_HOSTPTR(bits), nb); memcpy(o0, XBOX_HOSTPTR(out), no);
        mregs_get(&m0);
        sub_00176E70_xbox();
        mregs_get(&mx);
        memcpy(bx, XBOX_HOSTPTR(bits), nb); memcpy(ox, XBOX_HOSTPTR(out), no);
        memcpy(XBOX_HOSTPTR(bits), b0, nb); memcpy(XBOX_HOSTPTR(out), o0, no);
        mregs_set(&m0);
        math_00176E70();
        mregs_get(&mn);
        s_mpc_depth--;
        st.checked++;
        if (memcmp(mx.r, mn.r, sizeof mx.r) || memcmp(bx, XBOX_HOSTPTR(bits), nb) || memcmp(ox, XBOX_HOSTPTR(out), no)) {
            uint32_t k;
            for (k = 0; k < 8; k++)
                if (mx.r[k] != mn.r[k] && st.differ < 20)
                    fprintf(stderr, "[PORTCHECK] %s: register %u translated %08X native %08X\n", st.name, k, mx.r[k], mn.r[k]);
            if (memcmp(bx, XBOX_HOSTPTR(bits), nb) && st.differ < 20) fprintf(stderr, "[PORTCHECK] %s: bitset differs\n", st.name);
            if (memcmp(ox, XBOX_HOSTPTR(out), no) && st.differ < 20) fprintf(stderr, "[PORTCHECK] %s: out array differs\n", st.name);
            st.differ++;
        }
        if ((st.checked & (st.checked - 1u)) == 0 || (st.checked & 0xFFFFu) == 0)
            fprintf(stderr, "[PORTCHECK] %s: %u calls compared, %u differ (%u written last)\n", st.name, st.checked, st.differ, mn.r[0]);
        return;
    }
    if (!math_on()) { sub_00176E70_xbox(); return; }
    math_00176E70();
}

/* ---- the 16x16 table lookup (0x0017AB50) ---------------------------------
 * thiscall: ecx = o, x and y on the stack; ret 8, the result in st(0). Each
 * coordinate is |v| * [o+0x880] * [0x29EA34]; its integer part (truncated,
 * low four bits) picks a cell of layer [o+0x888] of the float table at
 * o+0x70 (16 x 16 per layer), its fractional part (fmodf(v, 1)) blends the
 * cell's four corners bilinearly: across x in each row, then down y; less
 * [0x29B7A8]. Translated it is five calls (two fabsf, two fmodf -- each
 * through the CRT's _CIfmod -- and the body); natively the same float
 * operations in the same order (x87 at 24-bit precision on float operands
 * is the float operation). Leaves the argument slots and eax/ecx/edx as
 * the x86 code does (xmm0/xmm1 are dead at its return: the translation
 * keeps them in locals and never writes them back). Non-finite coordinates (where fmod is a
 * CRT math error) take the translated path. */
extern void sub_0017AB50_xbox(void);
static void math_0017AB50(void)
{
    uint32_t esp0 = g_esp, o = g_ecx, L, ix, iy, ix1, iy1, i00, i01, i10, i11;
    float s, K, X, Y, fx, v00, v10, a, b, top, bottom, r;
    double fy;
    if ((g_fp_control_word & 0x300u) != 0) { sub_0017AB50_xbox(); return; }
    s = f_of(MEM32(o + 0x880u));
    K = G(0x0029EA34u);
    X = (fabsf(f_of(MEM32(esp0 + 4u))) * s) * K;
    Y = (fabsf(f_of(MEM32(esp0 + 8u))) * s) * K;
    if (!isfinite(X) || !isfinite(Y)) { sub_0017AB50_xbox(); return; }
    ix = (uint32_t)cvtt_f2i(X) & 0xFu;
    iy = (uint32_t)cvtt_f2i(Y) & 0xFu;
    fx = (float)fmod((double)X, 1.0);
    fy = fmod((double)Y, 1.0);
    L = MEM32(o + 0x888u) << 8;
    ix1 = (ix + 1u) & 0xFu; iy1 = (iy + 1u) & 0xFu;
    i00 = L + (iy << 4) + ix;  i10 = L + (iy << 4) + ix1;
    i01 = L + (iy1 << 4) + ix; i11 = L + (iy1 << 4) + ix1;
    v00 = f_of(MEM32(o + i00 * 4u + 0x70u));
    a   = f_of(MEM32(o + i01 * 4u + 0x70u));
    b   = f_of(MEM32(o + i11 * 4u + 0x70u));
    v10 = f_of(MEM32(o + i10 * 4u + 0x70u));
    bottom = b - a;  bottom = bottom * fx;  bottom = bottom + a;
    top = v10 - v00; top = top * fx;        top = top + v00;
    r = bottom - top;
    r = (float)fy * r;
    r = r + top;
    r = r - G(0x0029B7A8u);
    MEM32(esp0 + 4u) = u_of(fx);
    MEM32(esp0 + 8u) = u_of(top);
    g_eax = i11; g_ecx = ix1; g_edx = i10;
    x87_push(r);
    g_esp = esp0 + 12u;
}
/* port check without ebp: where fmod's remainder is zero the translated
 * path goes through the CRT (see _CIfmod above), whose prologue leaves its
 * frame as the published one; nothing reads it after the return */
void sub_0017AB50(void)
{
    NPROF(0x0017AB50u);
    if (mpc_enabled()) { static MathStat st = { "math 0017AB50" }; math_check_m(&st, math_0017AB50, sub_0017AB50_xbox, 0x20u); return; }
    if (!math_on()) { sub_0017AB50_xbox(); return; }
    math_0017AB50();
}

/* b40 (recomp_types.h): a guest pointer outside RAM's 64 MB -- the
 * contiguous window, the GPU's registers -- looks its bias up here, out of
 * line, so the inline fast path for RAM stays one compare and branch. */
#if defined(__arm__)
extern uintptr_t g_xbox_bias[256];
uintptr_t recomp_bias_slow(uint32_t va)
{
    return g_xbox_bias[va >> 24];
}
#endif

/* Build 91: the skeleton pose native below is compiled always; 0x0016CAF0 itself is the later join's
 * wrapper (dah2_drawq.inc), which calls dah2_eng_skel_pose() -- this native when DAH2_ENG_SKEL is on,
 * the translated body otherwise. DAH2_ENG_SKEL_CHECK=1 (desktop) runs both on the same state and
 * compares (dah2_eng_skel_check). The other engine natives stay under DAH2_ENG_NATIVES. */
#define DAH2_ENG_SKEL_BLOCK 1
/* ======================================================================
 * Build 48: engine natives -- whole engine routines in C, not just their
 * math. Each replaces a translated body that spent most of its time on the
 * guest ABI around its calls (return addresses pushed to the guest stack,
 * cached registers spilled and refilled, the wrapper of each native helper)
 * and on guest-memory addressing; here the helpers are called as C and the
 * routine's own locals stay where the x86 code keeps them on the guest
 * stack (a callee may be handed a pointer into them), written in the same
 * order with the same values.
 * ====================================================================== */

static inline uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* A guest call through a pointer, as RECOMP_ICALL_SAFE_AT does it: the flat
 * table, else the checked lookup; on failure the x86 code's call is skipped
 * (esp back, eax = 0). esp must already hold the pushed arguments. */
static void eng_icall(uint32_t target, uint32_t ret_va, uint32_t site, uint32_t esp_args)
{
    recomp_func_t f = RECOMP_FLAT_FN(target);
    if (!f) f = recomp_icall_slow(target, site, esp_args, 1);
    if (!f) { g_esp = esp_args; g_eax = 0; return; }
    g_esp = esp_args - 4u;
    MEM32(g_esp) = ret_va;
    f();
}

/* a call to a guest routine by address, registers already set */
static inline void eng_call(uint32_t ret_va, void (*fn)(void))
{
    g_esp -= 4u;
    MEM32(g_esp) = ret_va;
    fn();
}

/* ---- 0x0016CAF0: a skeleton's pose (3.2% of the game thread) -----------
 * thiscall, ecx = the skeleton; no stack arguments; ret.
 *   - its box: [this+0x60..0x68] = 0x29ECB4 (FLT_MAX), [+0x6C..0x74] =
 *     0x2A83DC (-FLT_MAX);
 *   - with a ring of skin buffers ([this+0x1C] of them at [this+0x24]),
 *     the next one: [this+0x18] = ([this+0x18] + 1) & (count - 1);
 *   - a depth-first walk from the root [this+0x5C] (node +0x0C first child,
 *     +0x40 next sibling) with a stack of 64-byte matrices on the guest
 *     stack: each node's matrix from its local transform (0x0013A8B0 of
 *     node+0x20), the 3x3 part times its scale [node+0x1C], translation
 *     [node+0x10..0x18], times the parent's matrix (0x0013BC80) below the
 *     root, the scale times the parent's; the box grown by the translation
 *     (0x0013A460 max, 0x0013A3D0 min); with a skin buffer, buffer +
 *     64 * ((node - [this+0x58]) / 96) = 0x0013BC90(inverse bind
 *     [node+0x5C] + 0x60, matrix); the node's virtual +0x24 (thiscall,
 *     matrix) -- on the translated path; then [node+0x3C] = scale,
 *     [node+0x38] = 1 / scale.
 * The frame (esp & ~15) - 0x914: +0 the translation pointer, +4 the parent
 * matrix pointer, +8 the skin buffer, +0xC this, +0x10 the inverse bind,
 * +0x14 the scales, +0x94 the node stack, +0x114 the matrices; ebx = depth.
 * Returns with eax = the translation pointer, edx = the parent pointer,
 * ecx = 0x40, as the x86 code does. */
extern void sub_0016CAF0_xbox(void);
extern void sub_0013A8B0(void), sub_0013BC90(void);
extern void dah2_d3dx_matmul(uint32_t out, uint32_t pa, uint32_t pb);
static void eng_0016CAF0(void)
{
    uint32_t esp_in = g_esp, self = g_ecx;
    uint32_t ebp = esp_in - 4u;
    uint32_t F = (ebp & ~15u) - 0x914u;
    uint32_t ebx0 = g_ebx, esi0 = g_esi, edi0 = g_edi, ebp0 = g_ebp;
    uint32_t skin = 0, cnt, A, Par, esi;
    int32_t lvl = 0;
    const uint32_t one = MEM32(0x0029B7A8u);
    if (!(math_ok(F - 64u, 0x914u + 64u) && ram_range(ebp, 8) && math_ok(self, 0x78))) {
        sub_0016CAF0_xbox(); return;
    }
    MEM32(ebp) = ebp0;                      /* push ebp */
    g_ebp = g_seh_ebp = ebp;
    MEM32(self + 0x6Cu) = MEM32(0x002A83DCu); MEM32(self + 0x70u) = MEM32(0x002A83DCu);
    MEM32(self + 0x74u) = MEM32(0x002A83DCu);
    MEM32(F - 4u) = ebx0;                   /* push ebx */
    MEM32(self + 0x60u) = MEM32(0x0029ECB4u); MEM32(self + 0x64u) = MEM32(0x0029ECB4u);
    MEM32(self + 0x68u) = MEM32(0x0029ECB4u);
    cnt = MEM32(self + 0x1Cu);
    MEM32(F - 8u) = esi0; MEM32(F - 12u) = edi0;
    MEM32(F + 0xCu) = self;
    if (cnt) {
        uint32_t idx = (cnt - 1u) & (MEM32(self + 0x18u) + 1u);
        MEM32(self + 0x18u) = idx;
        skin = MEM32(self + idx * 4u + 0x24u);
    }
    MEM32(F + 8u) = skin;
    esi = F + 0x114u;
    MEM32(F + 0x94u) = MEM32(self + 0x5Cu);
    A = F + 0x144u; Par = esi - 0x40u;
    MEM32(F + 0u) = A; MEM32(F + 4u) = Par;
    for (;;) {
        uint32_t node = MEM32(F + 0x94u + (uint32_t)lvl * 4u);
        if (!node) {
            Par -= 0x40u; lvl--; esi -= 0x40u; A -= 0x40u;
            MEM32(F + 4u) = Par; MEM32(F + 0u) = A;
        } else {
            float *m = (float *)XBOX_HOSTPTR(esi), s, s0;
            uint32_t t0, t1, t2, child, sib;
            /* the local matrix: 0x0013A8B0 (ecx = matrix, edx = node + 0x20) */
            if (math_ok(node + 0x20u, 16) && math_apart(esi, 64, node + 0x20u, 16))
                lift_0013A8B0(m, (const float *)XBOX_HOSTPTR(node + 0x20u));
            else {
                g_esp = F - 12u; g_ecx = esi; g_edx = node + 0x20u;
                g_ebx = (uint32_t)lvl; g_esi = esi; g_edi = node;
                eng_call(0x0016CBC1u, sub_0013A8B0);
            }
            s = MEMF(node + 0x1Cu);
            t0 = MEM32(node + 0x10u); t1 = MEM32(node + 0x14u); t2 = MEM32(node + 0x18u);
            MEMF(F + 0x14u + (uint32_t)lvl * 4u) = s;
            m[0] = s * m[0]; m[4] = m[4] * s; m[8] = m[8] * s;
            m[1] = m[1] * s; m[5] = m[5] * s; m[9] = m[9] * s;
            m[2] = m[2] * s; m[6] = m[6] * s; m[10] = m[10] * s;
            MEM32(esi + 0x0Cu) = 0; MEM32(esi + 0x1Cu) = 0; MEM32(esi + 0x2Cu) = 0;
            MEM32(A) = t0; MEM32(esi + 0x34u) = t1; MEM32(esi + 0x38u) = t2;
            MEM32(esi + 0x3Cu) = one;
            if (lvl > 0) {
                dah2_d3dx_matmul(esi, esi, Par);          /* 0x0013BC80 */
                s0 = MEMF(F + 0x10u + (uint32_t)lvl * 4u) * MEMF(F + 0x14u + (uint32_t)lvl * 4u);
                MEMF(F + 0x14u + (uint32_t)lvl * 4u) = s0;
            }
            {   /* 0x0013A460 / 0x0013A3D0: the box, out == b, a = translation */
                const float *a = (const float *)XBOX_HOSTPTR(A);
                float *mx = (float *)XBOX_HOSTPTR(self + 0x6Cu), *mn = (float *)XBOX_HOSTPTR(self + 0x60u);
                int i;
                for (i = 0; i < 3; i++) mx[i] = a[i] > mx[i] ? a[i] : mx[i];
                for (i = 0; i < 3; i++) mn[i] = mn[i] > a[i] ? a[i] : mn[i];
            }
            if (skin) {
                uint32_t ib = MEM32(node + 0x5Cu) + 0x60u, dst;
                int32_t off = (int32_t)(node - MEM32(self + 0x58u));
                int32_t hi = (int32_t)(((int64_t)off * 0x2AAAAAABll) >> 32), q;
                hi >>= 4;
                q = hi + (int32_t)((uint32_t)hi >> 31);
                dst = ((uint32_t)q << 6) + skin;
                MEM32(F + 0x10u) = ib;
                if (math_ok(esi, 64) && math_ok(dst, 64) && math_ok(ib, 64)
                        && math_apart(dst, 64, esi, 64) && math_apart(dst, 64, ib, 64))
                    lift_0013BC90((const float *)XBOX_HOSTPTR(esi), (float *)XBOX_HOSTPTR(dst),
                                  (const float *)XBOX_HOSTPTR(ib));
                else {
                    g_esp = F - 16u; MEM32(g_esp) = esi;   /* push esi */
                    g_ecx = dst; g_edx = ib; g_eax = skin;
                    g_ebx = (uint32_t)lvl; g_esi = esi; g_edi = node;
                    eng_call(0x0016CD1Fu, sub_0013BC90);
                }
            }
            /* the node's virtual +0x24 (thiscall, the matrix) */
            {
                uint32_t vt = MEM32(node);
                MEM32(F - 16u) = esi;              /* push esi */
                g_ecx = node; g_eax = vt;
                g_ebx = (uint32_t)lvl; g_esi = esi; g_edi = node;
                g_ebp = g_seh_ebp = ebp;
#if !defined(__vita__)
                {   /* desktop: which virtuals the walk reaches */
                    static uint32_t seen[32]; static int ns;
                    uint32_t tg = MEM32(vt + 0x24u); int k;
                    for (k = 0; k < ns && seen[k] != tg; k++) ;
                    if (k == ns && ns < 32) { seen[ns++] = tg; fprintf(stderr, "[ENG] 0016CAF0 virtual +0x24 -> %08X (vtable %08X)\n", tg, vt); }
                }
#endif
                eng_icall(MEM32(vt + 0x24u), 0x0016CD27u, 0x0016CD24u, F - 16u);
            }
            s = MEMF(F + 0x14u + (uint32_t)lvl * 4u);
            child = MEM32(node + 0x0Cu);
            MEMF(node + 0x3Cu) = s;
            MEMF(node + 0x38u) = MEMF(0x0029B7A8u) / s;
            sib = MEM32(node + 0x40u);
            if (child) {
                MEM32(F + 0x94u + (uint32_t)lvl * 4u) = sib;
                lvl++; Par += 0x40u; esi += 0x40u; A += 0x40u;
                MEM32(F + 4u) = Par; MEM32(F + 0u) = A;
                MEM32(F + 0x94u + (uint32_t)lvl * 4u) = child;
            } else
                MEM32(F + 0x94u + (uint32_t)lvl * 4u) = sib;
        }
        if (lvl < 0) break;
    }
    g_eax = A; g_edx = Par; g_ecx = 0x40u;
    g_ebx = ebx0; g_esi = esi0; g_edi = edi0;
    g_ebp = ebp0; g_seh_ebp = ebp;
    g_esp = esp_in + 4u;
}
/* DAH2_ENG_SKEL=0/1 (default 1 on the Vita, 0 on the desktop -- where the check runs it). */
#ifndef DAH2_ENG_SKEL_DEFAULT
#if defined(__vita__)
#define DAH2_ENG_SKEL_DEFAULT 1
#else
#define DAH2_ENG_SKEL_DEFAULT 0
#endif
#endif
static int s_eng_skel = -1, s_eng_skel_ab = 0;
static uint64_t s_eng_skel_ab_t;
int dah2_eng_skel_on(void)
{
    if (__builtin_expect(s_eng_skel < 0, 0)) {
        const char *e = getenv("DAH2_ENG_SKEL"), *ab = getenv("DAH2_ENG_SKEL_AB");
        s_eng_skel = e ? (e[0] == '1') : DAH2_ENG_SKEL_DEFAULT;
        s_eng_skel_ab = ab ? atoi(ab) : 0;
        if (s_eng_skel_ab > 0) s_eng_skel = 1;
        fprintf(stderr, "[ENG] skeleton pose 0x0016CAF0: %s%s\n", s_eng_skel ? "native" : "translated",
                s_eng_skel_ab > 0 ? " (A/B)" : "");
    }
    return s_eng_skel && math_on();
}
/* DAH2_ENG_SKEL_AB=<s>: native and translated in turn every s seconds (called once a frame) */
void dah2_eng_skel_ab_tick(uint64_t now_us)
{
    if (s_eng_skel_ab <= 0) return;
    if (!s_eng_skel_ab_t) { s_eng_skel_ab_t = now_us; return; }
    if (now_us - s_eng_skel_ab_t < (uint64_t)s_eng_skel_ab * 1000000u) return;
    s_eng_skel_ab_t = now_us;
    s_eng_skel = !s_eng_skel;
    fprintf(stderr, "[ENG] A/B: native pose %s from now (t=%.1f s)\n", s_eng_skel ? "on" : "off", now_us / 1e6);
}
int dah2_eng_skel_state(void) { return s_eng_skel > 0; }
void dah2_eng_skel_pose(void)
{
    NPROF(0x0016CAF0u);
    eng_0016CAF0();
}
#if !defined(__vita__)
/* DAH2_ENG_SKEL_CHECK=1: each pose runs translated, its results are kept, the state before is put
 * back, the native runs, and the two are compared: the skin buffer, the nodes' scale fields, the
 * skeleton's box and ring index, the registers. (The nodes' virtual +0x24 runs twice: it hands the
 * matrix to whatever is attached.) */
static uint8_t s_ck_self[0x78], s_ck_nodes[96 * 256], s_ck_skin[64 * 256];
static uint8_t s_ck_self2[0x78], s_ck_nodes2[96 * 256], s_ck_skin2[64 * 256];
static uint32_t s_ck_calls, s_ck_bad, s_ck_skip;
int dah2_eng_skel_check_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("DAH2_ENG_SKEL_CHECK") != NULL;
    return on;
}
void dah2_eng_skel_check(void)
{
    const uint32_t self = g_ecx, esp0 = g_esp;
    const uint32_t r0[6] = { g_ebx, g_esi, g_edi, g_ebp, g_eax, g_edx };
    uint32_t n = 0, base = 0, cnt, idx, buf = 0, nodes_sz, skin_sz, ra[8], rb[8], i;
    int bad = 0;
    if (!math_ok(self, 0x78)) { s_ck_skip++; sub_0016CAF0_xbox(); return; }
    n = MEM32(self + 0x20u); base = MEM32(self + 0x58u);
    cnt = MEM32(self + 0x1Cu); idx = MEM32(self + 0x18u);
    if (cnt && cnt <= 8u) buf = MEM32(self + 0x24u + ((idx + 1u) & (cnt - 1u)) * 4u);
    nodes_sz = n * 96u; skin_sz = buf ? n * 64u : 0;
    if (n == 0 || n > 256u || !math_ok(base, nodes_sz) || (buf && !math_ok(buf, skin_sz))) {
        s_ck_skip++; sub_0016CAF0_xbox(); return;
    }
    memcpy(s_ck_self, XBOX_HOSTPTR(self), 0x78);
    memcpy(s_ck_nodes, XBOX_HOSTPTR(base), nodes_sz);
    if (skin_sz) memcpy(s_ck_skin, XBOX_HOSTPTR(buf), skin_sz);
    sub_0016CAF0_xbox();
    ra[0] = g_eax; ra[1] = g_ecx; ra[2] = g_edx; ra[3] = g_esp; ra[4] = g_ebx; ra[5] = g_esi; ra[6] = g_edi; ra[7] = g_ebp;
    memcpy(s_ck_self2, XBOX_HOSTPTR(self), 0x78);
    memcpy(s_ck_nodes2, XBOX_HOSTPTR(base), nodes_sz);
    if (skin_sz) memcpy(s_ck_skin2, XBOX_HOSTPTR(buf), skin_sz);
    /* the state before, again */
    memcpy(XBOX_HOSTPTR(self), s_ck_self, 0x78);
    memcpy(XBOX_HOSTPTR(base), s_ck_nodes, nodes_sz);
    if (skin_sz) memcpy(XBOX_HOSTPTR(buf), s_ck_skin, skin_sz);
    g_ecx = self; g_esp = esp0;
    g_ebx = r0[0]; g_esi = r0[1]; g_edi = r0[2]; g_ebp = r0[3]; g_eax = r0[4]; g_edx = r0[5];
    eng_0016CAF0();
    rb[0] = g_eax; rb[1] = g_ecx; rb[2] = g_edx; rb[3] = g_esp; rb[4] = g_ebx; rb[5] = g_esi; rb[6] = g_edi; rb[7] = g_ebp;
    s_ck_calls++;
    if (memcmp(s_ck_self2, XBOX_HOSTPTR(self), 0x78)) bad |= 1;
    if (memcmp(s_ck_nodes2, XBOX_HOSTPTR(base), nodes_sz)) bad |= 2;
    if (skin_sz && memcmp(s_ck_skin2, XBOX_HOSTPTR(buf), skin_sz)) bad |= 4;
    for (i = 0; i < 7; i++) if (ra[i] != rb[i]) bad |= 8;   /* (ebp, r7: not in the routine's write-back mask -- dead after it) */
    if (bad) {
        s_ck_bad++;
        if (s_ck_bad <= 12) {
            fprintf(stderr, "[ENG] skeleton %08X (%u nodes, skin %08X): native differs (%s%s%s%s)", self, n, buf,
                    bad & 1 ? "skeleton " : "", bad & 2 ? "nodes " : "", bad & 4 ? "skin " : "", bad & 8 ? "registers" : "");
            if (bad & 8) for (i = 0; i < 8; i++) if (ra[i] != rb[i]) fprintf(stderr, " r%u %08X/%08X", i, ra[i], rb[i]);
            if (bad & 4) {
                const uint8_t *x = s_ck_skin2, *y = (const uint8_t *)XBOX_HOSTPTR(buf);
                for (i = 0; i < skin_sz; i += 4) if (memcmp(x + i, y + i, 4)) {
                    float fa, fb; memcpy(&fa, x + i, 4); memcpy(&fb, y + i, 4);
                    fprintf(stderr, " first skin difference at +%u: %.9g / %.9g", i, fa, fb); break;
                }
            }
            if (bad & 2) {
                const uint8_t *x = s_ck_nodes2, *y = (const uint8_t *)XBOX_HOSTPTR(base);
                for (i = 0; i < nodes_sz; i += 4) if (memcmp(x + i, y + i, 4)) {
                    fprintf(stderr, " first node difference at node %u +0x%X", i / 96u, i % 96u); break;
                }
            }
            fprintf(stderr, "\n");
        }
    }
    if ((s_ck_calls & 0xFFFu) == 0)
        fprintf(stderr, "[ENG] skeleton pose check: %u calls, %u differ, %u skipped\n", s_ck_calls, s_ck_bad, s_ck_skip);
}
#endif

/* engine wrappers and natives (rebuilt after the Nov 12 wipe) */
#include "dah2_eng.inc"
