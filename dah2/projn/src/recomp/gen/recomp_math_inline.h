/* recomp_math_inline.h -- written by b32_patch.py from dah2_math_lifted.inc.
 * The lifted math natives' fast paths, for their call sites in translated
 * code (see b32_patch.py). Do not edit: regenerate. */
#ifndef RECOMP_MATH_INLINE_H
#define RECOMP_MATH_INLINE_H
extern int g_rmi_off;          /* dah2_math.c: port check or DAH2_NATIVE_MATH=0 */
extern void dah2_d3dx_matmul(uint32_t out, uint32_t pa, uint32_t pb);
static inline __attribute__((always_inline)) int rmi_ok(uint32_t va, uint32_t n)
{
    uint32_t end = va + n - 1u;
    if (va & 3u) return 0;
    if (end < va || (va >> 26) != (end >> 26)) return 0;
    return va < 0x04000000u || (va >= 0x80000000u && va < 0x84000000u);
}
static inline __attribute__((always_inline)) int rmi_apart(uint32_t a, uint32_t na, uint32_t b, uint32_t nb)
{
    return a + na <= b || b + nb <= a;
}
#define RMI_G(va) (*(const float *)XBOX_HOSTPTR(va))
#define RMI_ARGF(off) (*(const float *)XBOX_HOSTPTR(rmi_esp + (uint32_t)(off)))

static inline __attribute__((always_inline)) void rmi_lift_0013BC90(uint32_t rmi_esp, const float *P_arg4, float *P_ecx, const float *P_edx)
{
    (void)rmi_esp;
    float x0, x1, x2, x3, x4, x5, x6, x7;
    float y0, y1, y2, y3, y4, y5, y6, y7;
    x0 = P_edx[0];
    x0 = x0 * P_arg4[0];
    x1 = P_edx[3];
    x1 = x1 * P_arg4[12];
    x0 = x0 + x1;
    x1 = P_edx[2];
    x1 = x1 * P_arg4[8];
    x0 = x0 + x1;
    x1 = P_arg4[4];
    x1 = x1 * P_edx[1];
    x0 = x0 + x1;
    const float o0 = x0;
    x0 = P_edx[1];
    x0 = x0 * P_arg4[5];
    x1 = P_arg4[9];
    x1 = x1 * P_edx[2];
    x0 = x0 + x1;
    x1 = P_arg4[1];
    x1 = x1 * P_edx[0];
    x0 = x0 + x1;
    x1 = P_arg4[13];
    x1 = x1 * P_edx[3];
    x0 = x0 + x1;
    const float o1 = x0;
    x0 = P_arg4[14];
    x0 = x0 * P_edx[3];
    x1 = P_edx[2];
    x1 = x1 * P_arg4[10];
    x0 = x0 + x1;
    x1 = P_edx[0];
    x1 = x1 * P_arg4[2];
    x0 = x0 + x1;
    x1 = P_arg4[6];
    x1 = x1 * P_edx[1];
    x0 = x0 + x1;
    const float o2 = x0;
    x0 = P_arg4[11];
    x0 = x0 * P_edx[2];
    x1 = P_arg4[3];
    x1 = x1 * P_edx[0];
    x0 = x0 + x1;
    x1 = P_edx[3];
    x1 = x1 * P_arg4[15];
    x0 = x0 + x1;
    x1 = P_arg4[7];
    x1 = x1 * P_edx[1];
    x0 = x0 + x1;
    const float o3 = x0;
    x0 = P_edx[4];
    x0 = x0 * P_arg4[0];
    x1 = P_edx[6];
    x1 = x1 * P_arg4[8];
    x0 = x0 + x1;
    x1 = P_arg4[4];
    x1 = x1 * P_edx[5];
    x0 = x0 + x1;
    x1 = P_edx[7];
    x1 = x1 * P_arg4[12];
    x0 = x0 + x1;
    const float o4 = x0;
    x0 = P_arg4[9];
    x0 = x0 * P_edx[6];
    x1 = P_arg4[1];
    x1 = x1 * P_edx[4];
    x0 = x0 + x1;
    x1 = P_arg4[5];
    x1 = x1 * P_edx[5];
    x0 = x0 + x1;
    x1 = P_arg4[13];
    x1 = x1 * P_edx[7];
    x0 = x0 + x1;
    const float o5 = x0;
    x0 = P_edx[6];
    x0 = x0 * P_arg4[10];
    x1 = P_arg4[6];
    x1 = x1 * P_edx[5];
    x0 = x0 + x1;
    x1 = P_edx[4];
    x1 = x1 * P_arg4[2];
    x0 = x0 + x1;
    x1 = P_arg4[14];
    x1 = x1 * P_edx[7];
    x0 = x0 + x1;
    const float o6 = x0;
    x0 = P_arg4[7];
    x0 = x0 * P_edx[5];
    x1 = P_edx[7];
    x1 = x1 * P_arg4[15];
    x0 = x0 + x1;
    x1 = P_edx[6];
    x1 = x1 * P_arg4[11];
    x0 = x0 + x1;
    x1 = P_edx[4];
    x1 = x1 * P_arg4[3];
    x0 = x0 + x1;
    const float o7 = x0;
    x0 = P_edx[8];
    x0 = x0 * P_arg4[0];
    x1 = P_edx[10];
    x1 = x1 * P_arg4[8];
    x0 = x0 + x1;
    x1 = P_arg4[4];
    x1 = x1 * P_edx[9];
    x0 = x0 + x1;
    x1 = P_edx[11];
    x1 = x1 * P_arg4[12];
    x0 = x0 + x1;
    const float o8 = x0;
    x0 = P_arg4[9];
    x0 = x0 * P_edx[10];
    x1 = P_arg4[1];
    x1 = x1 * P_edx[8];
    x0 = x0 + x1;
    x1 = P_arg4[5];
    x1 = x1 * P_edx[9];
    x0 = x0 + x1;
    x1 = P_arg4[13];
    x1 = x1 * P_edx[11];
    x0 = x0 + x1;
    const float o9 = x0;
    x0 = P_edx[10];
    x0 = x0 * P_arg4[10];
    x1 = P_arg4[6];
    x1 = x1 * P_edx[9];
    x0 = x0 + x1;
    x1 = P_edx[8];
    x1 = x1 * P_arg4[2];
    x0 = x0 + x1;
    x1 = P_arg4[14];
    x1 = x1 * P_edx[11];
    x0 = x0 + x1;
    const float o10 = x0;
    x0 = P_arg4[7];
    x0 = x0 * P_edx[9];
    x1 = P_edx[11];
    x1 = x1 * P_arg4[15];
    x0 = x0 + x1;
    x1 = P_edx[10];
    x1 = x1 * P_arg4[11];
    x0 = x0 + x1;
    x1 = P_edx[8];
    x1 = x1 * P_arg4[3];
    x0 = x0 + x1;
    const float o11 = x0;
    x0 = P_edx[15];
    x0 = x0 * P_arg4[12];
    x1 = P_edx[12];
    x1 = x1 * P_arg4[0];
    x0 = x0 + x1;
    x1 = P_edx[14];
    x1 = x1 * P_arg4[8];
    x0 = x0 + x1;
    x1 = P_edx[13];
    x1 = x1 * P_arg4[4];
    x0 = x0 + x1;
    const float o12 = x0;
    x0 = P_edx[15];
    x1 = P_arg4[9];
    x0 = x0 * P_arg4[13];
    x1 = x1 * P_edx[14];
    x0 = x0 + x1;
    x1 = P_arg4[1];
    x1 = x1 * P_edx[12];
    x0 = x0 + x1;
    x1 = P_edx[13];
    x1 = x1 * P_arg4[5];
    x0 = x0 + x1;
    const float o13 = x0;
    x0 = P_edx[14];
    x0 = x0 * P_arg4[10];
    x1 = P_edx[13];
    x1 = x1 * P_arg4[6];
    x0 = x0 + x1;
    x1 = P_edx[12];
    x1 = x1 * P_arg4[2];
    x0 = x0 + x1;
    x1 = P_edx[15];
    x1 = x1 * P_arg4[14];
    x0 = x0 + x1;
    const float o14 = x0;
    x0 = P_edx[15];
    x0 = x0 * P_arg4[15];
    x1 = P_arg4[7];
    x1 = x1 * P_edx[13];
    x0 = x0 + x1;
    x1 = P_edx[14];
    x1 = x1 * P_arg4[11];
    x0 = x0 + x1;
    x1 = P_edx[12];
    x1 = x1 * P_arg4[3];
    x0 = x0 + x1;
    const float o15 = x0;
    /* ret: esp += 8 */
    P_ecx[0] = o0;
    P_ecx[4] = o1;
    P_ecx[8] = o2;
    P_ecx[12] = o3;
    P_ecx[1] = o4;
    P_ecx[5] = o5;
    P_ecx[9] = o6;
    P_ecx[13] = o7;
    P_ecx[2] = o8;
    P_ecx[6] = o9;
    P_ecx[10] = o10;
    P_ecx[14] = o11;
    P_ecx[3] = o12;
    P_ecx[7] = o13;
    P_ecx[11] = o14;
    P_ecx[15] = o15;
    (void)x0; (void)x1; (void)x2; (void)x3; (void)x4; (void)x5; (void)x6; (void)x7;
    (void)y0; (void)y1; (void)y2; (void)y3; (void)y4; (void)y5; (void)y6; (void)y7;
}

static inline __attribute__((always_inline)) void rmi_lift_0013A0F0(uint32_t rmi_esp, const float *P_ecx, float *ret_x87)
{
    (void)rmi_esp;
    float x0, x1, x2, x3, x4, x5, x6, x7;
    float y0, y1, y2, y3, y4, y5, y6, y7;
    y0 = P_ecx[2];
    y1 = P_ecx[1];
    y2 = P_ecx[0];
    y3 = y2;
    y3 = y3 * y2;
    y4 = y1;
    y4 = y4 * y1;
    y3 = y3 + y4;
    y4 = y0;
    y4 = y4 * y0;
    y3 = y3 + y4;
    y3 = sqrtf(y3);
    y0 = y3;
    *ret_x87 = y0; /* ret: esp += 4, push st(0) */
    (void)x0; (void)x1; (void)x2; (void)x3; (void)x4; (void)x5; (void)x6; (void)x7;
    (void)y0; (void)y1; (void)y2; (void)y3; (void)y4; (void)y5; (void)y6; (void)y7;
}

static inline __attribute__((always_inline)) void rmi_lift_0013A8B0(uint32_t rmi_esp, float *P_ecx, const float *P_edx)
{
    (void)rmi_esp;
    float x0, x1, x2, x3, x4, x5, x6, x7;
    float y0, y1, y2, y3, y4, y5, y6, y7;
    x6 = P_edx[0];
    x4 = P_edx[1];
    x5 = P_edx[2];
    x3 = RMI_G(0x2A39D8);
    x1 = x4;
    x1 = x1 * x3;
    x2 = x6;
    x2 = x2 * x3;
    x0 = x5;
    x0 = x0 * x3;
    x3 = x1;
    x3 = x3 * x4;
    x4 = x0;
    x4 = x4 * x5;
    x5 = P_edx[3];
    x7 = x2;
    x2 = x2 * x5;
    const float t0 = x2;
    x2 = x1;
    x2 = x2 * x5;
    const float t1 = x2;
    x2 = x0;
    x2 = x2 * x5;
    x5 = x0;
    x1 = x1 * x6;
    x7 = x7 * x6;
    x5 = x5 * x6;
    x6 = P_edx[1];
    x0 = x0 * x6;
    x6 = RMI_G(0x29B7A8);
    const float t2 = x0;
    x0 = x4;
    x0 = x0 + x3;
    x6 = x6 - x0;
    x0 = x1;
    x0 = x0 + x2;
    const float o3 = x0;
    x1 = x1 - x2;
    x2 = t0;
    const float o4 = x6;
    x6 = t1;
    x0 = x5;
    x0 = x0 - x6;
    const float o5 = x0;
    const float o6 = x1;
    x1 = RMI_G(0x29B7A8);
    x4 = x4 + x7;
    x0 = x1;
    x0 = x0 - x4;
    const float o7 = x0;
    x0 = t2;
    x4 = x0;
    x0 = x0 - x2;
    const float o8 = x0;
    x3 = x3 + x7;
    x0 = x1;
    x0 = x0 - x3;
    const float o9 = x0;
    x0 = 0.0f;
    x4 = x4 + x2;
    x5 = x5 + x6;
    const float o10 = x4;
    const float o11 = x5;
    const float o12 = x0;
    const float o13 = x0;
    const float o14 = x0;
    const float o15 = x0;
    const float o16 = x0;
    const float o17 = x0;
    const float o18 = x1;
    /* ret: esp += 4 */
    P_ecx[1] = o3;
    P_ecx[0] = o4;
    P_ecx[2] = o5;
    P_ecx[4] = o6;
    P_ecx[5] = o7;
    P_ecx[9] = o8;
    P_ecx[10] = o9;
    P_ecx[6] = o10;
    P_ecx[8] = o11;
    P_ecx[14] = o12;
    P_ecx[13] = o13;
    P_ecx[12] = o14;
    P_ecx[11] = o15;
    P_ecx[7] = o16;
    P_ecx[3] = o17;
    P_ecx[15] = o18;
    (void)x0; (void)x1; (void)x2; (void)x3; (void)x4; (void)x5; (void)x6; (void)x7;
    (void)y0; (void)y1; (void)y2; (void)y3; (void)y4; (void)y5; (void)y6; (void)y7;
}

static inline __attribute__((always_inline)) void rmi_lift_0013A200(uint32_t rmi_esp, const float *P_ecx, const float *P_edx, float *ret_x87)
{
    (void)rmi_esp;
    float x0, x1, x2, x3, x4, x5, x6, x7;
    float y0, y1, y2, y3, y4, y5, y6, y7;
    y0 = P_ecx[0];
    y0 = y0 - P_edx[0];
    y1 = P_ecx[1];
    y1 = y1 - P_edx[1];
    y2 = P_ecx[2];
    y2 = y2 - P_edx[2];
    y3 = y2;
    y3 = y3 * y2;
    y4 = y0;
    y4 = y4 * y0;
    y3 = y3 + y4;
    y4 = y1;
    y4 = y4 * y1;
    y3 = y3 + y4;
    y0 = y3;
    *ret_x87 = y0; /* ret: esp += 4, push st(0) */
    (void)x0; (void)x1; (void)x2; (void)x3; (void)x4; (void)x5; (void)x6; (void)x7;
    (void)y0; (void)y1; (void)y2; (void)y3; (void)y4; (void)y5; (void)y6; (void)y7;
}

static inline __attribute__((always_inline)) void rmi_lift_0013A140(uint32_t rmi_esp, const float *P_ecx, float *ret_x87)
{
    (void)rmi_esp;
    float x0, x1, x2, x3, x4, x5, x6, x7;
    float y0, y1, y2, y3, y4, y5, y6, y7;
    y0 = P_ecx[2];
    y1 = P_ecx[1];
    y2 = P_ecx[0];
    y3 = y2;
    y3 = y3 * y2;
    y4 = y1;
    y4 = y4 * y1;
    y3 = y3 + y4;
    y4 = y0;
    y4 = y4 * y0;
    y3 = y3 + y4;
    y0 = y3;
    *ret_x87 = y0; /* ret: esp += 4, push st(0) */
    (void)x0; (void)x1; (void)x2; (void)x3; (void)x4; (void)x5; (void)x6; (void)x7;
    (void)y0; (void)y1; (void)y2; (void)y3; (void)y4; (void)y5; (void)y6; (void)y7;
}

static inline __attribute__((always_inline)) void rmi_lift_00139E40(uint32_t rmi_esp, float *P_ecx, const float *P_edx)
{
    (void)rmi_esp;
    float x0, x1, x2, x3, x4, x5, x6, x7;
    float y0, y1, y2, y3, y4, y5, y6, y7;
    x0 = P_edx[0];
    x3 = RMI_ARGF(4);
    x1 = P_edx[1];
    x2 = P_edx[2];
    x0 = x0 * x3;
    x1 = x1 * x3;
    x2 = x2 * x3;
    x3 = P_ecx[0];
    x3 = x3 + x0;
    x0 = P_ecx[1];
    x0 = x0 + x1;
    const float o0 = x0;
    x0 = P_ecx[2];
    x0 = x0 + x2;
    const float o1 = x3;
    const float o2 = x0;
    /* ret: esp += 8 */
    P_ecx[1] = o0;
    P_ecx[0] = o1;
    P_ecx[2] = o2;
    (void)x0; (void)x1; (void)x2; (void)x3; (void)x4; (void)x5; (void)x6; (void)x7;
    (void)y0; (void)y1; (void)y2; (void)y3; (void)y4; (void)y5; (void)y6; (void)y7;
}

static inline __attribute__((always_inline)) void rmi_lift_0013A090(uint32_t rmi_esp, const float *P_ecx, const float *P_edx, float *ret_x87)
{
    (void)rmi_esp;
    float x0, x1, x2, x3, x4, x5, x6, x7;
    float y0, y1, y2, y3, y4, y5, y6, y7;
    y0 = P_ecx[2];
    y0 = y0 * P_edx[2];
    y1 = P_ecx[1];
    y1 = y1 * P_edx[1];
    y0 = y0 + y1;
    y1 = P_ecx[0];
    y1 = y1 * P_edx[0];
    y0 = y0 + y1;
    *ret_x87 = y0; /* ret: esp += 4, push st(0) */
    (void)x0; (void)x1; (void)x2; (void)x3; (void)x4; (void)x5; (void)x6; (void)x7;
    (void)y0; (void)y1; (void)y2; (void)y3; (void)y4; (void)y5; (void)y6; (void)y7;
}

static inline __attribute__((always_inline)) void rmi_lift_0013C0B0(uint32_t rmi_esp, const float *P_arg4, float *P_ecx, const float *P_edx)
{
    (void)rmi_esp;
    float x0, x1, x2, x3, x4, x5, x6, x7;
    float y0, y1, y2, y3, y4, y5, y6, y7;
    x0 = P_arg4[8];
    x0 = x0 * P_edx[2];
    x1 = P_arg4[4];
    x1 = x1 * P_edx[1];
    x0 = x0 + x1;
    x1 = P_edx[0];
    x1 = x1 * P_arg4[0];
    x0 = x0 + x1;
    x0 = x0 + P_arg4[12];
    const float o0 = x0;
    x0 = P_arg4[9];
    x0 = x0 * P_edx[2];
    x1 = P_arg4[1];
    x1 = x1 * P_edx[0];
    x0 = x0 + x1;
    x1 = P_arg4[5];
    x1 = x1 * P_edx[1];
    x0 = x0 + x1;
    x0 = x0 + P_arg4[13];
    const float o1 = x0;
    x0 = P_arg4[10];
    x0 = x0 * P_edx[2];
    x1 = P_arg4[2];
    x1 = x1 * P_edx[0];
    x0 = x0 + x1;
    x1 = P_arg4[6];
    x1 = x1 * P_edx[1];
    x0 = x0 + x1;
    x0 = x0 + P_arg4[14];
    const float o2 = x0;
    /* ret: esp += 8 */
    P_ecx[0] = o0;
    P_ecx[1] = o1;
    P_ecx[2] = o2;
    (void)x0; (void)x1; (void)x2; (void)x3; (void)x4; (void)x5; (void)x6; (void)x7;
    (void)y0; (void)y1; (void)y2; (void)y3; (void)y4; (void)y5; (void)y6; (void)y7;
}

static inline __attribute__((always_inline)) void rmi_lift_0013A1B0(uint32_t rmi_esp, const float *P_ecx, const float *P_edx, float *ret_x87)
{
    (void)rmi_esp;
    float x0, x1, x2, x3, x4, x5, x6, x7;
    float y0, y1, y2, y3, y4, y5, y6, y7;
    y0 = P_ecx[0];
    y0 = y0 - P_edx[0];
    y1 = P_ecx[1];
    y1 = y1 - P_edx[1];
    y2 = P_ecx[2];
    y2 = y2 - P_edx[2];
    y3 = y2;
    y3 = y3 * y2;
    y4 = y0;
    y4 = y4 * y0;
    y3 = y3 + y4;
    y4 = y1;
    y4 = y4 * y1;
    y3 = y3 + y4;
    y3 = sqrtf(y3);
    y0 = y3;
    *ret_x87 = y0; /* ret: esp += 4, push st(0) */
    (void)x0; (void)x1; (void)x2; (void)x3; (void)x4; (void)x5; (void)x6; (void)x7;
    (void)y0; (void)y1; (void)y2; (void)y3; (void)y4; (void)y5; (void)y6; (void)y7;
}

static inline __attribute__((always_inline)) void rmi_lift_00139E90(uint32_t rmi_esp, float *P_ecx, const float *P_edx)
{
    (void)rmi_esp;
    float x0, x1, x2, x3, x4, x5, x6, x7;
    float y0, y1, y2, y3, y4, y5, y6, y7;
    x1 = P_edx[0];
    x0 = RMI_ARGF(4);
    x1 = x1 * x0;
    x1 = x1 + P_ecx[0];
    const float o0 = x1;
    x1 = P_edx[1];
    x1 = x1 * x0;
    x1 = x1 + P_ecx[1];
    const float o1 = x1;
    x1 = P_edx[2];
    x1 = x1 * x0;
    x1 = x1 + P_ecx[2];
    const float o2 = x1;
    x1 = P_edx[3];
    x1 = x1 * x0;
    x1 = x1 + P_ecx[3];
    const float o3 = x1;
    /* ret: esp += 8 */
    P_ecx[0] = o0;
    P_ecx[1] = o1;
    P_ecx[2] = o2;
    P_ecx[3] = o3;
    (void)x0; (void)x1; (void)x2; (void)x3; (void)x4; (void)x5; (void)x6; (void)x7;
    (void)y0; (void)y1; (void)y2; (void)y3; (void)y4; (void)y5; (void)y6; (void)y7;
}

static inline __attribute__((always_inline)) void rmi_lift_00139D10(uint32_t rmi_esp, float *P_ecx, const float *P_edx)
{
    (void)rmi_esp;
    float x0, x1, x2, x3, x4, x5, x6, x7;
    float y0, y1, y2, y3, y4, y5, y6, y7;
    x1 = P_edx[0];
    x0 = RMI_ARGF(4);
    x1 = x1 * x0;
    const float o0 = x1;
    x1 = P_edx[1];
    x1 = x1 * x0;
    const float o1 = x1;
    x1 = P_edx[2];
    x1 = x1 * x0;
    const float o2 = x1;
    /* ret: esp += 8 */
    P_ecx[0] = o0;
    P_ecx[1] = o1;
    P_ecx[2] = o2;
    (void)x0; (void)x1; (void)x2; (void)x3; (void)x4; (void)x5; (void)x6; (void)x7;
    (void)y0; (void)y1; (void)y2; (void)y3; (void)y4; (void)y5; (void)y6; (void)y7;
}

static inline __attribute__((always_inline)) int rmi_0013BC90(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{
    uint32_t va_arg4 = MEM32(esp0 + 4);
    (void)va_ecx; (void)va_edx; (void)cw; (void)rv; (void)eax_out;
    if (g_rmi_off || !(rmi_ok(va_arg4, 64) && rmi_ok(va_ecx, 64) && rmi_ok(va_edx, 64) && rmi_apart(va_ecx, 64, va_arg4, 64) && rmi_apart(va_ecx, 64, va_edx, 64))) return 0;
    rmi_lift_0013BC90(esp0, (const float *)XBOX_HOSTPTR(va_arg4), (float *)XBOX_HOSTPTR(va_ecx), (const float *)XBOX_HOSTPTR(va_edx));
    *eax_out = MEM32(esp0 + 4);
    return 1;
}

static inline __attribute__((always_inline)) int rmi_0013A0F0(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{

    (void)va_ecx; (void)va_edx; (void)cw; (void)rv; (void)eax_out;
    if (g_rmi_off || !((cw & 0x300u) == 0 && rmi_ok(va_ecx, 12))) return 0;
    rmi_lift_0013A0F0(esp0, (const float *)XBOX_HOSTPTR(va_ecx), rv);
    return 1;
}

static inline __attribute__((always_inline)) int rmi_0013A8B0(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{

    (void)va_ecx; (void)va_edx; (void)cw; (void)rv; (void)eax_out;
    if (g_rmi_off || !(rmi_ok(va_ecx, 64) && rmi_ok(va_edx, 16) && rmi_apart(va_ecx, 64, va_edx, 16))) return 0;
    rmi_lift_0013A8B0(esp0, (float *)XBOX_HOSTPTR(va_ecx), (const float *)XBOX_HOSTPTR(va_edx));
    return 1;
}

static inline __attribute__((always_inline)) int rmi_0013A200(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{

    (void)va_ecx; (void)va_edx; (void)cw; (void)rv; (void)eax_out;
    if (g_rmi_off || !((cw & 0x300u) == 0 && rmi_ok(va_ecx, 12) && rmi_ok(va_edx, 12))) return 0;
    rmi_lift_0013A200(esp0, (const float *)XBOX_HOSTPTR(va_ecx), (const float *)XBOX_HOSTPTR(va_edx), rv);
    return 1;
}

static inline __attribute__((always_inline)) int rmi_0013A140(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{

    (void)va_ecx; (void)va_edx; (void)cw; (void)rv; (void)eax_out;
    if (g_rmi_off || !((cw & 0x300u) == 0 && rmi_ok(va_ecx, 12))) return 0;
    rmi_lift_0013A140(esp0, (const float *)XBOX_HOSTPTR(va_ecx), rv);
    return 1;
}

static inline __attribute__((always_inline)) int rmi_00139E40(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{

    (void)va_ecx; (void)va_edx; (void)cw; (void)rv; (void)eax_out;
    if (g_rmi_off || !(rmi_ok(va_ecx, 12) && rmi_ok(va_edx, 12) && rmi_apart(va_ecx, 12, va_edx, 12))) return 0;
    rmi_lift_00139E40(esp0, (float *)XBOX_HOSTPTR(va_ecx), (const float *)XBOX_HOSTPTR(va_edx));
    return 1;
}

static inline __attribute__((always_inline)) int rmi_0013A090(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{

    (void)va_ecx; (void)va_edx; (void)cw; (void)rv; (void)eax_out;
    if (g_rmi_off || !((cw & 0x300u) == 0 && rmi_ok(va_ecx, 12) && rmi_ok(va_edx, 12))) return 0;
    rmi_lift_0013A090(esp0, (const float *)XBOX_HOSTPTR(va_ecx), (const float *)XBOX_HOSTPTR(va_edx), rv);
    return 1;
}

static inline __attribute__((always_inline)) int rmi_0013C0B0(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{
    uint32_t va_arg4 = MEM32(esp0 + 4);
    (void)va_ecx; (void)va_edx; (void)cw; (void)rv; (void)eax_out;
    if (g_rmi_off || !(rmi_ok(va_arg4, 60) && rmi_ok(va_ecx, 12) && rmi_ok(va_edx, 12) && rmi_apart(va_ecx, 12, va_arg4, 60) && rmi_apart(va_ecx, 12, va_edx, 12))) return 0;
    rmi_lift_0013C0B0(esp0, (const float *)XBOX_HOSTPTR(va_arg4), (float *)XBOX_HOSTPTR(va_ecx), (const float *)XBOX_HOSTPTR(va_edx));
    *eax_out = MEM32(esp0 + 4);
    return 1;
}

static inline __attribute__((always_inline)) int rmi_0013A1B0(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{

    (void)va_ecx; (void)va_edx; (void)cw; (void)rv; (void)eax_out;
    if (g_rmi_off || !((cw & 0x300u) == 0 && rmi_ok(va_ecx, 12) && rmi_ok(va_edx, 12))) return 0;
    rmi_lift_0013A1B0(esp0, (const float *)XBOX_HOSTPTR(va_ecx), (const float *)XBOX_HOSTPTR(va_edx), rv);
    return 1;
}

static inline __attribute__((always_inline)) int rmi_00139E90(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{

    (void)va_ecx; (void)va_edx; (void)cw; (void)rv; (void)eax_out;
    if (g_rmi_off || !(rmi_ok(va_ecx, 16) && rmi_ok(va_edx, 16) && rmi_apart(va_ecx, 16, va_edx, 16))) return 0;
    rmi_lift_00139E90(esp0, (float *)XBOX_HOSTPTR(va_ecx), (const float *)XBOX_HOSTPTR(va_edx));
    return 1;
}

static inline __attribute__((always_inline)) int rmi_00139D10(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{

    (void)va_ecx; (void)va_edx; (void)cw; (void)rv; (void)eax_out;
    if (g_rmi_off || !(rmi_ok(va_ecx, 12) && rmi_ok(va_edx, 12) && rmi_apart(va_ecx, 12, va_edx, 12))) return 0;
    rmi_lift_00139D10(esp0, (float *)XBOX_HOSTPTR(va_ecx), (const float *)XBOX_HOSTPTR(va_edx));
    return 1;
}

static inline __attribute__((always_inline)) int rmi_0013BC70(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{
    (void)cw; (void)rv;
    if (g_rmi_off) return 0;
    dah2_d3dx_matmul(va_ecx, va_edx, MEM32(esp0 + 4));
    *eax_out = va_ecx;
    return 1;
}


/* b32b */
static inline __attribute__((always_inline)) int rmi_0013BC80(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{
    (void)esp0; (void)cw; (void)rv;
    if (g_rmi_off) return 0;
    dah2_d3dx_matmul(va_ecx, va_ecx, va_edx);
    *eax_out = va_ecx;
    return 1;
}
static inline __attribute__((always_inline)) int rmi_minmax3(uint32_t esp0, uint32_t po, uint32_t pb, uint32_t *eax_out, int is_max)
{
    uint32_t pa = MEM32(esp0 + 4);
    const float *a, *b;
    float *o;
    int i;
    if (g_rmi_off || !(rmi_ok(pa, 12) && rmi_ok(pb, 12) && rmi_ok(po, 12))) return 0;   /* b32d: any overlap */
    a = (const float *)XBOX_HOSTPTR(pa); b = (const float *)XBOX_HOSTPTR(pb); o = (float *)XBOX_HOSTPTR(po);
    for (i = 0; i < 3; i++) o[i] = is_max ? (a[i] > b[i] ? a[i] : b[i]) : (b[i] > a[i] ? a[i] : b[i]);
    *eax_out = pa;
    return 1;
}
static inline __attribute__((always_inline)) int rmi_0013A460(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{
    (void)cw; (void)rv;
    return rmi_minmax3(esp0, va_ecx, va_edx, eax_out, 1);
}
static inline __attribute__((always_inline)) int rmi_0013A3D0(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{
    (void)cw; (void)rv;
    return rmi_minmax3(esp0, va_ecx, va_edx, eax_out, 0);
}

/* b32c: fmodf (0x0013C400): a = [esp+4], b = [esp+8]; st(0) = fmod(a, b) */
static inline __attribute__((always_inline)) int rmi_0013C400(uint32_t esp0, uint32_t va_ecx, uint32_t va_edx, unsigned cw, float *rv, uint32_t *eax_out)
{
    float a, b;
    double r;
    (void)va_ecx; (void)va_edx; (void)cw; (void)eax_out;
    if (g_rmi_off) return 0;
    a = *(const float *)XBOX_HOSTPTR(esp0 + 4u);
    b = *(const float *)XBOX_HOSTPTR(esp0 + 8u);
    if (!__builtin_isfinite(a) || !__builtin_isfinite(b) || b == 0.0f) return 0;
    r = __builtin_fmod((double)a, (double)b);
    if (r == 0.0) return 0;
    *rv = (float)r;
    return 1;
}
#endif
