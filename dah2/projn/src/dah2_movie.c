/*
 * DAH2 Bink movies through the Vita's hardware video decoder.
 *
 * The title plays its full-screen movies (intro, cut-scenes, credits) with
 * the Bink library linked into the XBE. Translated, that decoder is far too
 * slow on the Vita, so the movies are converted once on the user's PC
 * (dah2_extract.py --movies: intro.bik -> intro.mp4, H.264 + AAC) and played
 * here with sceAvPlayer, which decodes in hardware.
 *
 * The game's movie player (0x001A84F0 open, 0x001A8410 per frame, 0x001A7FA0
 * close) only uses eight Bink calls, so those are what is replaced:
 *
 *   BinkOpen(name, flags)                     0x00280C10  stdcall 2
 *   BinkWait(h)          -> nonzero = early   0x00282430  stdcall 1
 *   BinkDoFrame(h)                            0x00282940  stdcall 1
 *   BinkCopyToBuffer(h, dst, pitch, height,
 *                    x, y, flags) -> 0 = ok   0x00282900  stdcall 7
 *   BinkNextFrame(h)                          0x00282F40  stdcall 1
 *   BinkClose(h)                              0x002830F0  stdcall 1
 *   BinkSetVolume(h, track, vol)              0x00282760  stdcall 3
 *
 * The HBINK the title gets back is a small block of guest memory with the
 * four fields it reads: +0 Width, +4 Height, +8 Frames, +0xC FrameNum. It
 * closes the movie when FrameNum reaches Frames after BinkNextFrame, so
 * Frames stays huge until the player reports the end.
 *
 * With no .mp4 next to the .bik, everything goes to the translated Bink as
 * before (the desktop build plays the original .bik files that way; on the
 * Vita an empty .bik fails to open and the title skips the movie).
 *
 * The desktop build implements the same player by reading raw NV12 frames
 * from an ffmpeg pipe (no sound): enough to check the title's side of it.
 */
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <sys/stat.h>
#include <strings.h>
#include "recomp_types.h"

extern void sub_00280C10_xbox(void), sub_00282430_xbox(void), sub_00282940_xbox(void),
            sub_00282900_xbox(void), sub_00282F40_xbox(void), sub_002830F0_xbox(void),
            sub_00282760_xbox(void);
extern int xbox_translate_path(const char *xbox_path, char *host_path_buf, uint32_t buf_size);
extern uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);
extern void xbox_HeapFree(uint32_t xbox_va);
extern double dah2_now(void);
extern float dah2_audio_master(void);

#define MV_FRAMES_OPEN 0x7FFFFFF0u

static struct {
    uint32_t va;             /* the fake HBINK in guest memory; 0 = none open */
    int w, h;                /* frame size */
    int ended;               /* the player has no more frames */
    int have;                /* a frame fetched by BinkWait, not yet copied */
    const uint8_t *y, *uv;   /* that frame, NV12 */
    int ypitch;
    double last_frame_t;     /* when the last frame arrived (stall guard) */
    unsigned frames;
    double opened_t;
    int wide;                /* fill the Vita's screen (the logos): see mv_wide_rows */
} s_mv;

/* The start-up logos fill the Vita's 16:9 screen: the
 * middle of the 4:3 frame, zoomed to the full width. The presenter then
 * stretches the title's surface across the screen as it does in the game
 * (not pillarboxed), and the frame is copied into the same rectangle as
 * before with its top and bottom cut off, and the movies' own black side bars:
 * 640x448 -> columns 20..619, rows 50..397 (960x544 on the screen: 2% wider than
 * square). Both keep their logo whole (Pandemic's card is rows 56-391, THQ's 165-282). The rating screen (ESRB)
 * stays as it was: a card on black, which would only touch the screen's
 * edges zoomed. DAH2_WIDE_MOVIES=name,name,... changes the list. */
static int mv_is_wide(const char *orig)
{
    const char *list = getenv("DAH2_WIDE_MOVIES"), *base = orig, *p;
    char want[64];
    size_t n;
    if (!list) list = "logo_pan,logo_thq";
    for (p = orig; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':') base = p + 1;
    for (n = 0; base[n] && base[n] != '.' && n < sizeof want - 1; n++) want[n] = base[n];
    want[n] = 0;
    for (p = list; *p; ) {
        size_t k = strcspn(p, ",");
        if (k == n && k && strncasecmp(p, want, k) == 0) return 1;
        p += k;
        if (*p == ',') p++;
    }
    return 0;
}

/* BinkDoFrame on a large movie notes the time: the presenter shows the
 * surface 4:3 (pillarboxed) while a full-screen movie plays (the title
 * renders anamorphic 16:9 for the Vita's screen, its movies are 4:3). */
static volatile double s_movie_t = -1.0;
int host_present_43(void)
{
    double t = s_movie_t;
    return t >= 0 && dah2_now() - t < 0.25;
}

/* ---- NV12 (BT.601, studio range) -> X8R8G8B8 ------------------------------ */

static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

static void nv12_to_bgrx(uint8_t *dst, int dpitch, const uint8_t *py, const uint8_t *puv,
                         int ypitch, int w, int h)
{
    int x, row;
    for (row = 0; row + 1 < h; row += 2) {
        const uint8_t *y0 = py + row * ypitch, *y1 = y0 + ypitch, *uv = puv + (row / 2) * ypitch;
        uint8_t *d0 = dst + row * dpitch, *d1 = d0 + dpitch;
        x = 0;
#if defined(__ARM_NEON)
        for (; x + 16 <= w; x += 16) {
            uint8x8x2_t c = vld2_u8(uv + x);                 /* U0 V0 U1 V1 ... */
            int16x8_t u = vreinterpretq_s16_u16(vsubl_u8(c.val[0], vdup_n_u8(128)));
            int16x8_t v = vreinterpretq_s16_u16(vsubl_u8(c.val[1], vdup_n_u8(128)));
            /* coefficients x64: 1.164 -> 75, 1.596 -> 102, 0.391 -> 25, 0.813 -> 52, 2.018 -> 129 */
            int16x8_t cr = vmulq_n_s16(v, 102);
            int16x8_t cg = vmlaq_n_s16(vmulq_n_s16(u, -25), v, -52);
            int16x8_t cb = vmulq_n_s16(u, 129);
            int16x8x2_t r2 = vzipq_s16(cr, cr), g2 = vzipq_s16(cg, cg), b2 = vzipq_s16(cb, cb);
            int k;
            for (k = 0; k < 2; k++) {
                const uint8_t *ys = k ? y1 : y0;
                uint8_t *dd = k ? d1 : d0;
                uint8x16_t yv = vqsubq_u8(vld1q_u8(ys + x), vdupq_n_u8(16));
                int16x8_t ylo = vreinterpretq_s16_u16(vmull_u8(vget_low_u8(yv), vdup_n_u8(75)));
                int16x8_t yhi = vreinterpretq_s16_u16(vmull_u8(vget_high_u8(yv), vdup_n_u8(75)));
                uint8x16x4_t px;
                px.val[0] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(ylo, b2.val[0]), 6),
                                        vqrshrun_n_s16(vqaddq_s16(yhi, b2.val[1]), 6));
                px.val[1] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(ylo, g2.val[0]), 6),
                                        vqrshrun_n_s16(vqaddq_s16(yhi, g2.val[1]), 6));
                px.val[2] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(ylo, r2.val[0]), 6),
                                        vqrshrun_n_s16(vqaddq_s16(yhi, r2.val[1]), 6));
                px.val[3] = vdupq_n_u8(255);
                vst4q_u8(dd + x * 4, px);
            }
        }
#endif
        for (; x < w; x += 2) {
            int u = uv[x] - 128, v = uv[x + 1] - 128, k, j;
            int cr = 102 * v, cg = -25 * u - 52 * v, cb = 129 * u;
            for (k = 0; k < 2; k++)
                for (j = 0; j < 2 && x + j < w; j++) {
                    const uint8_t *ys = k ? y1 : y0;
                    uint8_t *dd = (k ? d1 : d0) + (x + j) * 4;
                    int yy = ys[x + j] - 16;
                    if (yy < 0) yy = 0;
                    yy *= 75;
                    dd[0] = clamp8((yy + cb + 32) >> 6);
                    dd[1] = clamp8((yy + cg + 32) >> 6);
                    dd[2] = clamp8((yy + cr + 32) >> 6);
                    dd[3] = 255;
                }
        }
    }
}

/* The wide copy: rows [c, h - c) and columns [sx, w - sx) of the frame,
 * stretched (linear, in 1/16 steps) over all of it, then converted as usual. */
static uint8_t *s_wy, *s_wuv, *s_wtmp;
static size_t s_wsize;
static uint16_t s_hx[2][1024];          /* [0] luma, [1] chroma pairs: first source column */
static uint8_t s_hq[2][1024];           /* its weight toward the next, 1/16ths */
static int s_hw = -1, s_hsx = -1;
static void hstretch_tables(int w, int sx)
{
    int x, sw = w - 2 * sx;
    if (w == s_hw && sx == s_hsx) return;
    for (x = 0; x < w && x < 1024; x++) {
        int p16 = sx * 16 + ((2 * x + 1) * sw * 8) / w - 8;
        if (p16 < 0) p16 = 0;
        if ((p16 >> 4) >= w - 1) p16 = (w - 1) << 4;
        s_hx[0][x] = (uint16_t)(p16 >> 4); s_hq[0][x] = (uint8_t)(p16 & 15);
    }
    for (x = 0; x < w / 2 && x < 1024; x++) {
        int p16 = sx * 8 + ((2 * x + 1) * sw * 8) / w - 8;
        if (p16 < 0) p16 = 0;
        if ((p16 >> 4) >= w / 2 - 1) p16 = (w / 2 - 1) << 4;
        s_hx[1][x] = (uint16_t)(p16 >> 4); s_hq[1][x] = (uint8_t)(p16 & 15);
    }
    s_hw = w; s_hsx = sx;
}
static void hstretch(uint8_t *d, const uint8_t *s, int w, int chroma)
{
    int x;
    if (!chroma) {
        for (x = 0; x < w; x++) {
            const uint8_t *p = s + s_hx[0][x];
            int q = s_hq[0][x];
            d[x] = (uint8_t)((p[0] * (16 - q) + p[q ? 1 : 0] * q + 8) >> 4);
        }
    } else {
        for (x = 0; x < w / 2; x++) {
            const uint8_t *p = s + 2 * s_hx[1][x];
            int q = s_hq[1][x], n = q ? 2 : 0;
            d[2 * x]     = (uint8_t)((p[0] * (16 - q) + p[n] * q + 8) >> 4);
            d[2 * x + 1] = (uint8_t)((p[1] * (16 - q) + p[n + 1] * q + 8) >> 4);
        }
    }
}
static void lerp_row(uint8_t *d, const uint8_t *a, const uint8_t *b, int q, int n)
{
    int x = 0;
    if (q == 0 || a == b) { memcpy(d, a, (size_t)n); return; }
#if defined(__ARM_NEON)
    {
        uint8x8_t wa = vdup_n_u8((uint8_t)(16 - q)), wb = vdup_n_u8((uint8_t)q);
        for (; x + 16 <= n; x += 16) {
            uint8x16_t va = vld1q_u8(a + x), vb = vld1q_u8(b + x);
            uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(va), wa), vget_low_u8(vb), wb);
            uint16x8_t hi = vmlal_u8(vmull_u8(vget_high_u8(va), wa), vget_high_u8(vb), wb);
            vst1q_u8(d + x, vcombine_u8(vrshrn_n_u16(lo, 4), vrshrn_n_u16(hi, 4)));
        }
    }
#endif
    for (; x < n; x++) d[x] = (uint8_t)((a[x] * (16 - q) + b[x] * q + 8) >> 4);
}
static void mv_wide_rows(const uint8_t *py, const uint8_t *puv, int ypitch, int w, int h, int c, int sx,
                         const uint8_t **oy, const uint8_t **ouv)
{
    size_t need = (size_t)w * (size_t)h * 3 / 2 + (size_t)w + 64;
    int r, sh = h - 2 * c;
    if (need > s_wsize) {
        free(s_wy);
        s_wy = memalign(64, need);
        s_wsize = s_wy ? need : 0;
        if (!s_wy) { *oy = py; *ouv = puv; return; }
    }
    s_wuv = s_wy + (size_t)w * (size_t)h;
    s_wtmp = s_wuv + (size_t)w * (size_t)(h / 2);
    if (sx > 0) hstretch_tables(w, sx);
    for (r = 0; r < h; r++) {
        int p16 = c * 16 + ((2 * r + 1) * sh * 8) / h - 8, i0, i1;   /* source row, 1/16ths */
        if (p16 < 0) p16 = 0;
        i0 = p16 >> 4; i1 = i0 + 1 < h ? i0 + 1 : i0;
        if (sx > 0) {
            lerp_row(s_wtmp, py + (size_t)i0 * ypitch, py + (size_t)i1 * ypitch, p16 & 15, w);
            hstretch(s_wy + (size_t)r * w, s_wtmp, w, 0);
        } else
            lerp_row(s_wy + (size_t)r * w, py + (size_t)i0 * ypitch, py + (size_t)i1 * ypitch, p16 & 15, w);
    }
    for (r = 0; r < h / 2; r++) {
        int p16 = c * 8 + ((2 * r + 1) * sh * 8) / h - 8, i0, i1;    /* chroma rows: half of it */
        if (p16 < 0) p16 = 0;
        i0 = p16 >> 4; i1 = i0 + 1 < h / 2 ? i0 + 1 : i0;
        if (sx > 0) {
            lerp_row(s_wtmp, puv + (size_t)i0 * ypitch, puv + (size_t)i1 * ypitch, p16 & 15, w);
            hstretch(s_wuv + (size_t)r * w, s_wtmp, w, 1);
        } else
            lerp_row(s_wuv + (size_t)r * w, puv + (size_t)i0 * ypitch, puv + (size_t)i1 * ypitch, p16 & 15, w);
    }
    *oy = s_wy; *ouv = s_wuv;
}

/* ---- the player ------------------------------------------------------------ */

#if defined(__vita__)
#include <psp2/avplayer.h>
#include <psp2/sysmodule.h>
#include <psp2/audioout.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

extern int vita_thread_role_mask(int role);
/* The handle is really a pointer (0x8xxxxxxx: "negative" as an int); errors
 * are SCE codes, 0x80xxxxxx. Build 45 took the handle for an error. */
static SceAvPlayerHandle s_av;
#define AV_OK(h) ((h) != 0 && ((uint32_t)(h) >> 24) != 0x80u)
static SceAvPlayerFrameInfo s_fr;
static SceUID s_aud_th = -1;
static volatile int s_aud_run, s_aud_vol = 32768;
static unsigned s_frame_bytes, s_frame_blocks;

static void *av_alloc(void *p, uint32_t align, uint32_t size)
{
    (void)p;
    return memalign(align < 8 ? 8 : align, size);
}
static void av_free(void *p, void *ptr) { (void)p; free(ptr); }

/* Frame memory for the decoder: physically contiguous memblocks (vita_gpu.c
 * leaves 16 MB of that memory out of vitaGL's pools for this). */
static void *av_alloc_frame(void *p, uint32_t align, uint32_t size)
{
    void *res = NULL;
    uint32_t sz = (size + 0xFFFFFu) & ~0xFFFFFu;
    SceUID blk;
    (void)p; (void)align;
    blk = sceKernelAllocMemBlock("dah2_movie", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, sz, NULL);
    if (blk < 0) {
        fprintf(stderr, "[MOVIE] frame memory: %u KB failed (0x%08X; %u KB in %u blocks so far)\n",
                sz / 1024, (unsigned)blk, s_frame_bytes / 1024, s_frame_blocks);
        return NULL;
    }
    sceKernelGetMemBlockBase(blk, &res);
    s_frame_bytes += sz; s_frame_blocks++;
    return res;
}
static void av_free_frame(void *p, void *ptr)
{
    SceUID blk = sceKernelFindMemBlockByAddr(ptr, 0);
    (void)p;
    if (blk >= 0) {
        SceKernelMemBlockInfo info;
        memset(&info, 0, sizeof info);
        info.size = sizeof info;
        if (sceKernelGetMemBlockInfoByAddr(ptr, &info) == 0) s_frame_bytes -= info.mappedSize;
        s_frame_blocks--;
        sceKernelFreeMemBlock(blk);
    }
}

static int aud_thread(SceSize args, void *argp)
{
    SceAvPlayerFrameInfo fr;
    int port, rate = 48000, grain = 1024, mode = SCE_AUDIO_OUT_MODE_STEREO, vol = -1;
    unsigned n = 0;
    (void)args; (void)argp;
    port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, grain, rate, mode);
    if (port < 0)                          /* the BGM port is taken: a main one (48 kHz only) */
        port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, grain, rate, mode);
    if (port < 0) {
        fprintf(stderr, "[MOVIE] audio port failed: 0x%08X\n", (unsigned)port);
        return sceKernelExitDeleteThread(0);
    }
    while (s_aud_run) {
        memset(&fr, 0, sizeof fr);
        if (AV_OK(s_av) && sceAvPlayerGetAudioData(s_av, &fr) && fr.pData) {
            int ch = fr.details.audio.channelCount ? fr.details.audio.channelCount : 2;
            int g = (int)(fr.details.audio.size / (2u * (unsigned)ch));
            int r = (int)fr.details.audio.sampleRate, m = ch == 1 ? SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO;
            if (g < 64 || g > 65472 || (g & 63)) continue;
            if (g != grain || r != rate || m != mode) {
                grain = g; rate = r; mode = m;
                sceAudioOutSetConfig(port, grain, rate, mode);
                if (n < 2) fprintf(stderr, "[MOVIE] audio %d Hz, %d ch, %d-sample frames\n", rate, ch, grain);
            }
            if (vol != s_aud_vol) {
                int v[2];
                vol = s_aud_vol;
                v[0] = v[1] = vol;
                sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, v);
            }
            sceAudioOutOutput(port, fr.pData);
            n++;
        } else
            sceKernelDelayThread(2000);
    }
    sceAudioOutOutput(port, NULL);
    sceAudioOutReleasePort(port);
    return sceKernelExitDeleteThread(0);
}

static void player_close(void)
{
    if (s_aud_th >= 0) {
        s_aud_run = 0;
        sceKernelWaitThreadEnd(s_aud_th, NULL, NULL);
        s_aud_th = -1;
    }
    if (AV_OK(s_av)) {
        sceAvPlayerStop(s_av);
        sceAvPlayerClose(s_av);
    }
    s_av = 0;
}

/* Fetches the next frame if the player has one due: 1 = got one. */
static int player_poll(void)
{
    if (!AV_OK(s_av)) return 0;
    memset(&s_fr, 0, sizeof s_fr);
    if (sceAvPlayerGetVideoData(s_av, &s_fr) && s_fr.pData) {
        s_mv.w = (int)s_fr.details.video.width;
        s_mv.h = (int)s_fr.details.video.height;
        s_mv.ypitch = s_mv.w;
        s_mv.y = s_fr.pData;
        s_mv.uv = s_fr.pData + (size_t)s_mv.ypitch * (size_t)s_mv.h;
        return 1;
    }
    return 0;
}
static int player_active(void) { return AV_OK(s_av) && sceAvPlayerIsActive(s_av); }
static void player_sleep(void) { sceKernelDelayThread(1000); }

static int player_open(const char *path)
{
    static int mod;
    SceAvPlayerInitData init;
    double t0;
    if (!mod) {
        int r = sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
        if (r < 0) { fprintf(stderr, "[MOVIE] AvPlayer module: 0x%08X\n", (unsigned)r); return 0; }
        mod = 1;
    }
    memset(&init, 0, sizeof init);
    init.memoryReplacement.allocate = av_alloc;
    init.memoryReplacement.deallocate = av_free;
    init.memoryReplacement.allocateTexture = av_alloc_frame;
    init.memoryReplacement.deallocateTexture = av_free_frame;
    init.basePriority = 0xA0;
    init.numOutputVideoFrameBuffers = 3;
    init.autoStart = 1;
    s_av = sceAvPlayerInit(&init);
    if (!AV_OK(s_av)) { fprintf(stderr, "[MOVIE] sceAvPlayerInit: 0x%08X\n", (unsigned)s_av); s_av = 0; return 0; }
    if (sceAvPlayerAddSource(s_av, path) < 0) {
        fprintf(stderr, "[MOVIE] cannot open %s\n", path);
        player_close();
        return 0;
    }
    s_aud_run = 1;
    /* on the helper core (the fourth with CapUnlocker; the wrapper in
     * win32_compat.c falls back to core 0 without it) */
    s_aud_th = sceKernelCreateThread("dah2_movie_audio", aud_thread, 0x10000100 - 10, 0x4000, 0,
                                     vita_thread_role_mask(1 /* XBOX_THREAD_ROLE_HELPER */), NULL);
    if (s_aud_th >= 0) sceKernelStartThread(s_aud_th, 0, NULL);
    /* the title needs the frame size now: wait for the first frame */
    t0 = dah2_now();
    while (dah2_now() - t0 < 4.0) {
        if (player_poll()) {
            fprintf(stderr, "[MOVIE] first frame after %.0f ms; frame memory %u KB in %u blocks\n",
                    (dah2_now() - t0) * 1000.0, s_frame_bytes / 1024, s_frame_blocks);
            return 1;
        }
        sceKernelDelayThread(2000);
    }
    fprintf(stderr, "[MOVIE] no frame from %s\n", path);
    player_close();
    return 0;
}
static void player_volume(int v)
{
    float m = dah2_audio_master();
    v = (int)((float)v * m);
    s_aud_vol = v < 0 ? 0 : v > 32768 ? 32768 : v;
}

#else /* desktop: frames from an ffmpeg pipe, no sound */

#include <time.h>
static FILE *s_pipe;
static uint8_t *s_buf;
static double s_fps, s_t0;
static unsigned s_read;
static int s_eof;

static void player_close(void)
{
    if (s_pipe) pclose(s_pipe);
    s_pipe = NULL;
    free(s_buf); s_buf = NULL;
}
static int player_poll(void)
{
    size_t n;
    if (!s_pipe || s_eof) return 0;
    if ((dah2_now() - s_t0) * s_fps < (double)s_read) return 0;
    n = fread(s_buf, 1, (size_t)s_mv.w * s_mv.h * 3 / 2, s_pipe);
    if (n != (size_t)s_mv.w * s_mv.h * 3 / 2) { s_eof = 1; return 0; }
    s_read++;
    s_mv.ypitch = s_mv.w;
    s_mv.y = s_buf;
    s_mv.uv = s_buf + (size_t)s_mv.w * s_mv.h;
    return 1;
}
static int player_active(void) { return s_pipe && !s_eof; }
static void player_sleep(void) { struct timespec t = { 0, 1000000 }; nanosleep(&t, NULL); }
static int player_open(const char *path)
{
    char cmd[1200], line[128];
    FILE *p;
    int w = 0, h = 0, fn = 0, fd = 1;
    snprintf(cmd, sizeof cmd, "ffprobe -v error -select_streams v:0 -show_entries stream=width,height,r_frame_rate "
             "-of csv=p=0 '%s'", path);
    if (!(p = popen(cmd, "r"))) return 0;
    if (fgets(line, sizeof line, p)) sscanf(line, "%d,%d,%d/%d", &w, &h, &fn, &fd);
    pclose(p);
    if (w <= 0 || h <= 0 || fn <= 0 || fd <= 0) { fprintf(stderr, "[MOVIE] ffprobe failed on %s\n", path); return 0; }
    snprintf(cmd, sizeof cmd, "ffmpeg -v error -i '%s' -f rawvideo -pix_fmt nv12 pipe:1", path);
    if (!(s_pipe = popen(cmd, "r"))) return 0;
    s_mv.w = w; s_mv.h = h;
    s_fps = (double)fn / fd;
    s_buf = malloc((size_t)w * h * 3 / 2);
    s_read = 0; s_eof = 0;
    s_t0 = dah2_now();
    while (!player_poll())
        if (s_eof) { player_close(); return 0; } else player_sleep();
    return 1;
}
static void player_volume(int v) { (void)v; }
#endif

/* ---- the Bink entry points ------------------------------------------------ */

static int mv_ours(uint32_t h) { return h && h == s_mv.va; }

static void mv_free(void)
{
    player_close();
    if (s_mv.va) xbox_HeapFree(s_mv.va);
    memset(&s_mv, 0, sizeof s_mv);
}

/* BinkOpen(name, flags) */
void sub_00280C10(void)
{
    uint32_t name_va = MEM32(g_esp + 4);
    char gpath[264], orig[264], host[600];
    int i, dot = -1;
    struct stat st;
    for (i = 0; i < 255; i++) {
        char c = (char)MEM8(name_va + i);
        gpath[i] = c;
        if (!c) break;
        if (c == '.') dot = i;
        if (c == '\\' || c == '/') dot = -1;
    }
    gpath[i] = 0;
    memcpy(orig, gpath, sizeof orig);
    strcpy(gpath + (dot >= 0 ? dot : i), ".mp4");
    if (getenv("DAH2_NO_MP4") == NULL && xbox_translate_path(gpath, host, sizeof host)
            && stat(host, &st) == 0 && st.st_size > 0) {
        if (s_mv.va) mv_free();
        if (player_open(host)) {
            uint32_t va = xbox_HeapAlloc(0x100, 16);
            if (va) {
                memset(XBOX_HOSTPTR(va), 0, 0x100);
                s_mv.va = va;
                s_mv.have = 1;
                s_mv.last_frame_t = s_mv.opened_t = dah2_now();
                s_mv.frames = 1;
                s_mv.wide = mv_is_wide(orig);
                MEM32(va + 0x0) = (uint32_t)s_mv.w;
                MEM32(va + 0x4) = (uint32_t)s_mv.h;
                MEM32(va + 0x8) = MV_FRAMES_OPEN;
                MEM32(va + 0xC) = 1;
                fprintf(stderr, "[MOVIE] %s: %dx%d, hardware decoder%s\n", host, s_mv.w, s_mv.h,
                        s_mv.wide ? ", filling the screen" : "");
                g_eax = va;
                g_esp += 12;
                return;
            }
            player_close();
        }
        fprintf(stderr, "[MOVIE] %s did not open; trying the .bik\n", host);
    }
    sub_00280C10_xbox();
    fprintf(stderr, "[MOVIE] BinkOpen(%s) -> %08X (Bink)\n", orig, g_eax);
}

/* BinkWait(h): nonzero while it is too early for the next frame. */
void sub_00282430(void)
{
    uint32_t h = MEM32(g_esp + 4);
    if (!mv_ours(h)) { sub_00282430_xbox(); return; }
    g_eax = 0;
    if (!s_mv.have && !s_mv.ended) {
        if (player_poll()) {
            s_mv.have = 1;
            s_mv.last_frame_t = dah2_now();
        } else if ((!player_active() && dah2_now() - s_mv.opened_t > 0.5)
                   || dah2_now() - s_mv.last_frame_t > 3.0) {
            s_mv.ended = 1;                  /* finished (or stalled) */
        } else {
            player_sleep();
            g_eax = 1;
        }
    }
    g_esp += 8;
}

/* BinkDoFrame(h) */
void sub_00282940(void)
{
    uint32_t h = MEM32(g_esp + 4);
    if (h && MEM32(h) >= 480 && MEM32(h + 4) >= 320 && !(mv_ours(h) && s_mv.wide))
        s_movie_t = dah2_now();
    if (!mv_ours(h)) { sub_00282940_xbox(); return; }
    g_eax = 0;
    g_esp += 8;
}

/* BinkCopyToBuffer(h, dest, destpitch, destheight, destx, desty, flags):
 * 0 = copied, 1 = nothing new (the title then keeps showing its other buffer). */
void sub_00282900(void)
{
    uint32_t h = MEM32(g_esp + 4), dst = MEM32(g_esp + 8), pitch = MEM32(g_esp + 12);
    uint32_t dh = MEM32(g_esp + 16), dx = MEM32(g_esp + 20), dy = MEM32(g_esp + 24);
    if (!mv_ours(h)) { sub_00282900_xbox(); return; }
    g_eax = 1;
    if (s_mv.have && dst) {
        int w = s_mv.w, hh = s_mv.h;
        if ((int)dh < hh + (int)dy) hh = (int)dh - (int)dy;
        if (hh > 0 && (int)(pitch / 4) >= w + (int)dx) {
            const uint8_t *py = s_mv.y, *puv = s_mv.uv;
            int yp = s_mv.ypitch;
            if (s_mv.wide && hh == s_mv.h) {
                /* the movies have 20-pixel black bars at the sides (640x448: picture in
                 * columns 20-619): those go too; then rows 50..397, 2% wider than square */
                int sx = s_mv.w / 32;
                int c = (s_mv.h - (s_mv.w - 2 * sx) * 544 / 960) / 2 - 4;
                if (c > 0) { mv_wide_rows(s_mv.y, s_mv.uv, s_mv.ypitch, w, hh, c, sx, &py, &puv); if (py != s_mv.y) yp = w; }
            }
            nv12_to_bgrx((uint8_t *)XBOX_HOSTPTR(dst + dy * pitch + dx * 4), (int)pitch,
                         py, puv, yp, w, hh);
        }
        s_mv.have = 0;
        g_eax = 0;
    }
    g_esp += 32;
}

/* BinkNextFrame(h) */
void sub_00282F40(void)
{
    uint32_t h = MEM32(g_esp + 4);
    if (!mv_ours(h)) { sub_00282F40_xbox(); return; }
    if (s_mv.ended)
        MEM32(h + 0xC) = MEM32(h + 0x8);         /* the title closes the movie */
    else if (MEM32(h + 0xC) + 1 < MV_FRAMES_OPEN)
        MEM32(h + 0xC) += 1;
    s_mv.frames++;
    g_esp += 8;
}

/* BinkClose(h) */
void sub_002830F0(void)
{
    uint32_t h = MEM32(g_esp + 4);
    if (!mv_ours(h)) { sub_002830F0_xbox(); return; }
    fprintf(stderr, "[MOVIE] closed after %u frames, %.1f s%s\n", s_mv.frames,
            dah2_now() - s_mv.opened_t, s_mv.ended ? "" : " (skipped)");
    mv_free();
    g_esp += 8;
}

/* BinkSetVolume(h, track, volume): 32768 = full. */
void sub_00282760(void)
{
    uint32_t h = MEM32(g_esp + 4), track = MEM32(g_esp + 8), vol = MEM32(g_esp + 12);
    if (!mv_ours(h)) { sub_00282760_xbox(); return; }
    if (track == 0)
        player_volume((int)vol);
    g_esp += 16;
}
