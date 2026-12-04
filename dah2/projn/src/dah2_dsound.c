/*
 * DAH2 - DirectSound HLE.
 *
 * Replaces the 39 DSOUND (XDK 5849) entry points the game calls directly,
 * plus the XMediaObject vtable of stream objects, with host code. Sound
 * buffers and streams become voices of the host mixer (dah2_audio.c), which
 * plays them on sceAudioOut (Vita) or SDL (PC).
 *
 * Why HLE rather than the MCPX APU model: the Vita has no use for an APU/DSP
 * emulation, and without one DirectSoundCreate half-initialises and the game
 * hangs inside IDirectSound_DownloadEffectsImage spinning on a DSP doorbell.
 *
 * What the game does with it (measured): every sound effect is a buffer
 * created for one play -- Xbox ADPCM, mostly 3D, mono 20-22 kHz -- whose
 * pitch, volume and position are updated each frame until GetStatus says it
 * finished, then released. Music and speech are ADPCM streams of 64 KB
 * packets. The listener never moves: positions arrive listener-relative,
 * +x right and +y ahead.
 *
 * Calling convention: every entry here is stdcall; on entry g_esp points at
 * the guest return address and the callee pops return address + args.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "recomp_types.h"
#include "dah2_audio.h"

/* the sampling profiler names the entry point running (as dah2_math.c) */
#if defined(RECOMP_CTX_REG) && !defined(RECOMP_NO_PROF_HOOKS)
#define NPROF(va) (g_recomp_ctx->r_cur = (uint32_t)(va))
#else
#define NPROF(va) ((void)0)
#endif

typedef void (*recomp_func_t)(void);
extern recomp_func_t recomp_lookup(uint32_t xbox_va);
extern uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

#define ARG(n)   MEM32(g_esp + 4 + 4 * (n))
#define RET(nargs, value) do { g_eax = (uint32_t)(value); g_esp += 4 + 4 * (nargs); } while (0)

#define XMEDIAPACKET_STATUS_SUCCESS  0x00000000u
#define XMEDIAPACKET_STATUS_PENDING  0x8000000Au
#define XMEDIAPACKET_STATUS_FLUSHED  0x80004004u
#define DSBSTATUS_PLAYING            0x00000001u
#define DSBSTATUS_LOOPING            0x00000004u
#define DSBPLAY_LOOPING              0x00000001u
#define DSBPLAY_FROMSTART            0x00000002u
#define DSBCAPS_CTRL3D               0x00000010u

static int s_log = 1;
/* DAH2_DSOUND_TRACE: every stream operation, with the time and caller. */
static int s_trace = -1;
#define TRACE(...) do { if (s_trace < 0) s_trace = getenv("DAH2_DSOUND_TRACE") != NULL; \
    if (s_trace) fprintf(stderr, "[DSTR] %8.3f " __VA_ARGS__); } while (0)
static double now_s(void);
#define LOGN(n, ...) do { static int _c; if (s_log && _c++ < (n)) fprintf(stderr, "[DSND] " __VA_ARGS__); } while (0)

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static float argf(int n) { uint32_t u = ARG(n); float f; memcpy(&f, &u, 4); return f; }

/* ---------------------------------------------------------------------
 * Guest objects. Layout (all dwords):
 *   +0 vtable VA   +4 refcount   +8 kind   +12 callback   +16 context
 *   +20 bytes/sec  +24 status (no voice)   +28 data VA   +32 data size
 *   +40 voice id + 1 (0: none)   +44 stream packets already completed
 * ------------------------------------------------------------------- */
enum { KIND_DS = 1, KIND_BUFFER = 2, KIND_STREAM = 3 };
#define OBJ_SIZE 64u
#define VOICE(o) ((int)MEM32((o) + 40) - 1)

/* Synthetic code VAs for host-implemented vtable methods. 0xFE400000 lies
 * between the kernel thunk range (0xFE000000) and the MCPX aperture
 * (0xFE800000); nothing in the title executes or reads there. */
#define SYN_BASE   0xFE400000u
#define SYN_STRIDE 0x10u
#define SYN_MAX    64

static recomp_func_t s_syn[SYN_MAX];
static uint32_t s_vt_stream, s_vt_generic, s_effect_desc, s_effect_scratch;

/* --- pending stream packets ------------------------------------------- */
typedef struct {
    uint32_t stream, packet_va;
    uint32_t completed_ptr, status_ptr, event, context, size;
    double   due;               /* only for a stream with no voice */
} Pending;
#define MAX_PENDING 1024
static Pending s_pend[MAX_PENDING];
static int s_npend;
/* per-stream play clock for voiceless streams */
#define MAX_STREAMS 256
static struct { uint32_t va; double busy_until; } s_clock[MAX_STREAMS];

static double *stream_clock(uint32_t va)
{
    int i, free_i = -1;
    for (i = 0; i < MAX_STREAMS; i++) {
        if (s_clock[i].va == va) return &s_clock[i].busy_until;
        if (!s_clock[i].va && free_i < 0) free_i = i;
    }
    if (free_i < 0) free_i = 0;
    s_clock[free_i].va = va;
    s_clock[free_i].busy_until = 0;
    return &s_clock[free_i].busy_until;
}

/* Call a guest stdcall function from host code. */
static void guest_stdcall(uint32_t fn, int nargs, const uint32_t *args)
{
    uint32_t sv_ebx = g_ebx, sv_esi = g_esi, sv_edi = g_edi, sv_ebp = g_ebp;
    uint32_t sv_eax = g_eax, sv_ecx = g_ecx, sv_edx = g_edx;
    uint32_t esp_after;
    recomp_func_t f;
    int i;

    for (i = nargs - 1; i >= 0; i--) { g_esp -= 4; MEM32(g_esp) = args[i]; }
    esp_after = g_esp;
    g_esp -= 4; MEM32(g_esp) = 0xFE4FFFF0u;      /* fake return address */
    f = recomp_lookup(fn);
    if (f) f();
    else LOGN(8, "callback 0x%08X not found\n", fn);
    g_esp = esp_after + 4u * (uint32_t)nargs;    /* stdcall: callee popped args */
    g_ebx = sv_ebx; g_esi = sv_esi; g_edi = sv_edi; g_ebp = sv_ebp;
    g_eax = sv_eax; g_ecx = sv_ecx; g_edx = sv_edx;
}

/* build 116: how often packet completions reach the game (each a chance for it to queue more) */
static uint32_t s_dl_calls, s_dl_maxgap_ms, s_proc_in_cb, s_proc_out;
static int s_in_cb;
static double s_dl_last;
static void complete_packet(const Pending *p, uint32_t status)
{
    TRACE("complete stream %08X packet ctx %08X status %08X\n", now_s(), p->stream, p->context, status);
    if (p->completed_ptr) MEM32(p->completed_ptr) = status ? 0 : p->size;
    if (p->status_ptr)    MEM32(p->status_ptr) = status;
    if (p->event)         LOGN(4, "packet completion event 0x%08X not signalled (TODO)\n", p->event);
    {
        uint32_t cb = MEM32(p->stream + 12);
        if (cb) {
            uint32_t a[3] = { MEM32(p->stream + 16), p->context, status };
            s_in_cb++;
            guest_stdcall(cb, 3, a);
            s_in_cb--;
        }
    }
}

/* Complete the packets that have played: for a stream with a voice, as many
 * of its oldest as the mixer has finished; for one without, by the clock.
 * flush_stream: complete all of that stream's packets as flushed. Order is
 * preserved, and callbacks run here -- on the game thread -- never on the
 * mixer's. */
void dah2_dsound_stats(uint32_t *calls, uint32_t *maxgap_ms, uint32_t *in_cb, uint32_t *outside)
{
    *calls = s_dl_calls; *maxgap_ms = s_dl_maxgap_ms; *in_cb = s_proc_in_cb; *outside = s_proc_out;
    s_dl_calls = s_dl_maxgap_ms = s_proc_in_cb = s_proc_out = 0;
}
static void deliver(double t, uint32_t flush_stream)
{
    int i, j = 0, nd = 0;
    static Pending done[MAX_PENDING];
    static struct { uint32_t stream, quota; } q[64];
    int nq = 0;
    if (s_dl_last > 0.0 && t > s_dl_last) {
        const uint32_t g = (uint32_t)((t - s_dl_last) * 1000.0);
        if (g > s_dl_maxgap_ms) s_dl_maxgap_ms = g;
    }
    s_dl_last = t;
    s_dl_calls++;
    for (i = 0; i < s_npend; i++) {
        uint32_t st = s_pend[i].stream;
        int fl = flush_stream && st == flush_stream, take = 0, k;
        if (fl)
            take = 1;
        else if (VOICE(st) >= 0) {
            for (k = 0; k < nq && q[k].stream != st; k++) ;
            if (k == nq && nq < 64) {
                uint32_t d = dah2_voice_done(VOICE(st));
                q[nq].stream = st;
                q[nq].quota = d - MEM32(st + 44);
                nq++;
            }
            if (k < nq && q[k].quota) {
                q[k].quota--;
                MEM32(st + 44)++;
                take = 1;
            }
        } else
            take = s_pend[i].due <= t;
        if (take) {
            done[nd] = s_pend[i];
            done[nd].due = fl ? -1.0 : 0.0;
            nd++;
        } else
            s_pend[j++] = s_pend[i];
    }
    s_npend = j;
    for (i = 0; i < nd; i++)
        complete_packet(&done[i], done[i].due < 0 ? XMEDIAPACKET_STATUS_FLUSHED
                                                  : XMEDIAPACKET_STATUS_SUCCESS);
}

static void stream_flush(uint32_t o)
{
    int v = VOICE(o);
    if (v >= 0) {
        dah2_stream_flush(v);
        MEM32(o + 44) = dah2_voice_done(v);
    }
    deliver(now_s(), o);
    *stream_clock(o) = 0;
}

static void obj_release_voice(uint32_t o)
{
    int v = VOICE(o);
    if (MEM32(o + 8) == KIND_STREAM)
        stream_flush(o);
    if (v >= 0) {
        dah2_voice_free(v);
        MEM32(o + 40) = 0;
    }
}

/* --- XMediaObject vtable (stream) ------------------------------------- */
static void vt_AddRef(void)  { uint32_t o = ARG(0); MEM32(o + 4)++; RET(1, MEM32(o + 4)); }
static void vt_Release(void)
{
    uint32_t o = ARG(0);
    TRACE("Release stream %08X (refs %u)\n", now_s(), o, MEM32(o + 4));
    if (MEM32(o + 4) && !--MEM32(o + 4))
        obj_release_voice(o);
    RET(1, MEM32(o + 4));
}
static void vt_GetInfo(void)
{
    uint32_t info = ARG(1);
    if (info) { MEM32(info) = 0; MEM32(info + 4) = 0; MEM32(info + 8) = 0; MEM32(info + 12) = 0; }
    RET(2, 0);
}
/* IDirectSoundStream::GetStatus. The title reads more than "accepts
 * input": it checks DSSTREAMSTATUS_PLAYING to decide whether a stream it
 * started is still going, and a stream that never reported playing was
 * flushed and released after its first packets -- every piece of music
 * and every line of dialogue cut off before it was heard. */
#define DSSTREAMSTATUS_READY    0x00000001u
#define DSSTREAMSTATUS_PLAYING  0x00010000u
#define DSSTREAMSTATUS_PAUSED   0x00020000u
#define DSSTREAMSTATUS_STARVED  0x00040000u
static void vt_GetStatus(void)
{
    NPROF(0xFE400F03u);   /* XMediaObject method (profiler name) */
    uint32_t o = ARG(0), p = ARG(1), st = 0, maxp;
    int i, n = 0;
    if (s_npend) deliver(now_s(), 0);
    for (i = 0; i < s_npend; i++)
        if (s_pend[i].stream == o) n++;
    maxp = o ? MEM32(o + 48) : 0;
    if (!maxp) maxp = 1;
    if ((uint32_t)n < maxp) st |= DSSTREAMSTATUS_READY;
    if (o && MEM32(o + 52)) st |= DSSTREAMSTATUS_PAUSED;
    else if (n) st |= DSSTREAMSTATUS_PLAYING;
    else st |= DSSTREAMSTATUS_STARVED;
    TRACE("GetStatus stream %08X -> %08X (%d pending, ret %08X)\n", now_s(), o, st, n, MEM32(g_esp));
    if (p) MEM32(p) = st;
    RET(2, 0);
}
static void vt_Process(void)
{
    NPROF(0xFE400F04u);   /* XMediaObject method (profiler name) */
    uint32_t o = ARG(0), in = ARG(1);
    if (in) {
        Pending p;
        if (s_in_cb) s_proc_in_cb++; else s_proc_out++;
        int v = VOICE(o);
        p.stream = o; p.packet_va = in;
        p.size = MEM32(in + 4);
        p.completed_ptr = MEM32(in + 8);
        p.status_ptr = MEM32(in + 12);
        p.event = MEM32(in + 16);
        p.context = MEM32(in + 24);
        p.due = 0;
        TRACE("Process stream %08X voice %d: %u bytes from %08X, cb %08X ctx %08X ev %08X status %08X done %08X (ret %08X)\n",
              now_s(), o, v, p.size, MEM32(in), MEM32(o + 12), p.context, p.event, p.status_ptr, p.completed_ptr, MEM32(g_esp));
        if (p.status_ptr) MEM32(p.status_ptr) = XMEDIAPACKET_STATUS_PENDING;
        if (p.completed_ptr) MEM32(p.completed_ptr) = 0;
        if (v >= 0 && dah2_stream_queue(v, (const uint8_t *)XBOX_PTR(MEM32(in)), p.size) != 0) {
            LOGN(4, "stream 0x%08X: packet queue full, skipping a packet\n", o);
            complete_packet(&p, XMEDIAPACKET_STATUS_SUCCESS);
        } else {
            if (v < 0) {                           /* no voice: complete on the clock */
                double *clk = stream_clock(o), t = now_s();
                uint32_t bps = MEM32(o + 20);
                if (*clk < t) *clk = t;
                *clk += bps ? (double)p.size / bps : 0.02;
                p.due = *clk;
            }
            if (s_npend < MAX_PENDING) s_pend[s_npend++] = p;
            else complete_packet(&p, XMEDIAPACKET_STATUS_SUCCESS);
        }
    }
    RET(3, 0);
}
static void vt_Discontinuity(void) { TRACE("Discontinuity stream %08X\n", now_s(), ARG(0)); RET(1, 0); }
static void vt_Flush(void)
{
    NPROF(0xFE400F06u);   /* XMediaObject method (profiler name) */
    TRACE("Flush stream %08X (ret %08X)\n", now_s(), ARG(0), MEM32(g_esp));
    stream_flush(ARG(0));
    RET(1, 0);
}
static void vt_unknown(void)
{
    TRACE("unknown vtable method (ret %08X, this %08X)\n", now_s(), MEM32(g_esp), ARG(0));
    /* Unknown slot: arg count unknown, so pop only `this`. Loud on purpose. */
    LOGN(16, "unknown vtable method called (ret 0x%08X, this 0x%08X)\n", MEM32(g_esp), ARG(0));
    RET(1, 0);
}

static uint32_t syn_register(recomp_func_t f)
{
    static int n;
    if (n >= SYN_MAX) return 0;
    s_syn[n] = f;
    return SYN_BASE + SYN_STRIDE * (uint32_t)(n++);
}

recomp_func_t dah2_lookup_manual(uint32_t va)
{
    if (va >= SYN_BASE && va < SYN_BASE + SYN_STRIDE * SYN_MAX && !((va - SYN_BASE) % SYN_STRIDE))
        return s_syn[(va - SYN_BASE) / SYN_STRIDE];
    return (recomp_func_t)0;
}

static void ds_init(void)
{
    static int done;
    uint32_t i;
    if (done) return;
    done = 1;
    s_vt_stream  = xbox_HeapAlloc(32 * 4, 16);
    s_vt_generic = xbox_HeapAlloc(32 * 4, 16);
    {
        uint32_t unk = syn_register(vt_unknown);
        for (i = 0; i < 32; i++) { MEM32(s_vt_stream + 4 * i) = unk; MEM32(s_vt_generic + 4 * i) = unk; }
        MEM32(s_vt_stream + 0)  = syn_register(vt_AddRef);
        MEM32(s_vt_stream + 4)  = syn_register(vt_Release);
        MEM32(s_vt_stream + 8)  = syn_register(vt_GetInfo);
        MEM32(s_vt_stream + 12) = syn_register(vt_GetStatus);
        MEM32(s_vt_stream + 16) = syn_register(vt_Process);
        MEM32(s_vt_stream + 20) = syn_register(vt_Discontinuity);
        MEM32(s_vt_stream + 24) = syn_register(vt_Flush);
        MEM32(s_vt_generic + 0) = MEM32(s_vt_stream + 0);
        MEM32(s_vt_generic + 4) = MEM32(s_vt_stream + 4);
    }
    /* Fake effects-image descriptor: 32 effect maps whose segment pointers
     * all land in one zeroed scratch block, so a title poking effect state
     * writes harmless memory instead of page 0. */
    s_effect_scratch = xbox_HeapAlloc(0x10000, 16);
    s_effect_desc = xbox_HeapAlloc(8 + 32 * 32, 16);
    memset((void *)XBOX_PTR(s_effect_scratch), 0, 0x10000);
    MEM32(s_effect_desc) = 32;
    MEM32(s_effect_desc + 4) = 0x10000;
    for (i = 0; i < 32; i++) {
        uint32_t m = s_effect_desc + 8 + 32 * i;
        MEM32(m + 0) = s_effect_scratch;  MEM32(m + 4) = 0x100;
        MEM32(m + 8) = s_effect_scratch;  MEM32(m + 12) = 0x1000;
        MEM32(m + 16) = s_effect_scratch; MEM32(m + 20) = 0x1000;
        MEM32(m + 24) = s_effect_scratch; MEM32(m + 28) = 0x1000;
    }
}

static uint32_t new_obj(int kind)
{
    uint32_t o;
    ds_init();
    o = xbox_HeapAlloc(OBJ_SIZE, 16);
    memset((void *)XBOX_PTR(o), 0, OBJ_SIZE);
    MEM32(o + 0) = kind == KIND_STREAM ? s_vt_stream : s_vt_generic;
    MEM32(o + 4) = 1;
    MEM32(o + 8) = (uint32_t)kind;
    return o;
}

/* A voice for a WAVEFORMATEX; mixbins give a 2D voice its left/right. */
static float db_gain(int32_t hdb)
{
    return hdb >= 0 ? 1.0f : hdb <= -10000 ? 0.0f : powf(10.0f, (float)hdb / 2000.0f);
}

static void apply_mixbins(int v, uint32_t mixbins);
static void attach_voice(uint32_t o, int is_stream, uint32_t wfx, uint32_t flags, uint32_t mixbins)
{
    int v;
    if (!wfx)
        return;
    v = dah2_voice_new(is_stream, MEM16(wfx), MEM16(wfx + 2), MEM32(wfx + 4), MEM16(wfx + 14), MEM16(wfx + 12));
    if (v < 0) {
        LOGN(8, "no voice for format %04X (%u ch, %u Hz): silent\n", MEM16(wfx), MEM16(wfx + 2), MEM32(wfx + 4));
        return;
    }
    MEM32(o + 40) = (uint32_t)v + 1;
    MEM32(o + 44) = 0;
    if (flags & DSBCAPS_CTRL3D)
        dah2_voice_3d(v, 1);
    else
        apply_mixbins(v, mixbins);
}

static void apply_mixbins(int v, uint32_t mixbins)
{
    if (mixbins && MEM32(mixbins) && MEM32(mixbins) <= 16 && MEM32(mixbins + 4)) {
        /* DSMIXBINS { count, pairs[] { bin, volume } }: speaker bins only
         * (0 FL, 1 FR, 2 C, 4 BL, 5 BR); effect sends are left out. */
        uint32_t n = MEM32(mixbins), pairs = MEM32(mixbins + 4), i;
        float l = 0.0f, r = 0.0f;
        int any = 0;
        for (i = 0; i < n; i++) {
            uint32_t bin = MEM32(pairs + 8 * i);
            float g = db_gain((int32_t)MEM32(pairs + 8 * i + 4));
            switch (bin) {
            case 0: case 4: l += g; any = 1; break;
            case 1: case 5: r += g; any = 1; break;
            case 2: l += 0.707f * g; r += 0.707f * g; any = 1; break;
            default: break;
            }
        }
        {   /* build 120, DAH2_AUDIO_STARTLOG: the bins a 2D voice is sent to (none of them speakers: it is
             * left at full volume, where the Xbox would only have it in the effect sends) */
            static int sl = -1;
            if (sl < 0) sl = getenv("DAH2_AUDIO_STARTLOG") != NULL;
            if (sl) {
                char b[160]; int o = 0;
                for (i = 0; i < n && o < 140; i++)
                    o += snprintf(b + o, sizeof b - (size_t)o, " %u:%d", MEM32(pairs + 8 * i), (int32_t)MEM32(pairs + 8 * i + 4));
                fprintf(stderr, "[AMIX] voice %d bins%s%s\n", v, b, any ? "" : " (no speaker bin)");
            }
        }
        if (any)
            dah2_voice_mix2d(v, l > 1.0f ? 1.0f : l, r > 1.0f ? 1.0f : r);
    }
}

/* --- flat API ----------------------------------------------------------- */
#define FLAT_OK(addr, nargs) void sub_##addr(void) { RET(nargs, 0); }

void sub_00265452(void)                 /* DirectSoundCreate(guid, ppDS, unused) */
{ NPROF(0x00265452u);
    uint32_t pp = ARG(1), o = new_obj(KIND_DS);
    if (pp) MEM32(pp) = o;
    dah2_audio_start();
    LOGN(2, "DirectSoundCreate -> 0x%08X\n", o);
    RET(3, 0);
}
static uint32_t create_buffer(uint32_t d)
{
    uint32_t o = new_obj(KIND_BUFFER);
    if (d) {   /* DSBUFFERDESC { size, flags, bytes, lpwfx, lpMixBins, inputMixBin } */
        uint32_t bytes = MEM32(d + 8);
        attach_voice(o, 0, MEM32(d + 12), MEM32(d + 4), MEM32(d + 16));
        if (bytes && bytes < 0x1000000) {
            /* DirectSound owns this buffer's memory (Bink's ring buffer,
             * written through Lock); 0 means the title supplies it later. */
            uint32_t mem = xbox_HeapAlloc(bytes, 32);
            if (mem) {
                memset((void *)XBOX_PTR(mem), 0, bytes);
                MEM32(o + 28) = mem;
                MEM32(o + 32) = bytes;
                if (VOICE(o) >= 0)
                    dah2_voice_set_data(VOICE(o), (const uint8_t *)XBOX_PTR(mem), bytes);
            }
        }
    }
    return o;
}
void sub_00265499(void)                 /* DirectSoundCreateBuffer(pdsbd, ppBuffer) */
{ NPROF(0x00265499u);
    uint32_t d = ARG(0), pp = ARG(1), o = create_buffer(d);
    if (pp) MEM32(pp) = o;
    RET(2, 0);
}
void sub_002651FA(void)                 /* IDirectSound_CreateSoundBuffer(this, pdsbd, ppBuffer, unk) */
{ NPROF(0x002651FAu);
    uint32_t d = ARG(1), pp = ARG(2), o = create_buffer(d);
    if (pp) MEM32(pp) = o;
    RET(4, 0);
}
void sub_002654F0(void)                 /* DirectSoundCreateStream(pdssd, ppStream) */
{ NPROF(0x002654F0u);
    uint32_t d = ARG(0), pp = ARG(1), o = new_obj(KIND_STREAM);
    if (d) {   /* DSSTREAMDESC { flags, maxPackets, lpwfx, callback, context, lpMixBins } */
        uint32_t wfx = MEM32(d + 8);
        MEM32(o + 48) = MEM32(d + 4);               /* dwMaxAttachedPackets */
        MEM32(o + 12) = MEM32(d + 12);              /* lpfnCallback */
        MEM32(o + 16) = MEM32(d + 16);              /* lpvContext   */
        if (wfx) MEM32(o + 20) = MEM32(wfx + 8);    /* nAvgBytesPerSec */
        attach_voice(o, 1, wfx, MEM32(d), MEM32(d + 20));
        TRACE("CreateStream %08X: flags %08X maxpkts %u fmt %04X ch %u rate %u align %u bits %u cb %08X voice %d (ret %08X)\n",
              now_s(), o, MEM32(d), MEM32(d + 4), wfx ? MEM16(wfx) : 0, wfx ? MEM16(wfx + 2) : 0, wfx ? MEM32(wfx + 4) : 0,
              wfx ? MEM16(wfx + 12) : 0, wfx ? MEM16(wfx + 14) : 0, MEM32(d + 12), VOICE(o), MEM32(g_esp));
    }
    if (pp) MEM32(pp) = o;
    RET(2, 0);
}
void sub_00263996(void)                 /* DirectSoundDoWork() */
{ NPROF(0x00263996u);
    if (s_npend) deliver(now_s(), 0);
    RET(0, 0);
}
void sub_00263796(void)                 /* IDirectSound_DownloadEffectsImage(this, img, size, loc, ppDesc) */
{ NPROF(0x00263796u);
    uint32_t pp = ARG(4);
    ds_init();
    if (pp) MEM32(pp) = s_effect_desc;
    LOGN(2, "DownloadEffectsImage(%u bytes) -> fake desc 0x%08X\n", ARG(2), s_effect_desc);
    RET(5, 0);
}
void sub_00262601(void) { NPROF(0x00262601u); uint32_t o = ARG(0); if (o && MEM32(o + 4)) MEM32(o + 4)--; RET(1, o ? MEM32(o + 4) : 0); } /* IDirectSound_Release */
void sub_0026261C(void)                 /* IDirectSoundBuffer_Release */
{ NPROF(0x0026261Cu);
    uint32_t o = ARG(0);
    if (o && MEM32(o + 4) && !--MEM32(o + 4))
        obj_release_voice(o);
    RET(1, o ? MEM32(o + 4) : 0);
}
void sub_00263861(void)                 /* IDirectSoundBuffer_Play(this, r1, r2, flags) */
{ NPROF(0x00263861u);
    uint32_t o = ARG(0), fl = ARG(3);
    if (o) {
        if (VOICE(o) >= 0)
            dah2_voice_play(VOICE(o), (fl & DSBPLAY_LOOPING) != 0, (fl & DSBPLAY_FROMSTART) != 0);
        MEM32(o + 24) = (fl & DSBPLAY_LOOPING) ? (DSBSTATUS_PLAYING | DSBSTATUS_LOOPING) : 0;
    }
    RET(4, 0);
}
static void buffer_stop(uint32_t o)
{
    if (!o) return;
    if (VOICE(o) >= 0) dah2_voice_stop(VOICE(o));
    MEM32(o + 24) = 0;
}
void sub_00263885(void) { NPROF(0x00263885u); buffer_stop(ARG(0)); RET(1, 0); }   /* Buffer_Stop */
void sub_0026389D(void) { NPROF(0x0026389Du); buffer_stop(ARG(0)); RET(4, 0); }   /* Buffer_StopEx(this, rt64, flags) */
void sub_002638DD(void)                 /* IDirectSoundBuffer_GetStatus(this, pdwStatus) */
{ NPROF(0x002638DDu);
    uint32_t o = ARG(0), p = ARG(1), st = 0;
    if (o)
        st = VOICE(o) >= 0 ? (uint32_t)dah2_voice_playing(VOICE(o)) == 3 ? DSBSTATUS_PLAYING | DSBSTATUS_LOOPING
                                    : (uint32_t)dah2_voice_playing(VOICE(o))
                           : MEM32(o + 24);
    if (p) MEM32(p) = st;
    RET(2, 0);
}
void sub_002649CB(void)                 /* IDirectSoundBuffer_SetBufferData(this, data, bytes) */
{ NPROF(0x002649CBu);
    uint32_t o = ARG(0);
    if (o) {
        MEM32(o + 28) = ARG(1); MEM32(o + 32) = ARG(2);
        if (VOICE(o) >= 0)
            dah2_voice_set_data(VOICE(o), ARG(1) ? (const uint8_t *)XBOX_PTR(ARG(1)) : NULL, ARG(1) ? ARG(2) : 0);
    }
    RET(3, 0);
}

/* Parameters: the same for a buffer and a stream (both are voices). */
static void p_volume(void)    { uint32_t o = ARG(0); if (o && MEM32(o + 8) == KIND_STREAM) TRACE("SetVolume stream %08X %d\n", now_s(), o, (int32_t)ARG(1));
                                if (o && VOICE(o) >= 0) dah2_voice_volume(VOICE(o), (int32_t)ARG(1)); RET(2, 0); }
static void p_pitch(void)     { uint32_t o = ARG(0); if (o && VOICE(o) >= 0) dah2_voice_pitch(VOICE(o), (int32_t)ARG(1)); RET(2, 0); }
static void p_frequency(void) { uint32_t o = ARG(0); if (o && VOICE(o) >= 0) dah2_voice_frequency(VOICE(o), ARG(1)); RET(2, 0); }
static void p_pause(void)     { uint32_t o = ARG(0); if (o && MEM32(o + 8) == KIND_STREAM) { TRACE("Pause stream %08X %u\n", now_s(), o, ARG(1)); MEM32(o + 52) = ARG(1) & 1; }
                                if (o && VOICE(o) >= 0) dah2_voice_pause(VOICE(o), (ARG(1) & 1) != 0); RET(2, 0); }
static void p_maxdist(void)   { uint32_t o = ARG(0); if (o && VOICE(o) >= 0) dah2_voice_distances(VOICE(o), -1.0f, argf(1)); RET(3, 0); }
static void p_mindist(void)   { uint32_t o = ARG(0); if (o && VOICE(o) >= 0) dah2_voice_distances(VOICE(o), argf(1), -1.0f); RET(3, 0); }
static void p_position(void)  { uint32_t o = ARG(0); if (o && VOICE(o) >= 0) dah2_voice_position(VOICE(o), argf(1), argf(2), argf(3)); RET(5, 0); }
static void p_rolloff(void)
{
    uint32_t o = ARG(0), pts = ARG(1), n = ARG(2), i;
    if (o && VOICE(o) >= 0 && pts) {
        float c[16];
        if (n > 16) n = 16;
        for (i = 0; i < n; i++) { uint32_t u = MEM32(pts + 4 * i); memcpy(&c[i], &u, 4); }
        dah2_voice_rolloff(VOICE(o), c, (int)n);
    }
    RET(4, 0);
}

void sub_002637D5(void) { NPROF(0x002637D5u); p_volume(); }      /* IDirectSoundBuffer_SetVolume */
void sub_002637F1(void) { NPROF(0x002637F1u); p_pitch(); }       /* IDirectSoundBuffer_SetPitch */
FLAT_OK(0026380D, 2)                         /* IDirectSoundBuffer_SetEG */
FLAT_OK(00263829, 2)                         /* IDirectSoundBuffer_SetHeadroom (always 0 here) */
void sub_002638C1(void) { NPROF(0x002638C1u); p_pause(); }       /* IDirectSoundBuffer_Pause */
void sub_00263965(void) { NPROF(0x00263965u); p_volume(); }      /* IDirectSoundStream_SetVolume */
void sub_0026396A(void) { NPROF(0x0026396Au); p_pitch(); }       /* IDirectSoundStream_SetPitch */
FLAT_OK(0026396F, 2)                         /* IDirectSoundStream_SetEG */
FLAT_OK(00263974, 2)                         /* IDirectSoundStream_SetHeadroom */
void sub_00263979(void) { NPROF(0x00263979u); p_pause(); }       /* IDirectSoundStream_Pause */
void sub_002642F6(void) { NPROF(0x002642F6u); p_frequency(); }   /* IDirectSoundBuffer_SetFrequency */
void sub_0026432E(void) { NPROF(0x0026432Eu); p_maxdist(); }     /* IDirectSoundBuffer_SetMaxDistance */
void sub_00264352(void) { NPROF(0x00264352u); p_mindist(); }     /* IDirectSoundBuffer_SetMinDistance */
void sub_00264376(void) { NPROF(0x00264376u); p_position(); }    /* IDirectSoundBuffer_SetPosition */
FLAT_OK(002643AB, 5)                         /* IDirectSoundBuffer_SetVelocity */
void sub_002643E0(void) { NPROF(0x002643E0u); p_rolloff(); }     /* IDirectSoundBuffer_SetRolloffCurve */
void sub_00264404(void) { NPROF(0x00264404u); p_frequency(); }   /* IDirectSoundStream_SetFrequency */
void sub_00264409(void) { NPROF(0x00264409u); p_maxdist(); }     /* IDirectSoundStream_SetMaxDistance */
void sub_00264421(void) { NPROF(0x00264421u); p_mindist(); }     /* IDirectSoundStream_SetMinDistance */
void sub_00264439(void) { NPROF(0x00264439u); p_position(); }    /* IDirectSoundStream_SetPosition */
FLAT_OK(00264462, 5)                         /* IDirectSoundStream_SetVelocity */
void sub_0026448B(void) { NPROF(0x0026448Bu); p_rolloff(); }     /* IDirectSoundStream_SetRolloffCurve */
FLAT_OK(00262632, 0)                         /* DirectSoundUseFullHRTF */
FLAT_OK(00264EA6, 1)                         /* IDirectSound_CommitDeferredSettings */
FLAT_OK(0026521E, 3)                         /* IDirectSound_SetDopplerFactor */
FLAT_OK(00265242, 8)                         /* IDirectSound_SetOrientation (fixed: +y ahead) */
FLAT_OK(0026528C, 3)                         /* IDirectSound_SetI3DL2Listener */

/* --- what Bink's audio uses ---------------------------------------------- */
void sub_00264312(void)                 /* IDirectSoundBuffer_SetMixBins(this, pMixBins) */
{ NPROF(0x00264312u);
    uint32_t o = ARG(0);
    if (o && VOICE(o) >= 0) apply_mixbins(VOICE(o), ARG(1));
    RET(2, 0);
}
void sub_00263845(void)                 /* IDirectSoundBuffer_SetMixBinVolumes(this, pMixBins) */
{ NPROF(0x00263845u);
    uint32_t o = ARG(0);
    if (o && VOICE(o) >= 0) apply_mixbins(VOICE(o), ARG(1));
    RET(2, 0);
}
void sub_002638F9(void)                 /* IDirectSoundBuffer_GetCurrentPosition(this, pPlay, pWrite) */
{ NPROF(0x002638F9u);
    uint32_t o = ARG(0), pp = ARG(1), pw = ARG(2), play = 0, size = o ? MEM32(o + 32) : 0;
    if (o && VOICE(o) >= 0) play = dah2_voice_get_cursor(VOICE(o));
    if (pp) MEM32(pp) = play;
    if (pw) MEM32(pw) = size ? (play + 2048u) % size : play;   /* a little ahead, as the hardware's */
    RET(3, 0);
}
void sub_00263919(void)                 /* IDirectSoundBuffer_SetCurrentPosition(this, dwPlay) */
{ NPROF(0x00263919u);
    uint32_t o = ARG(0);
    if (o && VOICE(o) >= 0) dah2_voice_set_cursor(VOICE(o), ARG(1));
    RET(2, 0);
}
void sub_00263935(void)                 /* IDirectSoundBuffer_Lock(this, off, bytes, pp1, pb1, pp2, pb2, flags) */
{ NPROF(0x00263935u);
    uint32_t o = ARG(0), off = ARG(1), bytes = ARG(2), pp1 = ARG(3), pb1 = ARG(4), pp2 = ARG(5), pb2 = ARG(6);
    uint32_t fl = ARG(7), base = o ? MEM32(o + 28) : 0, size = o ? MEM32(o + 32) : 0;
    uint32_t n1 = 0, n2 = 0, p1 = 0, p2 = 0;
    if (base && size) {
        if (fl & 1) {                                  /* DSBLOCK_FROMWRITECURSOR */
            uint32_t play = VOICE(o) >= 0 ? dah2_voice_get_cursor(VOICE(o)) : 0;
            off = (play + 2048u) % size;
        }
        if (fl & 2) { off = 0; bytes = size; }        /* DSBLOCK_ENTIREBUFFER */
        off %= size;
        if (bytes > size) bytes = size;
        p1 = base + off;
        n1 = bytes <= size - off ? bytes : size - off;
        if (n1 < bytes) { p2 = base; n2 = bytes - n1; }
    }
    if (pp1) MEM32(pp1) = p1;
    if (pb1) MEM32(pb1) = n1;
    if (pp2) MEM32(pp2) = p2;
    if (pb2) MEM32(pb2) = n2;
    RET(8, 0);
}
