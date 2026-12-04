/*
 * Read-only survey of the pushbuffer a title submits.
 *
 * The title builds NV2A commands in guest RAM and advances DMA_PUT; nothing
 * here executes them, so the framebuffer stays black however far the game
 * gets. Before any of that can be made to draw, the question is what it
 * actually asks for -- which methods, on which object classes, how many of
 * them -- because that is the difference between "the existing PGRAPH
 * translator nearly covers this" and "this needs a real one".
 *
 * Purely a reader: it walks the buffer and counts, and never writes to guest
 * memory or to the GPU state. Enabled with RECOMP_PB_SCAN.
 *
 * Pushbuffer encoding (NV20/NV2A), one dword per command header:
 *   (w & 0xE0030003) == 0x00000000  increasing methods
 *   (w & 0xE0030003) == 0x40000000  non-increasing (same method, count params)
 *   (w & 0x00000003) == 0x00000001  jump
 *   (w & 0x00000003) == 0x00000002  call
 *   (w & 0xFFFF0003) == 0x00020000  return
 * For a method header: count = (w >> 18) & 0x7FF, subchannel = (w >> 13) & 7,
 * method = w & 0x1FFC.
 */
#include "platform/recomp_hostctx.h"
#include <stdio.h>
#include "nv2a_vsh_interp.h"
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
#endif

#ifndef XBOX_CONTIG_BASE
#define XBOX_CONTIG_BASE 0x80000000u   /* physical P is at this + P */
#endif

extern ptrdiff_t xbox_GetMemoryOffset(void);

#define PB_MAX_METHODS 4096

static struct { uint32_t method, subch, count; } s_seen[PB_MAX_METHODS];
static int s_seen_count;

/* Time spent executing pushbuffers (the software GPU), for the profiler. */
volatile uint64_t g_pb_busy_us;
/* What the GPU thread is doing right now, for the sampling profiler
 * (vita_prof.c): 0 outside the executor, 1 reading the pushbuffer, and the
 * stages of a draw above that (GPU_PH_* in nv2a_gpu_gl.inc). One store per
 * stage; the sampler reads it once a millisecond. */
volatile uint32_t g_gpu_phase;
uint32_t g_pb_words_idx, g_pb_words_const, g_pb_words_prog, g_pb_words_other, g_pb_cmds;

/* Parse health. An inventory is only worth reading if the walk stayed in step
 * with the command stream: a decoder that desynchronises produces plausible
 * looking method numbers out of parameter data, and the counts then describe
 * nothing. Unrecognised words are the tell. */
static uint32_t s_tot_words, s_tot_unknown, s_tot_jumps, s_tot_segments;
static uint32_t s_tot_calls;

/* Executing is opt-in separately from surveying: a survey is read-only, while
 * the executor writes to guest memory. */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern void nv2a_pb_exec_report(void);
static int s_exec_enabled = -1;

/* Method inventory, only when a survey was asked for (RECOMP_PB_SCAN or
 * RECOMP_NV2A_TRACE). It is O(distinct methods) per word, and inline vertex
 * data is one "method" per dword: on the Vita this survey alone was most of
 * the GPU thread's time. Execution does not need it. */
static int s_survey = -1;

static void note(uint32_t subch, uint32_t method)
{
    if (s_survey <= 0) {
        if (s_survey < 0)
            s_survey = getenv("RECOMP_PB_SCAN") != NULL || getenv("RECOMP_NV2A_TRACE") != NULL;
        if (!s_survey)
            return;
    }
    for (int i = 0; i < s_seen_count; i++) {
        if (s_seen[i].method == method && s_seen[i].subch == subch) {
            s_seen[i].count++;
            return;
        }
    }
    if (s_seen_count >= PB_MAX_METHODS) {
        /* Silently dropping past the cap is how a truncated inventory reads as
         * "the title never does that" -- exactly the wrong conclusion when the
         * inventory is being used to decide what to implement. */
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "[PB] method table full at %d -- inventory is"
                            " truncated\n", PB_MAX_METHODS);
        }
    }
    if (s_seen_count < PB_MAX_METHODS) {
        s_seen[s_seen_count].method = method;
        s_seen[s_seen_count].subch  = subch;
        s_seen[s_seen_count].count  = 1;
        s_seen_count++;
    }
}

/* NV097 (Kelvin 3D class) methods worth naming. The point of the survey is to
 * decide what a translator has to implement, and a bare method number does not
 * answer that -- "0x1808 x412" only means something once it reads
 * INLINE_ARRAY. Unnamed ones still get counted. */
static const struct { uint32_t m; const char *name; } NV097_NAMES[] = {
    { 0x0000, "SET_OBJECT" },
    { 0x0100, "NO_OPERATION" },
    { 0x0104, "SET_WARNING_ENABLE" },
    { 0x0130, "SET_FLIP_READ" },
    { 0x0200, "SET_SURFACE_CLIP_HORIZONTAL" },
    { 0x0204, "SET_SURFACE_CLIP_VERTICAL" },
    { 0x0208, "SET_SURFACE_FORMAT" },
    { 0x020C, "SET_SURFACE_PITCH" },
    { 0x0210, "SET_SURFACE_COLOR_OFFSET" },
    { 0x0214, "SET_SURFACE_ZETA_OFFSET" },
    { 0x0300, "SET_ALPHA_TEST_ENABLE" },
    { 0x0304, "SET_BLEND_ENABLE" },
    { 0x030C, "SET_DEPTH_TEST_ENABLE" },
    { 0x0310, "SET_DITHER_ENABLE" },
    { 0x0314, "SET_LIGHTING_ENABLE" },
    { 0x033C, "SET_CULL_FACE_ENABLE" },
    { 0x0340, "SET_DEPTH_MASK" },
    { 0x0350, "SET_CLEAR_DEPTH_VALUE" },
    { 0x1D8C, "SET_CLEAR_DEPTH" },
    { 0x1D90, "SET_COLOR_CLEAR_VALUE" },
    { 0x1D94, "CLEAR_SURFACE" },
    { 0x1D6C, "SET_ZSTENCIL_CLEAR" },
    { 0x0B80, "SET_TRANSFORM_PROGRAM" },
    { 0x0B00, "SET_TRANSFORM_CONSTANT" },
    { 0x1720, "SET_VERTEX_DATA_ARRAY_OFFSET" },
    { 0x1760, "SET_VERTEX_DATA_ARRAY_FORMAT" },
    { 0x17FC, "SET_BEGIN_END" },
    { 0x1800, "ARRAY_ELEMENT16" },
    { 0x1808, "INLINE_ARRAY" },
    { 0x1810, "DRAW_ARRAYS" },
    { 0x1B00, "SET_TEXTURE_OFFSET" },
    { 0x1B04, "SET_TEXTURE_FORMAT" },
    { 0x1B08, "SET_TEXTURE_ADDRESS" },
    { 0x1B0C, "SET_TEXTURE_CONTROL0" },
    { 0x1B14, "SET_TEXTURE_IMAGE_RECT" },
    { 0x0FD8, "SET_COMBINER_*" },
    { 0x0000, NULL },
};

static const char *nv097_name(uint32_t m)
{
    int i;
    for (i = 0; NV097_NAMES[i].name; i++)
        if (NV097_NAMES[i].m == m)
            return NV097_NAMES[i].name;
    return "";
}

void nv2a_pb_scan_report(void)
{
    int i;

    if (s_exec_enabled > 0) {
        nv2a_pb_exec_report();
        fprintf(stderr, "[PB] %u pushbuffer calls followed\n", s_tot_calls);
    }
    if (!s_seen_count || !getenv("RECOMP_PB_SCAN"))
        return;
    fprintf(stderr, "[PB] %u segments, %u words, %u jumps, %u calls,"
                    " %u unrecognised -- %d distinct (subchannel, method)"
                    " pairs\n",
            s_tot_segments, s_tot_words, s_tot_jumps, s_tot_calls,
            s_tot_unknown, s_seen_count);
    for (i = 0; i < s_seen_count; i++)
        fprintf(stderr, "  [PB]   subch %u  method 0x%04X  x%-6u %s\n",
                s_seen[i].subch, s_seen[i].method, s_seen[i].count,
                nv097_name(s_seen[i].method));
    fflush(stderr);
}

/* Walk commands from va to end_va. Returns the words consumed.
 *
 * A CALL runs a subroutine -- a pushbuffer somewhere else in memory -- up to
 * its RETURN, then carries on after the CALL. This used to skip CALLs, which
 * was invisible until a title used them for real: RenderWare on the Xbox
 * compiles static geometry into pushbuffers and draws it with a CALL, so the
 * whole race track went missing from Burnout 3's main view while the
 * geometry it submits inline (environment maps, the HUD) drew fine.
 * The NV2A has one level of subroutine, so a CALL inside a call is not
 * followed. Addresses are physical, like PUT's, and reach guest memory the
 * same way: through the contiguous window. */
static uint32_t s_jump_target;   /* VA of the last top-level JUMP's target, 0 if none */

/* build 94: how far ahead pb_walk prefetches the stream (bytes; 0 = the old
 * single line 192 bytes ahead). RECOMP_PB_PF sets it (default 0); RECOMP_PB_PF_AB=<s> alternates 0 / 512 / 1024 every s seconds
 * (nv2a_gpu_gl.inc's [FPS] report says which). */
/* 94-1 on the Vita (A/B every 40 s): 0 58 us/draw, 512 67, 1024 69 -- the running prefetch costs more
 * than it hides (the lines may still be on their way from the writer's core): off by default */
uint32_t g_pb_pf_dist = 0;

static uint32_t pb_walk(uint32_t va, uint32_t end_va, int in_call,
                        uint32_t *jumps, uint32_t *unknown)
{
    if (s_survey < 0)
        s_survey = getenv("RECOMP_PB_SCAN") != NULL || getenv("RECOMP_NV2A_TRACE") != NULL;
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t words = 0;
    /* Per-command work is kept to what the stream needs: tens of thousands
     * of commands a frame go through here. Counters are summed locally and
     * published once; the GET register's address is worked out once. */
    const int exec = s_exec_enabled > 0, survey = s_survey > 0;
    volatile uint32_t *getp = (volatile uint32_t *)XBOX_HOSTPTR(0xFD800044u);
    uint32_t n_cmds = 0, n_idx = 0, n_const = 0, n_prog = 0, n_other = 0;
    extern uint32_t g_pb_words_idx, g_pb_words_const, g_pb_words_prog, g_pb_words_other, g_pb_cmds;
    extern volatile uint32_t g_dah2_watch_slot;
    extern void nv2a_pb_exec_methods(uint32_t subch, uint32_t method, int noninc,
                                     const uint32_t *wp, uint32_t n);
    extern int g_pb_fastrun;
    extern uint32_t nv2a_pb_exec_fastrun(const uint32_t *hp, const uint32_t *he, uint32_t va,
                                         volatile uint32_t *getp, uint32_t *ncmds, uint32_t *nidx,
                                         uint32_t *nother);
    const int fast_ok = exec && !survey;
    const uint32_t pfd = g_pb_pf_dist;          /* build 94 (RECOMP_PB_PF): 0 = one line 192 bytes ahead */
    uintptr_t pf = 0;
    (void)mem;

    while (va < end_va && words < 0x100000u) {
        uint32_t w;
        /* dah2: publish GET before fetching each top-level command, as the
         * hardware's DMA engine advances it. D3D patches a fence slot to
         * NOP(5) and then decides from GET whether the GPU already passed
         * it; a GET that only moved at the end of a batch let it sleep on an
         * interrupt for a slot that had already executed as NOP(0). */
        if (!in_call && exec) {
            /* No barrier per command (tens of thousands a frame): the methods
             * that write memory the title reads (semaphores, reports) issue
             * one after their write, which orders it before any later GET. */
            *getp = va & 0x0FFFFFFFu;
        }
        g_gpu_phase = 30;                   /* GPU_PH_PBFETCH, until the word is used */
        w = *(const volatile uint32_t *)(XBOX_HOSTPTR(va));
        /* the stream is read once, front to back, and was written by
         * another core: ask for the lines a few commands ahead */
        if (pfd) {
            /* build 94: a running prefetch pfd bytes ahead (up to 4 lines per
             * command, never past what has been written), so the bulk runs
             * -- constants, indices -- find their lines on the way too */
            const uintptr_t hp = (uintptr_t)XBOX_HOSTPTR(va);
            uintptr_t lim = hp + pfd;
            const uintptr_t endh = (uintptr_t)XBOX_HOSTPTR(end_va);
            int k;
            if (lim > endh && endh > hp) lim = endh;
            if (pf < hp || pf > hp + pfd + 64u) pf = hp & ~(uintptr_t)31u;
            for (k = 0; k < 4 && pf < lim; k++, pf += 32u)
                __builtin_prefetch((const void *)pf);
        } else
            __builtin_prefetch((const void *)(XBOX_HOSTPTR(va) + 192));
        if (__builtin_expect(g_dah2_watch_slot != 0, 0)) {   /* dah2 debug: watch the slot D3D is sleeping on */
            extern double dah2_now(void);
            if ((va & 0x0FFFFFFFu) == g_dah2_watch_slot)
                fprintf(stderr, "[SLOTDBG] t=%.4f executor read %08X %08X at slot (in_call=%d)\n",
                        dah2_now(), w, *(const volatile uint32_t *)(XBOX_HOSTPTR(va) + 4), in_call);
        }
        va += 4;
        words++;

        /* Build 43: the common command first. Most of a frame's 30,000
         * commands are a short run of increasing methods on subchannel 0
         * (state); those go straight to the per-word dispatch, without the
         * jump, call and return tests, the bulk-upload tests and their phase
         * marks. Anything else -- jumps, other subchannels, non-increasing
         * runs, runs that start in the program/constant uploads or the
         * index methods, runs cut off by the end -- takes the full path
         * below, which does the same for these. */
        if (__builtin_expect(fast_ok && (w & 0xE003E003u) == 0u, 1)) {
            uint32_t count = (w >> 18) & 0x7FFu, method = w & 0x1FFCu;
            if (count && (method - 0x0B00u) >= 0x100u && (method - 0x1800u) >= 0x20u
                    && (end_va - va) / 4 >= count) {
                g_gpu_phase = 1;
                if (g_pb_fastrun) {
                    /* build 97: this command and the plain ones after it in one call
                     * (nv2a_pb_exec_fastrun), up to the end or the next 16 MB (where
                     * the host mapping may change) */
                    const uint32_t c0 = va - 4u, rend = (c0 | 0x00FFFFFFu) + 1u;
                    const uint32_t lim = (rend > c0 && rend < end_va) ? rend : end_va;
                    const uint32_t *hp = (const uint32_t *)XBOX_HOSTPTR(c0);
                    uint32_t used = nv2a_pb_exec_fastrun(hp, hp + (lim - c0) / 4u, c0,
                                                         in_call ? NULL : getp, &n_cmds, &n_idx, &n_other);
                    if (used) {
                        va = c0 + 4u * used;
                        words += used - 1u;
                        continue;
                    }
                }
                n_cmds++;
                if ((method - 0x1800u) < 0x200u) n_idx += count; else n_other += count;
                nv2a_pb_exec_methods(0, method, 0, (const uint32_t *)XBOX_HOSTPTR(va), count);
                va += 4 * count;
                words += count;
                continue;
            }
        }

        if ((w & 3u) == 1u || (w & 0xE0000003u) == 0x20000000u) {
            uint32_t target = (w & 3u) == 1u ? (w & 0xFFFFFFFCu)
                                             : (w & 0x1FFFFFFCu);
            (*jumps)++;
            if (!in_call) {                   /* the ring: a jump ends it */
                s_jump_target = XBOX_CONTIG_BASE | (target & 0x0FFFFFFFu);
                break;
            }
            va = XBOX_CONTIG_BASE | (target & 0x0FFFFFFFu);
            end_va = va + 0x400000u;
            continue;
        }
        if ((w & 0xFFFF0003u) == 0x00020000u) {  /* RETURN */
            if (in_call)
                break;
            continue;
        }
        if ((w & 3u) == 2u) {                    /* CALL */
            if (!in_call) {
                uint32_t sub = XBOX_CONTIG_BASE | ((w & 0xFFFFFFFCu) & 0x0FFFFFFFu);
                s_tot_calls++;
                words += pb_walk(sub, sub + 0x400000u, 1, jumps, unknown);
            }
            continue;
        }
        if ((w & 0x00030003u) == 0u) {
            uint32_t count  = (w >> 18) & 0x7FFu;
            g_gpu_phase = 1;                    /* the word has arrived: decoding */
            uint32_t subch  = (w >> 13) & 7u;
            uint32_t method =  w & 0x1FFCu;
            int noninc = (w & 0xE0000000u) == 0x40000000u;

            /* dah2 dedup (dah2_dedup.inc): repeated state left out -- skip
             * the next `count` words */
            if (__builtin_expect(subch == 7u && method == 0x1FFCu, 0) && exec) {
#if !defined(__vita__)
                extern void dah2_dedup_check_skip(void) __attribute__((weak));
                if (dah2_dedup_check_skip) dah2_dedup_check_skip();
#endif
                n_cmds++;
                va += 4u * count; words += count;
                continue;
            }
            /* dah2 IDXREF: {guest address, count} of 16-bit indices */
            if (__builtin_expect(subch == 7u && method == 0x1FF8u && count == 2u, 0) && exec
                    && (end_va - va) >= 8u) {
                extern void nv2a_pb_exec_idxref(uint32_t va, uint32_t n);
                const uint32_t *wp = (const uint32_t *)XBOX_HOSTPTR(va);
                n_cmds++;
                n_idx += (wp[1] + 1u) >> 1;
                g_gpu_phase = 0x10000u | (0x1800u >> 2);
                nv2a_pb_exec_idxref(wp[0], wp[1]);
                g_gpu_phase = 1;
                va += 8; words += 2;
                continue;
            }
            /* per-frame word counts by kind, for the [FPS] report */
            n_cmds++;
            if (method >= 0x1800 && method < 0x1A00) n_idx += count;
            else if (method >= 0x0B80 && method < 0x0C00) n_const += count;
            else if (method >= 0x0B00 && method < 0x0B80) n_prog += count;
            else n_other += count;
            /* Bulk paths: index data, vertex program and constant uploads
             * are ~3/4 of a frame's words; one call per run instead of one
             * dispatch per word. (Not while surveying: note() wants every
             * word.) */
            if (exec && subch == 0 && !survey && count) {
                extern void nv2a_pb_exec_indices16(const uint32_t *w, uint32_t n);
                extern void nv2a_pb_exec_inline_words(const uint32_t *w, uint32_t n);
                extern void nv2a_pb_exec_indices32(const uint32_t *w, uint32_t n);
                uint32_t n = count, last = noninc ? method : method + (count - 1) * 4;
                const uint32_t *wp = (const uint32_t *)XBOX_HOSTPTR(va);
                if ((end_va - va) / 4 < n) n = (end_va - va) / 4;
                g_gpu_phase = 0x10000u | ((method >> 2) & 0x7FFu);
                if (method == 0x1800 && noninc) {
                    nv2a_pb_exec_indices16(wp, n);
                } else if (method == 0x1818 && noninc) {
                    nv2a_pb_exec_inline_words(wp, n);
                } else if (method == 0x1808 && noninc) {
                    nv2a_pb_exec_indices32(wp, n);
                } else if (method >= 0x0B80 && last < 0x0C00) {
                    nv2a_vsh_constant_words(wp, n);
                } else if (method >= 0x0B00 && last < 0x0B80) {
                    nv2a_vsh_program_words(wp, n);
                } else
                    n = 0;
                g_gpu_phase = 1;
                if (n) {
                    va += 4 * n;
                    words += n;
                    continue;
                }
            }
            {
                const uint32_t *wp = (const uint32_t *)XBOX_HOSTPTR(va);
                uint32_t n = count, i;
                if ((end_va - va) / 4 < n) n = (end_va - va) / 4;
                if (exec && !survey) {
                    nv2a_pb_exec_methods(subch, method, noninc, wp, n);
                    va += 4 * n;
                    words += n;
                    continue;
                }
                for (i = 0; i < n; i++) {
                    uint32_t m = noninc ? method : method + i * 4;
                    /* Same walk, two consumers: the survey counts, the
                     * executor acts. Keeping them on one decode means they
                     * can never disagree about what the stream said. */
                    if (survey)
                        note(subch, m);
                    if (s_exec_enabled) {
                        nv2a_pb_exec_method(subch, m, wp[i]);
                        g_gpu_phase = 1;
                    }
                }
                va += 4 * n;
                words += n;
            }
            continue;
        }
        (*unknown)++;
    }
    g_pb_cmds += n_cmds;
    g_pb_words_idx += n_idx;
    g_pb_words_const += n_const;
    g_pb_words_prog += n_prog;
    g_pb_words_other += n_other;
    return words;
}

/* dah2 IDXREF: may D3D send index runs by reference (the private command
 * subchannel 7 / 0x1FF8 that only the executor understands)? */
int nv2a_pb_idxref_ok(void)
{
    if (s_exec_enabled < 0)
        s_exec_enabled = getenv("RECOMP_PB_EXEC") != NULL;
    return s_exec_enabled > 0;
}

void nv2a_pb_scan(uint32_t start_va, uint32_t end_va)
{
    uint32_t words, jumps = 0, unknown = 0;

    if (s_exec_enabled < 0)
        s_exec_enabled = getenv("RECOMP_PB_EXEC") != NULL;
    static int scan = -1;
    if (scan < 0)
        scan = getenv("RECOMP_PB_SCAN") != NULL;
    if (!(scan || s_exec_enabled) || end_va <= start_va)
        return;
    if (end_va - start_va > 0x400000u)        /* a sane single-frame bound */
        end_va = start_va + 0x400000u;

    {
#if defined(__vita__)
        /* build 97: the microsecond clock as it is (no timespec round trip) */
        const uint64_t t0 = sceKernelGetProcessTimeWide();
        g_gpu_phase = 1;
        words = pb_walk(start_va, end_va, 0, &jumps, &unknown);
        g_gpu_phase = 0;
        g_pb_busy_us += sceKernelGetProcessTimeWide() - t0;
#else
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        g_gpu_phase = 1;
        words = pb_walk(start_va, end_va, 0, &jumps, &unknown);
        g_gpu_phase = 0;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        g_pb_busy_us += (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000000LL
                                   + (t1.tv_nsec - t0.tv_nsec) / 1000);
#endif
    }

    s_tot_words += words;
    s_tot_unknown += unknown;
    s_tot_jumps += jumps;
    s_tot_segments++;
}

/* Execute from start_va to put_va the way PFIFO does: follow top-level JUMPs.
 *
 * The ring wraps with a JUMP back to its start, and the JUMP sits wherever D3D
 * ran out of room -- not at any PUT the title ever published. Guessing the end
 * of the ring from the highest PUT seen dropped every command between that PUT
 * and the JUMP, one stretch per lap; a GET_REPORT lost that way left DAH2
 * polling a visibility test forever. */
void nv2a_pb_run(uint32_t start_va, uint32_t put_va)
{
    uint32_t cur = start_va;
    int iter;
    for (iter = 0; iter < 8 && cur != put_va; iter++) {
        uint32_t end = put_va > cur ? put_va : cur + 0x400000u;
        s_jump_target = 0;
        nv2a_pb_scan(cur, end);
        if (!s_jump_target)
            break;                            /* reached PUT */
        cur = s_jump_target;
    }
}
