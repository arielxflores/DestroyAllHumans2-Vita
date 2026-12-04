/*
 * NEON implementations of the hot SSE/MMX helpers (ARM builds; build 22).
 *
 * recomp_types.h defines every helper lane by lane in plain C, which is the
 * reference semantics. On ARM RecompXmm and RecompMmx are unions of NEON
 * vectors (float32x4_t, int16x4_t, ...) rather than of arrays, so that the
 * compiler keeps a guest xmm/mm register in a NEON register -- the lane-wise
 * reference code still compiles against that (GCC lets a vector be indexed
 * like an array), and this file then points the helpers the game uses most
 * at single NEON instructions instead. Included at the end of the SIMD
 * section of recomp_types.h, after the reference definitions, which the
 * macros below shadow.
 *
 * Exact where SSE/MMX semantics allow it: integer and bitwise ops,
 * saturation, shuffles and compares are bit-identical; MINPS/MAXPS keep the
 * SSE tie-break (second operand on equal or unordered). Packed float add,
 * subtract and multiply use NEON arithmetic, which flushes denormal inputs
 * and results to zero and returns the default NaN -- the only difference
 * from SSE, and one a game cannot see. Division, square root and the
 * reciprocal estimates stay with the reference (per-lane VFP, exact).
 *
 * selftest: tests/simd_neon_test.c compares every helper here against the
 * reference on random and special inputs under qemu-arm.
 */
#ifndef RECOMP_SIMD_NEON_H
#define RECOMP_SIMD_NEON_H
#if defined(RECOMP_SIMD_NEON)

/* ---- SSE ---------------------------------------------------------------- */

static inline __attribute__((always_inline)) RecompXmm rn_xmm_zero(void)
{ RecompXmm r; r.u = vdupq_n_u32(0); return r; }

static inline __attribute__((always_inline)) RecompXmm rn_xmm_scalar(float v)
{ RecompXmm r; r.f = vsetq_lane_f32(v, vdupq_n_f32(0.0f), 0); return r; }

static inline __attribute__((always_inline)) RecompXmm rn_xmm_scalar_bits(uint32_t v)
{ RecompXmm r; r.u = vsetq_lane_u32(v, vdupq_n_u32(0), 0); return r; }

static inline __attribute__((always_inline)) RecompXmm rn_xmm_scalar_double(double v)
{ RecompXmm r; uint64_t b; __builtin_memcpy(&b, &v, 8); r.q = vsetq_lane_u64(b, vdupq_n_u64(0), 0); return r; }

/* vld1/vst1 with no alignment qualifier: any address, like movups. */
static inline __attribute__((always_inline)) RecompXmm rn_xmm_mem(uint32_t addr)
{ RecompXmm r; r.u = vreinterpretq_u32_u8(vld1q_u8((const uint8_t *)XBOX_PTR(addr))); return r; }

static inline __attribute__((always_inline)) void rn_xmm_store(uint32_t addr, RecompXmm v)
{ vst1q_u8((uint8_t *)XBOX_PTR(addr), vreinterpretq_u8_u32(v.u)); }

static inline __attribute__((always_inline)) void rn_xmm_load_half(RecompXmm *dst, uint32_t addr, int high)
{
    uint64x1_t h = vreinterpret_u64_u8(vld1_u8((const uint8_t *)XBOX_PTR(addr)));
    if (high) dst->q = vcombine_u64(vget_low_u64(dst->q), h);
    else      dst->q = vcombine_u64(h, vget_high_u64(dst->q));
}
static inline __attribute__((always_inline)) void rn_xmm_store_half(uint32_t addr, RecompXmm src, int high)
{
    vst1_u8((uint8_t *)XBOX_PTR(addr),
            vreinterpret_u8_u64(high ? vget_high_u64(src.q) : vget_low_u64(src.q)));
}

static inline __attribute__((always_inline)) RecompXmm rn_xmm_move_lh(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.q = vcombine_u64(vget_low_u64(a.q), vget_low_u64(b.q)); return r; }
static inline __attribute__((always_inline)) RecompXmm rn_xmm_move_hl(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.q = vcombine_u64(vget_high_u64(b.q), vget_high_u64(a.q)); return r; }

static inline __attribute__((always_inline)) RecompXmm rn_xmm_add(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.f = vaddq_f32(a.f, b.f); return r; }
static inline __attribute__((always_inline)) RecompXmm rn_xmm_sub(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.f = vsubq_f32(a.f, b.f); return r; }
static inline __attribute__((always_inline)) RecompXmm rn_xmm_mul(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.f = vmulq_f32(a.f, b.f); return r; }
/* MINPS/MAXPS: the second operand on equal or unordered lanes. */
static inline __attribute__((always_inline)) RecompXmm rn_xmm_min(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.f = vbslq_f32(vcltq_f32(a.f, b.f), a.f, b.f); return r; }
static inline __attribute__((always_inline)) RecompXmm rn_xmm_max(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.f = vbslq_f32(vcgtq_f32(a.f, b.f), a.f, b.f); return r; }

static inline __attribute__((always_inline)) RecompXmm rn_xmm_and(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.u = vandq_u32(a.u, b.u); return r; }
static inline __attribute__((always_inline)) RecompXmm rn_xmm_or(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.u = vorrq_u32(a.u, b.u); return r; }
static inline __attribute__((always_inline)) RecompXmm rn_xmm_xor(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.u = veorq_u32(a.u, b.u); return r; }
/* ANDNPS is ~a & b */
static inline __attribute__((always_inline)) RecompXmm rn_xmm_andn(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.u = vbicq_u32(b.u, a.u); return r; }

static inline __attribute__((always_inline)) RecompXmm rn_xmm_cmp_eq(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.u = vceqq_f32(a.f, b.f); return r; }
static inline __attribute__((always_inline)) RecompXmm rn_xmm_cmp_lt(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.u = vcltq_f32(a.f, b.f); return r; }
static inline __attribute__((always_inline)) RecompXmm rn_xmm_cmp_le(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.u = vcleq_f32(a.f, b.f); return r; }
static inline __attribute__((always_inline)) RecompXmm rn_xmm_cmp_neq(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.u = vmvnq_u32(vceqq_f32(a.f, b.f)); return r; }
static inline __attribute__((always_inline)) RecompXmm rn_xmm_cmp_pred(RecompXmm a, RecompXmm b, int p)
{
    RecompXmm r;
    uint32x4_t ord = vandq_u32(vceqq_f32(a.f, a.f), vceqq_f32(b.f, b.f));
    switch (p & 7) {
    case 0:  r.u = vceqq_f32(a.f, b.f); break;
    case 1:  r.u = vcltq_f32(a.f, b.f); break;
    case 2:  r.u = vcleq_f32(a.f, b.f); break;
    case 3:  r.u = vmvnq_u32(ord); break;
    case 4:  r.u = vmvnq_u32(vceqq_f32(a.f, b.f)); break;
    case 5:  r.u = vmvnq_u32(vcltq_f32(a.f, b.f)); break;
    case 6:  r.u = vmvnq_u32(vcleq_f32(a.f, b.f)); break;
    default: r.u = ord; break;
    }
    return r;
}

static inline __attribute__((always_inline)) uint32_t rn_xmm_movemask(RecompXmm a)
{
    static const int32_t sh[4] = { 0, 1, 2, 3 };
    uint32x4_t m = vshlq_u32(vshrq_n_u32(a.u, 31), vld1q_s32(sh));
    uint32x2_t s = vadd_u32(vget_low_u32(m), vget_high_u32(m));
    s = vpadd_u32(s, s);
    return vget_lane_u32(s, 0);
}

/* Two lanes (x[i], x[j]) of a four-lane vector in one NEON operation (or
 * none), for constant i and j: the shufps immediates the game uses become
 * a vdup/vrev/vuzp/vext/vbsl per half rather than a table lookup. */
static inline __attribute__((always_inline)) uint32x2_t rn_half(uint32x4_t x, unsigned i, unsigned j)
{
    uint32x2_t lo = vget_low_u32(x), hi = vget_high_u32(x);
    static const uint32_t sel0[2] = { 0xFFFFFFFFu, 0 };
    switch (i * 4 + j) {
    case 0:  return vdup_lane_u32(lo, 0);
    case 5:  return vdup_lane_u32(lo, 1);
    case 10: return vdup_lane_u32(hi, 0);
    case 15: return vdup_lane_u32(hi, 1);
    case 1:  return lo;                                   /* 0,1 */
    case 11: return hi;                                   /* 2,3 */
    case 4:  return vrev64_u32(lo);                       /* 1,0 */
    case 14: return vrev64_u32(hi);                       /* 3,2 */
    case 2:  return vuzp_u32(lo, hi).val[0];              /* 0,2 */
    case 7:  return vuzp_u32(lo, hi).val[1];              /* 1,3 */
    case 8:  return vuzp_u32(hi, lo).val[0];              /* 2,0 */
    case 13: return vuzp_u32(hi, lo).val[1];              /* 3,1 */
    case 6:  return vext_u32(lo, hi, 1);                  /* 1,2 */
    case 12: return vext_u32(hi, lo, 1);                  /* 3,0 */
    case 3:  return vbsl_u32(vld1_u32(sel0), lo, hi);     /* 0,3 */
    default: return vbsl_u32(vld1_u32(sel0), hi, lo);     /* 2,1 */
    }
}
static inline __attribute__((always_inline)) RecompXmm rn_xmm_shuffle(RecompXmm a, RecompXmm b, uint32_t imm)
{
    RecompXmm r;
    if (__builtin_constant_p(imm)) {
        r.u = vcombine_u32(rn_half(a.u, imm & 3u, (imm >> 2) & 3u),
                           rn_half(b.u, (imm >> 4) & 3u, (imm >> 6) & 3u));
    } else {
#if defined(__clang__)
        /* clang's __builtin_shufflevector takes constant lanes only */
        uint32_t t[8], o[4];
        vst1q_u32(t, a.u); vst1q_u32(t + 4, b.u);
        o[0] = t[imm & 3u]; o[1] = t[(imm >> 2) & 3u];
        o[2] = t[4u + ((imm >> 4) & 3u)]; o[3] = t[4u + ((imm >> 6) & 3u)];
        r.u = vld1q_u32(o);
#else
        uint32x4_t m = { imm & 3u, (imm >> 2) & 3u, 4u + ((imm >> 4) & 3u), 4u + ((imm >> 6) & 3u) };
        r.u = __builtin_shuffle(a.u, b.u, m);
#endif
    }
    return r;
}
static inline __attribute__((always_inline)) RecompXmm rn_xmm_unpack_low(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.u = vzipq_u32(a.u, b.u).val[0]; return r; }
static inline __attribute__((always_inline)) RecompXmm rn_xmm_unpack_high(RecompXmm a, RecompXmm b)
{ RecompXmm r; r.u = vzipq_u32(a.u, b.u).val[1]; return r; }

/* cvtpi2ps: two dwords to the low lanes (round to nearest, as MXCSR's
 * default), the high lanes kept */
static inline __attribute__((always_inline)) RecompXmm rn_xmm_from_pi(RecompXmm dst, RecompMmx src)
{ RecompXmm r; r.f = vcombine_f32(vcvt_f32_s32(src.d), vget_high_f32(dst.f)); return r; }

#undef XMM_LOAD_LOW
#undef XMM_LOAD_HIGH
#undef XMM_STORE_LOW
#undef XMM_STORE_HIGH
#define XMM_ZERO              rn_xmm_zero
#define XMM_SCALAR            rn_xmm_scalar
#define XMM_SCALAR_BITS       rn_xmm_scalar_bits
#define XMM_SCALAR_DOUBLE     rn_xmm_scalar_double
#define XMM_MEM               rn_xmm_mem
#define XMM_STORE             rn_xmm_store
#define XMM_LOAD_LOW(dst, addr)   rn_xmm_load_half(&(dst), (addr), 0)
#define XMM_LOAD_HIGH(dst, addr)  rn_xmm_load_half(&(dst), (addr), 1)
#define XMM_STORE_LOW(addr, src)  rn_xmm_store_half((addr), (src), 0)
#define XMM_STORE_HIGH(addr, src) rn_xmm_store_half((addr), (src), 1)
#define XMM_MOVE_LOW_TO_HIGH  rn_xmm_move_lh
#define XMM_MOVE_HIGH_TO_LOW  rn_xmm_move_hl
#define XMM_ADD               rn_xmm_add
#define XMM_SUB               rn_xmm_sub
#define XMM_MUL               rn_xmm_mul
#define XMM_MIN               rn_xmm_min
#define XMM_MAX               rn_xmm_max
#define XMM_AND               rn_xmm_and
#define XMM_OR                rn_xmm_or
#define XMM_XOR               rn_xmm_xor
#define XMM_ANDN              rn_xmm_andn
#define XMM_CMP_EQ            rn_xmm_cmp_eq
#define XMM_CMP_LT            rn_xmm_cmp_lt
#define XMM_CMP_LE            rn_xmm_cmp_le
#define XMM_CMP_NEQ           rn_xmm_cmp_neq
#define XMM_CMP_PRED          rn_xmm_cmp_pred
#define XMM_MOVEMASK          rn_xmm_movemask
#define XMM_SHUFFLE           rn_xmm_shuffle
#define XMM_UNPACK_LOW        rn_xmm_unpack_low
#define XMM_UNPACK_HIGH       rn_xmm_unpack_high
#define XMM_FROM_PI           rn_xmm_from_pi

static inline __attribute__((always_inline)) RecompXmm rn_xmm_ldp(const void *p)
{ RecompXmm r; r.u = vreinterpretq_u32_u8(vld1q_u8((const uint8_t *)p)); return r; }
static inline __attribute__((always_inline)) void rn_xmm_stp(void *p, RecompXmm v)
{ vst1q_u8((uint8_t *)p, vreinterpretq_u8_u32(v.u)); }
#define recomp_xmm_ldp rn_xmm_ldp
#define recomp_xmm_stp rn_xmm_stp

/* ---- MMX ---------------------------------------------------------------- */

static inline __attribute__((always_inline)) RecompMmx rn_mmx_ldp(const void *p)
{ RecompMmx r; r.ub = vld1_u8((const uint8_t *)p); return r; }
static inline __attribute__((always_inline)) void rn_mmx_stp(void *p, RecompMmx v)
{ vst1_u8((uint8_t *)p, v.ub); }
#define recomp_mmx_ldp rn_mmx_ldp
#define recomp_mmx_stp rn_mmx_stp

static inline __attribute__((always_inline)) RecompMmx rn_mmx_zero(void)
{ RecompMmx r; r.ud = vdup_n_u32(0); return r; }
static inline __attribute__((always_inline)) RecompMmx rn_mmx_mem(uint32_t addr)
{ RecompMmx r; r.ub = vld1_u8((const uint8_t *)XBOX_PTR(addr)); return r; }
static inline __attribute__((always_inline)) void rn_mmx_store(uint32_t addr, RecompMmx v)
{ vst1_u8((uint8_t *)XBOX_PTR(addr), v.ub); }
static inline __attribute__((always_inline)) RecompMmx rn_mmx_from32(uint32_t v)
{ RecompMmx r; r.ud = vset_lane_u32(v, vdup_n_u32(0), 0); return r; }

#define RN_MMX2(name, field, expr) \
    static inline __attribute__((always_inline)) RecompMmx name(RecompMmx a, RecompMmx b) \
    { RecompMmx r; r.field = (expr); return r; }
RN_MMX2(rn_mmx_paddb,   b,  vadd_s8(a.b, b.b))
RN_MMX2(rn_mmx_paddw,   w,  vadd_s16(a.w, b.w))
RN_MMX2(rn_mmx_paddd,   d,  vadd_s32(a.d, b.d))
RN_MMX2(rn_mmx_psubb,   b,  vsub_s8(a.b, b.b))
RN_MMX2(rn_mmx_psubw,   w,  vsub_s16(a.w, b.w))
RN_MMX2(rn_mmx_psubd,   d,  vsub_s32(a.d, b.d))
RN_MMX2(rn_mmx_paddsb,  b,  vqadd_s8(a.b, b.b))
RN_MMX2(rn_mmx_paddsw,  w,  vqadd_s16(a.w, b.w))
RN_MMX2(rn_mmx_psubsb,  b,  vqsub_s8(a.b, b.b))
RN_MMX2(rn_mmx_psubsw,  w,  vqsub_s16(a.w, b.w))
RN_MMX2(rn_mmx_paddusb, ub, vqadd_u8(a.ub, b.ub))
RN_MMX2(rn_mmx_psubusb, ub, vqsub_u8(a.ub, b.ub))
RN_MMX2(rn_mmx_paddusw, uw, vqadd_u16(a.uw, b.uw))
RN_MMX2(rn_mmx_psubusw, uw, vqsub_u16(a.uw, b.uw))
RN_MMX2(rn_mmx_pmullw,  w,  vmul_s16(a.w, b.w))
RN_MMX2(rn_mmx_pmulhw,  w,  vshrn_n_s32(vmull_s16(a.w, b.w), 16))
RN_MMX2(rn_mmx_pavgb,   ub, vrhadd_u8(a.ub, b.ub))
RN_MMX2(rn_mmx_pavgw,   uw, vrhadd_u16(a.uw, b.uw))
RN_MMX2(rn_mmx_pminsw,  w,  vmin_s16(a.w, b.w))
RN_MMX2(rn_mmx_pmaxsw,  w,  vmax_s16(a.w, b.w))
RN_MMX2(rn_mmx_pcmpeqb, ub, vceq_s8(a.b, b.b))
RN_MMX2(rn_mmx_pcmpeqw, uw, vceq_s16(a.w, b.w))
RN_MMX2(rn_mmx_pcmpeqd, ud, vceq_s32(a.d, b.d))
RN_MMX2(rn_mmx_pcmpgtb, ub, vcgt_s8(a.b, b.b))
RN_MMX2(rn_mmx_pcmpgtw, uw, vcgt_s16(a.w, b.w))
RN_MMX2(rn_mmx_pcmpgtd, ud, vcgt_s32(a.d, b.d))
RN_MMX2(rn_mmx_pand,    ud, vand_u32(a.ud, b.ud))
RN_MMX2(rn_mmx_pandn,   ud, vbic_u32(b.ud, a.ud))
RN_MMX2(rn_mmx_por,     ud, vorr_u32(a.ud, b.ud))
RN_MMX2(rn_mmx_pxor,    ud, veor_u32(a.ud, b.ud))
RN_MMX2(rn_mmx_punpcklbw, ub, vzip_u8(a.ub, b.ub).val[0])
RN_MMX2(rn_mmx_punpckhbw, ub, vzip_u8(a.ub, b.ub).val[1])
RN_MMX2(rn_mmx_punpcklwd, uw, vzip_u16(a.uw, b.uw).val[0])
RN_MMX2(rn_mmx_punpckhwd, uw, vzip_u16(a.uw, b.uw).val[1])
RN_MMX2(rn_mmx_punpckldq, ud, vzip_u32(a.ud, b.ud).val[0])
RN_MMX2(rn_mmx_punpckhdq, ud, vzip_u32(a.ud, b.ud).val[1])
RN_MMX2(rn_mmx_packsswb, b,  vqmovn_s16(vcombine_s16(a.w, b.w)))
RN_MMX2(rn_mmx_packuswb, ub, vqmovun_s16(vcombine_s16(a.w, b.w)))
RN_MMX2(rn_mmx_packssdw, w,  vqmovn_s32(vcombine_s32(a.d, b.d)))
#undef RN_MMX2

/* pmaddwd: products of word pairs, adjacent pairs summed (wrapping) */
static inline __attribute__((always_inline)) RecompMmx rn_mmx_pmaddwd(RecompMmx a, RecompMmx b)
{
    RecompMmx r;
    int32x4_t p = vmull_s16(a.w, b.w);
    r.d = vpadd_s32(vget_low_s32(p), vget_high_s32(p));
    return r;
}

/* Shifts: a count at or past the lane width zeroes (logical) or fills with
 * the sign (arithmetic); the count is the whole unsigned 64-bit value. */
static inline __attribute__((always_inline)) RecompMmx rn_mmx_psllw(RecompMmx a, uint64_t c)
{ RecompMmx r; r.uw = c >= 16 ? vdup_n_u16(0) : vshl_u16(a.uw, vdup_n_s16((int16_t)c)); return r; }
static inline __attribute__((always_inline)) RecompMmx rn_mmx_psrlw(RecompMmx a, uint64_t c)
{ RecompMmx r; r.uw = c >= 16 ? vdup_n_u16(0) : vshl_u16(a.uw, vdup_n_s16(-(int16_t)c)); return r; }
static inline __attribute__((always_inline)) RecompMmx rn_mmx_pslld(RecompMmx a, uint64_t c)
{ RecompMmx r; r.ud = c >= 32 ? vdup_n_u32(0) : vshl_u32(a.ud, vdup_n_s32((int32_t)c)); return r; }
static inline __attribute__((always_inline)) RecompMmx rn_mmx_psrld(RecompMmx a, uint64_t c)
{ RecompMmx r; r.ud = c >= 32 ? vdup_n_u32(0) : vshl_u32(a.ud, vdup_n_s32(-(int32_t)c)); return r; }
static inline __attribute__((always_inline)) RecompMmx rn_mmx_psraw(RecompMmx a, uint64_t c)
{ RecompMmx r; r.w = vshl_s16(a.w, vdup_n_s16(-(int16_t)(c >= 16 ? 15 : c))); return r; }
static inline __attribute__((always_inline)) RecompMmx rn_mmx_psrad(RecompMmx a, uint64_t c)
{ RecompMmx r; r.d = vshl_s32(a.d, vdup_n_s32(-(int32_t)(c >= 32 ? 31 : c))); return r; }
static inline __attribute__((always_inline)) RecompMmx rn_mmx_psllq(RecompMmx a, uint64_t c)
{
    RecompMmx r;
    uint64x1_t v = vreinterpret_u64_u32(a.ud);
    v = c >= 64 ? vdup_n_u64(0) : vshl_u64(v, vdup_n_s64((int64_t)c));
    r.ud = vreinterpret_u32_u64(v);
    return r;
}
static inline __attribute__((always_inline)) RecompMmx rn_mmx_psrlq(RecompMmx a, uint64_t c)
{
    RecompMmx r;
    uint64x1_t v = vreinterpret_u64_u32(a.ud);
    v = c >= 64 ? vdup_n_u64(0) : vshl_u64(v, vdup_n_s64(-(int64_t)c));
    r.ud = vreinterpret_u32_u64(v);
    return r;
}
static inline __attribute__((always_inline)) RecompMmx rn_mmx_pshufw(RecompMmx a, uint32_t imm)
{
    RecompMmx r;
#if defined(__clang__)
    /* byte table lookup: lane k takes bytes 2*sel_k and 2*sel_k+1 */
    uint8x8_t m = { (uint8_t)(2u * (imm & 3u)), (uint8_t)(2u * (imm & 3u) + 1u),
                    (uint8_t)(2u * ((imm >> 2) & 3u)), (uint8_t)(2u * ((imm >> 2) & 3u) + 1u),
                    (uint8_t)(2u * ((imm >> 4) & 3u)), (uint8_t)(2u * ((imm >> 4) & 3u) + 1u),
                    (uint8_t)(2u * ((imm >> 6) & 3u)), (uint8_t)(2u * ((imm >> 6) & 3u) + 1u) };
    r.uw = vreinterpret_u16_u8(vtbl1_u8(vreinterpret_u8_u16(a.uw), m));
#else
    uint16x4_t m = { (uint16_t)(imm & 3u), (uint16_t)((imm >> 2) & 3u),
                     (uint16_t)((imm >> 4) & 3u), (uint16_t)((imm >> 6) & 3u) };
    r.uw = __builtin_shuffle(a.uw, m);
#endif
    return r;
}

#define MMX_ZERO      rn_mmx_zero
#define MMX_MEM       rn_mmx_mem
#define MMX_STORE     rn_mmx_store
#define MMX_FROM32    rn_mmx_from32
#define MMX_PADDB     rn_mmx_paddb
#define MMX_PADDW     rn_mmx_paddw
#define MMX_PADDD     rn_mmx_paddd
#define MMX_PSUBB     rn_mmx_psubb
#define MMX_PSUBW     rn_mmx_psubw
#define MMX_PSUBD     rn_mmx_psubd
#define MMX_PADDSB    rn_mmx_paddsb
#define MMX_PADDSW    rn_mmx_paddsw
#define MMX_PSUBSB    rn_mmx_psubsb
#define MMX_PSUBSW    rn_mmx_psubsw
#define MMX_PADDUSB   rn_mmx_paddusb
#define MMX_PSUBUSB   rn_mmx_psubusb
#define MMX_PADDUSW   rn_mmx_paddusw
#define MMX_PSUBUSW   rn_mmx_psubusw
#define MMX_PMULLW    rn_mmx_pmullw
#define MMX_PMULHW    rn_mmx_pmulhw
#define MMX_PAVGB     rn_mmx_pavgb
#define MMX_PAVGW     rn_mmx_pavgw
#define MMX_PMINSW    rn_mmx_pminsw
#define MMX_PMAXSW    rn_mmx_pmaxsw
#define MMX_PCMPEQB   rn_mmx_pcmpeqb
#define MMX_PCMPEQW   rn_mmx_pcmpeqw
#define MMX_PCMPEQD   rn_mmx_pcmpeqd
#define MMX_PCMPGTB   rn_mmx_pcmpgtb
#define MMX_PCMPGTW   rn_mmx_pcmpgtw
#define MMX_PCMPGTD   rn_mmx_pcmpgtd
#define MMX_PMADDWD   rn_mmx_pmaddwd
#define MMX_PAND      rn_mmx_pand
#define MMX_PANDN     rn_mmx_pandn
#define MMX_POR       rn_mmx_por
#define MMX_PXOR      rn_mmx_pxor
#define MMX_PSLLW     rn_mmx_psllw
#define MMX_PSRLW     rn_mmx_psrlw
#define MMX_PSLLD     rn_mmx_pslld
#define MMX_PSRLD     rn_mmx_psrld
#define MMX_PSRAW     rn_mmx_psraw
#define MMX_PSRAD     rn_mmx_psrad
#define MMX_PSLLQ     rn_mmx_psllq
#define MMX_PSRLQ     rn_mmx_psrlq
#define MMX_PUNPCKLBW rn_mmx_punpcklbw
#define MMX_PUNPCKHBW rn_mmx_punpckhbw
#define MMX_PUNPCKLWD rn_mmx_punpcklwd
#define MMX_PUNPCKHWD rn_mmx_punpckhwd
#define MMX_PUNPCKLDQ rn_mmx_punpckldq
#define MMX_PUNPCKHDQ rn_mmx_punpckhdq
#define MMX_PACKSSWB  rn_mmx_packsswb
#define MMX_PACKUSWB  rn_mmx_packuswb
#define MMX_PACKSSDW  rn_mmx_packssdw
#define MMX_PSHUFW    rn_mmx_pshufw

#endif /* RECOMP_SIMD_NEON */
#endif
