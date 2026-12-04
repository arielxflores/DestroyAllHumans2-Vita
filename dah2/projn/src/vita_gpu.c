/* vitaGL bring-up for the hardware renderer (nv2a_gpu_gl.inc). Called from
 * the pushbuffer executor's thread on its first draw, after the guest's
 * memory has been allocated -- vitaGL takes most of what is left. */
#include <stdio.h>
#include <time.h>
#include <psp2/io/stat.h>
#include <malloc.h>
#include <vitaGL.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/cpu.h>

static void mem_report(const char *when)
{
    SceKernelFreeMemorySizeInfo info;
    struct mallinfo mi = mallinfo();
    info.size = sizeof info;
    sceKernelGetFreeMemorySize(&info);
    fprintf(stderr, "[MEM] %s: free RAM %u KB, CDRAM %u KB, phycont %u KB; "
                    "C heap %u KB in use, %u KB free\n", when,
            (unsigned)(info.size_user / 1024), (unsigned)(info.size_cdram / 1024),
            (unsigned)(info.size_phycont / 1024),
            (unsigned)(mi.uordblks / 1024), (unsigned)(mi.fordblks / 1024));
}

void vita_mem_report(const char *when)
{
    mem_report(when);
    fprintf(stderr, "[MEM] vitaGL pools free: RAM %u KB, VRAM %u KB, phycont %u KB\n",
            (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024), (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024),
            (unsigned)(vglMemFree(VGL_MEM_PHYCONT) / 1024));
}

int g_vita_gl_ready;

/* ---- the display hold (DAH2_VSYNC_HOLD, b76; rebuilt Nov 12) --------------
 * vitaGL calls this on its display queue thread just before a finished frame
 * is put up (sceDisplaySetFrameBuf, NEXTFRAME: it shows from the next
 * refresh). The game presents every second refresh (interval 2): a frame
 * that is ready early waits until the one before it has been shown for that
 * many refreshes, so each frame stays up two refreshes instead of one and
 * then three (the judder of a frame rate near 30 that is not locked to the
 * display). Only while the guest's vblank follows the display ("new"
 * pacing). DAH2_VSYNC_HOLD=0 turns it off. */
#include <psp2/display.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
extern int xbox_pace_new(void);
extern int dah2_present_interval(void);
static int s_hold = -1;
static uint32_t s_vis;                  /* the refresh the shown frame went up on */
static int s_vis_hold;                  /* the refreshes it wants (0: the title's interval) */
static volatile uint32_t s_shown[5];
extern int glq_fg_hold_pop(void);
static void display_cb(void *fb)
{
    uint32_t vc = (uint32_t)sceDisplayGetVcount(), d;
    /* build 104: with frame generation (nv2a_glq_fg.inc) the GL thread says how long each frame
     * stays up -- a refresh each for a frame and its in-between frame, the title's interval for
     * a frame shown alone -- in the order it swaps them */
    const int want = glq_fg_hold_pop();
    (void)fb;
    if (s_hold > 0 && xbox_pace_new() && s_vis) {
        int iv = s_vis_hold > 0 ? s_vis_hold : dah2_present_interval(), n = 0;
        while ((int32_t)(vc + 1u - (s_vis + (uint32_t)iv)) < 0 && n++ < 4) {
            sceDisplayWaitVblankStart();
            vc = (uint32_t)sceDisplayGetVcount();
        }
    }
    if (s_vis) {
        d = vc + 1u - s_vis;
        s_shown[d < 4u ? d : 4u]++;
    }
    s_vis = vc + 1u;
    s_vis_hold = want;
}
/* refreshes each frame stayed up since the last call (index 4 = 4 or more) */
void vita_display_pace_take(uint32_t out[5])
{
    int i;
    for (i = 0; i < 5; i++) { out[i] = s_shown[i]; s_shown[i] = 0; }
}

void vita_gpu_init_display(int *w, int *h)
{
    mem_report("before vitaGL");
    /* Leave 24 MB of main memory for the runtime's own later allocations
     * (threads, file buffers); vitaGL pools the rest for textures and
     * vertex data. */
    /* The title draws ~650 times a frame into several render targets, and
     * its main target is drawn to twice a frame (before and after a pass
     * into another one). With GXM's defaults -- one scene per render target
     * per frame, 128 KB of VDM ring -- the second scene on a target waits for
     * the GPU to finish the first, and draws wait for ring space: the GPU
     * thread spent most of its frame inside glDrawRangeElements. Room for
     * four scenes per target and deeper rings let the CPU run ahead. */
    {   /* build 104: frame generation draws the screen-sized targets twice before a swap */
        const char *fg = getenv("RECOMP_FG");
        vglSetupRenderTargetScenesNum(1, (fg && fg[0] == '0') ? 4 : 8);
    }
    vglSetVDMBufferSize(512 * 1024);
    vglSetVertexBufferSize(4 * 1024 * 1024);
    vglSetFragmentBufferSize(2 * 1024 * 1024);
    vglSetUSSEBufferSize(64 * 1024);
    /* 16 MB of the physically contiguous memory stays out of vitaGL's pools
     * (it never used that pool): the hardware video decoder's frames go
     * there (dah2_movie.c). */
    {   /* vitaGL's garbage collector (frees what the GPU is done with) on
         * core 0 with the GL queue, not on the GPU thread's or the game's
         * core: DAH2_GC_CORE=n, -1 = any core */
        const char *e = getenv("DAH2_GC_CORE");
        int core = e ? atoi(e) : 0;
        vglSetupGarbageCollector(0x10000100, core >= 0 && core <= 3 ? (SCE_KERNEL_CPU_MASK_USER_0 << core) : 0);
    }
    {   /* build 118: GXM's parameter buffer (each scene's binned primitives). The 16 MB default can run
         * out at 960x544 with ~600 draws and large stencil volumes; GXM then renders the scene in parts
         * (partial renders, each a full store and reload of colour and depth). RECOMP_GPU_PB_MB=8..64,
         * default 40 (it comes out of the GPU memory vitaGL pools after it). */
        const char *e = getenv("RECOMP_GPU_PB_MB");
        int mb = e ? atoi(e) : 40;
        if (mb < 8 || mb > 64) mb = 40;
        vglSetParamBufferSize((uint32_t)mb * 1024u * 1024u);
        fprintf(stderr, "[VITA] GXM parameter buffer %d MB\n", mb);
    }
    {   /* build 132: RECOMP_SHC_FRESH=1 -- a new, empty shader cache for this run, as on a player's first
         * run (tests: ux0:data/dah2/shcfresh/<time>, left behind, a few hundred KB each) */
        const char *e = getenv("RECOMP_SHC_FRESH");
        if (e && e[0] == '1') {
            static char root[96];
            sceIoMkdir("ux0:data/dah2/shcfresh", 0777);
            snprintf(root, sizeof root, "ux0:data/dah2/shcfresh/%lu", (unsigned long)time(NULL));
            vglSetShaderCachePath(root);
            fprintf(stderr, "[VITA] shader cache: a fresh one, %s (RECOMP_SHC_FRESH)\n", root);
        }
    }
    vglInitWithCustomThreshold(0, 960, 544, 24 * 1024 * 1024, 0, 16 * 1024 * 1024,
                               0x8C6000 /* no common-dialog pool */, SCE_GXM_MULTISAMPLE_NONE);
    {   /* build 136: RECOMP_SHC_FAST=<fastmath><fastint> (default 11) -- the same options for vitaGL's own
         * compiles as for the compiler thread's (nv2a_gpu_gl.inc gpu_cg_opts) */
        const char *e = getenv("RECOMP_SHC_FAST");
        if (e && e[0] && e[1]) {
            vglSetupRuntimeShaderCompiler(SHARK_OPT_FAST, e[0] != '0', 0, e[1] != '0');
            fprintf(stderr, "[VITA] Cg compiler: fastmath %d, fastint %d (RECOMP_SHC_FAST)\n", e[0] != '0', e[1] != '0');
        }
    }
    {   /* build 117: depth/stencil loaded and stored only where a scene needs them (our vitaGL patch,
         * gxm.c dah2_ds_modes) -- RECOMP_GPU_DSPOLICY=0 keeps vitaGL's every-scene load and store */
        const char *e = getenv("RECOMP_GPU_DSPOLICY");
        const int on = !(e && e[0] == '0');
        vglDah2DepthPolicy(on);
        fprintf(stderr, "[VITA] depth/stencil per scene: %s\n", on ? "loaded only when a scene continues one, stored only when one continues it"
                                                                   : "loaded and stored every scene (RECOMP_GPU_DSPOLICY=0)");
    }
    {
        const char *e = getenv("DAH2_VSYNC_HOLD");
        s_hold = !(e && e[0] == '0');
        vglSetDisplayCallback(display_cb);
        fprintf(stderr, "[VITA] display hold %s\n", s_hold ? "on (frames shown for the game's present interval)" : "off");
    }
    *w = 960;
    *h = 544;
    fprintf(stderr, "[VITA] vitaGL ready (960x544); shaders are Cg, cached in ux0:data/shader_cache\n");
    vita_mem_report("after vitaGL");
    g_vita_gl_ready = 1;
}

/* vitaGL's own diagnostics (shader compile errors, GXM failures, failed
 * allocations), patched in place of its debug-console printf. */
#include <stdarg.h>
void dah2_vgl_log(const char *fmt, ...)
{
    va_list ap;
    fputs("[vitaGL] ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}
