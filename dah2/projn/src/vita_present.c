/*
 * Show the guest's front buffer on the Vita screen.
 *
 * The pushbuffer executor calls xbox_FramebufferWindowPresent at every flip
 * with the surface the title just finished. It is scaled (nearest) from
 * 640x480 to 725x544 -- 4:3 at full height -- into one of two display buffers
 * in CDRAM, and handed to the display at the next vblank. No GPU involved:
 * this is the CPU-rendered first build.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <psp2/display.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/power.h>

#include "platform/recomp_hostctx.h"

#define SCR_W   960
#define SCR_H   544
#define SCR_PITCH 960
#define SRC_W   640
#define SRC_H   480
#define DST_W   725
#define DST_X   ((SCR_W - DST_W) / 2)

static uint32_t *s_fb[2];
static int s_back;
static int s_ready;
static uint32_t s_fb_va, s_fb_pitch;
static uint16_t s_xmap[DST_W];
static uint16_t s_ymap[SCR_H];
static volatile uint32_t s_flips, s_last_draws;
static uint64_t s_stat_t0;
static uint32_t s_stat_flips;

static int gpu_mode(void)
{
    const char *e = getenv("RECOMP_GPU");
    return e && atoi(e) > 0;
}

void vita_present_init(void)
{
    int i;
    if (s_ready || gpu_mode())   /* vitaGL owns the display in GPU mode */
        return;
    for (i = 0; i < 2; i++) {
        void *p = NULL;
        SceUID uid = sceKernelAllocMemBlock("dah2_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                            2 * 1024 * 1024, NULL);
        if (uid < 0 || sceKernelGetMemBlockBase(uid, &p) < 0 || !p) {
            fprintf(stderr, "[VITA] display buffer alloc failed (0x%08X)\n", (unsigned)uid);
            return;
        }
        memset(p, 0, SCR_PITCH * SCR_H * 4);
        s_fb[i] = (uint32_t *)p;
    }
    for (i = 0; i < DST_W; i++) s_xmap[i] = (uint16_t)(i * SRC_W / DST_W);
    for (i = 0; i < SCR_H; i++) s_ymap[i] = (uint16_t)(i * SRC_H / SCR_H);
    {
        SceDisplayFrameBuf fb;
        memset(&fb, 0, sizeof fb);
        fb.size = sizeof fb;
        fb.base = s_fb[0];
        fb.pitch = SCR_PITCH;
        fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
        fb.width = SCR_W;
        fb.height = SCR_H;
        sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    }
    s_back = 1;
    s_ready = 1;
    fprintf(stderr, "[VITA] display ready (960x544, guest 640x480 scaled to %dx544)\n", DST_W);
}

void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch)
{
    s_fb_va = fb_va;
    if (pitch) s_fb_pitch = pitch;
}

void xbox_FramebufferWindowStart(void)
{
    vita_present_init();
}

void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars)
{
    (void)name; (void)max_chars;
}

uint32_t vita_present_flips(void) { return s_flips; }

void xbox_FramebufferWindowFrameStats(uint32_t draws)
{
    s_flips++;
    s_last_draws = draws;
}

int xbox_FramebufferKeyDown(int vk) { (void)vk; return 0; }
int xbox_VideoPlayFile(const char *p) { (void)p; return -1; }
int xbox_VideoIsPlaying(void) { return 0; }

static inline uint32_t xrgb_to_abgr(uint32_t v)
{
    return 0xFF000000u | (v & 0x0000FF00u) | ((v >> 16) & 0xFFu) | ((v & 0xFFu) << 16);
}

void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch)
{
    const uint8_t *src;
    uint32_t *dst, bpp;
    int x, y;

    if (!s_ready || !fb_va || !pitch)
        return;
    bpp = pitch / SRC_W;
    if (bpp != 4 && bpp != 2)
        return;
    src = XBOX_HOSTPTR(fb_va);
    dst = s_fb[s_back];
    for (y = 0; y < SCR_H; y++) {
        const uint8_t *row = src + (size_t)s_ymap[y] * pitch;
        uint32_t *out = dst + (size_t)y * SCR_PITCH + DST_X;
        if (bpp == 4) {
            const uint32_t *r = (const uint32_t *)row;
            for (x = 0; x < DST_W; x++)
                out[x] = xrgb_to_abgr(r[s_xmap[x]]);
        } else {
            const uint16_t *r = (const uint16_t *)row;
            for (x = 0; x < DST_W; x++) {
                uint16_t v = r[s_xmap[x]];
                uint32_t rr = ((v >> 11) & 0x1F) * 255u / 31u;
                uint32_t gg = ((v >> 5) & 0x3F) * 255u / 63u;
                uint32_t bb = (v & 0x1F) * 255u / 31u;
                out[x] = 0xFF000000u | (bb << 16) | (gg << 8) | rr;
            }
        }
    }
    {
        SceDisplayFrameBuf fb;
        memset(&fb, 0, sizeof fb);
        fb.size = sizeof fb;
        fb.base = dst;
        fb.pitch = SCR_PITCH;
        fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
        fb.width = SCR_W;
        fb.height = SCR_H;
        sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    }
    s_back ^= 1;

    /* Once every few seconds: frame rate to the log, and keep the Vita awake. */
    {
        uint64_t now = sceKernelGetProcessTimeWide();
        s_stat_flips++;
        if (!s_stat_t0) s_stat_t0 = now;
        if (now - s_stat_t0 >= 5000000u) {
            fprintf(stderr, "[VITA] %.2f fps (last frame %u draws)\n",
                    (double)s_stat_flips * 1e6 / (double)(now - s_stat_t0),
                    (unsigned)s_last_draws);
            s_stat_t0 = now;
            s_stat_flips = 0;
            sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        }
    }
}
