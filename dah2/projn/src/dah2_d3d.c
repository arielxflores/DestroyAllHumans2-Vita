/*
 * Native versions of the hottest Xbox D3D routines (build 29).
 *
 * The game thread spends about a sixth of its time inside the title's
 * statically linked D3D8 library, writing NV2A commands into the
 * pushbuffer. Translated, every one of those writes goes through the guest
 * memory model (a bias-table lookup per base register), every index copy is
 * an MMX loop with a lookup per load and store, and every packed colour
 * conversion is a libm call. The versions here do the same work on host
 * pointers: same commands, same order, same values, same guest-visible side
 * effects (device fields, D3D's shadow copies, the argument slots the x86
 * code reuses as scratch, the registers it returns with). Calls into other
 * D3D routines (making space in the ring, flushing state, kicking off) go
 * to the translated code with the guest stack laid out as the x86 code
 * would have it.
 *
 * postgen.py keeps each generated body as NAME_xbox. DAH2_PORTCHECK=1 (the
 * desktop build) runs both on every call that cannot reach the GPU -- the
 * translated one first, then the native one from the same starting state --
 * and reports any difference in registers, the D3D globals and device, the
 * pushbuffer they wrote or the argument slots.
 *
 * Also here: D3D_BlockOnTime timed by caller, the game thread's wait for
 * the GPU thread (Swap's frame pacing, ring space, resources in use).
 */
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include "recomp_types.h"

#define D3D_DEVICE_PTR 0x0025E5A8u      /* g_pDevice */

/* parallel drawing (dah2_drawq.inc, included at the end): the game thread
 * joins the draw thread before it calls into D3D while a draw is running */
static void dq_guard_at(int k);

extern void sub_00252BA0_xbox(void);   /* D3DDevice_SetPixelShaderConstant */
extern void sub_00253580_xbox(void);   /* D3DDevice_DrawIndexedVertices */
extern void sub_002551A0_xbox(void);   /* D3D_BlockOnTime */
extern void sub_00255450(void);        /* D3DDevice_MakeSpace */
extern void sub_00255460(void);        /* D3DDevice_BeginStateBig(count) -> put */
extern void sub_00259620(void);        /* CDevice::SetStateVB(this, arg) */
extern void sub_002550E0(void);        /* (kick-off) */

/* ---- small helpers -------------------------------------------------- */

static inline uint32_t *hp32(uint32_t va) { return (uint32_t *)XBOX_HOSTPTR(va); }

/* A guest call from native code, as RECOMP_ABI_CALL does it: the return
 * address on the guest stack, then the body (which pops it). */
/* The sampling profiler's "running now" (r_cur): a native names itself on
 * entry (NPROF) and gets its name back after each guest call, as translated
 * code does with RECOMP_PROF_BACK -- otherwise its time is charged to the
 * last translated function it called. */
#if defined(RECOMP_CTX_REG) && !defined(RECOMP_NO_PROF_HOOKS)
#define NPROF(va) (g_recomp_ctx->r_cur = (uint32_t)(va))
#define NPROF_GET() (g_recomp_ctx->r_cur)
#else
#define NPROF(va) ((void)0)
#define NPROF_GET() 0u
#endif
static inline void gcall(uint32_t ret_va, void (*fn)(void))
{
    uint32_t cur = NPROF_GET();
    g_esp -= 4;
    MEM32(g_esp) = ret_va;
    fn();
    NPROF(cur);
}
static inline void gpush(uint32_t v)
{
    g_esp -= 4;
    MEM32(g_esp) = v;
}

/* Copy n dwords of guest memory. Both ranges lie in host-contiguous guest
 * memory in practice (RAM below 64 MB or the contiguous window); anything
 * else goes a dword at a time. */
static inline int host_contig(uint32_t va, uint32_t bytes)
{
    uint32_t end = va + bytes - 1u;
    if (end < va) return 0;
    if ((va >> 26) != (end >> 26)) return 0;
    return va < 0x04000000u || (va >= 0x80000000u && va < 0x84000000u);
}
static inline void gcopy32(uint32_t dst, uint32_t src, uint32_t n)
{
    uint32_t bytes = n * 4u, i;
    if (!n) return;
    if (host_contig(dst, bytes) && host_contig(src, bytes)
            && (dst + bytes <= src || src + bytes <= dst)) {
        memcpy(XBOX_HOSTPTR(dst), XBOX_HOSTPTR(src), bytes);
        return;
    }
    for (i = 0; i < n; i++) MEM32(dst + i * 4u) = MEM32(src + i * 4u);
}

/* Build 41: ask for a range of guest memory ahead of use (read, or with
 * intent to write: PLDW, the A9's multiprocessing-extension hint). An index
 * buffer read for a draw is usually not in the cache, and copying it line by
 * line waited for each miss in turn; asked for all at once the misses
 * overlap. Capped: a long run streams anyway. */
static inline void gprefetch(uint32_t va, uint32_t bytes, int write)
{
    const uint8_t *p;
    uint32_t o;
    if (!bytes || !host_contig(va, bytes)) return;
    if (bytes > 2048u) bytes = 2048u;
    p = (const uint8_t *)XBOX_HOSTPTR(va & ~31u);
    bytes += va & 31u;
    for (o = 0; o < bytes; o += 32u) {
#if defined(__arm__)
        if (write) __asm__ volatile(".arch_extension mp\n\tpldw [%0]" :: "r"(p + o));
        else
#endif
        __builtin_prefetch(p + o, write);
    }
}

/* cvtss2si with the default MXCSR rounding (nearest, ties to even). The
 * callers here only convert values clamped to 0..255. */
static inline int32_t cvt_rn(float v)
{
#if defined(__arm__) && defined(__ARM_PCS_VFP)
    float r;
    int32_t i;
    __asm__("vcvtr.s32.f32 %0, %1" : "=t"(r) : "t"(v));
    __builtin_memcpy(&i, &r, 4);
    return i;
#else
    return (int32_t)nearbyintf(v);
#endif
}

/* ---- port check (desktop) ------------------------------------------- */

typedef struct {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi, seh_ebp;
    float xmm0[4];
} PcRegs;

static void pc_get(PcRegs *r)
{
    r->eax = g_eax; r->ecx = g_ecx; r->edx = g_edx; r->ebx = g_ebx;
    r->esp = g_esp; r->ebp = g_ebp; r->esi = g_esi; r->edi = g_edi;
    r->seh_ebp = g_seh_ebp;
    memcpy(r->xmm0, &g_xmm0, 16);
}
static void pc_set(const PcRegs *r)
{
    g_eax = r->eax; g_ecx = r->ecx; g_edx = r->edx; g_ebx = r->ebx;
    g_esp = r->esp; g_ebp = r->ebp; g_esi = r->esi; g_edi = r->edi;
    g_seh_ebp = r->seh_ebp;
    memcpy(&g_xmm0, r->xmm0, 16);
}

static int s_pc_depth;                  /* a check inside a check runs native only */
static int pc_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("DAH2_PORTCHECK"); on = e && (!strcmp(e, "1") || strstr(e, "d3d")); }
    return on && !s_pc_depth;
}

/* The natives below run unless DAH2_NATIVE_D3D=0 (env.txt), which runs the
 * translated bodies instead. (Port check, desktop, 8 minutes of play: 21
 * million calls compared, no difference.) */
/* b35: SetVertexShaderConstant1's fast path inlined at its call sites stays
 * off until the first native call has read the environment, and for good
 * when the port check or DAH2_NATIVE_D3D=0 is on, so those still see every
 * call. (With the port check on, d3d_on is reached only for calls it
 * skips.) */
#if defined(DAH2_RELEASE)
int g_d3di_off = 0;     /* never written: link-time optimisation folds it */
#else
int g_d3di_off = 1;
#endif
static int d3d_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("DAH2_NATIVE_D3D"), *p = getenv("DAH2_PORTCHECK");
        on = !(e && e[0] == '0');
        g_d3di_off = !on || (p && (!strcmp(p, "1") || strstr(p, "d3d")));
    }
    return on;
}
#if defined(DAH2_RELEASE)        /* build 47: always native, no port check */
#define d3d_on() 1
#define pc_enabled() 0
#endif
#define D3D_NATIVE_OR(xbox) do { if (!d3d_on()) { xbox(); return; } } while (0)

#define PC_GLOBALS_VA  0x0025D000u      /* D3D's globals and the device */
#define PC_GLOBALS_LEN 0x00005000u
#define PC_ARGS_LEN    0x40u
/* ...except the miniport object (its fence event is miniport+0x1A4 =
 * 0x0026037C): the vblank ISR and DPC on the timer thread and the GPU
 * thread's semaphore writes update it while a check runs, so it is neither
 * compared nor put back (putting back a fence the GPU had already passed
 * would make the title wait for it forever). */
#define PC_SKIP_VA     0x002601D8u
#define PC_SKIP_END    0x00260500u
/* ...and the displayed surface D3D's other thread (sub_00256900) sets */
#define PC_SKIP2_VA    0x00260D60u

typedef struct { const char *name; uint32_t checked, differ, skipped; } PcStat;

/* Run the translated body, then the native one from the same state, and
 * compare. pb_bytes: how much of the pushbuffer past PUT to compare. */
static void portcheck(PcStat *st, void (*native)(void), void (*xlat)(void), uint32_t pb_bytes)
{
    static uint8_t g0[PC_GLOBALS_LEN], gx[PC_GLOBALS_LEN];
    static uint8_t p0[0x10000], px[0x10000];
    uint8_t a0[PC_ARGS_LEN], ax[PC_ARGS_LEN];
    PcRegs r0, rx, rn;
    uint32_t esp0 = g_esp;
    uint32_t dev = MEM32(D3D_DEVICE_PTR), put = MEM32(dev);
    int bad = 0;
    pb_bytes = (pb_bytes + 3u) & ~3u;          /* whole dwords: they are compared a dword at a time */
    if (pb_bytes > sizeof p0) pb_bytes = sizeof p0;
    s_pc_depth++;
    pc_get(&r0);
    memcpy(g0, XBOX_HOSTPTR(PC_GLOBALS_VA), PC_GLOBALS_LEN);
    memcpy(p0, XBOX_HOSTPTR(put), pb_bytes);
    memcpy(a0, XBOX_HOSTPTR(esp0), PC_ARGS_LEN);

    xlat();
    pc_get(&rx);
    memcpy(gx, XBOX_HOSTPTR(PC_GLOBALS_VA), PC_GLOBALS_LEN);
    memcpy(px, XBOX_HOSTPTR(put), pb_bytes);
    memcpy(ax, XBOX_HOSTPTR(esp0), PC_ARGS_LEN);

    memcpy(XBOX_HOSTPTR(PC_GLOBALS_VA), g0, PC_SKIP_VA - PC_GLOBALS_VA);
    memcpy(XBOX_HOSTPTR(PC_SKIP_END), g0 + (PC_SKIP_END - PC_GLOBALS_VA), PC_SKIP2_VA - PC_SKIP_END);
    memcpy(XBOX_HOSTPTR(PC_SKIP2_VA + 4), g0 + (PC_SKIP2_VA + 4 - PC_GLOBALS_VA), PC_GLOBALS_VA + PC_GLOBALS_LEN - PC_SKIP2_VA - 4);
    memcpy(XBOX_HOSTPTR(put), p0, pb_bytes);
    memcpy(XBOX_HOSTPTR(esp0), a0, PC_ARGS_LEN);
    pc_set(&r0);

    native();
    pc_get(&rn);
    s_pc_depth--;
    st->checked++;
#define PC_REG(f) if (rx.f != rn.f) { if (st->differ < 20) fprintf(stderr, "[PORTCHECK] %s: %s translated %08X native %08X\n", st->name, #f, rx.f, rn.f); bad = 1; }
    PC_REG(eax) PC_REG(ecx) PC_REG(edx) PC_REG(ebx) PC_REG(esp) PC_REG(ebp) PC_REG(esi) PC_REG(edi) PC_REG(seh_ebp)
#undef PC_REG
    if (memcmp(rx.xmm0, rn.xmm0, 16)) {
        if (st->differ < 20) fprintf(stderr, "[PORTCHECK] %s: xmm0 differs\n", st->name);
        bad = 1;
    }
    {
        const uint8_t *gn = XBOX_HOSTPTR(PC_GLOBALS_VA), *pn = XBOX_HOSTPTR(put), *an = XBOX_HOSTPTR(esp0);
        uint32_t i;
        for (i = 0; i < PC_GLOBALS_LEN; i += 4)
            if ((PC_GLOBALS_VA + i >= PC_SKIP_VA && PC_GLOBALS_VA + i < PC_SKIP_END) || PC_GLOBALS_VA + i == PC_SKIP2_VA) continue;
            else if (memcmp(gx + i, gn + i, 4)) {
                if (st->differ < 20) fprintf(stderr, "[PORTCHECK] %s: global %08X translated %08X native %08X\n",
                                             st->name, PC_GLOBALS_VA + i, *(uint32_t *)(gx + i), *(const uint32_t *)(gn + i));
                bad = 1; break;
            }
        for (i = 0; i < pb_bytes; i += 4)
            if (memcmp(px + i, pn + i, 4)) {
                if (st->differ < 20) {
                    uint32_t k, lo = i >= 32 ? i - 32 : 0, hi = i + 32 < pb_bytes ? i + 32 : pb_bytes;
                    fprintf(stderr, "[PORTCHECK] %s: pushbuffer +%X translated %08X native %08X (put %08X, args %08X %08X %08X, put after %08X / %08X)\n",
                            st->name, i, *(uint32_t *)(px + i), *(const uint32_t *)(pn + i), put,
                            *(uint32_t *)(a0 + 4), *(uint32_t *)(a0 + 8), *(uint32_t *)(a0 + 12),
                            *(uint32_t *)(gx + (dev - PC_GLOBALS_VA)), MEM32(dev));
                    for (k = lo; k < hi; k += 4)
                        fprintf(stderr, "[PORTCHECK]     +%03X  %08X  %08X  %08X%s\n", k, *(uint32_t *)(p0 + k),
                                *(uint32_t *)(px + k), *(const uint32_t *)(pn + k), k == i ? "  <" : "");
                }
                bad = 1; break;
            }
        for (i = 0; i < PC_ARGS_LEN; i += 4)
            if (memcmp(ax + i, an + i, 4)) {
                if (st->differ < 20) fprintf(stderr, "[PORTCHECK] %s: stack esp+%X translated %08X native %08X\n",
                                             st->name, i, *(uint32_t *)(ax + i), *(const uint32_t *)(an + i));
                bad = 1; break;
            }
    }
    if (bad) st->differ++;
    if ((st->checked & (st->checked - 1u)) == 0 || (st->checked & 0xFFFFu) == 0 || (bad && st->differ <= 3))
        fprintf(stderr, "[PORTCHECK] %s: %u calls compared, %u differ, %u skipped (could reach the GPU)\n",
                st->name, st->checked, st->differ, st->skipped);
}

/* ---- D3DDevice_SetPixelShaderConstant(Register, pConstantData, Count) --
 * stdcall @ 0x00252BA0. Each constant is clamped to 0..1, scaled to 0..255
 * and packed as a D3DCOLOR into the device's copy; every combiner constant
 * slot of the current pixel shader that maps to this register gets a
 * method and D3D's shadow of it (8 + 8 stage constants, 2 final-combiner
 * ones); register 0 also sends its raw x, y, z as method 0x181C. */
static void spsc_native(void)
{
    NPROF(0x00252BA0u);
    uint32_t esp0 = g_esp;
    uint32_t reg = MEM32(esp0 + 4), p = MEM32(esp0 + 8), n = MEM32(esp0 + 12);
    uint32_t dev = MEM32(D3D_DEVICE_PTR);
    uint32_t psdef = MEM32(MEM32(dev + 0x784) + 8);
    uint32_t ebp = esp0 - 4;
    const float *lo = (const float *)XBOX_HOSTPTR(0x002F1D20u);
    const float *hi = (const float *)XBOX_HOSTPTR(0x00324030u);
    const float *sc = (const float *)XBOX_HOSTPTR(0x002F1D30u);
    uint32_t *shadow = hp32(0x0025E338u);       /* stage constants 0..15 */
    uint32_t *shadow_fc = hp32(0x0025E3BCu);    /* final combiner 0..1 */
    uint32_t ebx0 = g_ebx, esi0 = g_esi, edi0 = g_edi;
    uint32_t put = 0;

    MEM32(ebp) = g_ebp;                         /* push ebp; mov ebp, esp */
    g_ebp = g_seh_ebp = ebp;
    if (n == 0) {
        g_eax = 0; g_ecx = psdef; g_edx = dev;
        g_esp = esp0 + 16;
        return;
    }
    do {
        float v[4];
        uint32_t a, map, m, k, *pb;
        int i;
        memcpy(v, XBOX_HOSTPTR(p), 16);
        for (i = 0; i < 4; i++) {
            float x = v[i];
            x = x < lo[i] ? x : lo[i];          /* minps: the second operand unless less */
            x = x > hi[i] ? x : hi[i];          /* maxps */
            v[i] = x * sc[i];
        }
        a = ((uint32_t)cvt_rn(v[0]) << 16) | ((uint32_t)cvt_rn(v[1]) << 8)
          | (uint32_t)cvt_rn(v[2]) | ((uint32_t)cvt_rn(v[3]) << 24);
        MEM32(esp0 + 4) = a;                    /* the Register slot, used as scratch */
        MEM32(dev + reg * 4u + 0x8E4u) = a;
        put = MEM32(dev);
        if (put >= MEM32(dev + 4)) {
            g_esp = ebp - 20;                   /* ebp, 8 bytes of locals, ebx esi edi */
            g_eax = put; g_ecx = psdef; g_edx = dev;
            g_ebx = ebx0; g_esi = a; g_edi = reg;
            g_ebp = g_seh_ebp = ebp;
            gcall(0x00252C3Fu, sub_00255450);
            put = g_eax;
        }
        pb = hp32(put);
        map = MEM32(0x002F1D40u + reg * 4u);
        m = map ^ MEM32(psdef + 0xE4u);
        for (k = 0; k < 8; k++)
            if (!((m >> (4 * k)) & 0xFu)) {
                shadow[k] = a;
                pb[0] = 0x40A60u + 4 * k; pb[1] = a; pb += 2;
            }
        m = map ^ MEM32(psdef + 0xE8u);
        for (k = 0; k < 8; k++)
            if (!((m >> (4 * k)) & 0xFu)) {
                shadow[8 + k] = a;
                pb[0] = 0x40A80u + 4 * k; pb[1] = a; pb += 2;
            }
        m = map ^ MEM32(psdef + 0xECu);
        for (k = 0; k < 2; k++)
            if (!((m >> (4 * k)) & 0xFu)) {
                shadow_fc[k] = a;
                pb[0] = 0x41E20u + 4 * k; pb[1] = a; pb += 2;
            }
        if (reg == 0) {
            const uint32_t *s = hp32(p);
            pb[0] = 0x000C181Cu; pb[1] = s[0]; pb[2] = s[1]; pb[3] = s[2]; pb += 4;
        }
        put += (uint32_t)((uint8_t *)pb - (uint8_t *)hp32(put));
        MEM32(dev) = put;
        p += 16; reg++; n--;
        MEM32(esp0 + 8) = p;
        MEM32(esp0 + 12) = n;
    } while (n);
    /* (xmm0 is not written back: the translated code keeps it in a local,
     * and no caller reads it after this call) */
    g_eax = 0; g_ecx = p; g_edx = dev;
    g_ebx = ebx0; g_esi = esi0; g_edi = edi0;
    g_esp = esp0 + 16;
}

void sub_00252BA0(void)
{
    dq_guard_at(5);                          /* parallel drawing (dah2_drawq.inc) */
    if (pc_enabled()) {
        static PcStat st = { "SetPixelShaderConstant" };
        uint32_t dev = MEM32(D3D_DEVICE_PTR), n = MEM32(g_esp + 12);
        if (MEM32(dev) + n * 160u + 64u < MEM32(dev + 4)) {
            portcheck(&st, spsc_native, sub_00252BA0_xbox, n * 160u + 64u);
            return;
        }
        st.skipped++;
    }
    D3D_NATIVE_OR(sub_00252BA0_xbox);
    spsc_native();
}

/* DAH2_KICK=0: the GPU gets the frame only at D3D's own kick-offs (README) */
extern void sub_00254FC0(void);
static int kick_due(uint32_t pb)
{
    static int on = -1;
    static uint32_t bytes, last;
    if (on < 0) {
        const char *e = getenv("DAH2_KICK"), *k = getenv("DAH2_KICK_KB");
        on = !(e && e[0] == '0');
        bytes = (k ? (uint32_t)atoi(k) : 64u) * 1024u;
        if (bytes < 4096u) bytes = 4096u;
        fprintf(stderr, "[D3D] mid-frame kick-off %s (every %u KB of pushbuffer)\n", on ? "on" : "off", bytes / 1024u);
    }
    if (!on) return 0;
    if (pb < last || pb - last > 0x01000000u) { last = pb; return 0; }   /* the ring wrapped */
    if (pb - last < bytes) return 0;
    last = pb;
    return 1;
}

/* DAH2_IDXREF=0: indices copied into the pushbuffer as D3D does (README) */
extern int nv2a_pb_idxref_ok(void);
static int idxref_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("DAH2_IDXREF");
        on = !(e && e[0] == '0') && nv2a_pb_idxref_ok();
        fprintf(stderr, "[D3D] index runs %s\n", on ? "by reference (DAH2_IDXREF)" : "copied into the pushbuffer");
    }
    return on;
}
/* the executor reads the run from guest memory later: only where it can */
static inline int idx_by_ref_ok(uint32_t va, uint32_t count)
{
    const uint32_t n = count * 2u;
    return (va < 0x04000000u && va + n <= 0x04000000u)
        || (va - 0x80000000u < 0x04000000u && va + n - 0x80000000u <= 0x04000000u);
}

/* ---- D3DDevice_DrawIndexedVertices(PrimitiveType, VertexCount, pIndexData)
 * stdcall @ 0x00253580. Flushes vertex state (SetStateVB), then BEGIN, the
 * 16-bit indices two to a dword in runs of at most 511 dwords per method
 * header (the first run sized so the next header lands on 32 bytes), an odd
 * last index on its own, END. */
static void div_native(void)
{
    NPROF(0x00253580u);
    uint32_t esp0 = g_esp;
    uint32_t prim = MEM32(esp0 + 4), count = MEM32(esp0 + 8), pidx = MEM32(esp0 + 12);
    uint32_t dev = MEM32(D3D_DEVICE_PTR);
    uint32_t ebp = esp0 - 4;
    uint32_t ebx0 = g_ebx, esi0 = g_esi, edi0 = g_edi;
    uint32_t pb, f8, eax, edx, align, slot8, slotc, slot10;

    MEM32(ebp) = g_ebp;
    g_ebp = g_seh_ebp = ebp;
    gprefetch(pidx, count * 2u, 0);         /* the indices, while the state goes out */

    /* SetStateVB(dev->[0x1C]) -- thiscall, ecx = device */
    g_esp = ebp - 20;
    eax = MEM32(dev + 0x1Cu);
    gpush(eax);
    g_eax = eax; g_ecx = dev; g_esi = dev; g_ebx = ebx0; g_edi = edi0;
    gcall(0x0025359Du, sub_00259620);

    f8 = MEM32(dev + 8) | 0x800u;
    MEM32(dev + 8) = f8;
    g_esp = ebp - 20;
    gpush(0x209u);
    g_ebx = f8; g_esi = dev;
    g_ebp = g_seh_ebp = ebp;
    gcall(0x002535B3u, sub_00255460);
    pb = g_eax;
    gprefetch(pb, count * 2u + 32u, 1);     /* where they go */

    MEM32(pb) = 0x000417FCu;
    MEM32(pb + 4) = prim;
    pb += 8;
    if (count >= 12u && idxref_on() && idx_by_ref_ok(pidx, count)) {
        /* DAH2_IDXREF (default on): the indices by reference -- a private
         * command (subchannel 7, method 0x1FF8, two words: the guest address
         * and the count) that the executor reads them from, instead of
         * copying the run into the pushbuffer two to a word (~240 KB a frame,
         * ~6% of the game thread in 48r). Same END and tail as below. */
        MEM32(pb) = 0x0008FFF8u;
        MEM32(pb + 4) = pidx;
        MEM32(pb + 8) = count;
        pb += 12;
        slot8 = pb; slotc = count >> 1; slot10 = pidx + (count & ~1u) * 2u;
        edx = count & 1u;
        goto idx_end;
    }
    align = ((0u - pb) >> 2) & 7u;
    slot8 = pb;
    slotc = count;
    slot10 = pidx;
    edx = count;
    if (edx >= 2 * align + 0x3Eu) {
        uint32_t chunk;
        if (align) {
            uint32_t k = align - 1;             /* dwords of indices before the 32-byte boundary */
            MEM32(pb) = (k << 18) + 0x40001800u;
            gcopy32(pb + 4, pidx, k);
            pidx += k * 4;
            pb += k * 4 + 4;
            edx -= 2 * k;
            slot8 = pb; slot10 = pidx; slotc = edx;
        }
        {   /* the first full run: what is left over a multiple of 0x3FE */
            uint32_t q = edx % 0x3FEu;
            chunk = q < 0x3Eu ? 0x1FFu : ((((q >> 1) + 1) & ~0xFu) - 1);
        }
        for (;;) {
            MEM32(pb) = (chunk << 18) + 0x40001800u;
            gcopy32(pb + 4, pidx, chunk);
            pidx += chunk * 4;
            edx -= 2 * chunk;
            pb += chunk * 4 + 4;
            slot10 = pidx; slotc = edx;
            MEM32(dev) = pb;
            g_esp = ebp - 20;
            gpush(0x204u);
            g_ebp = g_seh_ebp = ebp;
            gcall(0x0025373Eu, sub_00255460);
            pb = g_eax;
            slot8 = pb;
            chunk = 0x1FFu;
            if (edx < 0x3FEu) break;
        }
    }
    {   /* the rest in one run, an odd index on its own */
        uint32_t k = edx >> 1;
        MEM32(pb) = (k << 18) + 0x40001800u;
        slotc = k;
        gcopy32(pb + 4, pidx, k);
        pidx += k * 4;
        pb += k * 4 + 4;
        if (edx & 1u) {
            MEM32(pb) = 0x00041808u;
            MEM32(pb + 4) = MEM16(pidx);
            pb += 8;
        }
    }
idx_end:
    MEM32(pb) = 0x000417FCu;
    MEM32(pb + 4) = 0;
    pb += 8;
    /* build 42: the next draw's state goes here (~1 KB a draw): ask for the
     * first lines now, with intent to write, so the translated D3D calls that fill
     * them do not each wait for a line */
    gprefetch(pb, 512u, 1);
    eax = MEM32(dev + 8);
    edx = eax & 0xFFFFE7FFu;
    MEM32(dev) = pb;
    MEM32(dev + 8) = edx;
    MEM32(esp0 + 4) = slot8;
    MEM32(esp0 + 8) = slotc;
    MEM32(esp0 + 12) = slot10;
    g_eax = eax; g_ecx = dev; g_edx = edx;
    g_ebx = ebx0; g_esi = esi0; g_edi = edi0;
    if (eax & 0x1000u) {
        g_esp = ebp - 8;
        gpush(1);
        g_ebp = g_seh_ebp = ebp;
        gcall(0x002537D1u, sub_002550E0);
    } else if (kick_due(pb)) {
        /* DAH2_KICK (b57, rebuilt): hand the GPU thread the frame's commands
         * so far, through D3D's own KickOff (0x00254FC0: write-combine flush,
         * DMA_PUT), every DAH2_KICK_KB of pushbuffer -- it then draws while
         * the game is still issuing the rest, instead of starting at the
         * frame's end */
        g_esp = ebp - 4;
        g_ecx = dev;
        g_ebp = g_seh_ebp = ebp;
        gcall(0x002537D1u, sub_00254FC0);
        g_eax = eax; g_ecx = dev; g_edx = edx;
        g_ebx = ebx0; g_esi = esi0; g_edi = edi0;
    }
    g_esp = esp0 + 16;
}

void sub_00253580(void)
{
    dq_guard_at(5);                          /* parallel drawing (dah2_drawq.inc) */
    if (pc_enabled()) {
        static PcStat st = { "DrawIndexedVertices" };
        uint32_t dev = MEM32(D3D_DEVICE_PTR), n = MEM32(g_esp + 8);
        uint32_t bytes = n * 2u + 0x200u;
        /* only calls that cannot need ring space or a kick-off, and whose
         * state flush has nothing dirty to emit */
        if (!(MEM32(dev + 8) & 0x1000u) && MEM32(dev) + bytes + 0x1000u < MEM32(dev + 4)
                && !(MEM32(0x0025E108u) & 0x3FFFFF8Fu)) {
            portcheck(&st, div_native, sub_00253580_xbox, bytes);
            return;
        }
        st.skipped++;
    }
    D3D_NATIVE_OR(sub_00253580_xbox);
    div_native();
}

/* ---- CDevice::SetStateVB(this = device, BaseVertexIndex) ---------------
 * thiscall, 1 stack argument, @ 0x00259620. Flushes dirty state (through
 * the translated LazySetState when anything but the vertex flags is dirty),
 * then, unless the vertex state is unchanged, the 16 vertex attribute
 * formats (when the vertex shader changed: bit 0x10) and the offsets of the
 * enabled ones in their vertex buffers, shifted by BaseVertexIndex strides.
 * The shader's attribute table is read through D3D's slot remap (two
 * orders, by a bit in the shader). */
extern void sub_00259620_xbox(void);
extern void sub_002595A0(void);
static void ssvb_native(void)
{
    NPROF(0x00259620u);
    uint32_t esp0 = g_esp;
    uint32_t dev = g_ecx, arg = MEM32(esp0 + 4);
    uint32_t *dirty = hp32(0x0025E108u);
    uint32_t flags = *dirty;
    uint32_t ebx0 = g_ebx, esi0 = g_esi, edi0 = g_edi;
    uint32_t vs, put, put0, remap, i, edx = g_edx;
    const uint8_t *rm;
    uint32_t *pb;

    *dirty = flags & 0xFFFFFFAFu;
    g_eax = flags & 0xFFFFFFAFu;
    if (flags & 0x3FFFFF8Fu) {
        g_esp = esp0 - 0x14;                    /* 12 bytes of locals, ebx, esi */
        g_ebx = flags; g_esi = dev;
        gcall(0x00259648u, sub_002595A0);
        edx = g_edx;
    }
    if ((flags & 0x40000000u) || (!(flags & 0x40u) && MEM32(dev + 0x20u) == arg)) {
        g_ebx = ebx0; g_esi = esi0; g_edi = edi0;
        g_esp = esp0 + 8;
        return;                                 /* eax, ecx, edx as they are */
    }
    vs = MEM32(dev + 0x794u);
    MEM32(dev + 0x20u) = arg;
    remap = (MEM32(vs + 4) & 0x10u) + 0x002F1CF8u;
    rm = (const uint8_t *)XBOX_HOSTPTR(remap);
    put = MEM32(dev);
    if (put >= MEM32(dev + 4)) {
        g_esp = esp0 - 0x1C;                    /* + edi, ebp */
        g_ebx = flags; g_esi = dev; g_edi = arg;
        gcall(0x0025968Fu, sub_00255450);
        put = g_eax;
    }
    put0 = put;
    pb = hp32(put);
    {
        const uint8_t *v = XBOX_HOSTPTR(vs);
        const uint8_t *streams = XBOX_HOSTPTR(0x00260A50u);   /* 12 bytes a stream: stride, offset, buffer */
        uint32_t meth = 0x00041720u;
        if (flags & 0x10u) {                    /* the attribute formats */
            *pb++ = 0x00401760u;
            for (i = 0; i < 16; i++) {
                const uint8_t *at = v + (uint32_t)rm[i] * 16u;
                uint32_t fmt = *(const uint32_t *)(at + 0x1C);
                uint32_t st = *(const uint32_t *)(at + 0x14);
                uint32_t stride = *(const uint32_t *)(streams + st * 12u);
                *pb++ = (stride << 8) + fmt;
            }
        }
        for (i = 0; i < 16; i++, meth += 4) {   /* the offsets */
            const uint8_t *at = v + (uint32_t)rm[i] * 16u;
            uint32_t st, vb;
            const uint8_t *sp;
            /* (edx as the x86 code leaves it: the attribute without a base
             * vertex, the device's vertex shader with one, then the stream) */
            edx = arg ? vs : vs + (uint32_t)rm[i] * 16u;
            if (*(const uint32_t *)(at + 0x1C) == 2u) continue;
            st = *(const uint32_t *)(at + 0x14);
            sp = streams + st * 12u;
            vb = *(const uint32_t *)(sp + 8);
            if (arg) edx = 0x00260A50u + st * 12u;
            if (!vb) continue;
            if (arg)
                *pb++ = meth, *pb++ = (uint32_t)((int32_t)*(const uint32_t *)sp * (int32_t)arg)
                                      + MEM32(vb + 4) + *(const uint32_t *)(at + 0x18) + *(const uint32_t *)(sp + 4);
            else
                *pb++ = meth, *pb++ = MEM32(vb + 4) + *(const uint32_t *)(at + 0x18) + *(const uint32_t *)(sp + 4);
        }
    }
    put = put0 + (uint32_t)((uint8_t *)pb - (uint8_t *)hp32(put0));
    MEM32(dev) = put;
    g_eax = dev; g_ecx = put; g_edx = edx;
    g_ebx = ebx0; g_esi = esi0; g_edi = edi0;
    g_esp = esp0 + 8;
}

void sub_00259620(void)
{
    if (pc_enabled()) {
        static PcStat st = { "SetStateVB" };
        uint32_t dev = g_ecx;
        if (!(MEM32(0x0025E108u) & 0x3FFFFF8Fu) && MEM32(dev) + 0x200u < MEM32(dev + 4)) {
            portcheck(&st, ssvb_native, sub_00259620_xbox, 0x200u);
            return;
        }
        st.skipped++;
    }
    D3D_NATIVE_OR(sub_00259620_xbox);
    ssvb_native();
}

/* ---- vertex shader constants ---------------------------------------------
 * The D3D device's pushbuffer pointer and limit are its first two fields,
 * and the device is a global (0x0025E5B0), so these use them directly.
 * Each sends SET_TRANSFORM_CONSTANT_LOAD (0x1EA4) = register, then the
 * values as SET_TRANSFORM_CONSTANT (0x0B80, up to 16 dwords a method), and
 * keeps D3D's copy of the constants at 0x0025D4F0 + 16 * register. */
#define D3D_PUT   0x0025E5B0u
#define D3D_LIMIT 0x0025E5B4u
#define D3D_VSC   0x0025D4F0u
extern void sub_0024FAB0_xbox(void), sub_0024FB10_xbox(void), sub_0024FBC0_xbox(void), sub_0024FCA0_xbox(void);
void sub_0024FBC0(void);

/* SetVertexShaderConstant1(ecx = register, edx = one constant) @ 0x0024FAB0 */
static void vsc1_native(void)
{
    NPROF(0x0024FAB0u);
    uint32_t esp0 = g_esp, reg = g_ecx, src = g_edx, put;
    uint32_t *pb, *sh;
    const uint32_t *in;
    for (;;) {
        put = MEM32(D3D_PUT) + 0x1Cu;
        if (put < MEM32(D3D_LIMIT)) break;
        g_esp = esp0 - 12;                      /* ebx, then edx and ecx around the call */
        g_eax = put;
        gcall(0x0024FB0Bu, sub_00255450);
        g_ecx = reg; g_edx = src;
    }
    MEM32(D3D_PUT) = put;
    pb = hp32(put - 0x1Cu);
    sh = hp32(D3D_VSC + reg * 16u);
    in = hp32(src);
    pb[0] = 0x00041EA4u; pb[1] = reg; pb[2] = 0x00100B80u;
    pb[3] = sh[0] = in[0]; pb[4] = sh[1] = in[1]; pb[5] = sh[2] = in[2]; pb[6] = sh[3] = in[3];
    g_eax = put;
    g_ecx = reg * 16u + D3D_VSC;
    g_esp = esp0 + 4;
}

/* SetVertexShaderConstant4(ecx = register, edx = four constants) @ 0x0024FB10 */
static void vsc4_native(void)
{
    NPROF(0x0024FB10u);
    uint32_t esp0 = g_esp, reg = g_ecx, src = g_edx, put;
    uint32_t *pb;
    for (;;) {
        put = MEM32(D3D_PUT) + 0x4Cu;
        if (put < MEM32(D3D_LIMIT)) break;
        g_esp = esp0 - 8;
        g_eax = put;
        gcall(0x0024FBABu, sub_00255450);
        g_ecx = reg; g_edx = src;
    }
    MEM32(D3D_PUT) = put;
    pb = hp32(put - 0x4Cu);
    pb[0] = 0x00041EA4u; pb[1] = reg; pb[2] = 0x00400B80u;
    memcpy(&pb[3], XBOX_HOSTPTR(src), 64);
    memcpy(XBOX_HOSTPTR(D3D_VSC + reg * 16u), &pb[3], 64);
    g_eax = put;
    g_ecx = reg * 16u + D3D_VSC;
    g_esp = esp0 + 4;
}

/* SetVertexShaderConstantNotInlineFast(ecx = register, edx = data,
 * [esp+4] = dword count) @ 0x0024FBC0: the load, then runs of 16 dwords,
 * then the rest; no copy kept. */
static void vscf_native(void)
{
    NPROF(0x0024FBC0u);
    uint32_t esp0 = g_esp, reg = g_ecx, src = g_edx, n = MEM32(esp0 + 4);
    uint32_t edi = MEM32(D3D_PUT), ecx = reg, eax;
    uint32_t esi0 = g_esi, edi0 = g_edi;
    /* edx is never written by the x86 code (it reads the data through esi),
     * so it leaves with its entry value, or what MakeSpace left in it; ecx
     * keeps the register unless MakeSpace ran inside the loop (where the
     * x86 code does not save it) */
    if (edi >= MEM32(D3D_LIMIT)) {
        g_esp = esp0 - 16;                      /* esi, edi, then eax and ecx */
        g_esi = src; g_edi = edi;
        gcall(0x0024FC87u, sub_00255450);
        edi = g_eax;
    }
    MEM32(edi) = 0x00041EA4u;
    MEM32(edi + 4) = reg;
    edi += 8;
    while (n >= 0x10u) {
        MEM32(edi) = 0x00400B80u;
        gcopy32(edi + 4, src, 16);
        edi += 0x44u;
        n -= 0x10u;
        if (!n) {
            MEM32(D3D_PUT) = edi;
            g_eax = 0; g_ecx = ecx;
            g_esi = esi0; g_edi = edi0;
            g_esp = esp0 + 8;
            return;
        }
        src += 0x40u;
        if (n < 0x10u) break;
        if (edi >= MEM32(D3D_LIMIT)) {
            MEM32(D3D_PUT) = edi;
            g_esp = esp0 - 12;                  /* esi, edi, eax */
            g_esi = src; g_edi = edi;
            gcall(0x0024FC7Bu, sub_00255450);
            edi = g_eax;
            ecx = g_ecx;
        }
    }
    eax = (n << 18) | 0x0B80u;
    MEM32(edi) = eax;
    edi += 4;
    gcopy32(edi, src, n);
    edi += n * 4u;
    MEM32(D3D_PUT) = edi;
    g_eax = eax; g_ecx = 0;
    g_esi = esi0; g_edi = edi0;
    g_esp = esp0 + 8;
}

/* SetVertexShaderConstantNotInline(ecx = register, edx = data, [esp+4] =
 * count of constants) @ 0x0024FCA0: keeps D3D's copy unless the device
 * flag at 0x0025E5B8 bit 4 says not to, then sends 4 * count dwords
 * through the routine above. */
static void vscn_native(void)
{
    NPROF(0x0024FCA0u);
    uint32_t esp0 = g_esp, reg = g_ecx, src = g_edx, cnt = MEM32(esp0 + 4);
    uint32_t ebx0 = g_ebx;
    if (!(MEM8(0x0025E5B8u) & 0x10u))
        gcopy32(reg * 16u + D3D_VSC, src, cnt);   /* (the x86 copies count dwords here, as written) */
    g_esp = esp0 - 4;                           /* ebx */
    gpush(cnt);
    g_ecx = reg; g_edx = src; g_eax = reg; g_ebx = cnt;
    gcall(0x0024FCCDu, sub_0024FBC0);
    g_ebx = ebx0;
    g_esp = esp0 + 8;
}

/* build 90: on the draw thread with the later join, a skin buffer's source
 * is read from its copy made at the handoff (dah2_drawq.inc); edx is put
 * back if the setter left it as it came */
uint32_t dah2_dq_pal_src(uint32_t src, uint32_t bytes);
#define VSC_SRC_IN(bytes) const uint32_t vsc_e0 = g_edx, vsc_t = dah2_dq_pal_src(vsc_e0, (bytes)); g_edx = vsc_t
#define VSC_SRC_OUT() do { if (vsc_t != vsc_e0 && g_edx == vsc_t) g_edx = vsc_e0; } while (0)
static void sub_0024FAB0_in(void);
static void sub_0024FB10_in(void);
static void sub_0024FBC0_in(void);
static void sub_0024FCA0_in(void);
void sub_0024FAB0(void) { VSC_SRC_IN(16u); sub_0024FAB0_in(); VSC_SRC_OUT(); }
void sub_0024FB10(void) { VSC_SRC_IN(64u); sub_0024FB10_in(); VSC_SRC_OUT(); }
void sub_0024FBC0(void) { VSC_SRC_IN(MEM32(g_esp + 4) * 4u); sub_0024FBC0_in(); VSC_SRC_OUT(); }
void sub_0024FCA0(void) { VSC_SRC_IN(MEM32(g_esp + 4) * 4u); sub_0024FCA0_in(); VSC_SRC_OUT(); }   /* (dwords: the x86 copies and sends that many) */
static void sub_0024FAB0_in(void)
{
    dq_guard_at(5);                          /* parallel drawing (dah2_drawq.inc) */
    if (pc_enabled()) {
        static PcStat st = { "SetVertexShaderConstant1" };
        if (MEM32(D3D_PUT) + 0x40u < MEM32(D3D_LIMIT)) { portcheck(&st, vsc1_native, sub_0024FAB0_xbox, 0x40u); return; }
        st.skipped++;
    }
    D3D_NATIVE_OR(sub_0024FAB0_xbox);
    vsc1_native();
}
static void sub_0024FB10_in(void)
{
    dq_guard_at(5);                          /* parallel drawing (dah2_drawq.inc) */
    if (pc_enabled()) {
        static PcStat st = { "SetVertexShaderConstant4" };
        if (MEM32(D3D_PUT) + 0x60u < MEM32(D3D_LIMIT)) { portcheck(&st, vsc4_native, sub_0024FB10_xbox, 0x60u); return; }
        st.skipped++;
    }
    D3D_NATIVE_OR(sub_0024FB10_xbox);
    vsc4_native();
}
static void sub_0024FBC0_in(void)
{
    if (pc_enabled()) {
        static PcStat st = { "SetVertexShaderConstantNotInlineFast" };
        uint32_t n = MEM32(g_esp + 4);
        if (n < 0x400u && MEM32(D3D_PUT) + n * 8u + 0x100u < MEM32(D3D_LIMIT)) {
            portcheck(&st, vscf_native, sub_0024FBC0_xbox, n * 8u + 0x100u); return;
        }
        st.skipped++;
    }
    D3D_NATIVE_OR(sub_0024FBC0_xbox);
    vscf_native();
}
static void sub_0024FCA0_in(void)
{
    dq_guard_at(5);                          /* parallel drawing (dah2_drawq.inc) */
    if (pc_enabled()) {
        static PcStat st = { "SetVertexShaderConstantNotInline" };
        uint32_t n = MEM32(g_esp + 4);
        if (n < 0x100u && MEM32(D3D_PUT) + n * 32u + 0x100u < MEM32(D3D_LIMIT)) {
            portcheck(&st, vscn_native, sub_0024FCA0_xbox, n * 32u + 0x100u); return;
        }
        st.skipped++;
    }
    D3D_NATIVE_OR(sub_0024FCA0_xbox);
    vscn_native();
}

/* ---- D3D_BlockOnTime(time, flags), stdcall @ 0x002551A0, timed --------
 * Returns at once when the GPU is already past `time`; otherwise it spins or
 * sleeps on the GPU's interrupt. The waiting calls are timed by their
 * caller and reported every 10 seconds. */
static uint64_t bot_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)(ts.tv_nsec / 1000);
}

static struct { uint32_t ret, n; uint64_t us; } s_bot[16];
static uint32_t s_bot_calls, s_bot_waits;
static uint32_t s_hf_bot_us;              /* build 102: the game thread's waits this frame (hitch report) */
static volatile uint32_t s_hf_dbot_us;    /* build 108: the draw thread's (Swap pacing above all) */
static uint64_t s_bot_t0;

static const char *bot_caller(uint32_t ret)
{
    if (ret >= 0x00252260u && ret < 0x00252340u) return "Swap (frame pacing)";
    if (ret >= 0x00255310u && ret < 0x00255450u) return "MakeRequestedSpace (ring space)";
    if (ret >= 0x002554B0u && ret < 0x002554D0u) return "KickOffAndWaitForIdle";
    if (ret >= 0x002554D0u && ret < 0x002555A0u) return "BlockOnResource (resource in use)";
    return "other";
}

int dah2_dq_on_draw(void);
void sub_002551A0(void)
{
    dq_guard_at(0);                          /* parallel drawing (dah2_drawq.inc) */
    uint32_t dev = MEM32(D3D_DEVICE_PTR);
    uint32_t t = MEM32(g_esp + 4), ret = MEM32(g_esp);
    uint32_t cpu = MEM32(dev + 0x2Cu), gpu = MEM32(MEM32(dev + 0x30u));
    uint64_t t0, t1;
    int i;
    s_bot_calls++;
    if (cpu - t >= cpu - gpu) {                 /* already passed: no wait */
        sub_002551A0_xbox();
        return;
    }
    s_bot_waits++;
#if !defined(__vita__)
    {   /* desktop DAH2_BORTRACE=1: each BlockOnResource wait's resource (BlockOnResource's argument, two
         * words above this call's) and the translated functions that led to it */
        static int on = -1, n;
        if (on < 0) on = getenv("DAH2_BORTRACE") != NULL;
        if (on && (ret == 0x00255583u || ret == 0x00255574u) && n < 400) {
            extern int backtrace(void **, int);
            extern char **backtrace_symbols(void *const *, int);
            uint32_t res = MEM32(g_esp + 16);
            void *bt[12];
            int nb = backtrace(bt, 12), j;
            char **sy = backtrace_symbols(bt, nb);
            uint64_t a = bot_now_us();
            if (res < 0x00010000u || res >= 0x04000000u) res = 0;
            sub_002551A0_xbox();
            n++;
            fprintf(stderr, "[BORT] %s waited %.2f ms: res %08X (common %08X data %08X lock %08X) cpu %08X gpu %08X | host:",
                    dah2_dq_on_draw() ? "draw" : "game", (bot_now_us() - a) / 1000.0, res, res ? MEM32(res) : 0,
                    res ? MEM32(res + 4) : 0, res ? MEM32(res + 8) : 0, cpu, gpu);
            for (j = 2; sy && j < nb; j++) {
                const char *o = strchr(sy[j], '('), *e = o ? strchr(o, '+') : NULL;
                if (o && e && e > o + 1) fprintf(stderr, " %.*s", (int)(e - o - 1), o + 1);
            }
            fprintf(stderr, "\n");
            free(sy);
            return;
        }
    }
#endif
    t0 = bot_now_us();
    sub_002551A0_xbox();
    t1 = bot_now_us();
    /* build 98: which thread waited (bit 31: the draw thread) */
    if (dah2_dq_on_draw()) { ret |= 0x80000000u; s_hf_dbot_us += (uint32_t)(t1 - t0); }
    else s_hf_bot_us += (uint32_t)(t1 - t0);
#if !defined(__vita__)
    if ((ret & 0x7FFFFFFFu) >= 0x002554D0u && (ret & 0x7FFFFFFFu) < 0x002555A0u) {
        /* desktop (DAH2_RA=1 writes return addresses): who locked a resource the GPU thread was
         * still to finish with, how far behind it was (fences) and for how long */
        static int shown;
        uint32_t via = MEM32(g_esp + 12), res = MEM32(g_esp + 16);
        /* (build 103: a RECOMP_VITA_SHAPE build pushes no return addresses, so these words can be anything:
         * read the "resource" only where guest RAM is) */
        if (res < 0x00010000u || res >= 0x04000000u) res = 0;
        uint32_t caller = via == 0x0025333Eu ? MEM32(g_esp + 28) : via == 0x00253362u ? MEM32(g_esp + 24) : 0;
        uint32_t flags = via == 0x0025333Eu ? MEM32(g_esp + 36) : via == 0x00253362u ? MEM32(g_esp + 32) : 0;
        if (shown++ < 200) {
            int k;
            fprintf(stderr, "[BOR] %s waited %.2f ms: ret %08X resource %08X (type %08X) locked by %08X via %08X flags %X, "
                    "%u fences behind | stack", (ret >> 31) ? "draw thread" : "game thread", (t1 - t0) / 1000.0,
                    ret & 0x7FFFFFFFu, res, res ? MEM32(res) : 0, caller, via, flags, t - gpu);
            for (k = 0; k < 16; k++) fprintf(stderr, " %08X", MEM32(g_esp + 4u * k));
            fprintf(stderr, "\n");
        }
    }
#endif
    for (i = 0; i < 16; i++)
        if (s_bot[i].ret == ret || !s_bot[i].ret) {
            s_bot[i].ret = ret; s_bot[i].n++; s_bot[i].us += t1 - t0;
            break;
        }
    if (!s_bot_t0) s_bot_t0 = t1;
    if (t1 - s_bot_t0 >= 10000000u) {
        double secs = (t1 - s_bot_t0) / 1e6, tot = 0;
        for (i = 0; i < 16 && s_bot[i].ret; i++) tot += s_bot[i].us;
        fprintf(stderr, "[PROF] game thread waiting for the GPU thread: %.1f ms/s in %u of %u BlockOnTime calls\n",
                tot / 1000.0 / secs, s_bot_waits, s_bot_calls);
        for (i = 0; i < 16 && s_bot[i].ret; i++)
            fprintf(stderr, "[PROF]   %-34s @%08X %s: %5u waits, %6.1f ms/s\n", bot_caller(s_bot[i].ret & 0x7FFFFFFFu),
                    s_bot[i].ret & 0x7FFFFFFFu, (s_bot[i].ret >> 31) ? "draw thread" : "game thread",
                    s_bot[i].n, s_bot[i].us / 1000.0 / secs);
        memset(s_bot, 0, sizeof s_bot);
        s_bot_calls = s_bot_waits = 0;
        s_bot_t0 = t1;
    }
}

/* ---- the renderer's dynamic buffers: more than two (build 99) ------------
 * The renderer (the object at the dynamic-geometry batcher, R) keeps its dynamic geometry in two sets
 * of buffers flipped every frame (R+0x668: which): two vertex buffers (0x12000 and 0x15000 bytes,
 * R+0x66C/0x688) and two index buffers (R+0x674/0x690). Each frame starts by locking that frame's
 * vertex buffers (0x00170B80, on the draw thread in mode 2), and the lock waits for the GPU to finish
 * with them (BlockOnResource) -- here the executor is a frame or so behind, so two sets were not
 * enough: 96-5 waited 127 ms/s there, ~9 ms a wait, every other frame, all on the draw thread (the
 * desktop's [BOR] lines: resource 0x00F80C60/0x00F80CA0 from 0x00170BDD, flags 0).
 * Here the renderer gets DAH2_DYNBUF (default 2) more sets, made with the others in its constructor
 * (0x00170AF0: the same create calls, same thread) and released with them (0x00170B40). When a
 * frame's set is still in use, the lock swaps it for a spare set the GPU is done with -- all four
 * buffers at once: the index buffers are written without a lock, and the executor reads them by
 * reference (IDXREF), so they follow their vertex buffers' fence. No spare free: the old wait.
 * DAH2_DYNBUF_AB=<s>: swapping on and off every s seconds ([DYNB] lines). */
extern void sub_00170AF0_xbox(void), sub_00170B40_xbox(void), sub_00170B80_xbox(void);
extern void sub_002532B0(void), sub_00253270(void), sub_00253020(void);
#define DYNB_MAX 4
static struct { uint32_t R, n, set[DYNB_MAX][4]; } s_dynb;
static uint32_t s_dynb_swaps, s_dynb_nofree, s_dynb_busy, s_dynb_locks;
static int s_dynb_on = -1, s_dynb_ab;
static uint64_t s_dynb_t0;
static const uint32_t k_dynb_off[4] = { 0x66Cu, 0x674u, 0x688u, 0x690u };
static int dynb_busy(uint32_t res)
{
    const uint32_t dev = MEM32(D3D_DEVICE_PTR);
    uint32_t t, cpu, gpu;
    if (!res || !dev) return 0;
    if (MEM32(res) & 0x780000u) return 1;       /* (BlockOnResource waits for everything on these) */
    t = MEM32(res + 8u);
    if (!t) return 0;
    cpu = MEM32(dev + 0x2Cu); gpu = MEM32(MEM32(dev + 0x30u));
    return !(cpu - t >= cpu - gpu);
}
static uint32_t dynb_create(void (*fn)(void), uint32_t size)
{
    gpush(size);
    g_ecx = 0;
    gcall(0x00170B05u, fn);                    /* (as from the constructor's own calls) */
    return g_eax;
}
void sub_00170AF0(void)
{
    const uint32_t R = g_ecx, ebx0 = g_ebx, esi0 = g_esi, edi0 = g_edi, ebp0 = g_ebp;
    uint32_t eax0, esp1, k, i;
    sub_00170AF0_xbox();
    eax0 = g_eax; esp1 = g_esp;
    if (s_dynb_on < 0) {
        const char *e = getenv("DAH2_DYNBUF"), *a = getenv("DAH2_DYNBUF_AB");
        s_dynb_on = e ? atoi(e) : 2;
        if (s_dynb_on > DYNB_MAX) s_dynb_on = DYNB_MAX;
        if (s_dynb_on < 0) s_dynb_on = 0;
        s_dynb_ab = a ? atoi(a) : 0;
    }
    if (s_dynb.R && s_dynb.R != R)
        fprintf(stderr, "[DYNB] a second renderer %08X (first %08X): no spare buffers for it\n", R, s_dynb.R);
    else if (s_dynb_on > 0) {
        s_dynb.R = R; s_dynb.n = 0;
        for (k = 0; k < (uint32_t)s_dynb_on; k++) {
            uint32_t r[4];
            r[0] = dynb_create(sub_002532B0, 0x12000u);
            r[1] = dynb_create(sub_00253270, 0x3000u);
            r[2] = dynb_create(sub_002532B0, 0x15000u);
            r[3] = dynb_create(sub_00253270, 0x3000u);
            if (!r[0] || !r[1] || !r[2] || !r[3]) {
                for (i = 0; i < 4; i++) if (r[i]) { gpush(r[i]); gcall(0x00170B59u, sub_00253020); }
                fprintf(stderr, "[DYNB] spare set %u not made (out of memory?)\n", k);
                break;
            }
            for (i = 0; i < 4; i++) s_dynb.set[k][i] = r[i];
            s_dynb.n++;
        }
        fprintf(stderr, "[DYNB] renderer %08X: %u spare sets of dynamic buffers (%u KB)\n", R, s_dynb.n,
                s_dynb.n * (0x12000u + 0x3000u + 0x15000u + 0x3000u) / 1024u);
    }
    g_eax = eax0; g_esp = esp1;
    g_ebx = ebx0; g_esi = esi0; g_edi = edi0; g_ebp = ebp0;
}
void sub_00170B40(void)
{
    const uint32_t R = g_ecx, ebx0 = g_ebx, esi0 = g_esi, edi0 = g_edi, ebp0 = g_ebp;
    uint32_t esp1, eax0, k, i;
    sub_00170B40_xbox();
    eax0 = g_eax; esp1 = g_esp;
    if (s_dynb.R == R) {
        for (k = 0; k < s_dynb.n; k++)
            for (i = 0; i < 4; i++)
                if (s_dynb.set[k][i]) { gpush(s_dynb.set[k][i]); gcall(0x00170B59u, sub_00253020); }
        fprintf(stderr, "[DYNB] renderer %08X gone: %u spare sets released\n", R, s_dynb.n);
        memset(&s_dynb, 0, sizeof s_dynb);
    }
    g_eax = eax0; g_esp = esp1;
    g_ebx = ebx0; g_esi = esi0; g_edi = edi0; g_ebp = ebp0;
}
void sub_00170B80(void)
{
    const uint32_t R = g_ecx;
    if (s_dynb.R == R && s_dynb.n) {
        const uint32_t idx = MEM8(R + 0x668u) & 1u;
        uint32_t cur[4], k, i;
        s_dynb_locks++;
        if (s_dynb_ab > 0) {
            const uint64_t now = bot_now_us();
            if (!s_dynb_t0) s_dynb_t0 = now;
            if (now - s_dynb_t0 >= (uint64_t)s_dynb_ab * 1000000u) {
                s_dynb_t0 = now;
                s_dynb_on = s_dynb_on > 0 ? 0 : (int)s_dynb.n;
                fprintf(stderr, "[DYNB] spare dynamic buffers %s from now\n", s_dynb_on ? "on" : "off");
            }
        }
        for (i = 0; i < 4; i++) cur[i] = MEM32(R + k_dynb_off[i] + idx * 4u);
        if (dynb_busy(cur[0]) || dynb_busy(cur[2])) {
            s_dynb_busy++;
            if (s_dynb_on > 0) {
                for (k = 0; k < s_dynb.n; k++)
                    if (!dynb_busy(s_dynb.set[k][0]) && !dynb_busy(s_dynb.set[k][2]))
                        break;
                if (k < s_dynb.n) {
                    for (i = 0; i < 4; i++) {
                        MEM32(R + k_dynb_off[i] + idx * 4u) = s_dynb.set[k][i];
                        s_dynb.set[k][i] = cur[i];
                    }
                    s_dynb_swaps++;
                } else
                    s_dynb_nofree++;
            }
        }
        if ((s_dynb_locks & 1023u) == 0)
            fprintf(stderr, "[DYNB] %u frames: the set was still in use in %u, swapped for a spare in %u, no spare free in %u (%s)\n",
                    s_dynb_locks, s_dynb_busy, s_dynb_swaps, s_dynb_nofree, s_dynb_on > 0 ? "on" : "off");
    }
    sub_00170B80_xbox();
}

/* ---- more double-buffered dynamic vertex buffers get spares (build 103) ---
 * 102's desktop BlockOnResource trace (DAH2_BORTRACE=1, [BORT]) after build 99's spare sets: three more
 * kinds of object lock one vertex buffer of a pair every frame with flags 0 and wait while the executor,
 * a frame or two behind, still reads the one from two frames back:
 *   - B1, on the draw thread (BeginFrame -> 0x00175AC0): buffers at B1+0x20/+0x24, the frame's one
 *     [B1+0x30] (0x00175AE0 flips it), the lock's pointer kept at B1+0x34 for the frame's writes;
 *   - B2, on the game thread (the scene draw -> 0x00179240, several of them): vertex buffers at
 *     B2+0xC/+0x10 and index buffers at B2+0x14/+0x18 written through their data pointer without a lock
 *     (read before the vertex lock), the frame's pair [renderer 0x2CA6A0 + 0xD4] & 1;
 *   - B3, on the game thread (the scene traversal -> 0x00171590): vertex buffers at B3+0x8D4/+0x8D8, the
 *     frame's one [B3+0x888], read again after the lock for the render queue entry;
 *   - B4, on the game thread (from the script VM's objects -> 0x00168EA0): one small vertex buffer at
 *     B4+0x48 (0x230 bytes), refilled every frame (its index buffer at +0x4C is written once).
 * The Vita's 100-2 waited 89 ms/s on average in BlockOnResource on the draw thread (the draw job the game
 * thread joins at the scene) and up to ~110 ms/s on the game thread.
 * Same remedy as 99: when the frame's buffer is still in use, the slot (and B2's index buffer: it follows
 * its vertex buffer's fence) takes a spare the GPU is done with, and the one it held becomes a spare. B1
 * and B2 swap on entry; B3 at its lock (0x00253300, whose argument is changed to match), only when the
 * locked buffer is the one in B3's slot. Spares are made on first need (D3D's own create calls, the
 * original's size), two per object (B4: three), for up to 48 objects; an object seen again with buffers that are not
 * the ones it was given is treated as new (its old spares stay allocated: rare, a few hundred KB).
 * DAH2_DYNB2=0: off. [DYNB2] lines every 4096 swaps checked. */
#define DB2_SPARES 3
#define DB2_OBJS 48
static const uint32_t k_db2_spares[4] = { 2, 2, 2, 3 };   /* B4 has one buffer, not two: one spare more */
typedef struct { uint32_t obj, kind, n, vb_size, ib_size, vb[DB2_SPARES], ib[DB2_SPARES], last; } Db2Obj;
static Db2Obj s_db2o[2][DB2_OBJS];    /* [0]: B1's (the draw thread), [1]: the others' (the game thread) */
static uint32_t s_db2_checks[4], s_db2_busy[4], s_db2_swaps[4], s_db2_nofree[4], s_db2_made, s_db2_tick;
static int s_db2_on = -1;
extern uint32_t xbox_ContiguousBlockSize(uint32_t addr);
extern uint32_t xbox_HeapBlockSize(uint32_t addr);
/* the size each vertex / index buffer was made with (D3D's create calls, wrapped below): the allocator's
 * block can be larger (the heap's, for index buffers) */
#define DB2_SZ_N 2048
static struct { uint32_t res, size; } s_db2_sz[DB2_SZ_N];
static void db2_note_size(uint32_t res, uint32_t size)
{
    uint32_t h, i;
    if (!res) return;
    h = (res >> 4) * 2654435761u;
    for (i = 0; i < 64; i++) {
        const uint32_t k = (h + i) & (DB2_SZ_N - 1);
        if (!s_db2_sz[k].res || s_db2_sz[k].res == res) { s_db2_sz[k].res = res; s_db2_sz[k].size = size; return; }
    }
}
static uint32_t db2_noted_size(uint32_t res)
{
    const uint32_t h = (res >> 4) * 2654435761u;
    uint32_t i;
    for (i = 0; i < 64; i++) {
        const uint32_t k = (h + i) & (DB2_SZ_N - 1);
        if (s_db2_sz[k].res == res) return s_db2_sz[k].size;
        if (!s_db2_sz[k].res) break;
    }
    return 0;
}
extern void sub_002532B0_xbox(void), sub_00253270_xbox(void);
/* 0x002532B0 / 0x00253270: CreateVertexBuffer / CreateIndexBuffer (stdcall, the size): the draw-thread guard
 * (tools/mkguards.py's) and the size noted */
void sub_002532B0(void) { const uint32_t n = MEM32(g_esp + 4u); dq_guard_at(5); sub_002532B0_xbox(); db2_note_size(g_eax, n); }
void sub_00253270(void) { const uint32_t n = MEM32(g_esp + 4u); dq_guard_at(5); sub_00253270_xbox(); db2_note_size(g_eax, n); }
static uint32_t db2_size(uint32_t res)
{
    const uint32_t d = res ? MEM32(res + 4u) : 0;
    uint32_t n;
    if (!d) return 0;
    if ((n = db2_noted_size(res))) return n;
    if ((n = xbox_ContiguousBlockSize(d)) || (n = xbox_ContiguousBlockSize(d | 0x80000000u))) return n;
    return xbox_HeapBlockSize(d);
}
static int db2_enabled(void)
{
    if (__builtin_expect(s_db2_on < 0, 0)) {
        const char *e = getenv("DAH2_DYNB2");
        s_db2_on = !(e && e[0] == '0');
        fprintf(stderr, "[DYNB2] spares for more double-buffered dynamic vertex buffers: %s\n", s_db2_on ? "on" : "off");
    }
    return s_db2_on;
}
/* the object's entry (made on first need); NULL: none could be made */
static Db2Obj *db2_obj(uint32_t obj, uint32_t kind, uint32_t vb, uint32_t ib)
{
    Db2Obj *const t = s_db2o[kind != 0];     /* one table per thread: B1 runs on the draw thread */
    Db2Obj *o = NULL, *lru = &t[0];
    uint32_t k, i;
    s_db2_tick++;
    for (k = 0; k < DB2_OBJS; k++) {
        if (t[k].obj == obj && t[k].kind == kind) { o = &t[k]; break; }
        if (t[k].last < lru->last) lru = &t[k];
    }
    if (o && o->n) {
        /* still the buffers we know? (an object made anew at the same address has others) */
        const uint32_t sz = db2_size(vb);
        if (sz && sz != o->vb_size) o = NULL;
    }
    if (!o) {
        const uint32_t ebx0 = g_ebx, esi0 = g_esi, edi0 = g_edi, ebp0 = g_ebp, ecx0 = g_ecx, edx0 = g_edx;
        const uint32_t eax0 = g_eax, esp0 = g_esp;
        o = lru;
        memset(o, 0, sizeof *o);
        o->obj = obj; o->kind = kind;
        o->vb_size = db2_size(vb);
        o->ib_size = ib ? db2_size(ib) : 0;
        if (o->vb_size && (!ib || o->ib_size))
            for (i = 0; i < k_db2_spares[kind]; i++) {
                const uint32_t v = dynb_create(sub_002532B0, o->vb_size);
                const uint32_t x = ib ? dynb_create(sub_00253270, o->ib_size) : 0;
                if (!v || (ib && !x)) break;
                o->vb[i] = v; o->ib[i] = x; o->n++;
            }
        s_db2_made += o->n;
        if (s_db2_made <= 64u)
            fprintf(stderr, "[DYNB2] batcher kind %u at %08X: %u spares (vertex buffer %u KB, index buffer %u KB)\n",
                    kind + 1u, obj, o->n, o->vb_size >> 10, o->ib_size >> 10);
        g_eax = eax0; g_esp = esp0; g_ecx = ecx0; g_edx = edx0;
        g_ebx = ebx0; g_esi = esi0; g_edi = edi0; g_ebp = ebp0;
    }
    o->last = s_db2_tick;
    return o->n ? o : NULL;
}
/* the slot's buffer(s) for this frame: swapped for a spare when still in use; returns the vertex buffer the
 * slot holds now */
static uint32_t db2_swap(uint32_t kind, uint32_t obj, uint32_t vb_slot, uint32_t ib_slot)
{
    const uint32_t vb = MEM32(vb_slot), ib = ib_slot ? MEM32(ib_slot) : 0;
    Db2Obj *o;
    uint32_t k;
    if (!vb || !db2_enabled()) return vb;
    s_db2_checks[kind]++;
    if ((s_db2_checks[0] + s_db2_checks[1] + s_db2_checks[2] + s_db2_checks[3]) % 4096u == 0)
        fprintf(stderr, "[DYNB2] still in use / swapped for a spare / no spare free: B1 %u/%u/%u of %u, B2 %u/%u/%u of %u, "
                "B3 %u/%u/%u of %u, B4 %u/%u/%u of %u; %u spares made\n", s_db2_busy[0], s_db2_swaps[0], s_db2_nofree[0],
                s_db2_checks[0], s_db2_busy[1], s_db2_swaps[1], s_db2_nofree[1], s_db2_checks[1], s_db2_busy[2],
                s_db2_swaps[2], s_db2_nofree[2], s_db2_checks[2], s_db2_busy[3], s_db2_swaps[3], s_db2_nofree[3],
                s_db2_checks[3], s_db2_made);
    if (!dynb_busy(vb)) return vb;
    s_db2_busy[kind]++;
    if (!(o = db2_obj(obj, kind, vb, ib))) return vb;
    for (k = 0; k < o->n; k++)
        if (!dynb_busy(o->vb[k])) break;
    if (k == o->n) { s_db2_nofree[kind]++; return vb; }
    MEM32(vb_slot) = o->vb[k]; o->vb[k] = vb;
    if (ib_slot) { MEM32(ib_slot) = o->ib[k]; o->ib[k] = ib; }
    s_db2_swaps[kind]++;
    return MEM32(vb_slot);
}
extern void sub_00175AC0_xbox(void), sub_00179240_xbox(void), sub_00171590_xbox(void), sub_00168EA0_xbox(void);
/* 0x00168EA0: B4's fill (thiscall, 2 arguments) */
void sub_00168EA0(void)
{
    const uint32_t o = g_ecx;
    if (o) db2_swap(3, o, o + 0x48u, 0);
    sub_00168EA0_xbox();
}
/* 0x00175AC0: B1's frame start (thiscall) */
void sub_00175AC0(void)
{
    const uint32_t o = g_ecx;
    if (o) db2_swap(0, o, o + 0x20u + (MEM32(o + 0x30u) & 1u) * 4u, 0);
    sub_00175AC0_xbox();
}
/* 0x00179240: B2's fill (thiscall, 2 arguments) */
void sub_00179240(void)
{
    const uint32_t o = g_ecx, R = MEM32(0x002CA6A0u);
    if (o && R) {
        const uint32_t idx = MEM32(R + 0xD4u) & 1u;
        db2_swap(1, o, o + 0xCu + idx * 4u, o + 0x14u + idx * 4u);
    }
    sub_00179240_xbox();
}
/* 0x00171590: B3's draw (thiscall, 1 argument) -- its vertex lock is handled at the lock */
static uint32_t s_b3_cur;
void sub_00171590(void)
{
    const uint32_t prev = s_b3_cur;
    s_b3_cur = g_ecx;
    sub_00171590_xbox();
    s_b3_cur = prev;
}
/* from the vertex-buffer lock wrapper (dah2_drawq.inc), game thread only: [esp+4] the buffer, [esp+8] flags */
static void db2_at_lock(void)
{
    const uint32_t o = s_b3_cur;
    uint32_t vb, idx, slot;
    if (!o || MEM32(g_esp + 8u) != 0u) return;
    vb = MEM32(g_esp + 4u);
    idx = MEM32(o + 0x888u);
    if (idx > 1u) return;
    slot = o + 0x8D4u + idx * 4u;
    if (MEM32(slot) != vb) return;
    MEM32(g_esp + 4u) = db2_swap(2, o, slot, 0);
}

#include "dah2_dedup.inc"
#include "dah2_drawq.inc"

/* Build 113: the title's gamma ramp, for the renderer's present pass. The Xbox's video DAC passes every pixel
 * shown through a 256-entry ramp per channel, and DAH2 sets one: D3DDevice_SetGammaRamp (0x00250250) keeps
 * two 768-byte ramps (red[256], green[256], blue[256]) in the device ([0x0025E5A8]) at +0x1C28+0x1DC, the
 * newest one's index at +0x1C28+0x7E4, and its vblank code (0x00255EBD) writes them to the DAC's palette
 * registers (PRMDIO 0x6813C8/0x6813C9) -- which nothing here read: the port showed every frame with an
 * identity ramp, darker than the Xbox wherever the title brightens (the player in the sunny street, 111). */
int xbox_host_gamma_ramp(uint8_t out[768])
{
    const uint32_t dev = *hp32(0x0025E5A8u);
    uint32_t idx;
    if (dev < 0x00010000u || dev >= 0x03FF0000u) return 0;
    idx = *hp32(dev + 0x1C28u + 0x7E4u) & 1u;
    memcpy(out, XBOX_HOSTPTR(dev + 0x1C28u + 0x1DCu + idx * 0x300u), 768);
    return 1;
}

#if !defined(__vita__)
/* Desktop tools from debugging the dark player (Dec 1), driven by the hooks in
 * dbgpatches/sun-direction-trace.patch (generated code, so kept as a patch):
 *   DAH2_PLAYERRAY=1      the player's sun ray (0x0004849D): start, end, hit point and normal;
 *   DAH2_RAYGRID=half,step[,cx,cy[,z]]  the game's own sun-ray test from a grid of points
 *                         around the player -> raygrid.ppm / raygrid.txt (top-down shade map);
 *   DAH2_LIGHTENTRY=1     the light entry each c46 upload reads (0x0016F805), DAH2_LENTRY_BODY=1
 *                         only the player's, DAH2_WATCH_LIGHT=1 write-watch on one;
 *   DAH2_LCACHE=1         the entry as 0x0017C0A0 fills it, DAH2_LCACHE_ENT=<va> one entry. */
/* DAH2_RAYGRID=half,step[,cx,cy]: the game's own sun-ray test (sub_0018C020, the player's filter) cast
 * from a grid of points around the player (or cx,cy), a few hundred per player ray, top-down map to
 * raygrid.ppm + raygrid.txt. Each point: a ray straight down for the ground (40 above to 30 below the
 * player's start), then the sun ray from 0.65 above that, as the player's. */
extern void sub_0018C020(void);
static int dbg_cast(uint32_t base, const float s[3], const float e[3], uint32_t ebx, float out[6])
{
    uint32_t sv[8] = { g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp };
    const uint32_t seh = g_seh_ebp;
    const int fpt = g_fp_top;
    double fps[8];
    RecompXmm xs[8] = { g_xmm0, g_xmm1, g_xmm2, g_xmm3, g_xmm4, g_xmm5, g_xmm6, g_xmm7 };
    const uint32_t vs = base + 0x200, ve = base + 0x210, res = base + 0x240;
    uint32_t sp = base + 0x100, i;
    int hit;
    memcpy(fps, g_fp_stack, sizeof fps);
    memcpy(XBOX_HOSTPTR(vs), s, 12);
    memcpy(XBOX_HOSTPTR(ve), e, 12);
    memset(XBOX_HOSTPTR(res), 0, 0x80);
    for (i = 0x1C; i <= 0x30; i += 4) *hp32(res + i) = ebx;
    *(uint16_t *)XBOX_HOSTPTR(res + 0x34) = (uint16_t)ebx;
    *hp32(res + 0x38) = ebx; *hp32(res + 0x3C) = ebx;
    sp -= 4; *hp32(sp) = ebx;
    sp -= 4; *hp32(sp) = res;
    sp -= 4; *hp32(sp) = 0x2A095Cu;
    sp -= 4; *hp32(sp) = 0x7C8D0CDCu;
    sp -= 4; *hp32(sp) = 0x0004849Du;
    g_esp = sp; g_ecx = vs; g_edx = ve;
    sub_0018C020();
    hit = (g_eax & 0xFF) != 0;
    memcpy(out, XBOX_HOSTPTR(res), 24);
    g_eax = sv[0]; g_ecx = sv[1]; g_edx = sv[2]; g_esp = sv[3]; g_ebx = sv[4]; g_esi = sv[5]; g_edi = sv[6]; g_ebp = sv[7];
    g_seh_ebp = seh; g_fp_top = fpt; memcpy(g_fp_stack, fps, sizeof fps);
    g_xmm0 = xs[0]; g_xmm1 = xs[1]; g_xmm2 = xs[2]; g_xmm3 = xs[3]; g_xmm4 = xs[4]; g_xmm5 = xs[5]; g_xmm6 = xs[6]; g_xmm7 = xs[7];
    return hit;
}
static void dbg_raygrid(uint32_t sp, uint32_t ebx, const float *st, const float *en)
{
    static int state = -1;          /* -1 unread, 0 off, 1 running, 2 done */
    static float half = 60, step = 1.0f, cx, cy, z0, sun[3];
    static int nx, k, total;
    static uint8_t *cls;            /* 0 lit, 1 shadow, 2 no ground, 3 roof lit, 4 roof shadow, 5 short hit */
    static float *hd;
    static int budget0 = 400;
    int budget;
#if defined(__vita__)
    uint32_t fpscr0 = 0;
#define RG_DIR "ux0:data/dah2/"
#else
#define RG_DIR ""
#endif
    if (state < 0) {
        const char *e = getenv("DAH2_RAYGRID");
        const char *b = getenv("DAH2_RAYGRID_BUDGET");
        if (b && atoi(b) > 0) budget0 = atoi(b);
        state = 0;
        if (e) {
            float a = 0, b = 0, c = 0, d = 0, z = 0;
            const int m = sscanf(e, "%f,%f,%f,%f,%f", &a, &b, &c, &d, &z);
            if (m >= 2 && a > 0 && b > 0) { half = a; step = b; }
            cx = st[0]; cy = st[1];
            if (m >= 4) { cx = c; cy = d; }
            z0 = m >= 5 ? z : st[2];
            sun[0] = (en[0] - st[0]) / 32; sun[1] = (en[1] - st[1]) / 32; sun[2] = (en[2] - st[2]) / 32;
            nx = (int)(2 * half / step) + 1; total = nx * nx; k = 0;
            cls = calloc((size_t)total, 1); hd = calloc((size_t)total, sizeof(float));
            state = 1;
            fprintf(stderr, "[RAYGRID] %d x %d points, step %.2f, around %.2f %.2f (start z %.2f), sun %.3f %.3f %.3f\n",
                    nx, nx, step, cx, cy, z0, sun[0], sun[1], sun[2]);
        }
    }
    if (state != 1) return;
    budget = budget0;
#if defined(__vita__)
    {   /* the real Vita's game threads run with FPSCR 03000000 (FZ, DN: [BENCH] FPSCR): cast with that */
        uint32_t want = 0x03000000u;
        __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr0));
        if (k == 0) fprintf(stderr, "[RAYGRID] FPSCR here %08X, casting with %08X\n", fpscr0, want);
        want |= fpscr0 & 0xF8000000u;
        __asm__ volatile("vmsr fpscr, %0" : : "r"(want));
    }
#endif
    {
        const uint32_t base = ((sp - 0x1000u) & ~15u);
        for (; k < total && budget > 0; k++, budget--) {
            const int ix = k % nx, iy = k / nx;
            const float x = cx - half + ix * step, y = cy - half + iy * step;
            float s[3] = { x, y, z0 + 40 }, e[3] = { x, y, z0 - 30 }, o[6], zg;
            int roof;
            if (!dbg_cast(base, s, e, ebx, o)) { cls[k] = 2; zg = z0 - 0.65f; roof = 0; }
            else { zg = o[2]; roof = zg > z0 + 1.5f; }
            s[2] = zg + 0.65f;
            e[0] = x + sun[0] * 32; e[1] = y + sun[1] * 32; e[2] = s[2] + sun[2] * 32;
            if (cls[k] == 2) {
                if (dbg_cast(base, s, e, ebx, o)) hd[k] = sqrtf((o[0]-x)*(o[0]-x) + (o[1]-y)*(o[1]-y) + (o[2]-s[2])*(o[2]-s[2]));
                continue;
            }
            if (dbg_cast(base, s, e, ebx, o)) {
                const float d = sqrtf((o[0]-x)*(o[0]-x) + (o[1]-y)*(o[1]-y) + (o[2]-s[2])*(o[2]-s[2]));
                hd[k] = d;
                cls[k] = d < 1.0f ? 5 : roof ? 4 : 1;
            } else
                cls[k] = roof ? 3 : 0;
        }
    }
#if defined(__vita__)
    __asm__ volatile("vmsr fpscr, %0" : : "r"(fpscr0));
#endif
    if (k >= total) {
        FILE *f = fopen(RG_DIR "raygrid.ppm", "wb");
        int i, c[6] = { 0 };
        state = 2;
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", nx, nx);
            for (i = 0; i < total; i++) {
                const int ix = i % nx, iy = nx - 1 - i / nx;   /* y up */
                const int j = iy * nx + ix;
                static const uint8_t col[6][3] = { {240,210,90}, {40,60,150}, {0,0,0}, {200,200,200}, {90,90,90}, {230,30,30} };
                const int px = ix, py = i / nx;
                const float x = cx - half + px * step, y = cy - half + (nx - 1 - py) * step;
                uint8_t rgb[3];
                memcpy(rgb, col[cls[j]], 3);
                if (fabsf(x - cx) < step * 1.5f && fabsf(y - cy) < step * 1.5f) { rgb[0] = 255; rgb[1] = 0; rgb[2] = 255; }
                fwrite(rgb, 1, 3, f);
            }
            fclose(f);
        }
        for (i = 0; i < total; i++) c[cls[i]]++;
        fprintf(stderr, "[RAYGRID] done: lit %d shadow %d noground %d rooflit %d roofshadow %d short %d -> raygrid.ppm\n",
                c[0], c[1], c[2], c[3], c[4], c[5]);
        f = fopen(RG_DIR "raygrid.txt", "w");
        if (f) {
            fprintf(f, "# x y class hitdist (class 0 lit 1 shadow 2 noground 3 rooflit 4 roofshadow 5 short)\n");
            for (i = 0; i < total; i++)
                fprintf(f, "%.2f %.2f %d %.2f\n", cx - half + (i % nx) * step, cy - half + (i / nx) * step, cls[i], hd[i]);
            fclose(f);
        }
    }
}

/* DAH2_LIGHTENTRY=1: the light entry (0xCC bytes) whose first vector goes to c46 (the sun's direction in
 * the model's space) at the c46 upload in 0x0016F805 -- the first 40, then every 2000th; desktop
 * DAH2_WATCH_LIGHT=1 also watches the first entry whose z is the sun's (0.753) for writes */
uint32_t g_dbg_badent[8];
/* DAH2_LCACHE=1: inside 0x0017C0A0 (a light entry being filled): after the sun's direction is turned into
 * the model's space (step 1) and after it is scaled (step 2); logged when step 2 leaves it near zero (first
 * 20) and the first 10 of each step regardless */
void dah2_dbg_lcache(int step, uint32_t entry, uint32_t light, uint32_t mgr)
{
    static int on = -1;
    static uint32_t n1, n2, nz;
    static float last1[3];
    static uint32_t want, nw;
    if (on < 0) { const char *w = getenv("DAH2_LCACHE_ENT"); on = getenv("DAH2_LCACHE") != NULL; want = w ? (uint32_t)strtoul(w, NULL, 16) : 0; }
    if (!on) return;
    if (want && (entry == want || entry == (want ^ 0x80000000u))
            && ((const float *)XBOX_HOSTPTR(light + 0x28u))[2] > 0.75f && nw++ < 80) {
        const float *e = (const float *)XBOX_HOSTPTR(entry), *l = (const float *)XBOX_HOSTPTR(light + 0x28u);
        fprintf(stderr, "[LCACHE] entry %08X step %d = %.3f %.3f %.3f %.3f (light %08X dir %.3f %.3f %.3f, mgr %08X)\n",
                entry, step, e[0], e[1], e[2], e[3], light, l[0], l[1], l[2], mgr);
    }
    {
        const float *e = (const float *)XBOX_HOSTPTR(entry), *l = (const float *)XBOX_HOSTPTR(light + 0x28u);
        const uint32_t node = *hp32(mgr + 0x90u);
        const float sc = node ? *(const float *)XBOX_HOSTPTR(node + 0x38u) : -1.0f;
        if (step == 1) {
            memcpy(last1, e, 12);
            if (n1++ < 10)
                fprintf(stderr, "[LCACHE] 1: entry %08X = %.3f %.3f %.3f (light %08X dir %.3f %.3f %.3f, mgr %08X node %08X scale %.4g)\n",
                        entry, e[0], e[1], e[2], light, l[0], l[1], l[2], mgr, node, sc);
        } else {
            const int z = fabsf(e[0]) < 1e-6f && fabsf(e[1]) < 1e-6f && fabsf(e[2]) < 1e-6f;
            if (n2++ < 10 || (z && nz++ < 20))
                fprintf(stderr, "[LCACHE] 2: entry %08X = %.3f %.3f %.3f (after step 1 %.3f %.3f %.3f; light %08X dir %.3f %.3f %.3f, mgr %08X node %08X scale %.4g)%s\n",
                        entry, e[0], e[1], e[2], last1[0], last1[1], last1[2], light, l[0], l[1], l[2], mgr, node, sc, z ? " ZERO" : "");
        }
    }
}
void dah2_dbg_lightentry(uint32_t e, uint32_t obj, uint32_t r)
{
    static int on = -1, wl, nbad;
    static uint32_t n, armed;
    if (on < 0) { on = getenv("DAH2_LIGHTENTRY") != NULL; wl = getenv("DAH2_WATCH_LIGHT") != NULL; }
    if (!on) return;
    n++;
    {
        const float *f = (const float *)XBOX_HOSTPTR(e);
        if (fabsf(f[0]) < 1e-6f && fabsf(f[1]) < 1e-6f && fabsf(f[2]) < 1e-6f && nbad < 8) {
            int k;
            for (k = 0; k < nbad && g_dbg_badent[k] != e; k++) ;
            if (k == nbad) {
                g_dbg_badent[nbad++] = e;
                uint32_t w3; memcpy(&w3, &f[3], 4);
                fprintf(stderr, "[LENTRY] zero direction: obj %08X word24 %08X entry %08X (w bits %08X, +1C %.3f %.3f %.3f) at #%u; obj words %08X %08X %08X %08X %08X %08X %08X %08X\n",
                        obj, *hp32(obj + 0x24u), e, w3, f[7], f[8], f[9], n, *hp32(obj), *hp32(obj + 4), *hp32(obj + 8), *hp32(obj + 12),
                        *hp32(obj + 16), *hp32(obj + 20), *hp32(obj + 0x28u), *hp32(obj + 0x2Cu));
            }
        }
        static int bodyonly = -1;
        if (bodyonly < 0) bodyonly = getenv("DAH2_LENTRY_BODY") != NULL;   /* the player's entries: the body is drawn with c48 ~ (0, 3, 1.6) */
        if (bodyonly) {
            static uint32_t nb;
            const float *c48 = (const float *)XBOX_HOSTPTR(0x0025D4F0u + 48u * 16u);
            if (fabsf(c48[1] - 2.98f) < 0.05f && fabsf(c48[0]) < 0.05f && nb++ < 40) {
                const uint32_t lc = *hp32(0x002CB8DCu);
                fprintf(stderr, "[LENTRY] body? #%u obj %08X word24 %08X entry %08X: %.3f %.3f %.3f %.3f | +1C %.3f %.3f %.3f | c48 %.3f %.3f %.3f"
                        " | upload's object %08X table %08X; light cache %08X table %08X count %u\n", n, obj,
                        *hp32(obj + 0x24u), e, f[0], f[1], f[2], f[3], f[7], f[8], f[9], c48[0], c48[1], c48[2],
                        r, *hp32(r + 0x50u), lc, lc ? *hp32(lc + 0x50u) : 0u, lc ? (unsigned)*(const uint16_t *)XBOX_HOSTPTR(lc + 0x84u) : 0u);
            }
        } else
        if (n <= 40 || n % 2000 == 0)
            fprintf(stderr, "[LENTRY] #%u obj %08X word24 %08X entry %08X: %.3f %.3f %.3f %.3f | +1C %.3f %.3f %.3f\n", n, obj,
                    *hp32(obj + 0x24u), e, f[0], f[1], f[2], f[3], f[7], f[8], f[9]);
#if !defined(__vita__)
        if (wl && !armed && f[2] > 0.75f && f[2] < 0.76f) {
            extern void nv2a_dbg_watch_arm(uint32_t va);
            armed = e;
            fprintf(stderr, "[LENTRY] watching entry %08X\n", e);
            nv2a_dbg_watch_arm(e);
        }
#endif
    }
}

/* DAH2_LUADUMP=<dir> (desktop, analysis only): every Lua chunk the game runs through 0x00211A80
 * (lua_dobuffer: ecx = L, edx = buffer, [esp+4] = size, [esp+8] = name) -> <dir>/NNNN_<name>, and a line */
void dah2_dbg_luachunk(uint32_t L, uint32_t buf, uint32_t sp)
{
    static int on = -1;
    static const char *dir;
    static uint32_t n;
    const uint32_t size = *hp32(sp + 4u), namep = *hp32(sp + 8u);
    char name[64] = "?", path[512];
    if (on < 0) { dir = getenv("DAH2_LUADUMP"); on = dir != NULL; }
    if (!on) return;
    if (namep) {
        int i;
        const char *s = (const char *)XBOX_HOSTPTR(namep);
        for (i = 0; i < 63 && s[i]; i++) name[i] = (s[i] == '/' || s[i] == '\\' || s[i] < 32) ? '_' : s[i];
        name[i] = 0;
    }
    n++;
    fprintf(stderr, "[LUA] #%u chunk %s, %u bytes, %s\n", n, name, size, *(const uint8_t *)XBOX_HOSTPTR(buf) == 0x1B ? "compiled" : "source");
    if (size && size < (16u << 20)) {
        FILE *f;
        snprintf(path, sizeof path, "%s/%04u_%s", dir, n, name);
        f = fopen(path, "wb");
        if (f) { fwrite(XBOX_HOSTPTR(buf), 1, size, f); fclose(f); }
    }
}

/* the other loader, 0x00211A30 (ecx = buffer, eax = name, [esp+4] = L, [esp+8] = size) */
void dah2_dbg_luachunk2(uint32_t buf, uint32_t namep, uint32_t sp)
{
    static int on = -1;
    static const char *dir;
    static uint32_t n;
    const uint32_t size = *hp32(sp + 8u);
    char name[64] = "?", path[512];
    if (on < 0) { dir = getenv("DAH2_LUADUMP"); on = dir != NULL; }
    if (!on) return;
    if (namep) {
        int i;
        const char *s = (const char *)XBOX_HOSTPTR(namep);
        for (i = 0; i < 63 && s[i]; i++) name[i] = (s[i] == '/' || s[i] == '\\' || s[i] < 32) ? '_' : s[i];
        name[i] = 0;
    }
    n++;
    fprintf(stderr, "[LUA] B#%u chunk %s, %u bytes, %s\n", n, name, size, *(const uint8_t *)XBOX_HOSTPTR(buf) == 0x1B ? "compiled" : "source");
    if (size && size < (16u << 20)) {
        FILE *f;
        snprintf(path, sizeof path, "%s/B%04u_%s", dir, n, name);
        f = fopen(path, "wb");
        if (f) { fwrite(XBOX_HOSTPTR(buf), 1, size, f); fclose(f); }
    }
}

void dah2_dbg_playerray(uint32_t hit, uint32_t sp, uint32_t state, uint32_t bx)
{
    static int on = -1;
    static uint32_t n;
    float f[16], o[6];
    if (on < 0) on = getenv("DAH2_PLAYERRAY") != NULL;
    if (!on) return;
    n++;
    memcpy(f, (const void *)XBOX_HOSTPTR(sp + 0x10), 64);
    memcpy(o, (const void *)XBOX_HOSTPTR(sp + 0x34), 24);
    if (n == 1) {
        fprintf(stderr, "[PRAY] ebx %08X\n", bx);
#if defined(__vita__)
        {   /* the game thread's FPSCR; DAH2_FPSCR=<hex> sets it (Vita3K: as the real Vita's 03000000) */
            uint32_t v;
            const char *e = getenv("DAH2_FPSCR");
            __asm__ volatile("vmrs %0, fpscr" : "=r"(v));
            fprintf(stderr, "[PRAY] game thread FPSCR %08X\n", v);
            if (e) {
                const uint32_t w = (uint32_t)strtoul(e, NULL, 16);
                __asm__ volatile("vmsr fpscr, %0" : : "r"(w));
                __asm__ volatile("vmrs %0, fpscr" : "=r"(v));
                fprintf(stderr, "[PRAY] FPSCR set to %08X\n", v);
            }
        }
#endif
    }
    {
        static int after = -1;
        if (after < 0) { const char *a = getenv("DAH2_RAYGRID_AFTER"); after = a ? atoi(a) : 30; }
        if ((int)n > after && (hit || after != 30)) dbg_raygrid(sp, bx, f, f + 6);
    }
    fprintf(stderr, "[PRAY] #%u state %u hit %u | start %.2f %.2f %.2f | end %.2f %.2f %.2f | hitpt %.2f %.2f %.2f n %.2f %.2f %.2f\n",
            n, state, hit, f[0], f[1], f[2], f[6], f[7], f[8], hit ? o[0] : 0, hit ? o[1] : 0, hit ? o[2] : 0, hit ? o[3] : 0, hit ? o[4] : 0, hit ? o[5] : 0);
}
#endif

/* build 125: the port's rows in the game's Options > Display */
#include "dah2_menu.inc"
