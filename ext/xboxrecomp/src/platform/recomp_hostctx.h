/*
 * recomp_hostctx.h - how guest addresses and guest registers reach the host.
 *
 * Guest memory: a 256-entry bias table, one entry per 16 MB of the 32-bit
 * guest address space. host = g_xbox_bias[va >> 24] + va. On a 64-bit host
 * every mapped entry holds the same flat offset and this is the old
 * "va + g_xbox_mem_offset"; on a 32-bit host (PS Vita) the guest regions --
 * RAM at 0, the contiguous window at 0x80000000, the NV2A registers at
 * 0xFD000000 -- cannot share one offset, so each gets its own. Aliases (RAM
 * mirrors, the tiled aperture) are just more entries pointing at the same
 * storage. Unmapped entries point at host page zero, so a stray access
 * faults instead of landing on host memory.
 *
 * Guest registers: thread-local in general. With RECOMP_CTX_REG (the Vita
 * build, where __thread is emulated and costs a call per access) the whole
 * register file lives in a per-thread struct whose address sits in r9 for
 * the life of the thread. Every translation unit must then be compiled with
 * -ffixed-r9, and every host thread must set it before touching a register:
 * the platform layer's thread trampolines do that.
 */
#ifndef RECOMP_HOSTCTX_H
#define RECOMP_HOSTCTX_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- guest memory ---------------------------------------------------- */

extern uintptr_t g_xbox_bias[256];

static inline __attribute__((always_inline)) uintptr_t xbox_hostaddr(uint32_t va)
{
    return g_xbox_bias[va >> 24] + (uintptr_t)va;
}
#define XBOX_HOSTPTR(va) ((uint8_t *)xbox_hostaddr((uint32_t)(va)))

/* Map [guest, guest+size) onto host storage. size need not be a multiple of
 * 16 MB; the entry still covers 16 MB of guest space, so keep accesses in
 * range. canonical = 1 makes this the region xbox_HostToGuest reports. */
void xbox_HostMapRegion(uint32_t guest, void *host, uint32_t size, int canonical);
/* Host pointer back to the canonical guest VA; 0 if it is not guest memory. */
uint32_t xbox_HostToGuest(const void *p);
/* Point every entry at the fault page (host address 0 + low bits). */
void xbox_HostMapReset(void);

/* ---- guest registers --------------------------------------------------- */

#if defined(RECOMP_CTX_REG)

typedef struct RecompCtx {
    /* r_ prefix: generated code #defines eax/esp/mm0/... as macros. */
    uint32_t r_eax, r_ecx, r_edx, r_esp, r_ebx, r_esi, r_edi, r_ebp;  /* 0x00 */
    uint32_t r_fs_base, r_seh_ebp;                                    /* 0x20 */
    int      r_fp_top, r_df, r_fp_cmp;                                /* 0x28 */
    uint16_t r_fp_control_word, r_fp_cc;                              /* 0x34 */
    double   r_fp_stack[8];                                           /* 0x38 */
    uint64_t r_mm[8];
    uint64_t r_xmm[8][2] __attribute__((aligned(16)));
    uint32_t r_cur;        /* guest function last entered (profiler) */
    uint32_t r_index;      /* registry slot */
    uint32_t r_bias;       /* g_xbox_bias[0], the guest RAM's bias: generated
                            * code loads it off r9 (recomp_ram_bias) */
    uint32_t r_calls;      /* translated functions entered (profiler) */
} RecompCtx;

#if defined(__clang__)
/* clang has no global register variables on ARM (llvm.read_register knows
 * only sp). Code it compiles reads r9 through an asm without side effects,
 * which the compiler may share across a function like any pure value; the
 * context never moves while a thread runs. Writing r9 (RECOMP_CTX_ENTER) is
 * for the GCC-built runtime only. */
static inline __attribute__((always_inline)) RecompCtx *recomp_ctx_r9(void)
{
    RecompCtx *p;
    __asm__("mov %0, r9" : "=r"(p));
    return p;
}
#define g_recomp_ctx (recomp_ctx_r9())
#else
register RecompCtx *g_recomp_ctx __asm__("r9");
#endif

/* A fresh register file with the values a new thread's TLS used to start
 * with. Never freed: threads are few and long-lived. */
RecompCtx *recomp_ctx_new(void);
/* Give the calling thread a register file if it has none yet. */
#if defined(__clang__)
#define RECOMP_CTX_ENTER() recomp_ctx_enter_is_for_gcc_builds_only()
#else
#define RECOMP_CTX_ENTER() do { g_recomp_ctx = recomp_ctx_new(); } while (0)
#endif
/* Every register file ever handed out, for the sampling profiler. */
int recomp_ctx_count(void);
RecompCtx *recomp_ctx_get(int i);
/* Sampling profiler hook: r_cur names the translated function running now.
 * Each function records its own address on entry and puts it back after
 * every call it makes (RECOMP_PROF_BACK, from RECOMP_ABI_CALL), so time a
 * function spends in its own loops after a call is charged to it, not to the
 * last function it called. Outside translated functions _prof_self is the
 * file-scope 0. */
static const uint32_t _prof_self = 0;
/* (build 25 counted calls here, r_calls: 1.45 million a second on the game
 * thread. The count stays in the struct, no longer kept up.) */
#if defined(RECOMP_NO_PROF_HOOKS)
/* performance builds: no per-call bookkeeping for the sampling profiler (a
 * store on entry and one after every call, ~2% of the game's instructions) */
#define RECOMP_PROF_ENTER(va) ((void)0)
#define RECOMP_PROF_BACK() ((void)0)
#else
#define RECOMP_PROF_ENTER(va) const uint32_t _prof_self = (va); g_recomp_ctx->r_cur = _prof_self
#define RECOMP_PROF_BACK() (g_recomp_ctx->r_cur = _prof_self)
#endif

#define g_eax  (g_recomp_ctx->r_eax)
#define g_ecx  (g_recomp_ctx->r_ecx)
#define g_edx  (g_recomp_ctx->r_edx)
#define g_esp  (g_recomp_ctx->r_esp)
#define g_ebx  (g_recomp_ctx->r_ebx)
#define g_esi  (g_recomp_ctx->r_esi)
#define g_edi  (g_recomp_ctx->r_edi)
#define g_ebp  (g_recomp_ctx->r_ebp)
#define g_fs_base (g_recomp_ctx->r_fs_base)
#define g_seh_ebp (g_recomp_ctx->r_seh_ebp)
#define g_fp_top  (g_recomp_ctx->r_fp_top)
#define g_df      (g_recomp_ctx->r_df)
#define g_fp_cmp  (g_recomp_ctx->r_fp_cmp)
#define g_fp_control_word (g_recomp_ctx->r_fp_control_word)
#define g_fp_cc   (g_recomp_ctx->r_fp_cc)
#define g_fp_stack (g_recomp_ctx->r_fp_stack)
#define g_mm0 (*(RecompMmx *)&g_recomp_ctx->r_mm[0])
#define g_mm1 (*(RecompMmx *)&g_recomp_ctx->r_mm[1])
#define g_mm2 (*(RecompMmx *)&g_recomp_ctx->r_mm[2])
#define g_mm3 (*(RecompMmx *)&g_recomp_ctx->r_mm[3])
#define g_mm4 (*(RecompMmx *)&g_recomp_ctx->r_mm[4])
#define g_mm5 (*(RecompMmx *)&g_recomp_ctx->r_mm[5])
#define g_mm6 (*(RecompMmx *)&g_recomp_ctx->r_mm[6])
#define g_mm7 (*(RecompMmx *)&g_recomp_ctx->r_mm[7])
#define g_xmm0 (*(RecompXmm *)&g_recomp_ctx->r_xmm[0])
#define g_xmm1 (*(RecompXmm *)&g_recomp_ctx->r_xmm[1])
#define g_xmm2 (*(RecompXmm *)&g_recomp_ctx->r_xmm[2])
#define g_xmm3 (*(RecompXmm *)&g_recomp_ctx->r_xmm[3])
#define g_xmm4 (*(RecompXmm *)&g_recomp_ctx->r_xmm[4])
#define g_xmm5 (*(RecompXmm *)&g_recomp_ctx->r_xmm[5])
#define g_xmm6 (*(RecompXmm *)&g_recomp_ctx->r_xmm[6])
#define g_xmm7 (*(RecompXmm *)&g_recomp_ctx->r_xmm[7])

#else
#define RECOMP_CTX_ENTER() do { } while (0)
#define RECOMP_PROF_ENTER(va) ((void)0)
#define RECOMP_PROF_BACK() ((void)0)
#endif

#ifdef __cplusplus
}
#endif
#endif /* RECOMP_HOSTCTX_H */
