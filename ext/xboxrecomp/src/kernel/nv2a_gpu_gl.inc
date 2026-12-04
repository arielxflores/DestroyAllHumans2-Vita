/*
 * nv2a_gpu_gl.inc - draw the pushbuffer executor's triangles on a real GPU.
 *
 * Included at the end of nv2a_pb_exec.c (it reads s_gpu and the executor's
 * texture helpers directly). Enabled with RECOMP_GPU=1.
 *
 * Division of labour, first version:
 *   CPU  - vertex programs (nv2a_vsh_run), near-plane clipping: unchanged.
 *   GPU  - rasterisation, texturing, the register combiners (compiled to a
 *          fragment shader per combiner setup), alpha test, depth, blending.
 *
 * Render targets live on the GPU: each colour surface the title draws into is
 * a texture + framebuffer object keyed by its guest address, and a texture
 * fetch from that address samples the FBO instead of guest memory. The flip
 * draws the finished surface to the screen.
 *
 * Desktop OpenGL (libepoxy) on the PC harness; vitaGL on the PS Vita. Kept
 * to the GL ES 2 / GLSL 1.20 subset both accept.
 */
#if defined(__vita__)
#include <vitaGL.h>
#include <psp2/kernel/processmgr.h>
#else
#include <epoxy/gl.h>
#include <SDL2/SDL.h>
#include <sys/stat.h>
#endif
#include <stdarg.h>
#include <time.h>
#if !defined(__vita__) && !defined(GLQ_DESKTOP) && !defined(GLQ_TEST)
/* build 126: the desktop's direct GL -- the visibility tests' queries are made here (else in nv2a_glq.c) */
#include "nv2a_vis.inc"
void glq_vis_begin(uint32_t key) { vis_exec_begin(key); }
void glq_vis_end(float scale) { vis_exec_end(scale); }
#endif
#if 0
#endif

#define GPU_MAX_VERTS   (3 * 8192)
#define GPU_VFLOATS     29          /* pos4 d0 4 d1 4 fog1 t0..t3 16 */
#define GPU_MAX_RT      48
#define GPU_MAX_TEX     1024
#define GPU_MAX_PROG    512

static int g_gpu_on = -1;
const char *nv2a_gpu_phase_name(uint32_t p)
{
    static const char *const n[GPU_PH_N] = {
        "waiting for the game", "reading the pushbuffer", "vertex program lookup", "alpha-test index range",
        "render target", "texture lookup", "texture upload", "alpha-test analysis", "pixel program lookup",
        "fixed-function GL state", "program pair", "uniforms", "vertex constants", "index copy",
        "vertex layout", "vertex cache lookup", "vertex packing", "vertex upload", "vertex array object",
        "index upload", "GL draw call", "clear", "present", "fixed-function batch", "draw setup",
        "state methods (fast path)", "alpha test: combiner ranges", "alpha test: vertex program ranges",
        "alpha test: vertex ranges", "alpha test: memo keys", "pushbuffer: next command word" };
    return p < GPU_PH_N ? n[p] : "?";
}
static int gpu_ready;
static float s_gv[GPU_MAX_VERTS * GPU_VFLOATS];
static uint32_t s_gv_count;
static int s_gv_screen;           /* batch came from the pre-transformed path */
static uint32_t s_gpu_frame;
uint32_t nv2a_gpu_frame_count(void) { return s_gpu_frame; }
static uint32_t s_gpu_draws;     /* host draw calls, for the frame-rate line */
/* Where the GPU thread's time goes, in microseconds, for the [FPS] line. */
static uint64_t s_t_vsh, s_t_prep, s_t_tex, s_t_unif, s_t_attr, s_t_draw, s_t_flip, s_t_flush;
/* Inside "draw": the index upload, and the GL draw call itself (where vitaGL
 * blocks when the GPU is behind); and how far behind the GPU is at a flip,
 * sampled with a glFinish once every 32 frames. */
static uint64_t s_t_idx, s_t_gldraw, s_t_gpuwait;
static uint64_t s_t_surf, s_t_atest, s_t_progf, s_t_ff, s_t_pair;   /* inside "state" */
static int s_vc_stagger = -1;         /* build 96: staggered vertex cache checks (see VcEntry) */
static int s_rcm_on = 1;              /* build 98: combiner answers remembered (at_rc_eval); RECOMP_GPU_RCMEMO[_AB] */
static uint32_t s_gpuwait_n;
/* build 131: equality of word arrays (state keys, uniforms). These were memcmp calls, and newlib's
 * memcmp took them a byte at a time: 4.0% of the GPU thread in 127-4's profile. bytes: a multiple of 4,
 * both sides word-aligned (uint32_t / float arrays). */
static inline __attribute__((always_inline)) int gpu_weq(const void *a, const void *b, size_t bytes)
{
    const uint32_t *x = (const uint32_t *)a, *y = (const uint32_t *)b;
    const size_t n = bytes >> 2;
    size_t i;
    uint32_t d = 0;
    for (i = 0; i + 4 <= n; i += 4)
        if ((x[i] ^ y[i]) | (x[i + 1] ^ y[i + 1]) | (x[i + 2] ^ y[i + 2]) | (x[i + 3] ^ y[i + 3]))
            return 0;
    for (; i < n; i++) d |= x[i] ^ y[i];
    return d == 0;
}

static inline uint64_t gpu_now_us(void);
/* build 132: RECOMP_GPU_TRILINEAR=1 -- textures the title filters trilinearly (NV2A min filter 6) get
 * blended between mip levels again (since build 9 the Vita took the nearest level: half the texture
 * reads, but visible bands where the level changes on roads and lawns). RECOMP_GPU_TRILINEAR_AB=<s>:
 * on and off every s seconds, for the SGX's time. */
static uint32_t s_tri_binds;
static __attribute__((unused)) int gpu_trilinear(void)
{
    static int mode = -1, ab;
    static uint64_t t0;
    if (mode < 0) {
        const char *e = getenv("RECOMP_GPU_TRILINEAR"), *a = getenv("RECOMP_GPU_TRILINEAR_AB");
        mode = e && e[0] == '1';
        ab = a ? atoi(a) : 0;
        fprintf(stderr, "[GPU] trilinear filtering (the title's min filter 6): %s\n", ab > 0 ? "A/B" : mode ? "on" : "off (nearest mip level)");
    }
    if (ab > 0) {
        const uint64_t now = gpu_now_us();
        int on;
        if (!t0) t0 = now;
        on = (((now - t0) / 1000000u / (uint64_t)ab) & 1u) == 0;
        if (on != mode) {
            mode = on;
            fprintf(stderr, "[GPU] trilinear %s from now (t=%.1f s; %u trilinear texture binds so far)\n",
                    on ? "on" : "off", now / 1e6, s_tri_binds);
        }
    }
    return mode;
}

static inline uint64_t gpu_now_us(void)
{
#if defined(__vita__)
    /* build 97: the microsecond clock itself; clock_gettime (vita_sdkfix's wrapper) made a timespec
     * of it with a 64-bit division and this undid that with another (__udivmoddi4, ~1% of the GPU
     * thread in 95-2's profile) */
    return sceKernelGetProcessTimeWide();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
}
/* Stage timing costs a clock read per stage per draw -- a few milliseconds a
 * frame on the Vita at 600 draws -- so only one frame in eight is timed. */
static int s_tmeasure = 1;
static uint32_t s_tframes;
static int s_tmeasure_on = -1;            /* build 108: RECOMP_GPU_TIMING's period (0: stage timing off) */
#define GPU_T_DECL(t) uint64_t t = 0
#define GPU_T_NOW(t) ((t) = s_tmeasure ? gpu_now_us() : 0)
#define GPU_T_ADD(t, acc) do { if (s_tmeasure) { uint64_t _n = gpu_now_us(); (acc) += _n - (t); (t) = _n; } } while (0)
static GLuint s_white_tex, s_present_prog, s_present_vbo_dummy;
static int s_scr_w = 640, s_scr_h = 480;
static int s_vc_on = -1;                       /* static vertex cache (below) */
static uint32_t s_vc_head, s_vc_hits, s_vc_miss, s_vc_dyn;
static uint32_t s_vc_rec_head, s_vc_rec_n;   /* the arena's record queue (below) */
static uint32_t s_vc_nofit, s_vc_noentry, s_vc_recs_full;   /* why a draw was packed and not kept */
static int s_ic_on = -1;                       /* build 115: index cache (below the vertex cache) */
static uint32_t s_ic_hits, s_ic_miss, s_ic_changed, s_ic_dyn, s_ic_nofit;
/* what the vertex packer did, for the [FPS] line: draws packed (inline
 * vertex data, data changed since cached, or not cacheable), vertices and
 * bytes packed, and the vertices those draws' indices actually use */
static uint32_t s_pk_draws, s_pk_inline, s_pk_verts, s_pk_bytes, s_pk_used, s_pk_max, s_pk_direct;
static uint32_t s_rcm_hits, s_rcm_miss;
static uint32_t s_atm_hits, s_atm_miss;   /* alpha test: material answers remembered / worked out */   /* at_rc_eval memo */
static int s_vdirect = 1;           /* RECOMP_GPU_VDIRECT=0 turns the direct block path off */

/* Fixed-function state, sent to GL only when it changes. vitaGL does real
 * work for some of these even when nothing changed: an enabled scissor test
 * re-applied before a draw costs two full-surface stencil passes on the
 * Vita's GPU, and that was happening before every one of ~600 draws a frame.
 * Code that sets GL state directly calls gpu_state_forget() afterwards. */
static struct {
    int scis, sx, sy, sw, sh, vx, vy, vw, vh;
    int blend, bsf, bdf, beq, dt, df, dm, cm, cull;
    int st, sfn, sref, sfm, sops, swm;          /* stencil */
    int poff;                                   /* build 110: polygon offset: 0 off, shadow volumes 1 toward, 2 away, 3 (139) blended overlays */
} s_gls;
/* build 100: texture bindings, sent only when they change. Every draw bound all four stages
 * (glActiveTexture + glBindTexture each, ~8 of the GL queue's ~14 records a draw) and the textures
 * are the draw before's in ~65% of draws (desktop RECOMP_STATE_SURVEY). Every bind and unit change
 * here goes through these; a deleted texture or GL state set elsewhere forgets them. */
static int s_tb_unit = -1;
static GLuint s_tb_tex[4];
static GLenum s_tb_tgt[4];
static uint32_t s_tb_sent, s_tb_kept;
static int s_tb_on = -1;           /* RECOMP_GPU_TEXBIND=0: every bind sent, as before */
static void gpu_tb_forget(void) { s_tb_unit = -1; memset(s_tb_tgt, 0, sizeof s_tb_tgt); }
static void gpu_tb_active(int unit)
{
    if (s_tb_on < 0) { const char *e = getenv("RECOMP_GPU_TEXBIND"); s_tb_on = !(e && e[0] == '0'); }
    if (!s_tb_on || unit != s_tb_unit) {
        glActiveTexture(GL_TEXTURE0 + unit);
        s_tb_unit = unit;
    }
}
static void gpu_tb_bind(GLenum tgt, GLuint tex)
{
    const int u = s_tb_unit;
    if (s_tb_on > 0 && u >= 0 && u < 4 && s_tb_tgt[u] == tgt && s_tb_tex[u] == tex) { s_tb_kept++; return; }
    glBindTexture(tgt, tex);
    s_tb_sent++;
    if (u >= 0 && u < 4) { s_tb_tgt[u] = tgt; s_tb_tex[u] = tex; }
}
static void gpu_state_forget(void) { memset(&s_gls, 0xFF, sizeof s_gls); gpu_tb_forget(); }
static uint32_t s_scissor_changes;   /* for the [FPS] line: each costs vitaGL a full-surface pass */
static int s_plog;                   /* (tentative; below) */
static void gpu_scissor(int on, int x, int y, int w, int h)
{
    if (s_gls.scis != on) {
        if (on) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
        s_gls.scis = on;
        s_scissor_changes++;
#if !defined(__vita__)
        if (s_plog) fprintf(stderr, "[PASS]   scissor %s %d,%d %dx%d\n", on ? "on" : "off", x, y, w, h);
#endif
    }
    if (on && (s_gls.sx != x || s_gls.sy != y || s_gls.sw != w || s_gls.sh != h)) {
        glScissor(x, y, w, h);
        s_gls.sx = x; s_gls.sy = y; s_gls.sw = w; s_gls.sh = h;
        s_scissor_changes++;
#if !defined(__vita__)
        if (s_plog) fprintf(stderr, "[PASS]   scissor region %d,%d %dx%d\n", x, y, w, h);
#endif
    }
}
static void gpu_viewport(int x, int y, int w, int h)
{
    if (s_gls.vx != x || s_gls.vy != y || s_gls.vw != w || s_gls.vh != h) {
        glViewport(x, y, w, h);
        s_gls.vx = x; s_gls.vy = y; s_gls.vw = w; s_gls.vh = h;
    }
}
static GLuint s_cur_fbo = 0xFFFFFFFFu;
static GLuint s_cur_prog;   /* see gpu_use_program */
/* RECOMP_GPU_DBGVIEW=<secs>: a diagnostic view for screenshots. Once the
 * game draws real frames, every <secs> seconds the picture switches to the
 * next of: 0 normal, 1 diffuse colour (v_d0.rgb), 2 diffuse alpha, 3 texture 0
 * colour, 4 texture 0 alpha, 5 texture coordinates 0 -- with no alpha test, so
 * missing geometry shows up too -- 6 (build 113) normal but without the shadow
 * volumes. The mode is drawn as that many white squares at the top left of
 * the screen. */
static int s_dbg_period = -1;
#define MEM32_HOST(va) (*(const uint32_t *)XBOX_HOSTPTR(va))
static float s_dbg_mode;
/* RECOMP_GPU_EXPT=<secs>: where the GPU's time goes, measured on the device
 * in one run. Once the game draws real frames, every <secs> seconds the
 * renderer switches to the next of these and the [FPS] lines show what each
 * one costs (the picture is wrong in all but the first, on purpose):
 *   0 normal
 *   1 no textures (every stage samples a 1x1 white texture)
 *   2 plain fragment shader (texture 0 x diffuse, no combiner maths, no discard)
 *   3 the real fragment shaders without the alpha test's discard
 *   4 every draw scissored to one pixel (geometry and draw calls only)
 *   5 no draws at all (clears, render target switches and the present) */
static int s_expt_period = -1, s_expt_mode;
static uint32_t s_fbo_switches;      /* render target changes, for the [FPS] line */
static uint32_t s_gpu_clears;        /* glClear calls, likewise */
/* The host's game thread CPU time in microseconds (0 = not known): how busy
 * the guest's own code keeps its core, for the [FPS] line. */
__attribute__((weak)) uint64_t host_game_thread_cpu_us(void) { return 0; }
/* The host can ask for a 4:3 present while the title is otherwise widescreen
 * (DAH2: while a 4:3 movie plays). */
__attribute__((weak)) int host_present_43(void) { return 0; }
static int s_plog;                   /* this draw is in the RECOMP_GPU_PASSLOG frame */
static int s_pdv_match = -1;         /* RECOMP_GPU_PASSDUMP_VSH: this logged draw's program is the one (-1: not set) */

static uint8_t s_stage_amin[4];      /* lowest alpha of each stage's bound texture (0 = not known) */
static int s_atest_skip;             /* this draw's alpha test is dropped (gpu_atest_never_fails) */
static uint32_t s_at_tested, s_at_skip_blend, s_at_skip_proof;   /* per [FPS] report */
static uint32_t s_at_glow;           /* (139) glow passes drawn without their alpha test (gpu_glow_pass_dead) */
#if !defined(__vita__)
static void gpu_repro_flip(void);   /* (build 146, below gpu_draw_program) */
#endif
static int s_glow_opaque_now;        /* (141) this draw is such a pass, drawn opaque (RECOMP_GPU_GLOW_PASS=2) */
static uint32_t s_at_early_pass, s_at_early_fail, s_at_noscan;
static uint32_t s_range_hits, s_range_scans, s_range_changed;      /* vertex range scan cache */
static uint32_t s_slm_hits, s_slm_miss;                            /* alpha slice memo */
static uint32_t s_range_verts;                                     /* vertices scanned */
static uint32_t s_at_mini, s_at_maxi;   /* the vertex range this draw's indices reach */
/* build 100: worked out only when the alpha-test analysis reads vertices (most draws settle before:
 * blended, remembered, or from constants) -- it was an index pass over every alpha-tested draw */
static const uint16_t *s_at_idx;
static uint32_t s_at_nidx;
static int s_at_range_due;
/* Lowest and highest index of a draw, and the indices rebased to the lowest:
 * every draw's indices go through these (two range passes and a rebase),
 * 8 at a time with NEON. */
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif
static void idx_range(const uint16_t *p, uint32_t n, uint32_t *plo, uint32_t *phi)
{
    uint32_t i = 0, lo = 0xFFFFu, hi = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    if (n >= 8) {
        uint16x8_t vlo = vdupq_n_u16(0xFFFFu), vhi = vdupq_n_u16(0);
        uint16x4_t l, h;
        for (; i + 8 <= n; i += 8) {
            uint16x8_t x = vld1q_u16(p + i);
            vlo = vminq_u16(vlo, x);
            vhi = vmaxq_u16(vhi, x);
        }
        l = vpmin_u16(vget_low_u16(vlo), vget_high_u16(vlo)); l = vpmin_u16(l, l); l = vpmin_u16(l, l);
        h = vpmax_u16(vget_low_u16(vhi), vget_high_u16(vhi)); h = vpmax_u16(h, h); h = vpmax_u16(h, h);
        lo = vget_lane_u16(l, 0);
        hi = vget_lane_u16(h, 0);
    }
#endif
    for (; i < n; i++) {
        if (p[i] < lo) lo = p[i];
        if (p[i] > hi) hi = p[i];
    }
    *plo = lo;
    *phi = hi;
}
static void idx_rebase(uint16_t *p, uint32_t n, uint16_t k)
{
    uint32_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    uint16x8_t vk = vdupq_n_u16(k);
    for (; i + 8 <= n; i += 8)
        vst1q_u16(p + i, vsubq_u16(vld1q_u16(p + i), vk));
#endif
    for (; i < n; i++)
        p[i] = (uint16_t)(p[i] - k);
}
static int s_plog_request;           /* log the next frame (RECOMP_GPU_EXPT asks, 10 s in) */

static int gpu_on(void)
{
    if (g_gpu_on < 0) {
        const char *e = getenv("RECOMP_GPU");
        g_gpu_on = e && atoi(e) > 0;
        if (g_gpu_on)
            fprintf(stderr, "  [GPU] hardware renderer on (GL)\n");
    }
    return g_gpu_on;
}

/* ---- context ------------------------------------------------------------ */

#if !defined(__vita__)
static SDL_Window *s_win;
static SDL_GLContext s_glctx;
#if defined(GLQ_DESKTOP)
static void gpu_desktop_swap(void) { SDL_GL_SwapWindow(s_win); }
#endif
#endif

/* GLSL -> Cg, for the Vita.
 *
 * vitaGL can take GLSL, but its translator runs inside glLinkProgram, prepends
 * an 11 KB header to every shader, and on the device it crashed there on the
 * very first program (build 5). Sony's compiler takes Cg directly, and the
 * GLSL this file generates is a small, regular subset, so it is rewritten
 * here instead: types and built-ins become Cg by macro, `attribute` becomes a
 * `varying in` (vitaGL binds those by name), and each varying gets a fixed
 * TEXCOORD by name so both stages of a program agree on it. Compile errors
 * then come back through glGetShaderInfoLog instead of taking the process. */
static int gpu_cg_slot(const char *name, size_t len)
{
    static const char *const names[] = { "v_d0", "v_d1", "v_fog", "v_t0", "v_t1", "v_t2", "v_t3" };
    int i;
    for (i = 0; i < 7; i++)
        if (strlen(names[i]) == len && !memcmp(names[i], name, len))
            return i;
    return len == 4 && !memcmp(name, "v_uv", 4) ? 0 : 7;
}

/* Fragment shaders can do their colour maths at half precision (vec2-4 and
 * float become half2-4 and half; the colour pipeline is 8 bits a channel and
 * the NV2A's own combiners only 9), which the Vita's shader units run at up
 * to twice the rate of full precision. Texture coordinates, which need the
 * full 32 bits, are written as fvec2/fvec4 and stay float. */
/* build 136: the Vita Cg compiler's options for every program, RECOMP_SHC_FAST=<fastmath><fastint>
 * (default "11", vitaGL's own). A program compiled with other options gets "// cg<m><i>" in front of
 * its source, so the shader cache keeps the two apart. */
static int s_cg_fm = -1, s_cg_fi = 1;
static void gpu_cg_opts(void)
{
    if (s_cg_fm < 0) {
        const char *e = getenv("RECOMP_SHC_FAST");
        s_cg_fi = !(e && e[0] && e[1] == '0');
        s_cg_fm = !(e && e[0] == '0');
    }
}
static char *gpu_glsl_to_cg_p(const char *src, int vs, int half)
{
    static const char *const pre_f =
        "#define vec2 float2\n#define vec3 float3\n#define vec4 float4\n"
        "#define fvec2 float2\n#define fvec4 float4\n#define ffloat float\n"
        "#define mix(a,b,c) lerp(a,b,c)\n#define fract(x) frac(x)\n"
        "#define inversesqrt rsqrt\n#define samplerCube samplerCUBE\n"
        "#define texture2D tex2D\n#define textureCube texCUBE\n";
    static const char *const pre_h =
        "#define vec2 half2\n#define vec3 half3\n#define vec4 half4\n#define float half\n"
        "#define fvec2 float2\n#define fvec4 float4\n#define ffloat float1\n"
        "#define mix(a,b,c) lerp(a,b,c)\n#define fract(x) frac(x)\n"
        "#define inversesqrt rsqrt\n#define samplerCube samplerCUBE\n"
        "#define texture2D tex2D\n#define textureCube texCUBE\n";
    const char *pre = (half && !vs) ? pre_h : pre_f;
    const char *body = strstr(src, "void main(");
    size_t cap = strlen(src) * 2 + 4096, n = 0;
    char *o = (char *)malloc(cap);
    const char *p = src;
    if (!o)
        return NULL;
    if (!body)
        body = src + strlen(src);
#define CG_PUT(str, len) do { size_t _l = (len); if (n + _l + 1 < cap) { memcpy(o + n, (str), _l); n += _l; } } while (0)
    gpu_cg_opts();
    if (s_cg_fm != 1 || s_cg_fi != 1) {
        char tag[16];
        const int tl = snprintf(tag, sizeof tag, "// cg%d%d\n", s_cg_fm, s_cg_fi);
        CG_PUT(tag, (size_t)tl);
    }
    CG_PUT(pre, strlen(pre));
    {
        const char *gl = vs ? "varying out float4 gl_Position : POSITION;\n"
                            : "varying out float4 gl_FragColor : COLOR;\n";
        CG_PUT(gl, strlen(gl));
    }
    /* Declarations: everything before main(), statement by statement. */
    while (p < body) {
        const char *e = memchr(p, ';', (size_t)(body - p));
        const char *st = p, *q;
        size_t sl;
        if (!e)
            break;
        while (st < e && (*st == ' ' || *st == '\n' || *st == '\t' || *st == '\r'))
            st++;
        sl = (size_t)(e - st);
        if (sl > 10 && !memcmp(st, "attribute ", 10)) {
            CG_PUT("varying in ", strlen("varying in "));
            CG_PUT(st + 10, sl - 10);
            CG_PUT(";\n", 2);
        } else if (sl > 8 && !memcmp(st, "varying ", 8)) {
            /* "varying <type> <name>" */
            char sem[32];
            const char *nm = st + sl;
            while (nm > st && nm[-1] != ' ')
                nm--;
            snprintf(sem, sizeof sem, " : TEXCOORD%d;\n", gpu_cg_slot(nm, (size_t)(st + sl - nm)));
            CG_PUT(vs ? "varying out " : "varying in ", strlen(vs ? "varying out " : "varying in "));
            CG_PUT(st + 8, sl - 8);
            CG_PUT(sem, strlen(sem));
        } else if (sl) {
            CG_PUT(st, sl);
            CG_PUT(";\n", 2);
        }
        p = e + 1;
        q = p;
        (void)q;
    }
    CG_PUT(body, strlen(body));
#undef CG_PUT
    o[n] = 0;
    return o;
}
static char *gpu_glsl_to_cg(const char *src, int vs) { return gpu_glsl_to_cg_p(src, vs, 0); }
static int s_gpu_half = -1;          /* RECOMP_GPU_HALF=0: fragment shaders at full precision */
/* Texture coordinates (build 88, from the Vita compiler's own counts, shcomp in Vita3K):
 *  - s_tsv: the per-texture scale (u_ts.xy: 1/size for linear textures, the render target's
 *    dynamic-resolution scale) is applied in the vertex shader (u_tsv) instead of per pixel;
 *  - s_tdirect: where the vertex program never writes oTn.w (w stays 1), the fragment shader
 *    samples v_tN.xy as it arrives -- a non-dependent read the SGX fetches before the shader
 *    runs -- instead of dividing by w first. Every texture read was dependent before: 543 ->
 *    380 pixel shader instructions over the game's 20 programs, and the reads' latency hidden.
 * RECOMP_GPU_TSV=0 / RECOMP_GPU_TDIRECT=0 turn them off (the first also turns off the second). */
static int s_tsv = -1, s_tdirect = -1;
/* build 127: stages whose texture is a rendered surface read through a format without alpha (u_ts[st].z = 1:
 * the sampled alpha is replaced by 1); the others have u_ts[st].z = 0, where max(a, 0) is a. The fragment
 * programs are generated for the mask instead of taking the max from a uniform: 1-2 instructions a pixel. */
static uint8_t s_aone;
static const char *const k_aone[4] = { " R8.a = 1.0;", " R9.a = 1.0;", " R10.a = 1.0;", " R11.a = 1.0;" };
#define AONE(st) (((s_aone >> (st)) & 1u) ? k_aone[st] : "")
static uint8_t s_cur_d1z;            /* build 127: this draw's vertex program leaves oD1 at (0,0,0,1) */
static uint8_t s_cur_tw = 0xFF;      /* this draw's vertex program's oTn.w writes (0xFF: not a vertex program) */
static void gpu_tc_flags(void)
{
    if (s_tsv < 0) {
        const char *e = getenv("RECOMP_GPU_TSV"), *d = getenv("RECOMP_GPU_TDIRECT");
        s_tsv = !e || e[0] != '0';
        s_tdirect = s_tsv && (!d || d[0] != '0');
    }
}

static char s_dump_tag[32] = "x";
static GLuint gpu_compile_body(GLenum type, const char *src)
{
    GLuint s;
    GLint ok = 0;
#if defined(__vita__)
    char *cg;
    int half;
    if (s_gpu_half < 0) {
        const char *e = getenv("RECOMP_GPU_HALF");
        s_gpu_half = !e || e[0] != '0';
    }
    half = s_gpu_half && type == GL_FRAGMENT_SHADER && strstr(src, "fvec4") != NULL;
    cg = gpu_glsl_to_cg_p(src, type == GL_VERTEX_SHADER, half);
    s = glCreateShader(type == GL_VERTEX_SHADER ? GL_CG_VERTEX_SHADER_EXT : GL_CG_FRAGMENT_SHADER_EXT);
#else
    s = glCreateShader(type);
    if (getenv("RECOMP_GPU_CG_TEST")) {     /* show what the Vita would compile */
        char *cg = gpu_glsl_to_cg_p(src, type == GL_VERTEX_SHADER, strstr(src, "fvec4") != NULL);
        static int shown;
        if (cg && strstr(src, "fvec4") && shown++ < 2) fprintf(stderr, "---- Cg ----\n%s\n------------\n", cg);
        free(cg);
    }
#endif
    {   /* RECOMP_GPU_SRC_DUMP=dir: every shader source, for checking them
         * against the Vita's GLSL translator off the device. */
        static int n;
        const char *dir = getenv("RECOMP_GPU_SRC_DUMP");
        if (dir) {
            char path[512];
            FILE *f;
            snprintf(path, sizeof path, "%s/%04d_%s_%s.glsl", dir, n,
                     type == GL_VERTEX_SHADER ? "vs" : "fs", s_dump_tag);
            if ((f = fopen(path, "w"))) { fputs(src, f); fclose(f); }
            {
                /* as the Vita compiles it: fragment shaders in half precision unless RECOMP_GPU_HALF=0 */
                const char *he = getenv("RECOMP_GPU_HALF");
                char *cg = gpu_glsl_to_cg_p(src, type == GL_VERTEX_SHADER,
                                            (!he || he[0] != '0') && type == GL_FRAGMENT_SHADER &&
                                            strstr(src, "fvec4") != NULL);
                snprintf(path, sizeof path, "%s/%04d_%s_%s.cg", dir, n,
                         type == GL_VERTEX_SHADER ? "vs" : "fs", s_dump_tag);
                if (cg && (f = fopen(path, "w"))) { fputs(cg, f); fclose(f); }
                free(cg);
            }
            n++;
        }
    }
#if defined(__vita__)
    {
        const char *srcs[1] = { cg ? cg : src };
        glShaderSource(s, 1, srcs, NULL);
    }
#else
    const char *srcs[2] = { "#version 120\n#define fvec2 vec2\n#define fvec4 vec4\n#define ffloat float\n", src };
    glShaderSource(s, 2, srcs, NULL);
#endif
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
#if defined(__vita__)
    if (!ok && half) {
        /* the half-precision form did not compile: say why once, and use
         * the full-precision one instead */
        static int told;
        char log[1024];
        GLsizei ln = 0;
        log[0] = 0;
        glGetShaderInfoLog(s, sizeof log, &ln, log);
        if (told++ < 3)
            fprintf(stderr, "  [GPU] half-precision shader did not compile, using full precision:\n%s\n", log);
        glDeleteShader(s);
        free(cg);
        cg = gpu_glsl_to_cg_p(src, 0, 0);
        s = glCreateShader(GL_CG_FRAGMENT_SHADER_EXT);
        {
            const char *srcs[1] = { cg ? cg : src };
            glShaderSource(s, 1, srcs, NULL);
        }
        glCompileShader(s);
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    }
#endif
    if (!ok) {
        static int shown;
        char log[2048];
        GLsizei n = 0;
        log[0] = 0;
        glGetShaderInfoLog(s, sizeof log, &n, log);
        if (shown++ < 6)
#if defined(__vita__)
            fprintf(stderr, "  [GPU] shader compile failed:\n%s\n--- source ---\n%s\n", log, cg ? cg : src);
#else
            fprintf(stderr, "  [GPU] shader compile failed:\n%s\n--- source ---\n%s\n", log, src);
#endif
    }
#if defined(__vita__)
    free(cg);
#endif
    return s;
}

static GLuint gpu_link_body(GLuint vs, GLuint fs)
{
    GLuint p = glCreateProgram();
    GLint ok = 0;
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "a_pos");
    glBindAttribLocation(p, 1, "a_d0");
    glBindAttribLocation(p, 2, "a_d1");
    glBindAttribLocation(p, 3, "a_fog");
    glBindAttribLocation(p, 4, "a_t0");
    glBindAttribLocation(p, 5, "a_t1");
    glBindAttribLocation(p, 6, "a_t2");
    glBindAttribLocation(p, 7, "a_t3");
    {   /* translated vertex programs read the title's arrays as a0..a15 */
        int i;
        for (i = 0; i < 16; i++) {
            char nm[8];
            snprintf(nm, sizeof nm, "a%d", i);
            glBindAttribLocation(p, (GLuint)i, nm);
        }
    }
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        GLsizei n = 0;
        glGetProgramInfoLog(p, sizeof log, &n, log);
        fprintf(stderr, "  [GPU] program link failed: %s\n", log);
    }
    return p;
}

/* build 102: shader compiles and links timed, for the hitch report (nv2a_gpu_hitch_info): vitaGL compiles
 * Cg at the first use of a program a run has not cached yet, tens of milliseconds on the GPU thread */
static uint32_t s_hf_sh_n, s_hf_sh_us;
static uint32_t s_hf_tex_n, s_hf_tex_kb;   /* texture uploads, never reset (the [FPS] line's counters are) */
#include "nv2a_shc.inc"     /* build 130: shaders compiled off the GPU thread */
/* lock: the compile may run the Vita's compiler, which the compiler thread may be running (nv2a_shc.inc) */
static GLuint gpu_compile_x(GLenum type, const char *src, int lock)
{
    const uint64_t t0 = gpu_now_us();
    GLuint s;
    if (lock) shc_lock();
    s = gpu_compile_body(type, src);
    if (lock) shc_unlock();
    s_hf_sh_n++;
    s_hf_sh_us += (uint32_t)(gpu_now_us() - t0);
    return s;
}
static GLuint gpu_compile(GLenum type, const char *src) { return gpu_compile_x(type, src, 1); }
/* (the cache has it: vitaGL reads the file and does not compile) */
static GLuint gpu_compile_nolock(GLenum type, const char *src) { return gpu_compile_x(type, src, 0); }
static GLuint gpu_link(GLuint vs, GLuint fs)
{
    const uint64_t t0 = gpu_now_us();
    const GLuint p = gpu_link_body(vs, fs);
    s_hf_sh_us += (uint32_t)(gpu_now_us() - t0);
    return p;
}

static volatile uint32_t s_hflip[8];       /* the last flips' intervals, us, by s_gpu_frame & 7 */
/* build 108: microseconds the GPU thread spent in its periodic reports ([FPS] every 5 s here, the
 * pushbuffer survey's [GPU]/[PB] every 10 s in xbox_memory_layout.c) -- 106-1's hitches came every 5
 * and 10 s, right after those reports */
volatile uint32_t g_gpu_report_us;
/* build 102: what the GPU thread did since the last call, for the game thread's [HITCH] line: [0] frames
 * flipped, [1] the longest flip interval among them (us, last 8 at most), [2] draws, [3] texture uploads,
 * [4] their KB, [5] shader compiles, [6] compile + link us, [7] executor busy us, [8] (108) report us.
 * Counters only grow here, so the reader's deltas need no lock. */
void nv2a_gpu_hitch_info(uint32_t out[10])
{
    extern volatile uint64_t g_pb_busy_us;
    static uint32_t prev[7], prev_frame;
    const uint32_t f = s_gpu_frame;
    uint32_t cur[7], i, n, mx = 0;
    cur[0] = s_gpu_draws; cur[1] = s_hf_tex_n; cur[2] = s_hf_tex_kb;
    cur[3] = s_hf_sh_n; cur[4] = s_hf_sh_us; cur[5] = (uint32_t)g_pb_busy_us; cur[6] = g_gpu_report_us;
    n = f - prev_frame;
    for (i = 0; i < n && i < 8u; i++) { const uint32_t v = s_hflip[(f - i) & 7u]; if (v > mx) mx = v; }
    out[0] = n; out[1] = mx;
    for (i = 0; i < 7; i++) { out[2 + i] = cur[i] - prev[i]; prev[i] = cur[i]; }
    out[9] = 0;
    prev_frame = f;
}

static const char *k_present_vs =
    "attribute vec4 a_pos;\n"
    "varying vec2 v_uv;\n"
    "void main() { v_uv = a_pos.zw; gl_Position = vec4(a_pos.xy, 0.0, 1.0); }\n";
static const char *k_present_fs =
    "uniform sampler2D u_tex;\n"
    "varying vec2 v_uv;\n"
    "void main() { gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb, 1.0); }\n";
/* Build 113: the title's gamma ramp (the Xbox's video DAC passes every pixel shown through it): the same
 * present with a 256x1 lookup per channel (u_lut, texture unit 1). The title's port reads the ramp out of
 * guest memory (xbox_host_gamma_ramp, dah2_d3d.c); an identity ramp keeps the plain present. */
static const char *k_present_gfs =
    "uniform sampler2D u_tex;\n"
    "uniform sampler2D u_lut;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  vec3 c = texture2D(u_tex, v_uv).rgb * (255.0/256.0) + (0.5/256.0);\n"
    "  gl_FragColor = vec4(texture2D(u_lut, vec2(c.r, 0.5)).r, texture2D(u_lut, vec2(c.g, 0.5)).g,\n"
    "                      texture2D(u_lut, vec2(c.b, 0.5)).b, 1.0);\n"
    "}\n";
__attribute__((weak)) int xbox_host_gamma_ramp(uint8_t out[768]) { (void)out; return 0; }
static GLuint s_present_gprog, s_gamma_tex;
static GLint s_present_gloc = -1;
static int s_gamma_on;
static uint8_t s_gamma_cur[768];
/* Build 123: the port's brightness (the settings panel's BRIGHTNESS, dah2_settings.c): a gamma lift
 * out = in^(1/g) through the same lookup. The game's colours on the Xbox were made for a TV, and the
 * Xbox captures of the sunny streets read like this render lifted by about 1.6-2.0 (sunlit pavement
 * 0.5 -> 0.75, shaded walls 0.2 -> 0.45, the player's suit in shade 0.2 -> 0.45): the lift brings up
 * what is dark against what is bright, which is the player against the street. 1.0 = as drawn. */
static volatile float s_port_gamma = 1.0f;
void nv2a_gpu_set_brightness(float g) { s_port_gamma = (g >= 0.5f && g <= 3.0f) ? g : 1.0f; }
GLuint g_fg_present_lut;               /* (nv2a_glq_fg.inc: the generated frames' present uses it too) */
/* At a present, now and then: the title's ramp and the port's lift, into the lookup texture when
 * either changed. */
static void gpu_gamma_poll(void)
{
    static int env = -1, have;
    static float applied_g = 1.0f;
    uint8_t r[768];
    int i, ident = 1, title, use_title;
    const float g = s_port_gamma;
    /* Opt-in (RECOMP_GAMMA=1): DAH2's ramp turned out to DARKEN (0 32 64 128 192 255 -> 0 18 49 117
     * 189 255, gamma ~1.15, set at the start of play) -- a TV-era curve; on the Vita's screen it only makes
     * dark scenes and the player darker, which is what the user asked to fix. Off, the port still logs it. */
    if (env < 0) { const char *e = getenv("RECOMP_GAMMA"); env = e && e[0] == '1'; }
    if (!s_present_gprog || (s_gpu_frame % 30u) != 1u)
        return;
    title = xbox_host_gamma_ramp(r);
    if (!title)
        for (i = 0; i < 256; i++) r[i] = r[256 + i] = r[512 + i] = (uint8_t)i;
    if (have && !memcmp(r, s_gamma_cur, sizeof r) && g == applied_g)
        return;
    if (title && (!have || memcmp(r, s_gamma_cur, sizeof r))) {
        int tid = 1;
        for (i = 0; i < 256; i++)
            if (r[i] != i || r[256 + i] != i || r[512 + i] != i) { tid = 0; break; }
        /* (only when the ramp changed: the title sets it rarely) */
        fprintf(stderr, "[GPU] gamma ramp from the title: %s (R 0:%u 32:%u 64:%u 128:%u 192:%u 255:%u, G 128:%u, B 128:%u)\n",
                tid ? "identity" : env ? "applied at the present" : "not applied (RECOMP_GAMMA=1 applies it)", r[0], r[32], r[64], r[128], r[192], r[255], r[256 + 128], r[512 + 128]);
    }
    if (g != applied_g || !have)
        fprintf(stderr, "[GPU] brightness %.2f%s\n", (double)g, g == 1.0f ? " (as drawn)" : " (a lift at the present)");
    have = 1;
    memcpy(s_gamma_cur, r, sizeof r);
    applied_g = g;
    use_title = 0;
    if (title && env)
        for (i = 0; i < 256; i++)
            if (r[i] != i || r[256 + i] != i || r[512 + i] != i) { use_title = 1; break; }
    ident = !use_title && g == 1.0f;
    if (!ident) {
        uint8_t px[256 * 4];
        const float inv = 1.0f / g;
        int c;
        for (i = 0; i < 256; i++) {
            for (c = 0; c < 3; c++) {
                const float base = (float)(use_title ? r[c * 256 + i] : i) / 255.0f;
                float v = powf(base, inv) * 255.0f + 0.5f;
                px[i * 4 + c] = (uint8_t)(v > 255.0f ? 255.0f : v);
            }
            px[i * 4 + 3] = 255;
        }
        if (!s_gamma_tex) glGenTextures(1, &s_gamma_tex);
        gpu_tb_active(1);
        gpu_tb_bind(GL_TEXTURE_2D, s_gamma_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gpu_tb_active(0);
    }
    s_gamma_on = !ident;
    g_fg_present_lut = s_gamma_on ? s_gamma_tex : 0;
}

/* ---- the port's settings panel (build 105) ---------------------------------
 * Text over the picture, drawn after the present: lines from xbox_host_overlay (the
 * title's port provides it -- dah2_settings.c), in a 5x7 pixel font of our own, from a 512x32
 * atlas (rows 0-7 white glyphs, 8-15 yellow, 16-23 grey; the panel's translucent black at
 * 504..511 x 24..31), blended with the present's vertex program and a fragment program that
 * keeps the texture's alpha. */
typedef struct { char text[48]; uint8_t color; } HostOverlayLine;
__attribute__((weak)) int xbox_host_overlay(HostOverlayLine *out, int max) { (void)out; (void)max; return 0; }
static const char *k_overlay_fs =
    "uniform sampler2D u_tex;\n"
    "varying vec2 v_uv;\n"
    "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";
static const char k_ov_chars[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:.-/()'<>,";
/* each glyph: 7 rows of 5 bits, top row first, leftmost pixel = bit 4 */
static const uint8_t k_ov_font[][7] = {
    {0,0,0,0,0,0,0},                                   /* space */
    {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30}, {14,17,16,16,16,17,14}, {30,17,17,17,17,17,30},   /* A B C D */
    {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16}, {14,17,16,23,17,17,15}, {17,17,17,31,17,17,17},   /* E F G H */
    {14,4,4,4,4,4,14}, {7,2,2,2,2,18,12}, {17,18,20,24,20,18,17}, {16,16,16,16,16,16,31},              /* I J K L */
    {17,27,21,21,17,17,17}, {17,17,25,21,19,17,17}, {14,17,17,17,17,17,14}, {30,17,17,30,16,16,16},    /* M N O P */
    {14,17,17,17,21,18,13}, {30,17,17,30,20,18,17}, {15,16,16,14,1,1,30}, {31,4,4,4,4,4,4},            /* Q R S T */
    {17,17,17,17,17,17,14}, {17,17,17,17,17,10,4}, {17,17,17,21,21,21,10}, {17,17,10,4,10,17,17},      /* U V W X */
    {17,17,10,4,4,4,4}, {31,1,2,4,8,16,31},                                                            /* Y Z */
    {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31}, {31,2,4,2,1,17,14},                 /* 0 1 2 3 */
    {2,6,10,18,31,2,2}, {31,16,30,1,1,17,14}, {6,8,16,30,17,17,14}, {31,1,2,4,8,8,8},                  /* 4 5 6 7 */
    {14,17,17,14,17,17,14}, {14,17,17,15,1,2,12},                                                      /* 8 9 */
    {0,12,12,0,12,12,0}, {0,0,0,0,0,12,12}, {0,0,0,31,0,0,0}, {1,1,2,4,8,16,16},                      /* : . - / */
    {2,4,8,8,8,4,2}, {8,4,2,2,2,4,8}, {12,4,8,0,0,0,0}, {2,4,8,16,8,4,2}, {8,4,2,1,2,4,8},            /* ( ) ' < > */
    {0,0,0,0,12,4,8},                                                                                  /* , */
};
static GLuint s_ov_prog, s_ov_tex;
static GLint s_ov_loc = -1;
static void gpu_use_program(GLuint prog);
static void gpu_overlay_init(void)
{
    static uint32_t px[32 * 512];
    static const uint32_t cols[3] = { 0xFFFFFFFFu, 0xFF40E0FFu, 0xFFB0B0B0u };   /* RGBA bytes, little-endian */
    int g, r, x, c;
    memset(px, 0, sizeof px);
    for (c = 0; c < 3; c++)
        for (g = 0; g < (int)(sizeof k_ov_font / sizeof k_ov_font[0]); g++)
            for (r = 0; r < 7; r++)
                for (x = 0; x < 5; x++)
                    if (k_ov_font[g][r] & (16 >> x)) px[(c * 8 + r) * 512 + g * 6 + x] = cols[c];
    for (r = 24; r < 32; r++)
        for (x = 504; x < 512; x++) px[r * 512 + x] = 0xC0000000u;          /* black, alpha 0.75 */
    glGenTextures(1, &s_ov_tex);
    gpu_tb_bind(GL_TEXTURE_2D, s_ov_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 512, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}
static int ov_glyph(char ch)
{
    const char *p;
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
    p = strchr(k_ov_chars, ch);
    return (p && ch) ? (int)(p - k_ov_chars) : 0;
}
static void gpu_overlay_draw(void)
{
    static float v[(2 + 12 * 48) * 6 * 4];
    HostOverlayLine lines[12];
    const int n = xbox_host_overlay(lines, 12);
    const int S = s_scr_h >= 540 ? 3 : 2, cw = 6 * S, lh = 10 * S;
    int i, j, maxc = 1, nv = 0, pw, ph, x0, y0;
    if (n <= 0 || !s_ov_prog || !s_ov_tex) return;
    for (i = 0; i < n; i++) { int l = (int)strlen(lines[i].text); if (l > maxc) maxc = l; }
    pw = (maxc + 4) * cw; ph = (n + 2) * lh;
    if (pw > s_scr_w) pw = s_scr_w;
    x0 = (s_scr_w - pw) / 2; y0 = (s_scr_h - ph) / 2;
#define OV_QUAD(X0, Y0, X1, Y1, U0, V0, U1, V1) do { \
        const float ax = -1.0f + 2.0f * (float)(X0) / (float)s_scr_w, bx = -1.0f + 2.0f * (float)(X1) / (float)s_scr_w; \
        const float ay = 1.0f - 2.0f * (float)(Y0) / (float)s_scr_h, by = 1.0f - 2.0f * (float)(Y1) / (float)s_scr_h; \
        const float q_[24] = { ax, ay, (U0), (V0),  bx, ay, (U1), (V0),  ax, by, (U0), (V1), \
                               bx, ay, (U1), (V0),  bx, by, (U1), (V1),  ax, by, (U0), (V1) }; \
        memcpy(&v[nv * 4], q_, sizeof q_); nv += 6; } while (0)
    OV_QUAD(x0, y0, x0 + pw, y0 + ph, 507.5f / 512.0f, 27.5f / 32.0f, 508.5f / 512.0f, 28.5f / 32.0f);
    for (i = 0; i < n; i++) {
        const int col = lines[i].color < 3 ? lines[i].color : 0;
        for (j = 0; lines[i].text[j] && j < 47; j++) {
            const int g = ov_glyph(lines[i].text[j]);
            const int x = x0 + 2 * cw + j * cw, y = y0 + lh + i * lh + (lh - 7 * S) / 2;
            if (!g) continue;
            OV_QUAD(x, y, x + 5 * S, y + 7 * S, (float)(g * 6) / 512.0f, (float)(col * 8) / 32.0f,
                    (float)(g * 6 + 5) / 512.0f, (float)(col * 8 + 7) / 32.0f);
        }
    }
#undef OV_QUAD
    glViewport(0, 0, s_scr_w, s_scr_h);
    gpu_use_program(s_ov_prog);
    gpu_tb_active(0);
    gpu_tb_bind(GL_TEXTURE_2D, s_ov_tex);
    glUniform1i(s_ov_loc, 0);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    for (i = 1; i < 8; i++) glDisableVertexAttribArray(i);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, v);
    glDrawArrays(GL_TRIANGLES, 0, nv);
    glDisable(GL_BLEND);
}


/* ---- renderer self-test ----------------------------------------------------
 *
 * A few tiny draws into a 16x16 target at start-up, each read back and
 * checked: vertex attribute formats, uniform arrays (indexed by a value from
 * a vertex, the way skinning indexes them), and the texture formats the title
 * uses. Mesa passes all of them; on the Vita a failure here names the part of
 * the GPU path that renders differently, straight from the log. On by default
 * on the Vita (RECOMP_GPU_SELFTEST=0 turns it off), opt-in elsewhere. */
/* Set when the self-test or a texture check finds the GPU's DXT path wrong:
 * from then on DXT textures are decoded on the CPU like everything else. */
static int s_dxt_broken;
static GLuint s_st_fbo, s_st_ptex;      /* kept for the texture checks (gpu_tex_check) */
static uint8_t s_st_dxt5big[2048];      /* 64x32 DXT5, all green opaque */
static int gpu_selftest_px(GLuint prog, const float *pos2, const void *attr, GLenum type,
                           GLint size, GLboolean norm, GLsizei astride, uint8_t *out, int full)
{
    glUseProgram(prog);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    {
        int a;
        for (a = 2; a < 16; a++) glDisableVertexAttribArray(a);
    }
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, pos2);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, size, type, norm, astride, attr);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    memset(out, 0, full ? 16 * 16 * 4 : 4);
    if (full) glReadPixels(0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, out);
    else      glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
    glDisableVertexAttribArray(1);
    return 1;
}

static int gpu_selftest_check(const char *what, const uint8_t got[4], const uint8_t want[4], int tol)
{
    int c, ok = 1;
    for (c = 0; c < 4; c++)
        if (abs((int)got[c] - (int)want[c]) > tol) ok = 0;
    fprintf(stderr, "[GPU] selftest %-22s got %3u %3u %3u %3u  want %3u %3u %3u %3u  %s\n", what,
            got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3], ok ? "ok" : "FAIL");
    return ok;
}

static void gpu_selftest(void)
{
    static const char *vs_attr =
        "attribute vec4 a0;\nattribute vec4 a1;\nvarying vec4 v_d0;\n"
        "void main() { v_d0 = a1; gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
    static const char *fs_attr =
        "varying vec4 v_d0;\nvoid main() { gl_FragColor = v_d0 * 0.5 + 0.5; }\n";
    static const char *vs_arr =
        "attribute vec4 a0;\nattribute vec4 a1;\nuniform vec4 c[8];\nvarying vec4 v_d0;\n"
        "void main() { v_d0 = c[int(a1.x + 0.5)]; gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
    static const char *fs_tex =
        "uniform sampler2D u_tex;\nvarying vec4 v_d0;\n"
        "void main() { gl_FragColor = texture2D(u_tex, v_d0.xy); }\n";
    static const float tri[6] = { -1, -1, 3, -1, -1, 3 };
    const char *e = getenv("RECOMP_GPU_SELFTEST");
    GLuint tex, fbo, p_attr, p_arr, p_tex;
    int fails = 0, i;
    uint8_t got[4];
#if defined(__vita__) && !defined(DAH2_RELEASE) && !defined(RECOMP_RELEASE)
    if (e && e[0] == '0') return;
#else
    /* build 132: off in release builds -- every hardware run has passed it (the cube note aside), and it
     * cost ~1.2 s of every boot (a GPU sync per check) plus, on a player's first run, compiling its
     * eight programs. RECOMP_GPU_SELFTEST=1 runs it. */
    if (!e || e[0] == '0') return;
#endif
    glGenTextures(1, &tex);
    gpu_tb_bind(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glViewport(0, 0, 16, 16);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    p_attr = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_attr), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
    p_arr = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_arr), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
    p_tex = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_attr), gpu_compile(GL_FRAGMENT_SHADER, fs_tex));

    {   /* attribute formats: (0.5, -0.5, 0.25, w) -> colour v*0.5+0.5 */
        static const float f4[3][4] = { { 0.5f, -0.5f, 0.25f, 1.0f }, { 0.5f, -0.5f, 0.25f, 1.0f },
                                        { 0.5f, -0.5f, 0.25f, 1.0f } };
        static const int16_t s4[3][4] = { { 16384, -16384, 8192, 32767 }, { 16384, -16384, 8192, 32767 },
                                          { 16384, -16384, 8192, 32767 } };
        static const int16_t s3[3][3] = { { 16384, -16384, 8192 }, { 16384, -16384, 8192 }, { 16384, -16384, 8192 } };
        static const int16_t si[3][4] = { { 1, 0, -1, 0 }, { 1, 0, -1, 0 }, { 1, 0, -1, 0 } };
        static const uint8_t u4[3][4] = { { 255, 0, 128, 255 }, { 255, 0, 128, 255 }, { 255, 0, 128, 255 } };
        static const struct { const char *name; const void *d; GLenum type; GLint size; GLboolean norm;
                              GLsizei stride; uint8_t want[4]; } t[] = {
            { "attr F32 x4",    f4, GL_FLOAT,         4, GL_FALSE, 16, { 191,  64, 159, 255 } },
            { "attr F32 x3",    f4, GL_FLOAT,         3, GL_FALSE, 16, { 191,  64, 159, 255 } },
            { "attr S16N x4",   s4, GL_SHORT,         4, GL_TRUE,   8, { 191,  64, 159, 255 } },
            { "attr S16N x3",   s3, GL_SHORT,         3, GL_TRUE,   6, { 191,  64, 159, 255 } },
            { "attr S16N x3 s8", s4, GL_SHORT,        3, GL_TRUE,   8, { 191,  64, 159, 255 } },
            { "attr S16N x2",   s4, GL_SHORT,         2, GL_TRUE,   8, { 191,  64, 128, 255 } },
            { "attr S16 x3",    si, GL_SHORT,         3, GL_FALSE,  8, { 255, 128,   0, 255 } },
            { "attr U8N x4",    u4, GL_UNSIGNED_BYTE, 4, GL_TRUE,   4, { 255, 128, 191, 255 } },
            { "attr U8N x3",    u4, GL_UNSIGNED_BYTE, 3, GL_TRUE,   4, { 255, 128, 191, 255 } },
        };
        for (i = 0; i < (int)(sizeof t / sizeof t[0]); i++) {
            gpu_selftest_px(p_attr, tri, t[i].d, t[i].type, t[i].size, t[i].norm, t[i].stride, got, 0);
            fails += !gpu_selftest_check(t[i].name, got, t[i].want, 3);
        }
    }
    {   /* a uniform array indexed by a vertex value */
        static const float idx[3][4] = { { 5, 0, 0, 0 }, { 5, 0, 0, 0 }, { 5, 0, 0, 0 } };
        float cv[8][4];
        static const uint8_t want[4] = { 255, 0, 128, 191 };
        for (i = 0; i < 8; i++) { cv[i][0] = -1; cv[i][1] = -1; cv[i][2] = -1; cv[i][3] = -1; }
        cv[5][0] = 1; cv[5][1] = -1; cv[5][2] = 0; cv[5][3] = 0.5f;
        glUseProgram(p_arr);
        glUniform4fv(glGetUniformLocation(p_arr, "c"), 8, &cv[0][0]);
        gpu_selftest_px(p_arr, tri, idx, GL_FLOAT, 4, GL_FALSE, 16, got, 0);
        fails += !gpu_selftest_check("uniform array c[i]", got, want, 3);
        {   /* the same array read at a fixed index, and indexed with the
             * whole attribute in use: which half of the above goes wrong */
            static const char *vs_fix =
                "attribute vec4 a0;\nattribute vec4 a1;\nuniform vec4 c[8];\nvarying vec4 v_d0;\n"
                "void main() { v_d0 = c[5] + a1*0.0; gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
            static const char *vs_dyn =
                "attribute vec4 a0;\nattribute vec4 a1;\nuniform vec4 c[8];\nvarying vec4 v_d0;\n"
                "void main() { int i = int(clamp(a1.x + 0.5, 0.0, 7.0)); v_d0 = c[i] + vec4(a1.yzw, 0.0)*0.0;"
                " gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
            GLuint p_fix = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_fix), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
            GLuint p_dyn = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_dyn), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
            glUseProgram(p_fix);
            glUniform4fv(glGetUniformLocation(p_fix, "c"), 8, &cv[0][0]);
            gpu_selftest_px(p_fix, tri, idx, GL_FLOAT, 4, GL_FALSE, 16, got, 0);
            fails += !gpu_selftest_check("uniform array c[5]", got, want, 3);
            glUseProgram(p_dyn);
            glUniform4fv(glGetUniformLocation(p_dyn, "c"), 8, &cv[0][0]);
            gpu_selftest_px(p_dyn, tri, idx, GL_FLOAT, 4, GL_FALSE, 16, got, 0);
            fails += !gpu_selftest_check("uniform array c[clamp]", got, want, 3);
        }
    }
    {   /* The packed vertex layout of a lit, textured mesh (the ground's):
         * float3 position, float2 texcoord, D3DCOLOR, 24 bytes a vertex, in
         * a buffer object behind a vertex array object and drawn indexed --
         * the way gpu_draw_program feeds the GPU. The colour must come out
         * per vertex, in RGBA order. */
        static const char *vs_mesh =
            "attribute vec4 a0;\nattribute vec4 a1;\nattribute vec4 a2;\nvarying vec4 v_d0;\n"
            "void main() { vec4 V0 = vec4(a0.xyz, 1.0); vec4 V1 = vec4(a1.xy, 0.0, 1.0); vec4 V2 = a2.bgra;\n"
            " v_d0 = V2 * 2.0 - 1.0 + V1 * 0.0; gl_Position = vec4(V0.xy, 0.0, 1.0); }\n";
        static const uint8_t want[4] = { 224, 192, 32, 255 };
        uint8_t vb[3 * 28];
        static const uint16_t ib[3] = { 0, 1, 2 };
        GLuint p_mesh = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_mesh), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
        int variant;
        for (variant = 0; variant < 3; variant++) {
            /* 0: stride 24 (float3 position), 1: stride 28 (float4
             * position, as the HUD's), 2: stride 24 from client memory */
            uint32_t stride = variant == 1 ? 28 : 24, pos_n = variant == 1 ? 4 : 3, k;
            GLuint vbo = 0, ibo = 0, vao = 0;
            static const char *names[3] = { "mesh f3/f2/color s24", "mesh f4/f2/color s28", "mesh s24 client" };
            memset(vb, 0, sizeof vb);
            for (k = 0; k < 3; k++) {
                float pos[4] = { tri[k * 2], tri[k * 2 + 1], 0.5f, 1.0f }, uv[2] = { 0.25f, 0.75f };
                uint8_t *v = vb + k * stride;
                memcpy(v, pos, pos_n * 4);
                memcpy(v + pos_n * 4, uv, 8);
                v[pos_n * 4 + 8] = 0x20; v[pos_n * 4 + 9] = 0xC0;      /* B G R A */
                v[pos_n * 4 + 10] = 0xE0; v[pos_n * 4 + 11] = 0xFF;
            }
            glUseProgram(p_mesh);
            if (variant != 2) {
                glGenBuffers(1, &vbo);
                glGenBuffers(1, &ibo);
                glBindBuffer(GL_ARRAY_BUFFER, vbo);
                glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(3 * stride), vb, GL_STATIC_DRAW);
            } else
                glBindBuffer(GL_ARRAY_BUFFER, 0);
            glGenVertexArrays(1, &vao);
            glBindVertexArray(vao);
            if (variant != 2) glBindBuffer(GL_ARRAY_BUFFER, vbo);
            {
                const uint8_t *base = variant != 2 ? NULL : vb;
                glVertexAttribPointer(0, (GLint)pos_n, GL_FLOAT, GL_FALSE, (GLsizei)stride, base);
                glEnableVertexAttribArray(0);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, (GLsizei)stride, base + pos_n * 4);
                glEnableVertexAttribArray(1);
                glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, (GLsizei)stride, base + pos_n * 4 + 8);
                glEnableVertexAttribArray(2);
            }
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
            if (variant != 2) {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
                glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof ib, ib, GL_STREAM_DRAW);
                glDrawRangeElements(GL_TRIANGLES, 0, 2, 3, GL_UNSIGNED_SHORT, (const void *)0);
            } else {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
                glDrawRangeElements(GL_TRIANGLES, 0, 2, 3, GL_UNSIGNED_SHORT, ib);
            }
            memset(got, 0, 4);
            glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
            fails += !gpu_selftest_check(names[variant], got, want, 3);
            glBindVertexArray(0);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            glDeleteVertexArrays(1, &vao);
            if (vbo) glDeleteBuffers(1, &vbo);
            if (ibo) glDeleteBuffers(1, &ibo);
        }
    }
    {   /* build 119: the head's vertex layout -- nine inputs at generic indices 0-4 and 10-13 (float3
         * position, float3 normal, two D3DCOLORs, float2, four float3 morph targets), interleaved in one
         * buffer behind a VAO, linked with gpu_link's a0..a15 bindings. One program, a selector uniform
         * picks the input that comes out as the colour: each input must arrive as itself. (The player's
         * head is drawn this way and reads dark on the Vita; a normal arriving as another input would
         * do exactly that.) */
        static const char *vs_9 =
            "attribute vec4 a0;\nattribute vec4 a1;\nattribute vec4 a2;\nattribute vec4 a3;\nattribute vec4 a4;\n"
            "attribute vec4 a10;\nattribute vec4 a11;\nattribute vec4 a12;\nattribute vec4 a13;\n"
            "uniform vec4 u_sa;\nuniform vec4 u_sb;\nvarying vec4 v_d0;\n"
            "void main() { vec3 v = a1.xyz*u_sa.x + a2.xyz*u_sa.y + a3.xyz*u_sa.z + vec3(a4.xy, 0.0)*u_sa.w\n"
            "  + a10.xyz*u_sb.x + a11.xyz*u_sb.y + a12.xyz*u_sb.z + a13.xyz*u_sb.w;\n"
            "  v_d0 = vec4(v, 1.0); gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
        static const float f1[3] = { 0.5f, -0.5f, 0.25f }, f4[2] = { -0.5f, 0.75f };
        static const float f10[3] = { 0.25f, 0.0f, -0.25f }, f11[3] = { -0.25f, 0.5f, 0.0f };
        static const float f12[3] = { 0.0f, -0.75f, 0.5f }, f13[3] = { 0.75f, 0.25f, -0.5f };
        static const uint8_t c2[4] = { 255, 0, 128, 255 }, c3[4] = { 0, 255, 64, 255 };
        static const uint8_t want9[8][4] = { { 191, 64, 159, 255 }, { 255, 128, 191, 255 }, { 128, 255, 160, 255 },
                                             { 64, 223, 128, 255 }, { 159, 128, 96, 255 }, { 96, 191, 128, 255 },
                                             { 128, 32, 191, 255 }, { 223, 159, 64, 255 } };
        static const char *const nm9[8] = { "9 inputs: a1 float3", "9 inputs: a2 color", "9 inputs: a3 color",
                                            "9 inputs: a4 float2", "9 inputs: a10 float3", "9 inputs: a11 float3",
                                            "9 inputs: a12 float3", "9 inputs: a13 float3" };
        static const uint16_t ib9[3] = { 0, 1, 2 };
        enum { S9 = 88 };                    /* 12 + 12 + 4 + 4 + 8 + 4 * 12 */
        uint8_t vb9[3 * S9];
        GLuint p9 = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_9), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
        GLuint vbo9 = 0, ibo9 = 0, vao9 = 0;
        GLint lsa = glGetUniformLocation(p9, "u_sa"), lsb = glGetUniformLocation(p9, "u_sb");
        int k, s;
        for (k = 0; k < 3; k++) {
            uint8_t *v = vb9 + k * S9;
            float pos[3] = { tri[k * 2], tri[k * 2 + 1], 0.5f };
            memcpy(v, pos, 12); memcpy(v + 12, f1, 12); memcpy(v + 24, c2, 4); memcpy(v + 28, c3, 4);
            memcpy(v + 32, f4, 8); memcpy(v + 40, f10, 12); memcpy(v + 52, f11, 12); memcpy(v + 64, f12, 12);
            memcpy(v + 76, f13, 12);
        }
        glUseProgram(p9);
        glGenBuffers(1, &vbo9); glGenBuffers(1, &ibo9);
        glBindBuffer(GL_ARRAY_BUFFER, vbo9);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof vb9, vb9, GL_STATIC_DRAW);
        glGenVertexArrays(1, &vao9);
        glBindVertexArray(vao9);
        glBindBuffer(GL_ARRAY_BUFFER, vbo9);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, S9, (const void *)0);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, S9, (const void *)12);
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, S9, (const void *)24);
        glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, S9, (const void *)28);
        glVertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, S9, (const void *)32);
        glVertexAttribPointer(10, 3, GL_FLOAT, GL_FALSE, S9, (const void *)40);
        glVertexAttribPointer(11, 3, GL_FLOAT, GL_FALSE, S9, (const void *)52);
        glVertexAttribPointer(12, 3, GL_FLOAT, GL_FALSE, S9, (const void *)64);
        glVertexAttribPointer(13, 3, GL_FLOAT, GL_FALSE, S9, (const void *)76);
        for (k = 0; k < 16; k++)
            if (k <= 4 || (k >= 10 && k <= 13)) glEnableVertexAttribArray((GLuint)k);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo9);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof ib9, ib9, GL_STREAM_DRAW);
        for (s = 0; s < 8; s++) {
            float sa[4] = { 0, 0, 0, 0 }, sb[4] = { 0, 0, 0, 0 };
            if (s < 4) sa[s] = 1.0f; else sb[s - 4] = 1.0f;
            glUniform4fv(lsa, 1, sa);
            glUniform4fv(lsb, 1, sb);
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawRangeElements(GL_TRIANGLES, 0, 2, 3, GL_UNSIGNED_SHORT, (const void *)0);
            memset(got, 0, 4);
            glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, got);
            fails += !gpu_selftest_check(nm9[s], got, want9[s], 3);
        }
        glBindVertexArray(0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        glDeleteVertexArrays(1, &vao9);
        glDeleteBuffers(1, &vbo9); glDeleteBuffers(1, &ibo9);
        for (k = 2; k < 16; k++) glDisableVertexAttribArray((GLuint)k);
    }
    {   /* build 119: the skinned programs' own pattern -- c[192], a bone index from a D3DCOLOR input times
         * c[191], areg = int(clamp(floor(x + 0.001), -86, 103)), rows c[areg + 86..88] -- next to fixed
         * reads of c[187] and c[190] (the head's ambient terms). Bone 5: c[101..103]. */
        static const char *vs_sk =
            "attribute vec4 a0;\nattribute vec4 a1;\nuniform vec4 c[192];\nuniform vec4 u_sa;\nuniform vec4 u_sb;\n"
            "varying vec4 v_d0;\n"
            "void main() { vec4 V3 = a1.bgra; vec4 R10 = V3 * c[191];\n"
            "  int areg = int(clamp(floor(R10.x + 0.001), -86.0, 103.0));\n"
            "  v_d0 = c[areg + 86]*u_sa.x + c[areg + 87]*u_sa.y + c[areg + 88]*u_sa.z + c[187]*u_sa.w + c[190]*u_sb.x;\n"
            "  gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
        static float cv[192][4];
        static const uint8_t bone[3][4] = { { 0, 0, 5, 0 }, { 0, 0, 5, 0 }, { 0, 0, 5, 0 } };   /* .bgra.x = byte 2 */
        static const char *const nm[5] = { "skin c[areg+86]", "skin c[areg+87]", "skin c[areg+88]", "skin c[187]", "skin c[190]" };
        static const float val[5][4] = { { 0.5f, -0.5f, 0.25f, 0.0f }, { -0.25f, 0.75f, 0.0f, 0.5f }, { 0.0f, 0.25f, -0.75f, -0.5f },
                                         { 0.75f, 0.0f, -0.25f, 0.25f }, { -0.5f, 0.5f, 0.5f, -0.25f } };
        GLuint psk = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_sk), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
        GLint lc = glGetUniformLocation(psk, "c"), lsa = glGetUniformLocation(psk, "u_sa"), lsb = glGetUniformLocation(psk, "u_sb");
        int k, s;
        for (k = 0; k < 192; k++) { cv[k][0] = -1; cv[k][1] = -1; cv[k][2] = -1; cv[k][3] = -1; }
        cv[191][0] = 765.0f; cv[191][1] = cv[191][2] = cv[191][3] = 765.0f;   /* 5/255 * 765 = 15 = 5 * 3 */
        memcpy(cv[101], val[0], 16); memcpy(cv[102], val[1], 16); memcpy(cv[103], val[2], 16);
        memcpy(cv[187], val[3], 16); memcpy(cv[190], val[4], 16);
        glUseProgram(psk);
        glUniform4fv(lc, 192, &cv[0][0]);
        for (s = 0; s < 5; s++) {
            float sa[4] = { 0, 0, 0, 0 }, sb[4] = { 0, 0, 0, 0 };
            uint8_t want[4];
            if (s < 4) sa[s] = 1.0f; else sb[0] = 1.0f;
            glUniform4fv(lsa, 1, sa);
            glUniform4fv(lsb, 1, sb);
            for (k = 0; k < 4; k++) want[k] = (uint8_t)((val[s][k] * 0.5f + 0.5f) * 255.0f + 0.5f);
            gpu_selftest_px(psk, tri, bone, GL_UNSIGNED_BYTE, 4, GL_TRUE, 4, got, 0);
            fails += !gpu_selftest_check(nm[s], got, want, 3);
        }
    }
    {   /* build 139: the skinned programs as the title's really run -- the address register set four times
         * (one bone per weight slot, R10.x .y .z .w), three rows read after each, c[191] = 128 and index
         * bytes 6m (the player's meshes: bones 0..25, rows 86..163), every bone in every slot. Each row holds
         * its own number; a wrong row or a zero shows as a mismatch. Only the failures and a total print. */
        static const char *vs_s4 =
            "attribute vec4 a0;\nattribute vec4 a1;\nuniform vec4 c[192];\nuniform vec4 u_sa;\nuniform vec4 u_sb;\n"
            "varying vec4 v_d0;\n"
            "void main() { vec4 V3 = a1.bgra; vec4 R10 = V3 * c[191]; vec4 r0; vec4 r1; vec4 r2; vec4 r3;\n"
            "  int areg = int(clamp(floor(R10.x + 0.001), -86.0, 103.0));\n"
            "  r0 = c[areg + 86]*u_sb.x + c[areg + 87]*u_sb.y + c[areg + 88]*u_sb.z;\n"
            "  areg = int(clamp(floor(R10.y + 0.001), -86.0, 103.0));\n"
            "  r1 = c[areg + 86]*u_sb.x + c[areg + 87]*u_sb.y + c[areg + 88]*u_sb.z;\n"
            "  areg = int(clamp(floor(R10.z + 0.001), -86.0, 103.0));\n"
            "  r2 = c[areg + 86]*u_sb.x + c[areg + 87]*u_sb.y + c[areg + 88]*u_sb.z;\n"
            "  areg = int(clamp(floor(R10.w + 0.001), -86.0, 103.0));\n"
            "  r3 = c[areg + 86]*u_sb.x + c[areg + 87]*u_sb.y + c[areg + 88]*u_sb.z;\n"
            "  v_d0 = r0*u_sa.x + r1*u_sa.y + r2*u_sa.z + r3*u_sa.w;\n"
            "  gl_Position = vec4(a0.xy, 0.0, 1.0); }\n";
        static float cv[192][4];
        GLuint ps4 = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_s4), gpu_compile(GL_FRAGMENT_SHADER, fs_attr));
        GLint lc = glGetUniformLocation(ps4, "c"), lsa = glGetUniformLocation(ps4, "u_sa"), lsb = glGetUniformLocation(ps4, "u_sb");
        int k, m, slot, row, bad = 0, total = 0;
        for (k = 0; k < 192; k++) {          /* row k: (k, 191 - k, k * 5 mod 192, 96) / 191, as -1..1 */
            cv[k][0] = (float)k / 191.0f * 2.0f - 1.0f;
            cv[k][1] = (float)(191 - k) / 191.0f * 2.0f - 1.0f;
            cv[k][2] = (float)((k * 5) % 192) / 191.0f * 2.0f - 1.0f;
            cv[k][3] = 0.0f;
        }
        cv[191][0] = cv[191][1] = cv[191][2] = cv[191][3] = 128.0f;
        glUseProgram(ps4);
        glUniform4fv(lc, 192, &cv[0][0]);
        for (m = 0; m <= 25; m++)
            for (slot = 0; slot < 4; slot++)
                for (row = 0; row < 3; row++) {
                    /* the slot's own bone m, the other slots other bones (m+7, m+13, m+19 mod 26) */
                    uint8_t bone[3][4], want[4];
                    float sa[4] = { 0, 0, 0, 0 }, sb[4] = { 0, 0, 0, 0 };
                    int j, v3[4];
                    const int kk = 86 + 3 * m + row;
                    for (j = 0; j < 4; j++) v3[j] = 6 * ((m + ((j - slot + 4) % 4) * 7 + (j != slot ? 6 : 0)) % 26);
                    v3[slot] = 6 * m;
                    for (j = 0; j < 3; j++) { bone[j][2] = (uint8_t)v3[0]; bone[j][1] = (uint8_t)v3[1]; bone[j][0] = (uint8_t)v3[2]; bone[j][3] = (uint8_t)v3[3]; }
                    sa[slot] = 1.0f; sb[row] = 1.0f;
                    glUniform4fv(lsa, 1, sa);
                    glUniform4fv(lsb, 1, sb);
                    want[0] = (uint8_t)((cv[kk][0] * 0.5f + 0.5f) * 255.0f + 0.5f);
                    want[1] = (uint8_t)((cv[kk][1] * 0.5f + 0.5f) * 255.0f + 0.5f);
                    want[2] = (uint8_t)((cv[kk][2] * 0.5f + 0.5f) * 255.0f + 0.5f);
                    want[3] = 128;
                    gpu_selftest_px(ps4, tri, bone, GL_UNSIGNED_BYTE, 4, GL_TRUE, 4, got, 0);
                    total++;
                    if (abs((int)got[0] - (int)want[0]) > 2 || abs((int)got[1] - (int)want[1]) > 2 || abs((int)got[2] - (int)want[2]) > 2) {
                        if (bad++ < 24) {
                            char nm4[40];
                            snprintf(nm4, sizeof nm4, "skin4 b%d s%d r%d", m, slot, row);
                            gpu_selftest_check(nm4, got, want, 2);
                        }
                    }
                }
        fprintf(stderr, "[GPU] selftest skin4 (26 bones x 4 slots x 3 rows): %d of %d wrong\n", bad, total);
        fails += bad != 0;
    }
    {   /* texture formats, sampled at the centre */
        static const float uv[3][4] = { { 0.5f, 0.5f, 0, 0 }, { 0.5f, 0.5f, 0, 0 }, { 0.5f, 0.5f, 0, 0 } };
        uint8_t dxt1[4 * 8], dxt5[4 * 16], rgba[16 * 16 * 4];
        static const uint8_t red[4] = { 255, 0, 0, 255 }, green[4] = { 0, 255, 0, 255 },
                             blue_a[4] = { 0, 0, 255, 128 };
        GLuint t2;
        for (i = 0; i < 4; i++) {            /* DXT1 8x8: four solid red blocks */
            uint8_t *b = dxt1 + i * 8;
            b[0] = 0x00; b[1] = 0xF8; b[2] = 0x1F; b[3] = 0x00; b[4] = b[5] = b[6] = b[7] = 0;
        }
        for (i = 0; i < 4; i++) {            /* DXT5 8x8: alpha 255, green */
            uint8_t *b = dxt5 + i * 16;
            memset(b, 0, 16);
            b[0] = 255; b[1] = 0;
            b[8] = 0xE0; b[9] = 0x07; b[10] = 0x1F; b[11] = 0x00;
        }
        for (i = 0; i < 128; i++) {          /* 16x8 blocks of the DXT5 green block */
            uint8_t *b = s_st_dxt5big + i * 16;
            memset(b, 0, 16);
            b[0] = 255; b[1] = 0;
            b[8] = 0xE0; b[9] = 0x07; b[10] = 0x1F; b[11] = 0x00;
        }
        for (i = 0; i < 16 * 16; i++) { rgba[i * 4] = 0; rgba[i * 4 + 1] = 0; rgba[i * 4 + 2] = 255; rgba[i * 4 + 3] = 128; }
        glGenTextures(1, &t2);
        gpu_tb_active(0);
        glUseProgram(p_tex);
        glUniform1i(glGetUniformLocation(p_tex, "u_tex"), 0);
#define GPU_ST_TEX(label, upload, want) do { \
            gpu_tb_bind(GL_TEXTURE_2D, t2); upload; \
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); \
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST); \
            gpu_selftest_px(p_tex, tri, uv, GL_FLOAT, 4, GL_FALSE, 16, got, 0); \
            fails += !gpu_selftest_check(label, got, want, 8); } while (0)
        {
            int f0 = fails;
            GPU_ST_TEX("tex DXT1 8x8", glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 8, 8, 0, 32, dxt1), red);
            GPU_ST_TEX("tex DXT5 8x8", glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 8, 8, 0, 64, dxt5), green);
            GPU_ST_TEX("tex DXT1 8x4", glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 8, 4, 0, 16, dxt1), red);
            GPU_ST_TEX("tex DXT5 64x32", glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 64, 32, 0, 2048, s_st_dxt5big), green);
            if (fails != f0) {
                s_dxt_broken = 1;
                fprintf(stderr, "[GPU] DXT textures render wrong on this GPU path: decoding them on the CPU\n");
            }
        }
        GPU_ST_TEX("tex RGBA 16x16", glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba), blue_a);
        GPU_ST_TEX("tex RGBA 12x10", glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 12, 10, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba), blue_a);
#undef GPU_ST_TEX
        { glDeleteTextures(1, &t2); gpu_tb_forget(); }
    }
    {   /* build 115: cube maps (the player's suit reflects one: prog 00061, a 64x64 DXT1 cube) -- which face
         * and which quarter of it a direction samples, against GL's table (the desktop's answer), for an
         * RGBA cube and a DXT1 one. A face or a flip off here = the reflection shows the wrong part of the sky. */
        static const char *fs_cube =
            "uniform samplerCube u_cube;\nvarying vec4 v_d0;\n"
            "void main() { gl_FragColor = textureCube(u_cube, v_d0.xyz); }\n";
        GLuint p_cube = gpu_link(gpu_compile(GL_VERTEX_SHADER, vs_attr), gpu_compile(GL_FRAGMENT_SHADER, fs_cube));
        GLuint tc;
        int kind;
        for (kind = 0; kind < 2 && p_cube; kind++) {
            int f, qd, bad = 0;
            char rep[24 * 12 + 1];
            size_t rl = 0;
            rep[0] = 0;
            glGenTextures(1, &tc);
            gpu_tb_active(0);
            gpu_tb_bind(GL_TEXTURE_CUBE_MAP, tc);
            for (f = 0; f < 6; f++) {
                if (kind == 0) {             /* RGBA 8x8: quarter q = (y/4)*2 + x/4 -> (40f+20, 60q+30, 77) */
                    uint8_t px[8 * 8 * 4];
                    int x, y;
                    for (y = 0; y < 8; y++)
                        for (x = 0; x < 8; x++) {
                            uint8_t *p = px + (y * 8 + x) * 4;
                            p[0] = (uint8_t)(40 * f + 20); p[1] = (uint8_t)(60 * ((y / 4) * 2 + x / 4) + 30); p[2] = 77; p[3] = 255;
                        }
                    glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
                } else {                     /* DXT1 8x8: block q solid, r5 = 5f+2, g6 = 15q+5 */
                    uint8_t blk[4 * 8];
                    int b;
                    for (b = 0; b < 4; b++) {
                        const uint16_t c0 = (uint16_t)(((5 * f + 2) << 11) | ((15 * b + 5) << 5) | 9);
                        uint8_t *p = blk + b * 8;
                        p[0] = (uint8_t)c0; p[1] = (uint8_t)(c0 >> 8); p[2] = p[3] = 0; p[4] = p[5] = p[6] = p[7] = 0;
                    }
                    glCompressedTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 8, 8, 0, 32, blk);
                }
            }
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glUseProgram(p_cube);
            glUniform1i(glGetUniformLocation(p_cube, "u_cube"), 0);
            for (f = 0; f < 6; f++)
                for (qd = 0; qd < 4; qd++) {
                    /* GL's table inverted: sc, tc = -0.5 / +0.5 for the quarter's column / row, |major| = 1 */
                    const float sc = (qd & 1) ? 0.5f : -0.5f, tcv = (qd & 2) ? 0.5f : -0.5f;
                    float d[3][4];
                    int v, gf, gq;
                    float rx = 0, ry = 0, rz = 0;
                    switch (f) {
                    case 0: rx = 1;  rz = -sc; ry = -tcv; break;
                    case 1: rx = -1; rz = sc;  ry = -tcv; break;
                    case 2: ry = 1;  rx = sc;  rz = tcv;  break;
                    case 3: ry = -1; rx = sc;  rz = -tcv; break;
                    case 4: rz = 1;  rx = sc;  ry = -tcv; break;
                    default: rz = -1; rx = -sc; ry = -tcv; break;
                    }
                    for (v = 0; v < 3; v++) { d[v][0] = rx; d[v][1] = ry; d[v][2] = rz; d[v][3] = 1.0f; }
                    gpu_selftest_px(p_cube, tri, d, GL_FLOAT, 4, GL_FALSE, 16, got, 0);
                    if (kind == 0) {
                        gf = ((int)got[0] - 20 + 20) / 40; gq = ((int)got[1] - 30 + 30) / 60;
                    } else {
                        const int r5 = ((int)got[0] * 31 + 127) / 255, g6 = ((int)got[1] * 63 + 127) / 255;
                        gf = (r5 - 2 + 2) / 5; gq = (g6 - 5 + 7) / 15;
                    }
                    if (gf != f || gq != qd) {
                        bad++;
                        if (rl + 12 < sizeof rep) rl += (size_t)snprintf(rep + rl, sizeof rep - rl, " %d%d>%d%d", f, qd, gf, gq);
                    }
                }
            fprintf(stderr, "[GPU] selftest cube %s: %d of 24 directions sample a different face/quarter than GL's table%s%s\n",
                    kind ? "DXT1" : "RGBA", bad, bad ? " (face quarter > got):" : "", rep);
            fails += bad != 0;
            glDeleteTextures(1, &tc);
            gpu_tb_forget();
        }
    }
    fprintf(stderr, "[GPU] selftest: %d failed\n", fails);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    s_st_fbo = fbo;                 /* kept: the game's textures are checked in it */
    s_st_ptex = p_tex;
    (void)tex;
    glUseProgram(0);
    s_cur_prog = 0;
    s_cur_fbo = 0xFFFFFFFFu;
    gpu_state_forget();
    glViewport(0, 0, s_scr_w, s_scr_h);
}

static void gpu_init(void)
{
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    if (gpu_ready)
        return;
    gpu_state_forget();
#if defined(__vita__)
    extern void vita_gpu_init_display(int *w, int *h);
    vita_gpu_init_display(&s_scr_w, &s_scr_h);
#else
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "  [GPU] SDL video init failed: %s\n", SDL_GetError());
        g_gpu_on = 0;
        return;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    s_win = SDL_CreateWindow("DAH2 (GPU)", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                             s_scr_w, s_scr_h, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!s_win || !(s_glctx = SDL_GL_CreateContext(s_win))) {
        fprintf(stderr, "  [GPU] GL context failed: %s\n", SDL_GetError());
        g_gpu_on = 0;
        return;
    }
    SDL_GL_SetSwapInterval(0);
    fprintf(stderr, "  [GPU] GL %s / %s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER));
#endif
    glGenTextures(1, &s_white_tex);
    gpu_tb_bind(GL_TEXTURE_2D, s_white_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    s_present_prog = gpu_link(gpu_compile(GL_VERTEX_SHADER, k_present_vs),
                              gpu_compile(GL_FRAGMENT_SHADER, k_present_fs));
    s_present_gprog = gpu_link(gpu_compile(GL_VERTEX_SHADER, k_present_vs),
                               gpu_compile(GL_FRAGMENT_SHADER, k_present_gfs));     /* build 113: gamma */
    if (s_present_gprog) {
        s_present_gloc = glGetUniformLocation(s_present_gprog, "u_tex");
        glUseProgram(s_present_gprog);
        glUniform1i(glGetUniformLocation(s_present_gprog, "u_lut"), 1);
        glUseProgram(0);
    }
    s_ov_prog = gpu_link(gpu_compile(GL_VERTEX_SHADER, k_present_vs),
                         gpu_compile(GL_FRAGMENT_SHADER, k_overlay_fs));     /* build 105: the settings panel */
    if (s_ov_prog) { s_ov_loc = glGetUniformLocation(s_ov_prog, "u_tex"); gpu_overlay_init(); }
    (void)s_present_vbo_dummy;
    gpu_selftest();
    shc_start();                  /* build 130: after the first compiles (vitaGL has started the compiler) */
#if defined(GLQ_DESKTOP)
    glq_set_swap_hook(gpu_desktop_swap);
#endif
    gpu_ready = 1; glq_start();   /* build 29: from here GL calls go to the GL thread (nv2a_glq.h) */
}

/* ---- render targets ----------------------------------------------------- */

typedef struct {
    uint32_t va;            /* colour surface guest address */
    int w, h;               /* its size in the title's pixels */
    GLuint tex, fbo;
    uint32_t zva;           /* depth surface currently attached */
    GLuint depth;
    uint32_t last_frame;
    int tw, th;             /* the GL texture's size (render scale, below) */
    int cw, ch;             /* the part of it the last frame drew into (dynamic resolution) */
    uint32_t rs_gen;        /* the render scale it was made for */
} GpuRT;

/* ---- render scale and dynamic resolution (Nov 12) ------------------------
 * Screen-sized targets (the title's width >= 512: the back buffers and the
 * full-screen effect surfaces) can be stored larger or smaller than the
 * title made them; smaller ones (reflections, shadows, glows) keep their
 * size. Positions reach GL in the title's pixels (u_vp divides by the
 * title's size), so only the viewport, the scissor, the depth buffer's size
 * and the scale a target is sampled with change.
 *   RECOMP_GPU_RSCALE=native: the Vita's screen, 960x544 for 640x480 (the
 *     title renders anamorphic 16:9) -- sharper, 1.7 times the pixels;
 *     =<x> or <x>x<y>: other factors (0.25..2).
 *   RECOMP_GPU_RDYN=1 (Killzone: Mercenary's dynamic resolution, horizontal
 *     only): while the GPU is still busy with the frame before when the next
 *     one is handed over (vitaGL's scene fence, nv2a_glq.c), screen-sized
 *     targets draw into a narrower part of their texture -- down to
 *     RECOMP_GPU_RDYN_MIN (0.75) of the width, in steps of 32 pixels -- and
 *     back up when it keeps up; the present stretches that part over the
 *     screen. RECOMP_GPU_RDYN_AB=<s> switches it on and off every s seconds;
 *     RECOMP_GPU_RDYN_TEST=<s> (desktop) steps through fixed widths. */
static float s_rs_x = 1.0f, s_rs_y = 1.0f, s_rs_k = 1.0f, s_rs_kmin = 0.75f;
static int s_rs_ready, s_rs_dyn, s_rs_ab, s_rs_test;
static uint32_t s_rs_gen = 1;
static uint32_t s_rt_epoch = 1;          /* build 101: bumped whenever a target or depth buffer changes */
static uint64_t s_rs_t0;
static float s_rs_busy;                 /* EMA of "the GPU was behind at the hand-over" */
static uint32_t s_rs_steps_dn, s_rs_steps_up, s_rs_kframes;
static double s_rs_ksum;
static void rs_setup(void)
{
    const char *e, *d, *m;
    if (s_rs_ready) return;
    s_rs_ready = 1;
    e = getenv("RECOMP_GPU_RSCALE");
#if defined(__vita__)
    /* Build 89: the Vita's own 960x544 with dynamic width by default (87-3: 22.6-23.9 fps against
     * 22.8 at 640x480; the GPU fell behind in heavy scenes only with dynamic width off).
     * RECOMP_GPU_RSCALE=1 (and RECOMP_GPU_RDYN=0) for the old 640x480. */
    if (!e) {
        e = "native";
        if (!getenv("RECOMP_GPU_RDYN")) setenv("RECOMP_GPU_RDYN", "1", 0);
        if (!getenv("RECOMP_GPU_RDYN_MIN")) setenv("RECOMP_GPU_RDYN_MIN", "0.67", 0);
    }
#endif
    if (e && !strcmp(e, "native")) { s_rs_x = 960.0f / 640.0f; s_rs_y = 544.0f / 480.0f; }
    else if (e) {
        float x = (float)atof(e), y = x;
        const char *xs = strchr(e, 'x');
        if (xs) y = (float)atof(xs + 1);
        if (x >= 0.25f && x <= 2.0f) s_rs_x = x;
        if (y >= 0.25f && y <= 2.0f) s_rs_y = y;
    }
    d = getenv("RECOMP_GPU_RDYN");
    s_rs_dyn = d && d[0] == '1';
    m = getenv("RECOMP_GPU_RDYN_MIN");
    if (m) { s_rs_kmin = (float)atof(m); if (s_rs_kmin < 0.4f) s_rs_kmin = 0.4f; if (s_rs_kmin > 1.0f) s_rs_kmin = 1.0f; }
    if ((e = getenv("RECOMP_GPU_RDYN_AB"))) s_rs_ab = atoi(e);
    if ((e = getenv("RECOMP_GPU_RDYN_TEST"))) s_rs_test = atoi(e);
    if (s_rs_ab > 0 || s_rs_test > 0) s_rs_dyn = 1;
    if (s_rs_x != 1.0f || s_rs_y != 1.0f || s_rs_dyn)
        fprintf(stderr, "[GPU] render scale %.3f x %.3f for screen-sized targets (640x480 -> %dx%d)%s\n",
                (double)s_rs_x, (double)s_rs_y, (int)(640 * s_rs_x + 0.5f), (int)(480 * s_rs_y + 0.5f),
                s_rs_dyn ? "; dynamic width on" : "");
}
static inline int rs_screen(int gw) { return gw >= 512; }
/* the frame just handed over: was the GPU still busy with the one before? */
extern int nv2a_gpu_behind(void) __attribute__((weak));
/* build 105: the settings screen's switch (dah2_settings.c) */
void nv2a_gpu_set_fg_user(int on) { glq_fg_user(on); }
int nv2a_gpu_fg_available(void) { return glq_fg_mode() > 0; }
/* build 104: frame generation's governor. On while the title presents every second refresh
 * (30 fps: each frame becomes two); off for RECOMP_FG_REST seconds (15) when the GPU stays
 * behind with the width already at its frame-generation minimum (RECOMP_FG_RMIN, 0.55) for
 * three seconds -- then 30 fps at the usual width, and another try. */
static float s_rs_kmin_fg = 0.55f;
/* build 106: and off when it costs the game frames -- the executor waiting at its swaps for the GL
 * thread (which makes both drawings) more than RECOMP_FG_WAITMS (3) ms a frame on average (105-1: 23 ms,
 * the game at 18 fps): the GL thread is the limit, not the GPU, and nothing narrower helps. Rests grow
 * 15 -> 30 -> 60 -> 120 s while it keeps failing; a minute on without trouble resets them. */
static void rs_fg_governor(uint64_t now, float *k)
{
    static int init, rest = 15, fails;
    static float waitms = 3.0f, wait_ema;
    static uint64_t at_min_since, off_until, last_wait, on_since;
    extern int xbox_host_present_interval(void);
    int want;
    if (glq_fg_mode() <= 0) return;
    if (!init) {
        const char *e = getenv("RECOMP_FG_RMIN");
        init = 1;
        if (e) { s_rs_kmin_fg = (float)atof(e); if (s_rs_kmin_fg < 0.4f) s_rs_kmin_fg = 0.4f; if (s_rs_kmin_fg > 1.0f) s_rs_kmin_fg = 1.0f; }
        if ((e = getenv("RECOMP_FG_REST"))) rest = atoi(e);
        if ((e = getenv("RECOMP_FG_WAITMS"))) waitms = (float)atof(e);
        last_wait = glq_swap_wait_total_us();
    }
    want = xbox_host_present_interval() == 2 && now >= off_until;
    {
        const uint64_t tw = glq_swap_wait_total_us();
        const float w = (float)(tw - last_wait) / 1000.0f;
        last_wait = tw;
        if (glq_fg_engaged()) {
            if (!on_since) on_since = now;
            wait_ema += (w - wait_ema) * 0.1f;
            if (now - on_since > 60000000u) fails = 0;
            if (rest > 0 && now - on_since > 1000000u && wait_ema > waitms) {
                const int r = rest << (fails < 3 ? fails : 3);
                fprintf(stderr, "[FG] the GL thread cannot make both drawings in time (the game waited %.1f ms a frame): "
                                "30 fps for %d s (t=%.1f s)\n", (double)wait_ema, r, now / 1e6);
                off_until = now + (uint64_t)r * 1000000u;
                fails++;
                want = 0;
            }
        } else {
            on_since = 0;
            wait_ema = 0.0f;
        }
    }
    if (want && glq_fg_engaged() && s_rs_dyn) {
        if (*k <= s_rs_kmin_fg + 0.001f && s_rs_busy > 0.6f) {
            if (!at_min_since) at_min_since = now;
            else if (now - at_min_since > 3000000u && rest > 0) {
                fprintf(stderr, "[FG] the GPU cannot draw two frames per frame at width %.2f: 30 fps for %d s (t=%.1f s)\n",
                        (double)*k, rest, now / 1e6);
                off_until = now + (uint64_t)rest * 1000000u;
                want = 0;
                s_rs_busy = 0.0f;
                at_min_since = 0;
            }
        } else
            at_min_since = 0;
    }
    {
        static int set = 1;                /* (what the governor last asked for; the player's setting is apart) */
        if (want != set) {
            if (want && off_until) fprintf(stderr, "[FG] frame generation on again (t=%.1f s)\n", now / 1e6);
            glq_fg_engage(want);
            set = want;
        }
    }
}
static void rs_tick(void)
{
    static const float steps[4] = { 1.0f, 0.75f, 0.875f, 0.625f };
    uint64_t now;
    float k = s_rs_k;
    rs_setup();
    if (!s_rs_dyn && !s_rs_ab) { rs_fg_governor(gpu_now_us(), &k); return; }
    now = gpu_now_us();
    if (!s_rs_t0) s_rs_t0 = now;
    if (s_rs_test > 0) {
        k = steps[((now - s_rs_t0) / 1000000u / (uint64_t)s_rs_test) % 4u];
    } else {
        if (s_rs_ab > 0) {
            const int on = (((now - s_rs_t0) / 1000000u / (uint64_t)s_rs_ab) & 1u) == 0;
            if (on != s_rs_dyn) {
                s_rs_dyn = on;
                fprintf(stderr, "[GPU] dynamic resolution %s from now (t=%.1f s)\n", on ? "on" : "off", now / 1e6);
            }
        }
        if (!s_rs_dyn) k = 1.0f;
        else {
            /* narrower only while frames miss the title's rate (its present
             * interval of 60 Hz refreshes) with the GPU behind: a steady
             * 30 fps keeps its full width even when the GPU is near its limit */
            static uint64_t last;
            extern int xbox_host_present_interval(void);
            const int iv = xbox_host_present_interval();
            const uint64_t dt = last ? now - last : 0, target = (uint64_t)(iv > 0 ? iv : 1) * 16683u;
            const int behind = nv2a_gpu_behind ? nv2a_gpu_behind() : 0;
            const int late = dt > target + 3000u;
            last = now;
            /* (build 106: the same rule with frame generation on -- 104's "behind at the swap"
             * alone narrowed the picture to 0.60 while the GL thread, not the GPU, was the limit) */
            s_rs_busy += ((behind && late ? 1.0f : 0.0f) - s_rs_busy) * 0.1f;
            if (s_rs_busy > 0.35f) { k -= 0.01f; s_rs_steps_dn++; }
            else if (s_rs_busy < 0.05f) { k += 0.004f; s_rs_steps_up++; }
        }
    }
    rs_fg_governor(now, &k);
    if (k < (glq_fg_engaged() ? s_rs_kmin_fg : s_rs_kmin)) k = glq_fg_engaged() ? s_rs_kmin_fg : s_rs_kmin;
    if (k > 1.0f) k = 1.0f;
    s_rs_k = k;
    s_rs_ksum += k; s_rs_kframes++;
    if (s_rs_kframes >= 600u) {
        fprintf(stderr, "[GPU] dynamic resolution: mean width %.2f of %d (now %.2f), frames late with the GPU behind %.0f%% (EMA), %u steps down, %u up%s\n",
                s_rs_ksum / s_rs_kframes, (int)(640 * s_rs_x + 0.5f), (double)s_rs_k, (double)(s_rs_busy * 100.0f),
                s_rs_steps_dn, s_rs_steps_up, glq_fg_engaged() ? " (frame generation on: GPU behind at the swap)" : "");
        s_rs_ksum = 0; s_rs_kframes = 0; s_rs_steps_dn = s_rs_steps_up = 0;
    }
}
/* the viewport and scissor for a target: the title's clip rectangle in its
 * pixels, onto the part of the texture this frame draws into */
static void rs_view(GpuRT *rt)
{
    int cw = rt->tw, ch = rt->th;
    if (rs_screen(rt->w) && s_rs_k < 1.0f) {
        cw = ((int)(rt->tw * s_rs_k) + 16) & ~31;
        if (cw > rt->tw) cw = rt->tw;
        if (cw < 64) cw = 64;
    }
    rt->cw = cw; rt->ch = ch;
    gpu_viewport(0, 0, cw, ch);
    if (s_gpu.clip_x == 0 && s_gpu.clip_y == 0 && (int)s_gpu.clip_w >= rt->w && (int)s_gpu.clip_h >= rt->h)
        gpu_scissor(0, 0, 0, 0, 0);
    else if (cw == rt->w && ch == rt->h)
        gpu_scissor(1, (int)s_gpu.clip_x, (int)s_gpu.clip_y, (int)s_gpu.clip_w, (int)s_gpu.clip_h);
    else {
        /* build 102: the pixels whose centres fall inside the scaled clip
         * rectangle -- the ones a quad over that rectangle covers. Rounding
         * outwards (floor/ceil, before 102) let a clear reach one row or
         * column more than the title's mask quads, which then showed: the
         * radar's thin dark square at 960x544. */
        const float fx = (float)cw / (float)rt->w, fy = (float)ch / (float)rt->h;
        const int x0 = (int)ceilf((float)s_gpu.clip_x * fx - 0.5f), y0 = (int)ceilf((float)s_gpu.clip_y * fy - 0.5f);
        const int x1 = (int)ceilf((float)(s_gpu.clip_x + s_gpu.clip_w) * fx - 0.5f);
        const int y1 = (int)ceilf((float)(s_gpu.clip_y + s_gpu.clip_h) * fy - 0.5f);
        gpu_scissor(1, x0, y0, x1 - x0, y1 - y0);
    }
}
/* texture coordinates in the title's pixels -> this target's GL texture */
static inline float rs_fx(const GpuRT *rt) { return (float)rt->cw / ((float)rt->w * (float)rt->tw); }
static inline float rs_fy(const GpuRT *rt) { return (float)rt->ch / ((float)rt->h * (float)rt->th); }
static GpuRT s_rts[GPU_MAX_RT];
static int s_nrts;
/* build 116: a render target's size by its framebuffer, for the GL thread's GPU scene profile
 * (nv2a_glq.c, RECOMP_GPU_SCENEPROF): read without a lock, rarely, for a report */
int nv2a_gpu_fbo_info(unsigned fbo, int *w, int *h, unsigned *va)
{
    int i;
    for (i = 0; i < s_nrts && i < GPU_MAX_RT; i++)
        if (s_rts[i].fbo == fbo) { *w = s_rts[i].tw; *h = s_rts[i].th; *va = s_rts[i].va; return 1; }
    return 0;
}

typedef struct { uint32_t va; int w, h; GLuint rb; } GpuDepth;
static GpuDepth s_depths[16];
static int s_ndepths;

static GLuint gpu_depth_for(uint32_t zva, int w, int h)
{
    int i;
    for (i = 0; i < s_ndepths; i++)
        if (s_depths[i].va == zva && s_depths[i].w >= w && s_depths[i].h >= h)
            return s_depths[i].rb;
    for (i = 0; i < s_ndepths; i++)
        if (s_depths[i].va == zva)
            break;
    if (i == s_ndepths) {
        if (s_ndepths == 16) i = (int)(zva >> 12) & 15; else s_ndepths++;
    } else {
        glDeleteRenderbuffers(1, &s_depths[i].rb);
        s_rt_epoch++;
    }
    s_depths[i].va = zva;
    s_depths[i].w = w;
    s_depths[i].h = h;
    glGenRenderbuffers(1, &s_depths[i].rb);
    glBindRenderbuffer(GL_RENDERBUFFER, s_depths[i].rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    return s_depths[i].rb;
}

/* build 96: addresses that have ever been a render target, by a small hash: most lookups (every
 * texture stage of every draw) are for ordinary textures and now stop here instead of scanning all
 * the targets. A mark is never cleared: a stale one only costs the scan. */
static uint8_t s_rt_mark[1024];
#define GPU_RT_MARK(va) s_rt_mark[(((va) >> 12) ^ ((va) >> 22)) & 1023u]
static GpuRT *gpu_rt_find(uint32_t va)
{
    int i;
    static int on = -1;
    if (on < 0) { const char *e = getenv("RECOMP_GPU_RT_MARK"); on = !e || e[0] != '0'; }
#if !defined(__vita__)
    if (on && !GPU_RT_MARK(va)) {  /* (desktop: check the shortcut) */
        static int bad;
        for (i = 0; i < s_nrts; i++)
            if (s_rts[i].va == va && bad++ < 20)
                fprintf(stderr, "[RTMARK] %08X is target %d but not marked\n", va, i);
        return NULL;
    }
#else
    if (on && !GPU_RT_MARK(va))
        return NULL;
#endif
    for (i = 0; i < s_nrts; i++)
        if (s_rts[i].va == va)
            return &s_rts[i];
    return NULL;
}

static GpuRT *gpu_rt_for(uint32_t va, int w, int h)
{
    GpuRT *rt = gpu_rt_find(va);
    rs_setup();
    s_rt_epoch++;                  /* (only reached on a miss of gpu_bind_surface's draw-before cache) */
    if (rt && rt->tex && rt->rs_gen != s_rs_gen) {          /* made for another render scale */
        glDeleteFramebuffers(1, &rt->fbo);
        { glDeleteTextures(1, &rt->tex); gpu_tb_forget(); }
        rt->fbo = rt->tex = 0;
    }
    if (rt && (rt->w < w || rt->h < h)) {
        glDeleteFramebuffers(1, &rt->fbo);
        { glDeleteTextures(1, &rt->tex); gpu_tb_forget(); }
        rt->fbo = rt->tex = 0;
    }
    if (!rt) {
        int i, oldest = 0;
        if (s_nrts < GPU_MAX_RT)
            rt = &s_rts[s_nrts++];
        else {
            for (i = 1; i < s_nrts; i++)
                if (s_rts[i].last_frame < s_rts[oldest].last_frame) oldest = i;
            rt = &s_rts[oldest];
            glDeleteFramebuffers(1, &rt->fbo);
            { glDeleteTextures(1, &rt->tex); gpu_tb_forget(); }
        }
        memset(rt, 0, sizeof *rt);
        rt->va = va;
        GPU_RT_MARK(va) = 1;
    }
    if (!rt->tex) {
        rt->w = w > rt->w ? w : rt->w;
        rt->h = h > rt->h ? h : rt->h;
        rt->tw = rs_screen(rt->w) ? (int)((float)rt->w * s_rs_x + 0.5f) : rt->w;
        rt->th = rs_screen(rt->w) ? (int)((float)rt->h * s_rs_y + 0.5f) : rt->h;
        if (rt->tw > 2048) rt->tw = 2048;
        if (rt->th > 2048) rt->th = 2048;
        rt->cw = rt->tw; rt->ch = rt->th;
        rt->rs_gen = s_rs_gen;
        glGenTextures(1, &rt->tex);
        gpu_tb_bind(GL_TEXTURE_2D, rt->tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, rt->tw, rt->th, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &rt->fbo);
        glq_fg_fbo_class(rt->fbo, rs_screen(rt->w));   /* build 104: small targets are not drawn again */
        glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
        s_cur_fbo = rt->fbo;
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt->tex, 0);
        rt->zva = 0;
        rt->depth = 0;
        if (rt->tw != rt->w || rt->th != rt->h)
            fprintf(stderr, "  [GPU] render target %08X %dx%d (stored %dx%d)\n", va, rt->w, rt->h, rt->tw, rt->th);
        else
            fprintf(stderr, "  [GPU] render target %08X %dx%d\n", va, rt->w, rt->h);
    }
    return rt;
}


/* Stencil written as colour. For its shadow volumes the title points the
 * colour surface at its own Z24S8 depth buffer, enables only the blue byte
 * -- the stencil byte -- and blends +1 / -1 into it (two-sided colour, signed
 * add), then tests that stencil under a full-screen darkening quad. A GL
 * colour target cannot alias a depth buffer, so such a draw goes to the
 * surface that owns the depth buffer with colour writes off, and its blend
 * becomes stencil increments and decrements (gpu_sv_ops). Without this the
 * volumes landed in a texture nobody read and the darkening covered the
 * whole screen: the dark sky and dim lighting of build 15. */
static int s_sv_alias;                 /* this draw: colour surface == depth buffer */
static GpuRT *s_zrt;                   /* the surface the depth buffer was last bound to */

/* Bind the surface the title is drawing into, with its depth buffer. */
static GpuRT *gpu_bind_surface(int want_depth)
{
    uint32_t bpp, va;
    int w, h;
    GpuRT *rt;
    /* build 101: the same surface state as the draw before (the target changes a few times a
     * frame): its target, without the address lookups. Any target or depth buffer made, resized or
     * dropped since (s_rt_epoch), or a new render scale, and it is looked up again. */
    static struct { uint32_t k[11]; GpuRT *rt; } lc;
    const uint32_t key[11] = { s_gpu.color_offset, s_gpu.zeta_offset, s_gpu.pitch, s_gpu.format,
                               s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h,
                               (uint32_t)want_depth, s_rt_epoch, s_rs_gen };
    if (lc.rt && gpu_weq(lc.k, key, sizeof key)) {
        rt = lc.rt;
        s_sv_alias = 0;
        rt->last_frame = s_gpu_frame;
        if (s_cur_fbo != rt->fbo) {
            glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
            s_cur_fbo = rt->fbo;
            s_fbo_switches++;
        }
        if (want_depth && s_gpu.zeta_offset)
            s_zrt = rt;
#if !defined(__vita__)
        {   /* desktop: the target the lookup would give */
            static uint32_t n, bad;
            const uint32_t cva = dma_resolve(s_gpu.color_offset);
            if ((rt->va != cva || (want_depth && s_gpu.zeta_offset && rt->zva != dma_resolve(s_gpu.zeta_offset))) && bad++ < 20)
                fprintf(stderr, "[SURFCACHE] kept target %08X (depth %08X) for %08X\n", rt->va, rt->zva, cva);
            if ((++n & 0xFFFFFu) == 0)
                fprintf(stderr, "[SURFCACHE] %u kept, %u wrong\n", n, bad);
        }
#endif
        rs_view(rt);
        return rt;
    }
    lc.rt = NULL;
    bpp = surface_bpp();
    s_sv_alias = 0;
    if (!s_gpu.color_offset || !s_gpu.pitch || (bpp != 2 && bpp != 4))
        return NULL;
    va = dma_resolve(s_gpu.color_offset);
    if (s_gpu.zeta_offset && va == dma_resolve(s_gpu.zeta_offset)) {
        rt = s_zrt;
        if (!rt || rt->zva != va || !rt->fbo || ((s_gpu.format >> 4) & 0xF) != 2)
            return NULL;                   /* no stencil to write into */
        s_sv_alias = 1;
        rt->last_frame = s_gpu_frame;
        if (s_cur_fbo != rt->fbo) {
            glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
            s_cur_fbo = rt->fbo;
            s_fbo_switches++;
        }
        rs_view(rt);
        return rt;
    }
    w = (int)(s_gpu.pitch / bpp);
    h = (int)(s_gpu.clip_y + s_gpu.clip_h);
    if (w > 2048) w = 2048;
    if (h < 1) h = 1;
    if (h > 2048) h = 2048;
    rt = gpu_rt_for(va, w, h);
    rt->last_frame = s_gpu_frame;
    if (s_cur_fbo != rt->fbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
        s_cur_fbo = rt->fbo;
        s_fbo_switches++;
    }
    if (want_depth && s_gpu.zeta_offset) {
        uint32_t zva = dma_resolve(s_gpu.zeta_offset);
        GLuint rb = gpu_depth_for(zva, rt->tw, rt->th);
        if (rt->zva != zva || rt->depth != rb) {
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
            rt->zva = zva;
            rt->depth = rb;
        }
        s_zrt = rt;
    }
    /* (a clip rectangle covering the whole surface needs no scissor at all) */
    rs_view(rt);
    {   /* (the key as it stands now: gpu_rt_for / gpu_depth_for may have moved the epoch) */
        const uint32_t k2[11] = { s_gpu.color_offset, s_gpu.zeta_offset, s_gpu.pitch, s_gpu.format,
                                  s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h,
                                  (uint32_t)want_depth, s_rt_epoch, s_rs_gen };
        memcpy(lc.k, k2, sizeof k2);
        lc.rt = rt;
    }
    return rt;
}

/* ---- textures ------------------------------------------------------------ */

typedef struct {
    uint32_t va, fmt, w, h, pitch, palette, cube, filter;
    uint32_t hash, checked_frame, last_frame;
    GLuint tex;
    uint32_t params;           /* filter/wrap last set on it (0 = none yet) */
    uint32_t mips;             /* mip levels it has on the GPU */
    uint8_t amin;              /* lowest alpha in it (0 = not known) */
    uint8_t stable;            /* checks in a row that found it unchanged */
} GpuTex;
static GpuTex s_texs[GPU_MAX_TEX];
static int s_ntexs;
static uint32_t *s_decode;

static size_t s_decode_cap;

static uint32_t gpu_tex_bytes(const Texture *t)
{
    uint32_t block = d3d8_format_dxt_block_bytes(t->color);
    uint32_t w = t->width ? t->width : 1, h = t->height ? t->height : 1;
    if (!tex_size_from_format(t->color))
        return t->pitch * h;
    if (block)
        return ((w + 3) / 4) * ((h + 3) / 4) * block;
    return w * h * tex_texel_bytes(t->color);
}

/* Sparse content hash: enough to notice a texture that was rewritten, cheap
 * enough to do once per texture per frame. */
static uint32_t gpu_tex_hash(const Texture *t)
{
    uint32_t bytes = gpu_tex_bytes(t), h = 2166136261u, i, step, n;
    const uint8_t *p = XBOX_HOSTPTR(t->offset);
    if (t->cube)
        bytes = tex_face_stride(t) * 6;
    n = bytes / 4;
    if (!n) return h;
    /* 128 words spread over the texture: enough to see a video frame or a
     * reloaded level texture change; every texture in use is checked once a
     * frame, so on the Vita this was ~150k scattered reads a frame at 512. */
    step = n > 128 ? n / 128 : 1;
    /* each sample is usually a cache miss of its own: ask for all of them
     * first, so the misses overlap instead of following one another */
    if (step >= 8)
        for (i = 0; i < n; i += step)
            __builtin_prefetch((const void *)((const uint32_t *)p + i));
    for (i = 0; i < n; i += step)
        h = (h ^ ((const uint32_t *)p)[i]) * 16777619u;
    h = (h ^ ((const uint32_t *)p)[n - 1]) * 16777619u;
    if (t->palette) {
        const uint32_t *pal = (const uint32_t *)XBOX_HOSTPTR(t->palette);
        for (i = 0; i < 256; i += 7)
            h = (h ^ pal[i]) * 16777619u;
    }
    return h;
}

/* Texture replacement (RECOMP_TEX_REPLACE=file).
 *
 * Built by a script from the user's own disc: dah2_ps2glyphs.py turns the PS2
 * version's button pictures into replacements for the Xbox ones. Each entry is
 * keyed by an FNV-1a checksum of the Xbox texture's bytes, so a picture is
 * swapped wherever the title loads it -- every level carries its own copy --
 * and nothing else is ever touched. Rectangles listed as "keep" stay as the
 * Xbox drew them (icons the PS2 sheet has no twin for). */
typedef struct {
    uint32_t key;
    uint16_t w, h, nkeep;
    const uint16_t *keep;               /* nkeep * (x0, y0, x1, y1) */
    const uint8_t *rgba;                /* w * h * 4, RGBA */
} GpuRepl;
static GpuRepl *s_repl;
static int s_nrepl = -1;

static void gpu_repl_load(void)
{
    const char *path = getenv("RECOMP_TEX_REPLACE");
    uint8_t *buf;
    long n;
    uint32_t i, cnt, off;
    FILE *f;

    s_nrepl = 0;
    if (!path || !(f = fopen(path, "rb")))
        return;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (uint8_t *)malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n || n < 8 || memcmp(buf, "DGL1", 4)) {
        fclose(f);
        free(buf);
        return;
    }
    fclose(f);
    memcpy(&cnt, buf + 4, 4);
    s_repl = (GpuRepl *)calloc(cnt ? cnt : 1, sizeof *s_repl);
    for (i = 0, off = 8; i < cnt && off + 12 <= (uint32_t)n; i++) {
        GpuRepl *r = &s_repl[s_nrepl];
        memcpy(&r->key, buf + off, 4);
        memcpy(&r->w, buf + off + 4, 2);
        memcpy(&r->h, buf + off + 6, 2);
        memcpy(&r->nkeep, buf + off + 8, 2);
        off += 12;
        r->keep = (const uint16_t *)(buf + off);
        off += 8u * r->nkeep;
        r->rgba = buf + off;
        off += (uint32_t)r->w * r->h * 4u;
        if (off > (uint32_t)n)
            break;
        s_nrepl++;
    }
    fprintf(stderr, "[GPU] %d texture replacements from %s\n", s_nrepl, path);
}

/* a title's own picture patches (DAH2: dah2_glyphs.c); 1 = it changed rgba (w * h, RGBA) */
__attribute__((weak)) int recomp_tex_patch(uint32_t key, uint32_t w, uint32_t h, uint8_t *rgba)
{
    (void)key; (void)w; (void)h; (void)rgba;
    return 0;
}

static void gpu_repl_apply(const Texture *t, uint32_t w, uint32_t h)
{
    uint32_t key = 0, i, x, y;
    int have = 0, k;
    if (s_nrepl < 0)
        gpu_repl_load();
#if !defined(__vita__)
    {   /* desktop RECOMP_TEX_DUMPKEYS=<prefix>: the three Xbox button sheets, decoded, as <prefix><key>.rgba */
        static const char *pre; static int init;
        if (!init) { init = 1; pre = getenv("RECOMP_TEX_DUMPKEYS"); }
        if (pre && tex_texel_bytes(t->color) == 4 && !t->cube && w <= 256 && h <= 256) {
            const uint8_t *p = XBOX_HOSTPTR(t->offset);
            uint32_t j, nb = w * h * 4u, kk = 2166136261u;
            for (j = 0; j < nb; j++) kk = (kk ^ p[j]) * 16777619u;
            if (kk == 0x90A5CF34u || kk == 0x5E3F4A8Bu || kk == 0x687AD3ABu) {
                char path[512]; FILE *f;
                snprintf(path, sizeof path, "%s%08X_%ux%u.rgba", pre, kk, w, h);
                if ((f = fopen(path, "rb"))) fclose(f);
                else if ((f = fopen(path, "wb"))) { fwrite(s_decode, 4, (size_t)w * h, f); fclose(f); fprintf(stderr, "[GPU] dumped button sheet %s\n", path); }
            }
        }
    }
#endif
    if (tex_texel_bytes(t->color) != 4 || t->cube)
        return;
    for (i = 0; i < (uint32_t)s_nrepl; i++) {
        const GpuRepl *r = &s_repl[i];
        if (r->w != w || r->h != h)
            continue;
        if (!have) {
            const uint8_t *p = XBOX_HOSTPTR(t->offset);
            uint32_t j, nb = w * h * 4u;
            key = 2166136261u;
            for (j = 0; j < nb; j++)
                key = (key ^ p[j]) * 16777619u;
            have = 1;
        }
        if (key != r->key)
            continue;
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                int kept = 0;
                for (k = 0; k < r->nkeep && !kept; k++) {
                    const uint16_t *q = r->keep + 4 * k;
                    kept = x >= q[0] && y >= q[1] && x < q[2] && y < q[3];
                }
                if (!kept)
                    memcpy(&s_decode[(size_t)y * w + x], r->rgba + ((size_t)y * w + x) * 4, 4);
            }
        {
            static int shown;
            if (shown++ < 16)
                fprintf(stderr, "[GPU] texture %08X %ux%u replaced (key %08X)\n", t->offset, w, h, key);
        }
        return;
    }
    /* build 147: no picture from the file for it -- the title's own patches (dah2_glyphs.c: the port's
     * PlayStation-style button pictures, drawn without either disc), if it has any */
    if (w == 128 && (h == 128 || h == 80)) {
        if (!have) {
            const uint8_t *p = XBOX_HOSTPTR(t->offset);
            uint32_t j, nb = w * h * 4u;
            key = 2166136261u;
            for (j = 0; j < nb; j++)
                key = (key ^ p[j]) * 16777619u;
        }
        if (recomp_tex_patch(key, w, h, (uint8_t *)s_decode)) {
            static int shown;
            if (shown++ < 16)
                fprintf(stderr, "[GPU] texture %08X %ux%u: the port's button pictures (key %08X)\n", t->offset, w, h, key);
#if !defined(__vita__)
            {   const char *pre = getenv("RECOMP_TEX_DUMPKEYS");
                if (pre) { char path[512]; FILE *f; snprintf(path, sizeof path, "%s%08X_%ux%u_patched.rgba", pre, key, w, h);
                    if ((f = fopen(path, "wb"))) { fwrite(s_decode, 4, (size_t)w * h, f); fclose(f); } } }
#endif
        }
    }
}

static uint32_t s_up_levels;     /* mip levels the last gpu_tex_upload gave the GPU */
static uint8_t s_up_amin;        /* ... and the lowest alpha in what it gave (0 = not known) */
static uint32_t s_tex_up_n, s_tex_up_kb;   /* uploads, for the [FPS] line */

/* Lowest alpha in DXT data (n blocks of `block` bytes, format fmt). */
static uint8_t dxt_alpha_min(const uint8_t *b, uint32_t n, uint32_t block, uint32_t fmt)
{
    uint32_t k, q, amin = 255;
    for (k = 0; k < n && amin; k++, b += block) {
        if (fmt == 0x0C) {                           /* DXT1: see-through texels */
            uint32_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
            uint32_t bits = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
            if (c0 <= c1)
                for (q = 0; q < 16; q++)
                    if (((bits >> (2 * q)) & 3) == 3) { amin = 0; break; }
        } else if (fmt == 0x0E) {                    /* DXT3: explicit 4-bit alpha */
            for (q = 0; q < 8; q++) {
                uint32_t lo = (b[q] & 15u) * 17u, hi = (b[q] >> 4) * 17u;
                if (lo < amin) amin = lo;
                if (hi < amin) amin = hi;
            }
        } else {                                     /* DXT5: interpolated alpha */
            uint32_t a0 = b[0], a1 = b[1], pal[8];
            uint64_t idx = 0;
            for (q = 0; q < 6; q++) idx |= (uint64_t)b[2 + q] << (8 * q);
            pal[0] = a0; pal[1] = a1;
            if (a0 > a1)
                for (q = 2; q < 8; q++) pal[q] = ((8 - q) * a0 + (q - 1) * a1) / 7;
            else {
                for (q = 2; q < 6; q++) pal[q] = ((6 - q) * a0 + (q - 1) * a1) / 5;
                pal[6] = 0; pal[7] = 255;
            }
            for (q = 0; q < 16; q++) {
                uint32_t a = pal[(idx >> (3 * q)) & 7];
                if (a < amin) amin = a;
            }
        }
    }
    return (uint8_t)(amin ? amin : 0);
}
static void gpu_tex_upload_inner(const Texture *t, GLenum target, uint32_t face_off);
static void gpu_tex_upload(const Texture *t, GLenum target, uint32_t face_off)
{
    uint32_t ph = g_gpu_phase;
    GPU_PH(GPU_PH_TEXUP);
    gpu_tex_upload_inner(t, target, face_off);
    GPU_PH(ph);
}
static void gpu_tex_upload_inner(const Texture *t, GLenum target, uint32_t face_off)
{
    uint32_t w = t->width, h = t->height, x, y;
    s_up_levels = 1;
    s_up_amin = 0;
    s_tex_up_n++;
    s_tex_up_kb += gpu_tex_bytes(t) >> 10;
    s_hf_tex_n++;
    s_hf_tex_kb += gpu_tex_bytes(t) >> 10;
    if (!w || !h || w > 4096 || h > 4096)
        return;
    /* DXT goes to the GPU as it is: both GPUs sample S3TC natively. Decoding
     * it to RGBA here cost a function call per texel at every level load and
     * four to eight times the memory -- most of this title's textures are
     * DXT, and on the Vita that is the difference between fitting and not. */
    {
        static int dxt_ok = -1;
        uint32_t block = d3d8_format_dxt_block_bytes(t->color);
        if (dxt_ok < 0)
            dxt_ok = !getenv("RECOMP_GPU_NO_DXT") && !getenv("RECOMP_TEX_DUMP");
        if (block && dxt_ok && !s_dxt_broken) {
            GLenum ifmt = t->color == 0x0C ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
                        : t->color == 0x0E ? GL_COMPRESSED_RGBA_S3TC_DXT3_EXT
                                           : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
            const uint8_t *p = XBOX_HOSTPTR(t->offset) + face_off;
            uint32_t sz = ((w + 3) / 4) * ((h + 3) / 4) * block;
            static int mips_on = -1;
            glCompressedTexImage2D(target, 0, ifmt, (GLsizei)w, (GLsizei)h, 0, (GLsizei)sz, p);
            s_up_levels = 1;
            s_up_amin = dxt_alpha_min(p, sz / block, block, t->color);
            /* The smaller levels, where the title has them (they follow level
             * 0 in memory). Without them every distant or sloping surface
             * samples the full-size image -- slow on any GPU's texture cache
             * and a shimmer on screen. Down to 4x4: one whole DXT block. */
            if (mips_on < 0) {
                const char *e = getenv("RECOMP_GPU_MIPS");
                mips_on = !e || e[0] != '0';
            }
            if (mips_on && target == GL_TEXTURE_2D && t->levels > 1) {
                uint32_t lw = w, lh = h, off = sz, lv;
                for (lv = 1; lv < t->levels; lv++) {
                    uint32_t lsz;
                    lw >>= 1; lh >>= 1;
                    if (lw < 4 || lh < 4)
                        break;
                    lsz = (lw / 4) * (lh / 4) * block;
                    glCompressedTexImage2D(target, (GLint)lv, ifmt, (GLsizei)lw, (GLsizei)lh, 0, (GLsizei)lsz, p + off);
                    if (s_up_amin) {
                        uint8_t am = dxt_alpha_min(p + off, lsz / block, block, t->color);
                        if (am < s_up_amin) s_up_amin = am;
                    }
                    off += lsz;
                    s_up_levels++;
                }
            }
#if !defined(__vita__)
            if (target == GL_TEXTURE_2D)
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)s_up_levels - 1);
#endif
            return;
        }
    }
    if ((size_t)w * h > s_decode_cap) {
        free(s_decode);
        s_decode_cap = (size_t)w * h;
        s_decode = (uint32_t *)malloc(s_decode_cap * 4);
    }
    /* The common 32-bit and palettised formats, a row at a time: Morton
     * order walked with the masked increment instead of a sample_tex call
     * (and a full swizzle_offset) per texel. Level loads on the Vita spent
     * most of their GPU-thread time here. */
    {
        uint32_t f = t->color, lf;
        int sw = d3d8_format_is_swizzled(f);
        lf = sw ? linear_twin(f) : f;
        if ((lf == 0x12 || lf == 0x1E || (f == 0x0B && t->palette))
            && (!sw || ((w & (w - 1)) == 0 && (h & (h - 1)) == 0))) {
            const uint8_t *src = XBOX_HOSTPTR(t->offset) + face_off;
            const uint32_t *pal = f == 0x0B ? (const uint32_t *)XBOX_HOSTPTR(t->palette) : NULL;
            uint32_t mx = 0, my = 0, oy = 0, orx = lf == 0x1E ? 0xFF000000u : 0u;
            if (sw)
                xbox_swizzle_masks(w, h, &mx, &my);
            for (y = 0; y < h; y++) {
                uint32_t ox = 0, *out = &s_decode[(size_t)y * w];
                const uint8_t *row = sw ? src : src + (size_t)y * t->pitch;
                for (x = 0; x < w; x++) {
                    uint32_t idx = sw ? oy + ox : x, argb;
                    argb = pal ? pal[row[idx]] : ((const uint32_t *)row)[idx];
                    argb |= orx;
                    out[x] = (argb & 0xFF00FF00u) | ((argb >> 16) & 0xFFu) | ((argb & 0xFFu) << 16);
                    if (sw) ox = (ox - mx) & mx;
                }
                if (sw) oy = (oy - my) & my;
            }
            {   /* RECOMP_TEX_VERIFY: check the fast path against sample_tex */
                static int verify = -1, bad;
                if (verify < 0) verify = getenv("RECOMP_TEX_VERIFY") != NULL;
                if (verify) {
                    Texture tt = *t;
                    uint32_t nbad = 0;
                    tt.addr_u = tt.addr_v = 1;
                    for (y = 0; y < h; y++)
                        for (x = 0; x < w; x++) {
                            uint32_t argb = 0xFFFF00FFu, c;
                            sample_tex(&tt, face_off, x, y, &argb);
                            c = (argb & 0xFF00FF00u) | ((argb >> 16) & 0xFFu) | ((argb & 0xFFu) << 16);
                            if (c != s_decode[(size_t)y * w + x]) nbad++;
                        }
                    if (nbad && bad++ < 20)
                        fprintf(stderr, "[TEXV] fmt %02X %ux%u: %u texels differ\n", f, w, h, nbad);
                    else if (!nbad && verify++ < 6)
                        fprintf(stderr, "[TEXV] fmt %02X %ux%u ok\n", f, w, h);
                }
            }
            goto decoded;
        }
    }
    /* sample_tex already knows every format the executor understands
     * (swizzled, DXT, palettised, linear); wrap mode 0 never folds a
     * coordinate inside the image. */
    {
        Texture tt = *t;
        tt.addr_u = tt.addr_v = 1;
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                uint32_t argb = 0xFFFF00FFu;
                sample_tex(&tt, face_off, x, y, &argb);
                /* ARGB -> RGBA bytes */
                s_decode[(size_t)y * w + x] = (argb & 0xFF00FF00u)
                                            | ((argb >> 16) & 0xFFu) | ((argb & 0xFFu) << 16);
            }
    }
decoded:
    if (target == GL_TEXTURE_2D)
        gpu_repl_apply(t, w, h);
    {   /* RECOMP_TEX_DUMP=dir: every decoded texture as raw RGBA, for
         * finding a texture by eye (button glyphs, fonts). */
        static const char *dir = (const char *)-1;
        if (dir == (const char *)-1) dir = getenv("RECOMP_TEX_DUMP");
        if (dir && target == GL_TEXTURE_2D) {
            char path[512];
            FILE *f;
            snprintf(path, sizeof path, "%s/%08X_%ux%u_f%02X_%08X.rgba", dir, t->offset, w, h,
                     t->color, gpu_tex_hash(t));
            if ((f = fopen(path, "wb"))) { fwrite(s_decode, 4, (size_t)w * h, f); fclose(f); }
        }
    }
    glTexImage2D(target, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, s_decode);
    {   /* lowest alpha in it */
        uint32_t i2, n2 = w * h, am = 255;
        for (i2 = 0; i2 < n2 && am; i2++) {
            uint32_t a = s_decode[i2] >> 24;
            if (a < am) am = a;
        }
        s_up_amin = (uint8_t)am;
    }
}

static GLenum gpu_wrap(uint32_t m)
{
    switch (m) {
    case 1:  return GL_REPEAT;
    case 2:  return GL_MIRRORED_REPEAT;
    default: return GL_CLAMP_TO_EDGE;
    }
}

/* Texture for stage st, bound to unit st. Returns 1 if it is a cube map. */

/* The first textures of each format the title uses, drawn into the self-test
 * target as soon as they are uploaded and compared texel by texel with what
 * the CPU decodes (RECOMP_GPU_TEXCHECK=<n> per format, default 3 on the Vita
 * when the self-test runs, 0 = off). A format the GPU path gets wrong shows
 * up as "[GPU] texcheck ... differ" in the log. */
static void gpu_tex_check(int st, const Texture *t)
{
    static int per = -2, seen[64], lines;
    static const float tri[6] = { -1, -1, 3, -1, -1, 3 };
    static const float uv[3][4] = { { 0, 0, 0, 0 }, { 2, 0, 0, 0 }, { 0, 2, 0, 0 } };
    uint8_t got[16 * 16 * 4];
    uint32_t w = t->width, h = t->height, fmt = t->color & 63, bad = 0, firstbad = 0xFFFFFFFFu;
    uint32_t want_first = 0;
    int dxt, px, py;
    GLuint fbo = s_cur_fbo;
    if (per == -2) {
        const char *e = getenv("RECOMP_GPU_TEXCHECK");
        /* every hardware run so far: 0 differ; each check is a GPU sync
         * (glReadPixels) in the first minutes of play -- off in release */
#if defined(DAH2_RELEASE) || defined(RECOMP_RELEASE)
        per = e ? atoi(e) : 0;
#else
        per = e ? atoi(e) : 3;
#endif
    }
    if (per <= 0 || !s_st_fbo || t->cube || !w || !h || w > 4096 || h > 4096 || seen[fmt] >= per)
        return;
    seen[fmt]++;
    dxt = d3d8_format_dxt_block_bytes(t->color) && !getenv("RECOMP_GPU_NO_DXT") && !getenv("RECOMP_TEX_DUMP");
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, s_st_fbo);
    glViewport(0, 0, 16, 16);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(s_st_ptex);
    glUniform1i(glGetUniformLocation(s_st_ptex, "u_tex"), st);
    gpu_selftest_px(s_st_ptex, tri, uv, GL_FLOAT, 4, GL_FALSE, 16, got, 1);
    for (py = 0; py < 16; py++)
        for (px = 0; px < 16; px++) {
            const uint8_t *g = &got[(py * 16 + px) * 4];
            float fu = (px + 0.5f) / 16.0f * (float)w, fv = (py + 0.5f) / 16.0f * (float)h;
            int ok = 0, k;
            uint32_t want = 0;
            for (k = 0; k < 4 && !ok; k++) {       /* either texel next to a boundary */
                int tx = (int)(fu + ((k & 1) ? 0.25f : -0.25f)), ty = (int)(fv + ((k & 2) ? 0.25f : -0.25f)), c;
                if (tx < 0) tx = 0;
                if (ty < 0) ty = 0;
                if (tx >= (int)w) tx = (int)w - 1;
                if (ty >= (int)h) ty = (int)h - 1;
                if (dxt) {
                    Texture tt = *t;
                    uint32_t argb = 0;
                    tt.addr_u = tt.addr_v = 1;
                    sample_tex(&tt, 0, (uint32_t)tx, (uint32_t)ty, &argb);
                    want = (argb & 0xFF00FF00u) | ((argb >> 16) & 0xFFu) | ((argb & 0xFFu) << 16);
                } else
                    want = s_decode[(size_t)ty * w + (size_t)tx];
                ok = 1;
                for (c = 0; c < 4; c++)
                    if (abs((int)g[c] - (int)((want >> (8 * c)) & 0xFF)) > 12) ok = 0;
            }
            if (!ok) {
                if (!bad) { firstbad = (uint32_t)(py * 16 + px); want_first = want; }
                bad++;
            }
        }
    if (dxt && bad > 64 && !s_dxt_broken) {
        s_dxt_broken = 1;
        fprintf(stderr, "[GPU] DXT texture %08X came out wrong: DXT is decoded on the CPU from now on\n", t->offset);
    }
    if (lines++ < 160) {
        if (bad) {
            const uint8_t *g = &got[firstbad * 4];
            fprintf(stderr, "[GPU] texcheck fmt %02X %ux%u at %08X: %u/256 differ (e.g. got %u %u %u %u, want %u %u %u %u)\n",
                    t->color, w, h, t->offset, bad, g[0], g[1], g[2], g[3], want_first & 0xFF,
                    (want_first >> 8) & 0xFF, (want_first >> 16) & 0xFF, want_first >> 24);
        } else
            fprintf(stderr, "[GPU] texcheck fmt %02X %ux%u at %08X: ok\n", t->color, w, h, t->offset);
    }
    if (dxt && s_dxt_broken)                /* this one again, decoded */
        gpu_tex_upload(t, GL_TEXTURE_2D, 0);
    {   /* back to the title's target and state */
        int vx = s_gls.vx, vy = s_gls.vy, vw = s_gls.vw, vh = s_gls.vh;
        int sc = s_gls.scis, sx = s_gls.sx, sy = s_gls.sy, sw = s_gls.sw, sh = s_gls.sh;
        if (fbo != 0xFFFFFFFFu) glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        gpu_state_forget();
        s_cur_prog = s_st_ptex;
        if (vw >= 0) gpu_viewport(vx, vy, vw, vh);
        if (sc == 0 || sc == 1) gpu_scissor(sc, sx, sy, sw, sh);
    }
}

static int gpu_bind_tex(int st, float scale[2])
{
    const Texture *t = &s_gpu.texs[st];
    GpuRT *rt;
    GpuTex *e = NULL;
    int i, swz = tex_size_from_format(t->color);
    uint32_t mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
    GLenum filt = (mag == 2 || min == 2 || min == 4 || min == 6) ? GL_LINEAR : GL_NEAREST;

    gpu_tb_active(st);
    scale[0] = scale[1] = 1.0f;
    s_stage_amin[st & 3] = 0;
    if (!t->valid || !t->offset || s_expt_mode == 1) {
        gpu_tb_bind(GL_TEXTURE_2D, s_white_tex);
        s_stage_amin[st & 3] = 255;
        return 0;
    }
    /* A surface the GPU rendered: sample it where it is. Read through a
     * format with no alpha (X8R8G8B8, R5G6B5, X1R5G5B5) the sampler returns
     * alpha 1, whatever the surface's alpha bytes hold; the GL texture keeps
     * real alpha, so the shader is told to override it (u_ts[st].z). The
     * title screen copies its frame through LIN_X8R8G8B8 with an alpha
     * test: with the frame's own alpha, every place a subtractive smoke
     * sprite had cleared it was dropped -- the black blocks over the
     * explosion. */
    rt = gpu_rt_find(t->offset);
    if (rt && rt->tex) {
        uint32_t c = t->color;
        if (c == 0x07 || c == 0x1E || c == 0x05 || c == 0x11 || c == 0x03 || c == 0x1C) {
            scale[2] = 1.0f;
            s_stage_amin[st & 3] = 255;
        }
        gpu_tb_bind(GL_TEXTURE_2D, rt->tex);
        if (swz) { scale[0] = (float)t->width * rs_fx(rt); scale[1] = (float)t->height * rs_fy(rt); }
        else     { scale[0] = rs_fx(rt); scale[1] = rs_fy(rt); }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
        return 0;
    }
    if (!swz) { scale[0] = 1.0f / (float)(t->width ? t->width : 1); scale[1] = 1.0f / (float)(t->height ? t->height : 1); }
    /* A direct-mapped index in front of the list: hundreds of textures and
     * hundreds of draws a frame made the linear search a real cost. A slot
     * that went stale (its entry was reused) fails the match and falls back. */
    {
        static int16_t slot[4096];
        uint32_t sk = ((t->offset >> 8) ^ (t->offset >> 20) ^ t->color * 31u ^ t->width) & 4095u;
        int si = slot[sk] - 1;
#define GPU_TEX_MATCH(c) ((c)->va == t->offset && (c)->fmt == t->color && (c)->w == t->width \
            && (c)->h == t->height && (c)->pitch == t->pitch && (c)->palette == t->palette \
            && (c)->cube == (uint32_t)t->cube)
        if (si >= 0 && si < s_ntexs && GPU_TEX_MATCH(&s_texs[si]))
            e = &s_texs[si];
        else
            for (i = 0; i < s_ntexs; i++)
                if (GPU_TEX_MATCH(&s_texs[i])) {
                    e = &s_texs[i];
                    slot[sk] = (int16_t)(i + 1);
                    break;
                }
#undef GPU_TEX_MATCH
    }
    /* Whether the texture's memory changed: sampled once a frame -- a few
     * hundred cache misses per texture on the Vita. One that has stayed the
     * same for a while is looked at every fourth frame instead (staggered),
     * and goes back to every frame as soon as it is seen to change. */
    if (e && e->checked_frame != s_gpu_frame
        && (e->stable < 16 || ((s_gpu_frame + (uint32_t)(e - s_texs)) & 3u) == 0)) {
        uint32_t h = gpu_tex_hash(t);
        e->checked_frame = s_gpu_frame;
        if (h == e->hash) {
            if (e->stable < 255) e->stable++;
        } else {
            e->stable = 0;
            e->hash = h;
            gpu_tb_bind(t->cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, e->tex);
            if (t->cube) {
                uint32_t f, stride = tex_face_stride(t);
                for (f = 0; f < 6; f++)
                    gpu_tex_upload(t, GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, f * stride);
            } else
                gpu_tex_upload(t, GL_TEXTURE_2D, 0);
            if (!t->cube && s_up_levels != e->mips) {
                e->mips = s_up_levels;
                e->params = 0;                 /* the min filter depends on it */
            }
            e->amin = t->cube ? 0 : s_up_amin;
        }
    }
    if (!e) {
        if (s_ntexs < GPU_MAX_TEX)
            e = &s_texs[s_ntexs++];
        else {
            int oldest = 0;
            for (i = 1; i < s_ntexs; i++)
                if (s_texs[i].last_frame < s_texs[oldest].last_frame) oldest = i;
            e = &s_texs[oldest];
            { glDeleteTextures(1, &e->tex); gpu_tb_forget(); }
        }
        memset(e, 0, sizeof *e);
        e->va = t->offset; e->fmt = t->color; e->w = t->width; e->h = t->height;
        e->pitch = t->pitch; e->palette = t->palette; e->cube = (uint32_t)t->cube;
        e->hash = gpu_tex_hash(t);
        e->checked_frame = s_gpu_frame;
        glGenTextures(1, &e->tex);
        gpu_tb_bind(t->cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, e->tex);
        if (t->cube) {
            uint32_t f, stride = tex_face_stride(t);
            static int shown;
            if (shown++ < 8)
                fprintf(stderr, "[GPU] cube map %ux%u fmt %02X at %08X\n", t->width, t->height, t->color, t->offset);
            for (f = 0; f < 6; f++)
                gpu_tex_upload(t, GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, f * stride);
        } else {
            gpu_tex_upload(t, GL_TEXTURE_2D, 0);
            e->mips = s_up_levels;
            e->amin = s_up_amin;
            gpu_tex_check(st, t);     /* leaves e->params at 0: filters are set below */
        }
    }
    e->last_frame = s_gpu_frame;
    s_stage_amin[st & 3] = e->amin;
    {
        GLenum tgt = t->cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
        GLenum minf = filt;
        if (e->mips > 1 && min >= 3 && min <= 6) {
            /* NV2A 3-6: nearest/linear within a level, nearest/linear between
             * levels. Between-level blending doubles the texture reads; the
             * Vita takes the nearest level instead. */
#if defined(__vita__)
            minf = (min == 3 || min == 5) ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_NEAREST;
            if (min == 6) {        /* build 132: the title's trilinear kept when the SGX has the time (gpu_trilinear) */
                s_tri_binds++;
                if (gpu_trilinear()) minf = GL_LINEAR_MIPMAP_LINEAR;
            }
#else
            static const GLenum mm[4] = { GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_NEAREST,
                                          GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR_MIPMAP_LINEAR };
            minf = mm[min - 3];
#endif
        }
        uint32_t params = 0x80000000u | (filt == GL_LINEAR ? 1u : 0u) | ((uint32_t)(minf != filt) << 8) | (min << 9)
                        | (uint32_t)(minf == GL_LINEAR_MIPMAP_LINEAR || minf == GL_NEAREST_MIPMAP_LINEAR) << 20
                        | (t->cube ? 0u : ((t->addr_u & 7u) << 1) | ((t->addr_v & 7u) << 4));
        gpu_tb_bind(tgt, e->tex);
        if (e->params != params) {
            e->params = params;
            glTexParameteri(tgt, GL_TEXTURE_MIN_FILTER, minf);
            glTexParameteri(tgt, GL_TEXTURE_MAG_FILTER, filt);
            if (t->cube) {
                glTexParameteri(tgt, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(tgt, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            } else {
                glTexParameteri(tgt, GL_TEXTURE_WRAP_S, gpu_wrap(t->addr_u));
                glTexParameteri(tgt, GL_TEXTURE_WRAP_T, gpu_wrap(t->addr_v));
            }
        }
    }
    return t->cube;
}

/* ---- shaders: register combiners -> GLSL --------------------------------- */

typedef struct {
    GLint u_vp, u_c0, u_c1, u_fc0, u_fc1, u_fogc, u_aref, u_ts, u_s[4], u_c, u_fogp, u_dbg, u_tsv, u_vdbg;
    float dbg_last;
    /* The values last given to this program. GL keeps uniforms per program,
     * so a value that has not changed is not sent again -- on the Vita every
     * glUniform marks the program's whole uniform block for re-upload. */
    float last[30][4];
    int have;
    uint32_t raw[40];          /* the NV2A state those values were made from */
} GpuLocs;

/* glUseProgram only when it changes: vitaGL re-sends every uniform of the
 * program after one. */
static void gpu_use_program(GLuint prog)
{
    if (prog != s_cur_prog) {
        glUseProgram(prog);
        s_cur_prog = prog;
    }
}

typedef struct {
    uint32_t key[48];
    int nkey;
    GLuint prog, fs;
    int fs_job;                /* build 130: fs still compiling on the compiler thread (nv2a_shc.inc) */
    GpuLocs l;
} GpuProg;
struct GpuVsh;
static int gpu_shc_ready(struct GpuVsh *v, GpuProg *f);

static void gpu_get_locs(GLuint prog, GpuLocs *l)
{
    int st;
    l->u_vp = glGetUniformLocation(prog, "u_vp");
    l->u_c0 = glGetUniformLocation(prog, "u_c0");
    l->u_c1 = glGetUniformLocation(prog, "u_c1");
    l->u_fc0 = glGetUniformLocation(prog, "u_fc0");
    l->u_fc1 = glGetUniformLocation(prog, "u_fc1");
    l->u_fogc = glGetUniformLocation(prog, "u_fogc");
    l->u_aref = glGetUniformLocation(prog, "u_aref");
    l->u_ts = glGetUniformLocation(prog, "u_ts");
    l->u_tsv = glGetUniformLocation(prog, "u_tsv");
    l->u_c = glGetUniformLocation(prog, "c");
    l->u_fogp = glGetUniformLocation(prog, "u_fogp");
    l->u_dbg = glGetUniformLocation(prog, "u_dbg");
    l->u_vdbg = glGetUniformLocation(prog, "u_vdbg");
    l->dbg_last = -1.0f;
    for (st = 0; st < 4; st++) {
        char nm[8];
        snprintf(nm, sizeof nm, "u_s%d", st);
        l->u_s[st] = glGetUniformLocation(prog, nm);
    }
    gpu_use_program(prog);
    for (st = 0; st < 4; st++)
        if (l->u_s[st] >= 0) glUniform1i(l->u_s[st], st);
}
static GpuProg s_progs[GPU_MAX_PROG];
#define GPU_PROG_HT 2048
static int16_t s_prog_ht[GPU_PROG_HT];   /* index + 1 into s_progs, by key hash */
static int s_nprogs;

static const char *k_vs =
    "attribute vec4 a_pos; attribute vec4 a_d0; attribute vec4 a_d1; attribute float a_fog;\n"
    "attribute vec4 a_t0; attribute vec4 a_t1; attribute vec4 a_t2; attribute vec4 a_t3;\n"
    "uniform vec4 u_vp; uniform vec4 u_tsv[4];\n"
    "varying vec4 v_d0; varying vec4 v_d1; varying float v_fog;\n"
    "varying vec4 v_t0; varying vec4 v_t1; varying vec4 v_t2; varying vec4 v_t3;\n"
    "void main() {\n"
    "  float w = a_pos.w;\n"
    "  gl_Position = vec4((a_pos.x * u_vp.x - 1.0) * w, (a_pos.y * u_vp.y - 1.0) * w,\n"
    "                     (a_pos.z * u_vp.z * 2.0 - 1.0) * w, w);\n"
    "  v_d0 = a_d0; v_d1 = a_d1; v_fog = a_fog;\n"
    "  v_t0 = vec4(a_t0.xy*u_tsv[0].xy, a_t0.zw); v_t1 = vec4(a_t1.xy*u_tsv[1].xy, a_t1.zw);\n"
    "  v_t2 = vec4(a_t2.xy*u_tsv[2].xy, a_t2.zw); v_t3 = vec4(a_t3.xy*u_tsv[3].xy, a_t3.zw);\n"
    "}\n";

typedef struct { char *p; size_t n, cap; } Sb;
static void sb_add(Sb *b, const char *fmt, ...)
{
    va_list ap;
    int k;
    if (!b->p) { b->cap = 16384; b->p = (char *)malloc(b->cap); b->n = 0; b->p[0] = 0; }
    for (;;) {
        va_start(ap, fmt);
        k = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
        va_end(ap);
        if (k >= 0 && (size_t)k < b->cap - b->n) { b->n += (size_t)k; return; }
        b->cap *= 2;
        b->p = (char *)realloc(b->p, b->cap);
    }
}

static const char *k_rn[16] = { "R0","R1","R2","R3","R4","R5","R6","R7",
                                "R8","R9","R10","R11","R12","R13","R14","R15" };

/* map_in, as an expression over x */
static void sb_map_in(Sb *b, const char *x, uint32_t byte, int vec3)
{
    const char *z = vec3 ? "vec3(0.0)" : "0.0";
    const char *one = vec3 ? "vec3(1.0)" : "1.0";
    switch ((byte >> 5) & 7) {
    case 0: sb_add(b, "max(%s,%s)", x, z); break;
    case 1: sb_add(b, "(%s-clamp(%s,0.0,1.0))", one, x); break;
    case 2: sb_add(b, "(2.0*max(%s,%s)-%s)", x, z, one); break;
    case 3: sb_add(b, "(-2.0*max(%s,%s)+%s)", x, z, one); break;
    case 4: sb_add(b, "(max(%s,%s)-0.5)", x, z); break;
    case 5: sb_add(b, "(-max(%s,%s)+0.5)", x, z); break;
    case 6: sb_add(b, "(%s)", x); break;
    default: sb_add(b, "(-(%s))", x); break;
    }
}

static void sb_rgb(Sb *b, uint32_t byte)
{
    char x[24];
    snprintf(x, sizeof x, (byte & 0x10) ? "vec3(%s.a)" : "%s.rgb", k_rn[byte & 0xF]);
    sb_map_in(b, x, byte, 1);
}

static void sb_alpha(Sb *b, uint32_t byte)
{
    char x[24];
    snprintf(x, sizeof x, (byte & 0x10) ? "%s.a" : "%s.b", k_rn[byte & 0xF]);
    sb_map_in(b, x, byte, 0);
}

static void sb_map_out(Sb *b, const char *x, uint32_t mapping)
{
    switch (mapping) {
    case 0x08: sb_add(b, "clamp(%s-0.5,-1.0,1.0)", x); break;
    case 0x10: sb_add(b, "clamp(%s*2.0,-1.0,1.0)", x); break;
    case 0x18: sb_add(b, "clamp((%s-0.5)*2.0,-1.0,1.0)", x); break;
    case 0x20: sb_add(b, "clamp(%s*4.0,-1.0,1.0)", x); break;
    case 0x30: sb_add(b, "clamp(%s*0.5,-1.0,1.0)", x); break;
    default:   sb_add(b, "clamp(%s,-1.0,1.0)", x); break;
    }
}

static GpuProg *gpu_prog_for(int use_rc, int cube_mask)
{
    uint32_t key[48];
    int nk = 0, i, st;
    const Nv2aCombiner *rc = &s_gpu.rc;
    GpuProg *p;
    Sb b = {0};

    uint32_t direct;
    gpu_tc_flags();
    /* stages whose coordinates arrive with w = 1 (the vertex program never writes oTn.w): sampled
     * as they come (s_tdirect). Only known for vertex programs (s_cur_tw, set by gpu_draw_program). */
    direct = (s_tdirect && s_cur_tw != 0xFF) ? (~(uint32_t)s_cur_tw & 0xFu) & ~(uint32_t)cube_mask : 0u;
    key[nk++] = (uint32_t)use_rc | (uint32_t)cube_mask << 4 | (uint32_t)s_gv_screen << 8 | direct << 12
              | (uint32_t)s_tsv << 16 | (uint32_t)s_aone << 20 | (uint32_t)s_cur_d1z << 24
              | (uint32_t)(!s_gpu.fog_enable || s_gv_screen) << 25;
    key[nk++] = ((s_gpu.alpha_test && !s_atest_skip) ? (0x100u | (s_gpu.alpha_func & 0xFF)) : 0)
              | ((s_expt_mode == 2 || s_expt_mode == 3) ? (uint32_t)s_expt_mode << 12 : 0u);
    if (use_rc) {
        uint32_t n = rc->control & 0xFF;
        if (n > 8) n = 8;
        key[nk++] = rc->control;
        key[nk++] = rc->stage_program;
        key[nk++] = s_gpu.clip_plane_mode;
        key[nk++] = rc->final0;
        key[nk++] = rc->final1;
        for (i = 0; i < (int)n; i++) {
            key[nk++] = rc->color_icw[i]; key[nk++] = rc->color_ocw[i];
            key[nk++] = rc->alpha_icw[i]; key[nk++] = rc->alpha_ocw[i];
        }
    } else {
        key[nk++] = s_gpu.texs[0].valid;
    }
    /* build 100: the same key as the draw before (combiners unchanged in ~90% of draws, desktop
     * RECOMP_STATE_SURVEY): its program, without the hash and the probe */
    {
        static uint32_t lkey[48];
        static int lnk;
        static GpuProg *lp;
        if (lp && lnk == nk && gpu_weq(lkey, key, (size_t)nk * 4)) {
            p = lp;
            return p;
        }
        p = NULL;
        {
            /* Looked up by a hash of the key: a linear search compared the key with
             * every program made so far, for every draw. */
            uint32_t h = 2166136261u, slot;
            for (i = 0; i < nk; i++) { h = (h ^ key[i]) * 16777619u; h ^= h >> 15; }
            slot = h & (GPU_PROG_HT - 1);
            while (s_prog_ht[slot]) {
                GpuProg *q = &s_progs[s_prog_ht[slot] - 1];
                if (q->nkey == nk && gpu_weq(q->key, key, (size_t)nk * 4)) { p = q; break; }
                slot = (slot + 1) & (GPU_PROG_HT - 1);
            }
        }
        if (p) {
            memcpy(lkey, key, (size_t)nk * 4); lnk = nk; lp = p;
            return p;
        }
        lp = NULL;
    }
    {
        uint32_t h = 2166136261u, slot;
        for (i = 0; i < nk; i++) { h = (h ^ key[i]) * 16777619u; h ^= h >> 15; }
        slot = h & (GPU_PROG_HT - 1);
        while (s_prog_ht[slot]) {
            GpuProg *q = &s_progs[s_prog_ht[slot] - 1];
            if (q->nkey == nk && gpu_weq(q->key, key, (size_t)nk * 4))
                return q;
            slot = (slot + 1) & (GPU_PROG_HT - 1);
        }
        if (s_nprogs >= GPU_MAX_PROG)
            return &s_progs[0];
        s_prog_ht[slot] = (int16_t)(s_nprogs + 1);
    }
    snprintf(s_dump_tag, sizeof s_dump_tag, "prog%d", s_nprogs);

    sb_add(&b, "uniform fvec4 u_c0[8]; uniform fvec4 u_c1[8]; uniform fvec4 u_fc0; uniform fvec4 u_fc1;\n"
               "uniform fvec4 u_fogc; uniform ffloat u_aref; uniform fvec4 u_ts[4];\n");
    if (s_dbg_period < 0) {
        const char *e = getenv("RECOMP_GPU_DBGVIEW");
        s_dbg_period = e ? atoi(e) : 0;
    }
    if (s_dbg_period > 0)
        sb_add(&b, "uniform ffloat u_dbg;\n");
    for (st = 0; st < 4; st++)
        sb_add(&b, "uniform %s u_s%d;\n", (cube_mask >> st) & 1 ? "samplerCube" : "sampler2D", st);
    sb_add(&b, "varying vec4 v_d0; varying vec4 v_d1; varying float v_fog;\n"
               "varying fvec4 v_t0; varying fvec4 v_t1; varying fvec4 v_t2; varying fvec4 v_t3;\n"
               "void main() {\n"
               "  vec4 R0=vec4(0.0),R1=vec4(0.0),R2=vec4(0.0),R3,R4=v_d0,R5=%s,R6=vec4(0.0),R7=vec4(0.0);\n"
               "  vec4 R8,R9,R10,R11,R12=vec4(0.0),R13=vec4(0.0),R14=vec4(0.0),R15=vec4(0.0);\n"
               "  fvec4 tc[4]; tc[0]=v_t0; tc[1]=v_t1; tc[2]=v_t2; tc[3]=v_t3;\n"
               "  R3 = vec4(u_fogc.rgb, %s);\n",
               /* build 127: the specular colour the vertex program never writes, and the fog factor when fog is
                * off (the vertex shaders give exactly 1 then), as constants: the final combiner's sum and fog
                * blend fold away */
               s_cur_d1z ? "vec4(0.0,0.0,0.0,1.0)" : "v_d1",
               (!s_gpu.fog_enable || s_gv_screen) ? "1.0" : "v_fog");
    if (!use_rc) {
        if (s_gpu.texs[0].valid && (direct & 1))
            sb_add(&b, "  vec4 o = texture2D(u_s0, v_t0.xy);\n"
                       "  %so = v_d0 * o;\n", (s_aone & 1u) ? "o.a = 1.0; " : "");
        else if (s_gpu.texs[0].valid)
            sb_add(&b, "  vec4 o = texture2D(u_s0, (v_t0.xy/(v_t0.w!=0.0?v_t0.w:1.0))%s);\n"
                       "  %so = v_d0 * o;\n", s_tsv ? "" : "*u_ts[0].xy", (s_aone & 1u) ? "o.a = 1.0; " : "");
        else
            sb_add(&b, "  vec4 o = v_d0;\n");
    } else {
        uint32_t n = rc->control & 0xFF, flags = rc->control >> 8, s;
        if (n > 8) n = 8;
        /* texture stages */
        for (st = 0; st < 4; st++) {
            uint32_t mode = (rc->stage_program >> (st * 5)) & 0x1F;
            switch (mode) {
            case 0:
                sb_add(&b, "  R%d = vec4(0.0,0.0,0.0,1.0);\n", 8 + st);
                break;
            case 1: case 2:
                if ((cube_mask >> st) & 1)
                    sb_add(&b, "  R%d = textureCube(u_s%d, tc[%d].xyz);\n", 8 + st, st, st);
                else if ((direct >> st) & 1)    /* w is 1: a non-dependent read */
                    sb_add(&b, "  R%d = texture2D(u_s%d, v_t%d.xy);%s\n", 8 + st, st, st, AONE(st));
                else if (s_tsv)                 /* scaled in the vertex shader */
                    sb_add(&b, "  R%d = texture2D(u_s%d, tc[%d].xy/(tc[%d].w!=0.0?tc[%d].w:1.0));%s\n",
                           8 + st, st, st, st, st, AONE(st));
                else
                    sb_add(&b, "  R%d = texture2D(u_s%d, (tc[%d].xy/(tc[%d].w!=0.0?tc[%d].w:1.0))*u_ts[%d].xy);%s\n",
                           8 + st, st, st, st, st, st, AONE(st));
                break;
            case 3:
                if ((cube_mask >> st) & 1)
                    sb_add(&b, "  R%d = textureCube(u_s%d, tc[%d].xyz);\n", 8 + st, st, st);
                else if (s_tsv)                 /* no divide: as it arrives, scaled in the vertex shader */
                    sb_add(&b, "  R%d = texture2D(u_s%d, v_t%d.xy);%s\n", 8 + st, st, st, AONE(st));
                else
                    sb_add(&b, "  R%d = texture2D(u_s%d, tc[%d].xy*u_ts[%d].xy);%s\n", 8 + st, st, st, st, AONE(st));
                break;
            case 4:
                sb_add(&b, "  R%d = clamp(tc[%d],0.0,1.0);\n", 8 + st, st);
                break;
            case 5: {
                int j;
                sb_add(&b, "  R%d = vec4(0.0);\n", 8 + st);
                for (j = 0; j < 4; j++) {
                    int ge = (s_gpu.clip_plane_mode >> (st * 4 + j)) & 1;
                    sb_add(&b, "  if (tc[%d][%d] %s 0.0) discard;\n", st, j, ge ? ">=" : "<");
                }
                break;
            }
            default:
                sb_add(&b, "  R%d = vec4(0.0);\n", 8 + st);
                break;
            }
        }
        sb_add(&b, "  R12.a = %s;\n", (rc->stage_program & 0x1F) ? "R8.a" : "1.0");
        for (s = 0; s < n; s++) {
            uint32_t icw = rc->color_icw[s], ocw = rc->color_ocw[s];
            uint32_t aicw = rc->alpha_icw[s], aocw = rc->alpha_ocw[s];
            uint32_t fl = ocw >> 12, afl = aocw >> 12;
            sb_add(&b, "  { R1 = u_c0[%u]; R2 = u_c1[%u];\n",
                   (flags & 0x010) ? s : 0, (flags & 0x100) ? s : 0);
            if (flags & 1)
                sb_add(&b, "    bool mux = R12.a >= 0.5;\n");
            else
                sb_add(&b, "    bool mux = mod(floor(R12.a*255.0),2.0) >= 1.0;\n");
            sb_add(&b, "    vec3 A="); sb_rgb(&b, icw >> 24);
            sb_add(&b, "; vec3 B="); sb_rgb(&b, icw >> 16);
            sb_add(&b, "; vec3 C="); sb_rgb(&b, icw >> 8);
            sb_add(&b, "; vec3 D="); sb_rgb(&b, icw);
            sb_add(&b, ";\n    float aA="); sb_alpha(&b, aicw >> 24);
            sb_add(&b, "; float aB="); sb_alpha(&b, aicw >> 16);
            sb_add(&b, "; float aC="); sb_alpha(&b, aicw >> 8);
            sb_add(&b, "; float aD="); sb_alpha(&b, aicw);
            sb_add(&b, ";\n");
            sb_add(&b, "    vec3 pab = %s; vec3 pcd = %s;\n",
                   (fl & 2) ? "vec3(dot(A,B))" : "A*B", (fl & 1) ? "vec3(dot(C,D))" : "C*D");
            sb_add(&b, "    vec3 psum = %s;\n", (fl & 4) ? "(mux ? pcd : pab)" : "pab + pcd");
            sb_add(&b, "    vec3 ab = "); sb_map_out(&b, "pab", fl & 0x38);
            sb_add(&b, "; vec3 cd = "); sb_map_out(&b, "pcd", fl & 0x38);
            sb_add(&b, "; vec3 ms = "); sb_map_out(&b, "psum", fl & 0x38);
            sb_add(&b, ";\n    float qab = aA*aB, qcd = aC*aD; float qsum = %s;\n",
                   (afl & 4) ? "(mux ? qcd : qab)" : "qab + qcd");
            sb_add(&b, "    float aab = "); sb_map_out(&b, "qab", afl & 0x38);
            sb_add(&b, "; float acd = "); sb_map_out(&b, "qcd", afl & 0x38);
            sb_add(&b, "; float ams = "); sb_map_out(&b, "qsum", afl & 0x38);
            sb_add(&b, ";\n");
            if ((ocw >> 4) & 0xF) {
                sb_add(&b, "    %s.rgb = ab;\n", k_rn[(ocw >> 4) & 0xF]);
                if (fl & 0x80) sb_add(&b, "    %s.a = ab.b;\n", k_rn[(ocw >> 4) & 0xF]);
            }
            if (ocw & 0xF) {
                sb_add(&b, "    %s.rgb = cd;\n", k_rn[ocw & 0xF]);
                if (fl & 0x40) sb_add(&b, "    %s.a = cd.b;\n", k_rn[ocw & 0xF]);
            }
            if ((ocw >> 8) & 0xF)
                sb_add(&b, "    %s.rgb = ms;\n", k_rn[(ocw >> 8) & 0xF]);
            if ((aocw >> 4) & 0xF) sb_add(&b, "    %s.a = aab;\n", k_rn[(aocw >> 4) & 0xF]);
            if (aocw & 0xF)        sb_add(&b, "    %s.a = acd;\n", k_rn[aocw & 0xF]);
            if ((aocw >> 8) & 0xF) sb_add(&b, "    %s.a = ams;\n", k_rn[(aocw >> 8) & 0xF]);
            sb_add(&b, "    R0 = vec4(0.0); }\n");
        }
        if (rc->final0 || rc->final1) {
            uint32_t f0 = rc->final0, f1 = rc->final1, ff = f1 & 0xFF;
            sb_add(&b, "  R1 = u_fc0; R2 = u_fc1;\n");
            sb_add(&b, "  { vec3 fa = %s; vec3 fb = %s; R14 = vec4(%s, 0.0);\n",
                   (ff & 0x40) ? "vec3(1.0)-R5.rgb" : "R5.rgb",
                   (ff & 0x20) ? "vec3(1.0)-R12.rgb" : "R12.rgb",
                   (ff & 0x80) ? "clamp(fa+fb,0.0,1.0)" : "fa+fb");
            sb_add(&b, "    vec3 E="); sb_rgb(&b, f1 >> 24);
            sb_add(&b, "; vec3 F="); sb_rgb(&b, f1 >> 16);
            sb_add(&b, "; R15 = vec4(E*F, 0.0);\n");
            sb_add(&b, "    vec3 A="); sb_rgb(&b, f0 >> 24);
            sb_add(&b, "; vec3 B="); sb_rgb(&b, f0 >> 16);
            sb_add(&b, "; vec3 C="); sb_rgb(&b, f0 >> 8);
            sb_add(&b, "; vec3 D="); sb_rgb(&b, f0);
            sb_add(&b, ";\n    float G="); sb_alpha(&b, f1 >> 8);
            sb_add(&b, ";\n    R12 = vec4(D + C*(vec3(1.0)-A) + B*A, G); }\n");
        }
        sb_add(&b, "  vec4 o = clamp(R12, 0.0, 1.0);\n");
    }
    if (s_dbg_period > 0) {
        if ((cube_mask & 1) || !s_gpu.texs[0].valid)
            sb_add(&b, "  vec4 dt = vec4(1.0);\n");
        else
            sb_add(&b, "  vec4 dt = texture2D(u_s0, (v_t0.xy/(v_t0.w!=0.0?v_t0.w:1.0))%s);\n", s_tsv ? "" : "*u_ts[0].xy");
        /* build 121: 7 = texture 1 as sampled (R9), 8 = r1 after the general combiners (R13: the body's
         * env-map term), 9 = the fog factor (R3.a); 6 stays the picture without shadow volumes */
        sb_add(&b, "  if (u_dbg > 0.5 && (u_dbg < 5.5 || u_dbg > 6.5)) {\n"
                   "    if (u_dbg < 1.5) o = vec4(clamp(v_d0.rgb, 0.0, 1.0), 1.0);\n"
                   "    else if (u_dbg < 2.5) o = vec4(vec3(clamp(v_d0.a, 0.0, 1.0)), 1.0);\n"
                   "    else if (u_dbg < 3.5) o = vec4(dt.rgb, 1.0);\n"
                   "    else if (u_dbg < 4.5) o = vec4(vec3(dt.a), 1.0);\n"
                   "    else if (u_dbg < 5.5) o = vec4(fract(v_t0.xy), 0.0, 1.0);\n"
                   "    else if (u_dbg < 7.5) o = vec4(clamp(R9.rgb, 0.0, 1.0), 1.0);\n"
                   "    else if (u_dbg < 8.5) o = vec4(clamp(R13.rgb, 0.0, 1.0), 1.0);\n"
                   "    else o = vec4(vec3(clamp(R3.a, 0.0, 1.0)), 1.0);\n"
                   "  } else {\n");
    }
    if (s_expt_mode == 2) {            /* RECOMP_GPU_EXPT: the plain shader */
        if ((cube_mask & 1) || !s_gpu.texs[0].valid)
            sb_add(&b, "  o = v_d0;\n");
        else
            sb_add(&b, "  o = texture2D(u_s0, v_t0.xy%s) * v_d0;\n", s_tsv ? "" : "*u_ts[0].xy");
    }
    if (s_gpu.alpha_test && !s_atest_skip && s_expt_mode != 2 && s_expt_mode != 3) {
        static const char *ops[8] = { "false", "<", "==", "<=", ">", "!=", ">=", "true" };
        uint32_t f = s_gpu.alpha_func & 7;
        if (f == 0)
            sb_add(&b, "  discard;\n");
        else if (f != 7)
            sb_add(&b, "  if (!(floor(o.a*255.0+0.5) %s u_aref)) discard;\n", ops[f]);
    }
    if (s_dbg_period > 0)
        sb_add(&b, "  }\n");
    sb_add(&b, "  gl_FragColor = o;\n}\n");

    p = &s_progs[s_nprogs++];
    memset(p, 0, sizeof *p);
    memcpy(p->key, key, (size_t)nk * 4);
    p->nkey = nk;
    p->fs = gpu_compile_or_queue(GL_FRAGMENT_SHADER, b.p, &p->fs_job);
    p->prog = 0;               /* the screen-space pairing is linked on first use */
    free(b.p);
    if (s_nprogs % 16 == 1)
        fprintf(stderr, "  [GPU] %d shader programs\n", s_nprogs);
    return p;
}

/* ---- batching ------------------------------------------------------------ */

static void gpu_put_vertex(const Nv2aVshOutput *v)
{
    float *o;
    int k;
    if (s_gv_count >= GPU_MAX_VERTS)
        return;
    o = &s_gv[s_gv_count++ * GPU_VFLOATS];
    for (k = 0; k < 4; k++) o[k] = v->pos[k];
    if (o[3] <= 0.0f) o[3] = 1e-6f;
    for (k = 0; k < 4; k++) o[4 + k] = v->d0[k];
    for (k = 0; k < 4; k++) o[8 + k] = v->d1[k];
    o[12] = s_gv_screen ? 1.0f : fog_factor(v->fog[0]);
    for (k = 0; k < 16; k++) o[13 + k] = (&v->tex[0][0])[k];
}

static void gpu_flush(void);

static void gpu_tri(const Nv2aVshOutput *a, const Nv2aVshOutput *b, const Nv2aVshOutput *c)
{
    if (s_gv_count + 3 > GPU_MAX_VERTS)
        gpu_flush();
    gpu_put_vertex(a);
    gpu_put_vertex(b);
    gpu_put_vertex(c);
    s_gpu.tris_drawn++;
}

/* Everything a draw needs apart from its vertices and vertex shader: the
 * surface, the textures, the fragment program and the fixed-function state. */
static int gpu_atest_never_fails(int use_rc);

/* Stencil ops for a shadow-volume draw (s_sv_alias): what the blend would
 * have done to the blue byte, per face. [0] front faces, [1] back faces --
 * different when two-sided colour gives them different diffuse colours.
 * s_sv_two: the two differ, so the draw goes out twice (gpu_sv_face). */
static GLenum s_sv_op[2];
static int s_sv_ref[2], s_sv_two;
struct GpuVsh;
static const struct GpuVsh *s_at_vsh;
static int s_cull_mode = -1;           /* RECOMP_GPU_CULL: 0 off, 1 normal, 2 flipped */
static int gpu_sv_blue(const struct GpuVsh *v, int i, float *out);   /* after GpuVsh */

static void gpu_sv_ops(void)
{
    int f;
    for (f = 0; f < 2; f++) {
        float x;
        int b, d;
        int known = gpu_sv_blue(s_at_vsh, f && s_gpu.two_side_light ? 1 : 0, &x);
        s_sv_ref[f] = 0;
        if (!known) {                     /* the usual convention: front +1, back -1 */
            s_sv_op[f] = !s_gpu.two_side_light ? GL_INCR : f ? GL_DECR : GL_INCR;
            continue;
        }
        if (x < 0.0f) x = 0.0f;
        if (x > 1.0f) x = 1.0f;
        b = (int)(x * 255.0f + 0.5f);
        if (!s_gpu.blend_enable) {        /* written as it is */
            s_sv_op[f] = GL_REPLACE;
            s_sv_ref[f] = b;
            continue;
        }
        d = 0;
        if (s_gpu.blend_sfactor == GL_ONE && s_gpu.blend_dfactor == GL_ONE) {
            switch (s_gpu.blend_equation) {
            case 0xF006: d = b - 128; break;           /* FUNC_ADD_SIGNED: src + dst - 0.5 */
            case 0xF005: d = 128 - b; break;           /* REVERSE_SUBTRACT_SIGNED */
            case 0x800B: d = -b; break;                /* REVERSE_SUBTRACT: dst - src */
            case 0x8006: case 0: d = b; break;         /* ADD */
            default: break;
            }
        }
        s_sv_op[f] = d > 0 ? GL_INCR : d < 0 ? GL_DECR : GL_KEEP;
    }
    s_sv_two = s_sv_op[0] != s_sv_op[1] || s_sv_ref[0] != s_sv_ref[1];
}

/* One face set of a two-pass shadow-volume draw: f 0 draws the faces the
 * NV2A calls front, 1 the back ones, each with its own stencil op. Facing
 * is decided the same way as for culling (gpu_prepare). */
static int gpu_sv_face(int f)
{
    int cw = s_gpu.front_face != GL_CCW;
    if (s_gpu.cull_enable) {              /* the title's own culling still applies */
        uint32_t cf = s_gpu.cull_face;
        if (cf == GL_FRONT_AND_BACK || (f == 0 && cf == GL_FRONT) || (f == 1 && cf == GL_BACK))
            return 0;
    }
    if (s_cull_mode != 2) cw = !cw;
    if (f) cw = !cw;
    glEnable(GL_CULL_FACE);
    glFrontFace(cw ? GL_CW : GL_CCW);
    glCullFace(GL_BACK);
    glStencilFunc(GL_ALWAYS, s_sv_ref[f], 0xFF);
    glStencilOp(GL_KEEP, GL_KEEP, s_sv_op[f]);
    s_gls.cull = -1;
    s_gls.sfn = s_gls.sops = -1;
    return 1;
}
/* (build 113: RECOMP_GPU_DBGVIEW mode 6 leaves the shadow volumes out -- no stencil marks, so the darkening
 * quad darkens nothing: whether the shadows are what makes a character dark in the sun) */
#define GPU_SV_DRAW(stmt) do { \
        if (s_sv_alias && s_dbg_period > 0 && s_dbg_mode == 6.0f) break; \
        if (s_sv_two) { if (gpu_sv_face(0)) { stmt; } if (gpu_sv_face(1)) { stmt; } } \
        else { stmt; } } while (0)

static GLenum gpu_stencil_op(uint32_t v)
{
    switch (v) {
    case 0x1E00: case 0: case 0x1E01: case 0x1E02: case 0x1E03:
    case 0x150A: case 0x8507: case 0x8508:
        return (GLenum)v;
    default:
        return GL_KEEP;
    }
}

static GpuRT *gpu_prepare(GpuProg **pp, float ts[4][4])
{
    GpuRT *rt;
    int st, cube_mask = 0, use_rc;
    static int no_rc = -1;
    GPU_T_DECL(tp);

    if (!gpu_ready) gpu_init();
    if (!gpu_ready) return NULL;
    if (no_rc < 0) no_rc = getenv("RECOMP_NO_COMBINERS") != NULL;
    GPU_T_NOW(tp);
    GPU_PH(GPU_PH_SURF);
    rt = gpu_bind_surface(1);
    GPU_T_ADD(tp, s_t_surf);
    GPU_PH(GPU_PH_TEX);
    if (!rt) return NULL;
    use_rc = s_gpu.rc_seen && !no_rc;

    memset(ts, 0, sizeof(float) * 16);
    for (st = 0; st < 4; st++) {
        uint32_t mode = use_rc ? (s_gpu.rc.stage_program >> (st * 5)) & 0x1F : (st == 0);
        if (!mode || mode >= 4) {
            gpu_tb_active(st);
            gpu_tb_bind(GL_TEXTURE_2D, s_white_tex);
            ts[st][0] = ts[st][1] = 1.0f;
            s_stage_amin[st] = 255;
            continue;
        }
        {
            GPU_T_DECL(tt);
            GPU_T_NOW(tt);
            if (gpu_bind_tex(st, ts[st])) {
                cube_mask |= 1 << st;
                ts[st][3] = 1.0f;      /* (u_ts.w: no scale in the vertex shader for a cube map) */
            }
            GPU_T_ADD(tt, s_t_tex);
        }
    }
#if !defined(__vita__)
    {   /* desktop RECOMP_STAGESTAT=1: the texture-stage modes, formats and combiner setups in use (which
         * stage programs the shader generator leaves black: modes 6-18) */
        static int on = -1, n;
        static uint32_t key[256], cnt[256];
        if (on < 0) on = getenv("RECOMP_STAGESTAT") != NULL;
        if (on && use_rc) {
            uint32_t k = s_gpu.rc.stage_program & 0xFFFFFu, i;
            for (st = 0; st < 4; st++)
                if ((s_gpu.rc.stage_program >> (st * 5)) & 0x1F)
                    k = k * 31u + (s_gpu.texs[st].color | (uint32_t)s_gpu.texs[st].cube << 8);
            for (i = 0; i < (uint32_t)n && key[i] != k; i++) { }
            if (i == (uint32_t)n && n < 256) {
                key[n] = k; cnt[n] = 0; n++;
                fprintf(stderr, "[STAGESTAT] new: prog %05X stages %u fin %08X %08X",
                        s_gpu.rc.stage_program, s_gpu.rc.control & 0xFF, s_gpu.rc.final0, s_gpu.rc.final1);
                for (st = 0; st < 4; st++) {
                    uint32_t m = (s_gpu.rc.stage_program >> (st * 5)) & 0x1F;
                    if (m) fprintf(stderr, " | t%d mode %u fmt %02X %ux%u%s", st, m, s_gpu.texs[st].color,
                                   s_gpu.texs[st].width, s_gpu.texs[st].height, s_gpu.texs[st].cube ? " cube" : "");
                }
                fputc(10, stderr);
                {   /* the general stages and the combiner constants */
                    uint32_t k2;
                    for (k2 = 0; k2 < (s_gpu.rc.control & 0xFF) && k2 < 8; k2++)
                        fprintf(stderr, "[STAGESTAT]   s%u icw %08X %08X ocw %08X %08X c %08X %08X\n", k2,
                                s_gpu.rc.color_icw[k2], s_gpu.rc.alpha_icw[k2], s_gpu.rc.color_ocw[k2],
                                s_gpu.rc.alpha_ocw[k2], s_gpu.rc.factor0[k2], s_gpu.rc.factor1[k2]);
                }
            }
            if (i < (uint32_t)n) cnt[i]++;
            if ((s_gpu_draws & 0x1FFFFu) == 0)
                for (i = 0; i < (uint32_t)n; i++)
                    fprintf(stderr, "[STAGESTAT] #%u: %u draws\n", i, cnt[i]);
        }
    }
#endif
    GPU_T_NOW(tp);
    GPU_PH(GPU_PH_ATEST);
    s_glow_opaque_now = 0;
    s_atest_skip = gpu_atest_never_fails(use_rc);
    GPU_T_ADD(tp, s_t_atest);
    GPU_PH(GPU_PH_PROGF);
    s_aone = 0;
    for (st = 0; st < 4; st++)
        if (ts[st][2] == 1.0f && !((cube_mask >> st) & 1)) s_aone |= (uint8_t)(1u << st);
    *pp = gpu_prog_for(use_rc, cube_mask);
    GPU_T_ADD(tp, s_t_progf);
    GPU_PH(GPU_PH_FF);

    /* fixed-function state */
    if (s_gpu.blend_enable && !s_sv_alias && !s_glow_opaque_now) {
        int sf = (int)(s_gpu.blend_sfactor ? s_gpu.blend_sfactor : GL_ONE), df = (int)s_gpu.blend_dfactor;
#if !defined(__vita__)
        {   /* desktop RECOMP_BLENDSTAT=1: which blend factor pairs (and equations, colours) the title draws with */
            static int on = -1, n;
            static uint32_t key[64], cnt[64], col[64];
            if (on < 0) on = getenv("RECOMP_BLENDSTAT") != NULL;
            if (on) {
                const uint32_t k = ((uint32_t)sf & 0xFFFFu) << 16 | ((uint32_t)df & 0xFFFFu);
                int i;
                for (i = 0; i < n && key[i] != k; i++) { }
                if (i == n && n < 64) { key[n] = k; cnt[n] = 0; n++; }
                if (i < n) { cnt[i]++; col[i] = s_gpu.blend_color; }
                if ((s_gpu_draws & 0xFFFFu) == 0)
                    for (i = 0; i < n; i++)
                        fprintf(stderr, "[BLENDSTAT] src %04X dst %04X: %u draws (eq %04X, colour %08X)\n",
                                key[i] >> 16, key[i] & 0xFFFFu, cnt[i], (unsigned)s_gpu.blend_equation, col[i]);
            }
        }
#endif
        if (s_gls.blend != 1) { glEnable(GL_BLEND); s_gls.blend = 1; }
        if (s_gls.bsf != sf || s_gls.bdf != df) {
            glBlendFunc((GLenum)sf, (GLenum)df);
            s_gls.bsf = sf; s_gls.bdf = df;
        }
        if (s_gpu.blend_equation) {
            /* NV2A's two signed equations have no GL twin; the unsigned ones
             * are the nearest, and an unknown enum left the previous one. */
            GLenum eq = s_gpu.blend_equation == 0xF006 ? GL_FUNC_ADD
                      : s_gpu.blend_equation == 0xF005 ? GL_FUNC_REVERSE_SUBTRACT
                      : (GLenum)s_gpu.blend_equation;
            if (s_gls.beq != (int)eq) { glBlendEquation(eq); s_gls.beq = (int)eq; }
        }
#if !defined(__vita__)   /* vitaGL has no constant blend colour */
        {
            float bc[4];
            nv2a_rc_unpack(s_gpu.blend_color, bc);
            glBlendColor(bc[0], bc[1], bc[2], bc[3]);
        }
#endif
    } else if (s_gls.blend != 0) {
        glDisable(GL_BLEND);
        s_gls.blend = 0;
    }
    {
        int dt = 0, df = 0, dm, cm;
        if (!s_gv_screen && s_gpu.depth_test && s_gpu.zeta_offset) {
            dt = 1; df = (int)(s_gpu.depth_func ? s_gpu.depth_func : GL_LESS);
        } else if (!s_gv_screen && s_gpu.depth_mask && s_gpu.zeta_offset) {
            dt = 1; df = GL_ALWAYS;
        }
#if !defined(__vita__)
        {   static int noz = -1;
            if (noz < 0) noz = getenv("RECOMP_GPU_DBG_NOZ") != NULL;
            if (noz && s_plog) dt = 0; }
#endif
        if (s_gls.dt != dt) {
            if (dt) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
            s_gls.dt = dt;
        }
        if (dt && s_gls.df != df) { glDepthFunc((GLenum)df); s_gls.df = df; }
        dm = (!s_gv_screen && s_gpu.depth_mask) ? 1 : 0;
        if (s_gls.dm != dm) { glDepthMask(dm ? GL_TRUE : GL_FALSE); s_gls.dm = dm; }
        cm = ((s_gpu.color_mask >> 16) & 0xFF ? 1 : 0) | ((s_gpu.color_mask >> 8) & 0xFF ? 2 : 0)
           | (s_gpu.color_mask & 0xFF ? 4 : 0) | ((s_gpu.color_mask >> 24) & 0xFF ? 8 : 0);
        if (s_sv_alias) cm = 0;            /* the "colour" is the stencil byte */
        if (s_gls.cm != cm) {
            glColorMask(cm & 1 ? GL_TRUE : GL_FALSE, cm & 2 ? GL_TRUE : GL_FALSE,
                        cm & 4 ? GL_TRUE : GL_FALSE, cm & 8 ? GL_TRUE : GL_FALSE);
            s_gls.cm = cm;
        }
        {   /* Back-face culling, as the title sets it. Without it every
             * transparent closed shape (shields, glows, the tractor beam)
             * blended its far side over its near side, and the Vita's GPU
             * drew every back face of everything. RECOMP_GPU_CULL=0 turns
             * it off; 2 flips the facing (diagnostic). */
            int key = 0, mode;
            if (s_cull_mode < 0) { const char *e = getenv("RECOMP_GPU_CULL"); s_cull_mode = e ? atoi(e) : 1; }
            mode = s_cull_mode;
            if (mode && s_gpu.cull_enable && !s_gv_screen
                && (s_gpu.cull_face == GL_FRONT || s_gpu.cull_face == GL_BACK || s_gpu.cull_face == GL_FRONT_AND_BACK)) {
                /* The title's coordinates arrive y-down and are drawn as
                 * they are, so a winding that is clockwise for the NV2A is
                 * counter-clockwise for GL. */
                int cw = s_gpu.front_face != GL_CCW;
                GLenum face = (GLenum)s_gpu.cull_face;
                if (mode == 1) cw = !cw;
                /* culling front faces is culling back faces of the other
                 * winding (vitaGL only implements GL_BACK) */
                if (face == GL_FRONT) { face = GL_BACK; cw = !cw; }
                key = 1 | (cw ? 2 : 0) | (face == GL_BACK ? 8 : 12);
                if (s_gls.cull != key) {
                    if (s_gls.cull <= 0) glEnable(GL_CULL_FACE);
                    glFrontFace(cw ? GL_CW : GL_CCW);
                    glCullFace(face);
                    s_gls.cull = key;
                }
            } else if (s_gls.cull != 0) { glDisable(GL_CULL_FACE); s_gls.cull = 0; }
        }
        {   /* Stencil test, as the title sets it -- or, for a shadow volume
             * drawn as colour into the depth buffer, the stencil writes its
             * blend stood for. */
            int st = 0, fn = GL_ALWAYS, ref = 0, fm = 0xFF, wm = 0xFF, ops = 0;
            GLenum sf = GL_KEEP, zf = GL_KEEP, zp = GL_KEEP;
            s_sv_two = 0;
            if (s_sv_alias) {
                gpu_sv_ops();
                st = 1;
                zp = s_sv_op[0];
                ref = s_sv_ref[0];
            } else if (s_gpu.stencil_enable && s_gpu.zeta_offset && ((s_gpu.format >> 4) & 0xF) == 2) {
                st = 1;
                fn = s_gpu.stencil_func >= 0x200 && s_gpu.stencil_func <= 0x207 ? (int)s_gpu.stencil_func : GL_ALWAYS;
                ref = (int)(s_gpu.stencil_ref & 0xFF);
                fm = (int)(s_gpu.stencil_fmask & 0xFF);
                wm = (int)(s_gpu.stencil_wmask & 0xFF);
                sf = gpu_stencil_op(s_gpu.stencil_fail);
                zf = gpu_stencil_op(s_gpu.stencil_zfail);
                zp = gpu_stencil_op(s_gpu.stencil_zpass);
            }
            {   /* Build 110: a depth offset for the shadow volumes. The title draws them with the depth test
                 * GREATER (counted where they lie behind the scene), from the caster's own triangles: the
                 * ones facing the light stay where the caster is, at exactly its depth on the Xbox (both
                 * vertex programs compute the position with the same instructions), so they never count.
                 * The Vita's shader compiler gives no such guarantee between two programs; where the
                 * volume lands a hair behind the caster it counts, and the darkening quad shades the
                 * caster's lit side -- the player's character dark in full sun (the user, 109). Pulled a
                 * little toward the viewer (pushed away for a LESS/LEQUAL test) they no longer do.
                 * RECOMP_GPU_SV_BIAS=factor,units (default 1,8 on the Vita, 0,0 = off; the desktop's
                 * default is off: its programs agree). */
                static float sv_f = -1.0f, sv_u = -1.0f;
                int po = 0;
                if (sv_f < 0.0f) {
                    const char *e = getenv("RECOMP_GPU_SV_BIAS");
#if defined(__vita__)
                    sv_f = 1.0f; sv_u = 8.0f;
#else
                    sv_f = 0.0f; sv_u = 0.0f;
#endif
                    if (e) { sv_f = (float)atof(e); sv_u = strchr(e, ',') ? (float)atof(strchr(e, ',') + 1) : 0.0f; }
                    if (sv_f < 0.0f) sv_f = -sv_f;
                    if (sv_u < 0.0f) sv_u = -sv_u;
                    fprintf(stderr, "[GPU] shadow volumes: depth offset %.1f, %.1f units\n", sv_f, sv_u);
                }
                static int sv_ab = -1;   /* RECOMP_GPU_SV_BIAS_AB=1: offset on even frames only (A/B pairs) */
                if (sv_ab < 0) sv_ab = getenv("RECOMP_GPU_SV_BIAS_AB") != NULL;
                if (s_sv_alias && dt && (sv_f > 0.0f || sv_u > 0.0f) && !(sv_ab && (s_gpu_frame & 1u))) {
                    if (df == GL_GREATER || df == GL_GEQUAL) po = 1;
                    else if (df == GL_LESS || df == GL_LEQUAL) po = 2;
                }
                {   /* Build 139 (diagnostic, off): the same offset for blended overlays -- draws with blend on,
                     * no depth write and depth test LEQUAL (glows and decals drawn over a surface by another
                     * vertex program). Tried for the player's dark collar, which turned out to be the glow
                     * pass's alpha test (gpu_glow_pass_dead), not depth. RECOMP_GPU_DECAL_BIAS=factor,units
                     * turns it on (negative = pushed away instead). */
                    static float dc_f = -1.0f, dc_u, dc_sg = -1.0f;
                    if (dc_f < 0.0f) {
                        const char *e = getenv("RECOMP_GPU_DECAL_BIAS");
                        dc_f = 0.0f; dc_u = 0.0f;
                        if (e) { dc_f = (float)atof(e); dc_u = strchr(e, ',') ? (float)atof(strchr(e, ',') + 1) : 0.0f; }
                        if (dc_f < 0.0f || dc_u < 0.0f) dc_sg = 1.0f;
                        if (dc_f < 0.0f) dc_f = -dc_f;
                        if (dc_u < 0.0f) dc_u = -dc_u;
                        if (e) fprintf(stderr, "[GPU] blended overlays: depth offset %.1f, %.1f units%s\n", dc_f, dc_u,
                                       dc_sg > 0.0f ? " (pushed away: diagnostic)" : "");
                    }
                    if (!po && !s_sv_alias && dt && df == GL_LEQUAL && !dm && s_gpu.blend_enable && !s_gv_screen
                        && (dc_f > 0.0f || dc_u > 0.0f))
                        po = 3;
                    if (s_gls.poff != po) {
                        if (po == 3) {
                            glPolygonOffset(dc_sg * dc_f, dc_sg * dc_u);
                            if (s_gls.poff <= 0) glEnable(GL_POLYGON_OFFSET_FILL);
                        } else if (po) {
                            const float sg = po == 1 ? -1.0f : 1.0f;
                            glPolygonOffset(sg * sv_f, sg * sv_u);
                            if (s_gls.poff <= 0) glEnable(GL_POLYGON_OFFSET_FILL);
                        } else
                            glDisable(GL_POLYGON_OFFSET_FILL);
                        s_gls.poff = po;
                    }
                }
            }
            if (s_gls.st != st) {
                if (st) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);
                s_gls.st = st;
            }
            if (st) {
                ops = (int)(((sf & 0xFFFF) * 31u + (zf & 0xFFFF)) * 31u + (zp & 0xFFFF));
                if (s_gls.sfn != fn || s_gls.sref != ref || s_gls.sfm != fm) {
                    glStencilFunc((GLenum)fn, ref, (GLuint)fm);
                    s_gls.sfn = fn; s_gls.sref = ref; s_gls.sfm = fm;
                }
                if (s_gls.sops != ops) {
                    glStencilOp(sf, zf, zp);
                    s_gls.sops = ops;
                }
                if (s_gls.swm != wm) { glStencilMask((GLuint)wm); s_gls.swm = wm; }
            }
        }
    }
    GPU_T_ADD(tp, s_t_ff);
    return rt;
}

static void gpu_set_uniforms(GpuLocs *l, const GpuRT *rt, float ts[4][4])
{
    float u[30][4];
    uint32_t zf = (s_gpu.format >> 4) & 0xF;
    int st, all = !l->have;
    gpu_tc_flags();
    if (s_dbg_period > 0 && l->u_dbg >= 0) {
        /* build 119: RECOMP_GPU_DBGVIEW_ONLY=<final combiner word, hex> limits modes 1-5 to the draws
         * with that final combiner (130E0300: the player and the other lit characters); the rest of
         * the picture stays normal, so a screenshot shows the character against the real scene */
        static int only_set;
        static uint32_t only;
        float m = s_dbg_mode;
        if (!only_set) { const char *e = getenv("RECOMP_GPU_DBGVIEW_ONLY"); only = e ? (uint32_t)strtoul(e, NULL, 16) : 0; only_set = 1; }
        if (only && s_gpu.rc.final0 != only && (m < 5.5f || m > 6.5f)) m = 0.0f;
        if (l->dbg_last != m) {
            glUniform1f(l->u_dbg, m);
            l->dbg_last = m;
        }
    }
    {   /* Nothing this program's uniforms come from has changed since it
         * last drew: nothing to unpack, compare or send. */
        uint32_t raw[40];
        memcpy(raw, s_gpu.rc.factor0, 32);
        memcpy(raw + 8, s_gpu.rc.factor1, 32);
        raw[16] = s_gpu.rc.final_c0; raw[17] = s_gpu.rc.final_c1;
        raw[18] = s_gpu.fog_color; raw[19] = (s_gpu.alpha_ref & 0xFF) | zf << 8;
        raw[20] = s_gpu.fog_enable;
        memcpy(raw + 21, s_gpu.fog_param, 8);
        raw[23] = (uint32_t)rt->w | (uint32_t)rt->h << 16;
        memcpy(raw + 24, ts, 64);
        if (l->have && gpu_weq(raw, l->raw, sizeof raw))
            return;
        memcpy(l->raw, raw, sizeof raw);
    }
    u[0][0] = 2.0f / (float)rt->w; u[0][1] = 2.0f / (float)rt->h;
    u[0][2] = 1.0f / (zf == 1 ? 65535.0f : 16777215.0f); u[0][3] = 0.0f;
    for (st = 0; st < 8; st++) {
        nv2a_rc_unpack(s_gpu.rc.factor0[st], u[1 + st]);
        nv2a_rc_unpack(s_gpu.rc.factor1[st], u[9 + st]);
    }
    nv2a_rc_unpack(s_gpu.rc.final_c0, u[17]);
    nv2a_rc_unpack(s_gpu.rc.final_c1, u[18]);
    nv2a_rc_unpack(s_gpu.fog_color, u[19]);
    { float r = u[19][2]; u[19][2] = u[19][0]; u[19][0] = r; }
    u[20][0] = (float)(s_gpu.alpha_ref & 0xFF); u[20][1] = u[20][2] = u[20][3] = 0.0f;
    memcpy(u[21], ts, sizeof(float) * 16);
    u[25][0] = s_gpu.fog_enable ? 1.0f : 0.0f; u[25][1] = s_gpu.fog_param[0];
    u[25][2] = s_gpu.fog_param[1]; u[25][3] = 0.0f;
    for (st = 0; st < 4; st++) {   /* u_tsv: the scale the vertex shader applies (ts[st][3] set: not this stage) */
        const int vs_scaled = s_tsv && ts[st][3] == 0.0f;
        u[26 + st][0] = vs_scaled ? ts[st][0] : 1.0f; u[26 + st][1] = vs_scaled ? ts[st][1] : 1.0f;
        u[26 + st][2] = u[26 + st][3] = 0.0f;
    }
#define GPU_UNIF(loc, i, n, call) \
    if ((loc) >= 0 && (all || !gpu_weq(l->last[i], u[i], sizeof(float) * 4 * (n)))) { \
        call; memcpy(l->last[i], u[i], sizeof(float) * 4 * (n)); }
    GPU_UNIF(l->u_vp, 0, 1, glUniform4fv(l->u_vp, 1, u[0]))
    GPU_UNIF(l->u_c0, 1, 8, glUniform4fv(l->u_c0, 8, u[1]))
    GPU_UNIF(l->u_c1, 9, 8, glUniform4fv(l->u_c1, 8, u[9]))
    GPU_UNIF(l->u_fc0, 17, 1, glUniform4fv(l->u_fc0, 1, u[17]))
    GPU_UNIF(l->u_fc1, 18, 1, glUniform4fv(l->u_fc1, 1, u[18]))
    GPU_UNIF(l->u_fogc, 19, 1, glUniform4fv(l->u_fogc, 1, u[19]))
    GPU_UNIF(l->u_aref, 20, 1, glUniform1f(l->u_aref, u[20][0]))
    GPU_UNIF(l->u_ts, 21, 4, glUniform4fv(l->u_ts, 4, u[21]))
    GPU_UNIF(l->u_fogp, 25, 1, glUniform4fv(l->u_fogp, 1, u[25]))
    GPU_UNIF(l->u_tsv, 26, 4, glUniform4fv(l->u_tsv, 4, u[26]))
#undef GPU_UNIF
    l->have = 1;
}

#if !defined(__vita__)
/* build 141, desktop RECOMP_GPU_KEY_T0=<texture address, hex>[,1]: before the first draw of a frame that
 * samples that texture in a screen-sized target, the colour is cleared to magenta (depth kept); with ",1"
 * every later draw into a screen-sized target that does not sample it is left out -- whatever of the
 * scene behind that mesh is not drawn again shows magenta: a see-through hole. 1 = leave the draw out. */
static int gpu_key_t0(const GpuRT *rt)
{
    static int on = -1, only;
    static uint32_t key, done = 0xFFFFFFFFu;
    const int mine = s_gpu.texs[0].valid && s_gpu.texs[0].offset == key;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_KEY_T0");
        on = e != NULL; key = e ? (uint32_t)strtoul(e, NULL, 16) : 0;
        only = e && strchr(e, ',') != NULL;
    }
    if (!on || !rs_screen(rt->w)) return 0;
    if (done == s_gpu_frame) return only && !mine;
    if (mine) {
        GLboolean sc, cm[4];
        sc = glIsEnabled(GL_SCISSOR_TEST);
        glGetBooleanv(GL_COLOR_WRITEMASK, cm);
        done = s_gpu_frame;
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(1.0f, 0.0f, 1.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glClearColor(0, 0, 0, 1);
        if (sc) glEnable(GL_SCISSOR_TEST);
        glColorMask(cm[0], cm[1], cm[2], cm[3]);
    }
    return 0;
}
#endif
static void gpu_flush_inner(void);
#if !defined(__vita__)
static void gpu_repro_draw(const struct GpuVsh *v, const GpuRT *rt);   /* (build 146) */
#endif
static void gpu_flush(void)
{
    uint32_t ph = g_gpu_phase;
    GPU_T_DECL(t);
    GPU_T_NOW(t);
    GPU_PH(GPU_PH_FLUSH);
    gpu_flush_inner();
    GPU_PH(ph);
    GPU_T_ADD(t, s_t_flush);
}

static void gpu_flush_inner(void)
{
    GpuRT *rt;
    GpuProg *p;
    float ts[4][4];
    int a;

    if (!s_gv_count)
        return;
    rt = gpu_prepare(&p, ts);
    if (!rt) { s_gv_count = 0; return; }
    if (p->fs_job && !gpu_shc_ready(NULL, p)) { s_gv_count = 0; return; }   /* build 130: still compiling */
#if !defined(__vita__)
    if (gpu_key_t0(rt)) { s_gv_count = 0; return; }
    gpu_repro_draw(NULL, rt);
#endif
    if (!p->prog) {
        static GLuint kvs;     /* build 130: one shader for every pairing (was compiled again for each) */
        if (!kvs) kvs = gpu_compile(GL_VERTEX_SHADER, k_vs);
        p->prog = gpu_link(kvs, p->fs);
        gpu_get_locs(p->prog, &p->l);
    }
    gpu_use_program(p->prog);
    gpu_set_uniforms(&p->l, rt, ts);
    {
        const float *base = s_gv;
        GLsizei stride = GPU_VFLOATS * sizeof(float);
        for (a = 8; a < 16; a++) glDisableVertexAttribArray(a);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, stride, base + 0);
        glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, stride, base + 4);
        glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, base + 8);
        glEnableVertexAttribArray(3); glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, stride, base + 12);
        glEnableVertexAttribArray(4); glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, stride, base + 13);
        glEnableVertexAttribArray(5); glVertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, stride, base + 17);
        glEnableVertexAttribArray(6); glVertexAttribPointer(6, 4, GL_FLOAT, GL_FALSE, stride, base + 21);
        glEnableVertexAttribArray(7); glVertexAttribPointer(7, 4, GL_FLOAT, GL_FALSE, stride, base + 25);
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)s_gv_count);
        s_gpu_draws++;
    }
    s_gv_count = 0;
    note_drawn();
}

/* Build 126: one of the title's visibility tests (nv2a_pb_exec.c vis_report). Its points -- screen
 * position and depth from the vertex program, size in the title's pixels -- become the squares the NV2A's
 * point sprites cover (texture coordinates 0..1 across, as a sprite's), drawn with the title's state
 * (depth test, textures, alpha test) but no colour or depth writes, inside an occlusion query whose result
 * is counted back in the title's pixels. No points (all behind the eye): an empty query, so the offset's
 * answer becomes 0. */
static void gpu_vis_test(uint32_t key, const Nv2aVshOutput *pt, const float *size, int n)
{
    GpuRT *rt;
    const uint32_t cm = s_gpu.color_mask, dm = s_gpu.depth_mask, dt = s_gpu.depth_test;
    const int scr = s_gv_screen;
    float scale = 1.0f;
    int i, drawn = 0;
    static int keepmask = -1, nodepth;  /* build 128 diagnostics: RECOMP_VIS_KEEPMASK=1, RECOMP_VIS_DEPTH=0 */
    static float vis_bias;              /* RECOMP_VIS_BIAS=<depth units>: the squares that much nearer (z-fighting check) */
    if (keepmask < 0) {
        const char *e = getenv("RECOMP_VIS_KEEPMASK"), *d = getenv("RECOMP_VIS_DEPTH");
        keepmask = e && e[0] == '1'; nodepth = d && d[0] == '0';
        if (getenv("RECOMP_VIS_BIAS")) vis_bias = (float)atof(getenv("RECOMP_VIS_BIAS"));
        if (keepmask || nodepth) fprintf(stderr, "[VIS] diagnostics:%s%s\n", keepmask ? " the title's colour mask kept" : "", nodepth ? " no depth test" : "");
    }
    if (!gpu_ready) gpu_init();
    if (!gpu_ready) return;
    gpu_flush();
    rt = gpu_bind_surface(1);
    if (!rt) return;
    if (rt->w > 0 && rt->h > 0 && rt->cw > 0 && rt->ch > 0)
        scale = (float)rt->cw / (float)rt->w * ((float)rt->ch / (float)rt->h);
    if (!keepmask) s_gpu.color_mask = 0;
    if (nodepth) s_gpu.depth_test = 0;
    s_gpu.depth_mask = 0; s_gv_screen = 0;
    for (i = 0; i < n; i++) {
        Nv2aVshOutput c[4];
        const float h = size[i] * 0.5f, x = pt[i].pos[0], y = pt[i].pos[1];
        int k, t;
        if (x + h <= 0.0f || y + h <= 0.0f || x - h >= (float)rt->w || y - h >= (float)rt->h)
            continue;                             /* wholly off the target: no pixels, nothing to draw */
        for (k = 0; k < 4; k++) {                 /* 0 top left, 1 top right, 2 bottom right, 3 bottom left */
            const float u = (k == 1 || k == 2) ? 1.0f : 0.0f, v = k >= 2 ? 1.0f : 0.0f;
            c[k] = pt[i];
            c[k].pos[0] = x + (u * 2.0f - 1.0f) * h;
            c[k].pos[1] = y + (v * 2.0f - 1.0f) * h;
            c[k].pos[2] -= vis_bias;
            for (t = 0; t < 4; t++) { c[k].tex[t][0] = u; c[k].tex[t][1] = v; c[k].tex[t][2] = 0.0f; c[k].tex[t][3] = 1.0f; }
        }
        gpu_tri(&c[0], &c[1], &c[2]);
        gpu_tri(&c[0], &c[2], &c[3]);
        drawn++;
    }
#if !defined(__vita__)
    if (s_vis_log > 0)
        fprintf(stderr, "[VIS] state: depth %u func %X mask %u | alpha test %u func %X ref %u | stencil %u | blend %u | cull %u | rc %d stages %05X | colour %08X zeta %08X | %d of %d drawn\n",
                s_gpu.depth_test, s_gpu.depth_func, dm, s_gpu.alpha_test, s_gpu.alpha_func, s_gpu.alpha_ref, s_gpu.stencil_enable,
                s_gpu.blend_enable, s_gpu.cull_enable, s_gpu.rc_seen, s_gpu.rc.stage_program, s_gpu.color_offset, s_gpu.zeta_offset, drawn, n);
#endif
    glq_vis_begin(key);                           /* (nothing drawn: an empty query, the answer becomes 0) */
    if (drawn) gpu_flush();
    glq_vis_end(scale);
    s_gpu.color_mask = cm; s_gpu.depth_mask = dm; s_gpu.depth_test = dt; s_gv_screen = scr;
}

/* CLEAR_SURFACE: colour (bits 4-7), depth (0) and stencil (1), inside the
 * clip rectangle. */
static void gpu_clear(uint32_t param)
{
    GpuRT *rt;
    GLbitfield bits = 0;
    uint32_t zf = (s_gpu.format >> 4) & 0xF;
    gpu_flush();
    if (!gpu_ready) gpu_init();
    if (!gpu_ready) return;
    rt = gpu_bind_surface((param & 3) != 0);
    if (!rt) return;
    if (s_sv_alias && (param & 0xF0)) {
        /* colour clear of the depth buffer: blue is the stencil byte,
         * red/green/alpha the depth */
        if (param & 0x80) param |= 2;
        if ((param & 0x70) == 0x70) param |= 1;
        s_gpu.zstencil_clear = s_gpu.clear_color;
        param &= ~0xF0u;
    }
    if (param & 0xF0) {
        float c[4];
        nv2a_rc_unpack(s_gpu.clear_color, c);
        glColorMask((param & 0x20) != 0, (param & 0x40) != 0, (param & 0x80) != 0, (param & 0x10) != 0);
        glClearColor(c[0], c[1], c[2], c[3]);
        bits |= GL_COLOR_BUFFER_BIT;
    }
    if ((param & 1) && s_gpu.zeta_offset) {
        glDepthMask(GL_TRUE);
        glClearDepthf(zf == 1 ? (float)(s_gpu.zstencil_clear & 0xFFFF) / 65535.0f
                              : (float)(s_gpu.zstencil_clear >> 8) / 16777215.0f);
        bits |= GL_DEPTH_BUFFER_BIT;
    }
    if ((param & 2) && s_gpu.zeta_offset) {
        glStencilMask(0xFF);
        glClearStencil((GLint)(s_gpu.zstencil_clear & 0xFF));
        bits |= GL_STENCIL_BUFFER_BIT;
    }
    if (s_plog)
        fprintf(stderr, "[PASS] f%u clear %02X rt %08X %dx%d zeta %08X clip %u,%u %ux%u color %08X z %08X\n",
                s_gpu_frame, param, rt->va, rt->w, rt->h, s_gpu.zeta_offset, s_gpu.clip_x, s_gpu.clip_y,
                s_gpu.clip_w, s_gpu.clip_h, s_gpu.clear_color, s_gpu.zstencil_clear);
    if (bits) {
        glClear(bits);
        s_gpu_clears++;
    }
    s_gls.cm = s_gls.dm = s_gls.swm = -1;          /* set directly above */
    s_gpu.clears++;
    note_drawn();
}

/* ---- present ------------------------------------------------------------- */

static int s_probe_final;              /* build 122: the probed draw's pixels to be read again at the frame's end */
static GLuint s_probe_final_fbo;
static uint8_t *s_probe_fmask;          /* (the first object-sized probed draw of the frame: its pixels) */
static uint32_t s_probe_fhash, s_probe_ft0, s_probe_fframe = 0xFFFFFFFFu;
static double s_probe_fpic[3];
static void gpu_probe_final_read(GpuRT *rt);
static int s_probe_flipdump;
static void gpu_dump_rt(GpuRT *rt, const char *prefix)
{
    static int seq;
    char path[512];
    int w = rt->cw ? rt->cw : rt->w, h = rt->ch ? rt->ch : rt->h, y, x, x0 = 0, y0 = 0;
    uint8_t *px, hdr[54];
    uint32_t row, pad, size;
    FILE *f;
    {   /* build 138: RECOMP_GPU_PASSDUMP_CROP=x,y,w,h -- only that part of the surface (its own pixels, top-left
         * origin), to keep the Vita's dumps small */
        const char *e = getenv("RECOMP_GPU_PASSDUMP_CROP");
        int cx, cy, cw, ch;
        if (e && sscanf(e, "%d,%d,%d,%d", &cx, &cy, &cw, &ch) == 4 && cx >= 0 && cy >= 0 && cw > 0 && ch > 0) {
            if (cx + cw > w) cw = w - cx;
            if (cy + ch > h) ch = h - cy;
            if (cw > 0 && ch > 0) { x0 = cx; y0 = cy; w = cw; h = ch; }
        }
    }
    px = (uint8_t *)malloc((size_t)w * h * 4);
    row = (uint32_t)w * 3; pad = (4 - (row & 3)) & 3; size = 54 + (row + pad) * (uint32_t)h;
    if (!px) return;
    glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
    s_cur_fbo = rt->fbo;
    glReadPixels(x0, y0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    snprintf(path, sizeof path, "%s%05d.bmp", prefix, seq++);
    f = fopen(path, "wb");
    if (!f) {                                  /* (138) the prefix's folder, made once if missing */
        char dir[512];
        char *sl;
        snprintf(dir, sizeof dir, "%s", prefix);
        if ((sl = strrchr(dir, '/')) != NULL) {
            *sl = 0;
#if defined(__vita__)
            sceIoMkdir(dir, 0777);
#else
            mkdir(dir, 0777);
#endif
            f = fopen(path, "wb");
        }
    }
    if (f) {
        memset(hdr, 0, sizeof hdr);
        hdr[0] = 'B'; hdr[1] = 'M'; memcpy(hdr + 2, &size, 4); hdr[10] = 54; hdr[14] = 40;
        memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4); hdr[26] = 1; hdr[28] = 24;
        fwrite(hdr, 1, 54, f);
        /* GL row 0 is the Xbox's top row (we render y-down); BMP is bottom-up */
        for (y = h - 1; y >= 0; y--) {
            uint8_t line[2048 * 3 + 4];
            for (x = 0; x < w; x++) {
                const uint8_t *p = px + ((size_t)y * w + x) * 4;
                line[x * 3 + 0] = p[2]; line[x * 3 + 1] = p[1]; line[x * 3 + 2] = p[0];
            }
            memset(line + row, 0, pad);
            fwrite(line, 1, row + pad, f);
        }
        fclose(f);
    }
    free(px);
}

/* The flip: the finished surface to the screen. Returns 1 when handled. */
static int gpu_flip_inner(uint32_t fb_va);
static int gpu_flip(uint32_t fb_va)
{
    GPU_T_DECL(t);
    int r;
    GPU_T_NOW(t);
    r = gpu_flip_inner(fb_va);
    GPU_T_ADD(t, s_t_flip);
    s_tframes += (uint32_t)s_tmeasure;      /* the frame just finished was timed */
    {   /* build 40: one in 32 (a clock read is ~0.9 us on the Vita). build 97: RECOMP_GPU_TIMING=N,
         * one frame in N (0: none); by default one in 32 for test runs (DAH2_PHASES=1) and none
         * otherwise -- a timed frame takes a clock read per stage of every draw, a few ms more than
         * the others, which players would see as a stumble every second for a report they never read */
        static int every = -1;
        if (every < 0) {
            const char *e = getenv("RECOMP_GPU_TIMING"), *ph = getenv("DAH2_PHASES");
            every = e ? atoi(e) : (ph && ph[0] == '1') ? 32 : 0;
            if (every < 0) every = 0;
            s_tmeasure_on = every;
        }
        s_tmeasure = every > 0 && (s_gpu_frame % (uint32_t)every) == 0;
    }
    return r;
}

static int gpu_flip_inner(uint32_t fb_va)
{
    GpuRT *rt;
    gpu_flush();
#if !defined(__vita__)
    {   /* RECOMP_FLIPLOG=a-b: when each flip of frames a..b happened, with
         * its draw count (debug: frames that arrive in bursts) */
        static int fa = -2, fb;
        static uint32_t last_draws;
        if (fa == -2) {
            const char *e = getenv("RECOMP_FLIPLOG");
            fa = e ? atoi(e) : -1;
            fb = e && strchr(e, '-') ? atoi(strchr(e, '-') + 1) : fa;
        }
        if (fa >= 0 && (int)s_gpu_frame >= fa && (int)s_gpu_frame <= fb) {
            extern int xbox_cs_try_fail_count(void);
            fprintf(stderr, "[FLIP] f%u t %.1f ms draws %u fb %08X tryfail %d\n", s_gpu_frame, gpu_now_us() / 1000.0,
                    s_gpu_draws - last_draws, fb_va, xbox_cs_try_fail_count());
            if (getenv("RECOMP_FLIPLOG_DUMP") && s_gpu_draws - last_draws > 1 && gpu_rt_find(fb_va))
                gpu_dump_rt(gpu_rt_find(fb_va), getenv("RECOMP_FLIPLOG_DUMP"));
        }
        last_draws = s_gpu_draws;
    }
#endif
    s_gpu_frame++;
    {   /* build 102: flip-to-flip time on the GPU thread, for the hitch report */
        static uint64_t last;
        const uint64_t now = gpu_now_us();
        s_hflip[s_gpu_frame & 7u] = last ? (uint32_t)(now - last) : 0;
        last = now;
    }
    if (!gpu_ready)
        return 0;
    rt = gpu_rt_find(fb_va);
    if (!rt || !rt->tex)
        return 1;
    {
        static const char *dump = (const char *)-1;
        static int every = 1;
        if (dump == (const char *)-1) {
            dump = getenv("RECOMP_FB_DUMP_FLIPS") ? getenv("RECOMP_FB_DUMP") : NULL;
            if (getenv("RECOMP_FB_DUMP_EVERY")) every = atoi(getenv("RECOMP_FB_DUMP_EVERY"));
            if (every < 1) every = 1;
        }
        if (s_probe_final) gpu_probe_final_read(rt);
#if !defined(__vita__)
        gpu_repro_flip();
#endif
        {   /* desktop RECOMP_RT_DUMP=<hex addr>,<prefix>: that render target too, whenever the frame is dumped */
            static int have = -1; static uint32_t addr; static char pre[400];
            if (have < 0) { const char *e = getenv("RECOMP_RT_DUMP"); have = 0; if (e && strchr(e, ',')) { addr = (uint32_t)strtoul(e, NULL, 16); snprintf(pre, sizeof pre, "%s", strchr(e, ',') + 1); have = 1; } }
            if (have && dump && (s_gpu_frame % (uint32_t)every) == 0) { GpuRT *r2 = gpu_rt_find(addr); if (r2 && r2->tex) gpu_dump_rt(r2, pre); }
        }
        if (s_probe_flipdump) {   /* RECOMP_PROBE_FRAMES=dir: the frame each probe ran in */
            const char *pf = getenv("RECOMP_PROBE_FRAMES");
            s_probe_flipdump = 0;
            if (pf) { gpu_dump_rt(rt, pf); fprintf(stderr, "[PROBE] frame %u dumped\n", s_gpu_frame); }
        }
        if (dump && (s_gpu_frame % (uint32_t)every) == 0) {
            gpu_dump_rt(rt, dump);
            if (s_dbg_period > 0) fprintf(stderr, "[FBDUMP] frame %u debug view %.0f\n", s_gpu_frame, s_dbg_mode);
        }
    }
    /* build 104: frame generation's marker -- the present that follows goes to its frame image */
    gpu_gamma_poll();                      /* build 113 */
    if (s_gamma_on)
        glq_fg_present(s_present_gprog, s_present_gloc, s_scr_w, s_scr_h);
    else
        glq_fg_present(s_present_prog, glq_present_loc(s_present_prog), s_scr_w, s_scr_h);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glViewport(0, 0, s_scr_w, s_scr_h);
    glClear(GL_COLOR_BUFFER_BIT);
    {
        /* 4:3 in the middle of the screen, full height -- or, when the
         * title renders anamorphic 16:9 (the kernel reports a widescreen
         * set-up, RECOMP_WIDESCREEN), stretched across the whole screen. */
        static int wide = -1;
        int dw, dx;
        if (wide < 0) { const char *e = getenv("RECOMP_WIDESCREEN"); wide = !(e && e[0] == '0'); }
        dw = (wide && !host_present_43()) ? s_scr_w : s_scr_h * 4 / 3;
        dx = (s_scr_w - dw) / 2;
        /* the title's 640x480 (or less) of the target, as far as it was drawn */
        float u1 = (float)(rt->w < 640 ? rt->w : 640) * rs_fx(rt), v1 = (float)(rt->h < 480 ? rt->h : 480) * rs_fy(rt);
        float q[16] = { -1, -1, 0, v1,   1, -1, u1, v1,   -1, 1, 0, 0,   1, 1, u1, 0 };
        if (rt->cw < rt->tw) u1 -= 0.5f / (float)rt->tw;   /* (not the column past the drawn part) */
        q[3] = v1; q[6] = u1; q[7] = v1; q[14] = u1;
        glViewport(dx, 0, dw, s_scr_h);
        if (s_gamma_on) {                  /* build 113: through the title's gamma ramp */
            gpu_use_program(s_present_gprog);
            gpu_tb_active(1);
            gpu_tb_bind(GL_TEXTURE_2D, s_gamma_tex);
            gpu_tb_active(0);
            gpu_tb_bind(GL_TEXTURE_2D, rt->tex);
            glUniform1i(s_present_gloc, 0);
        } else {
            gpu_use_program(s_present_prog);
            gpu_tb_active(0);
            gpu_tb_bind(GL_TEXTURE_2D, rt->tex);
            glUniform1i(glq_present_loc(s_present_prog), 0);     /* the location, looked up once */
        }
        for (int a = 1; a < 8; a++) glDisableVertexAttribArray(a);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, q);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        gpu_overlay_draw();                /* build 105: the settings panel, when open */
#if !defined(__vita__)
        {   /* desktop RECOMP_PRESENT_DUMP=<prefix>: what the screen shows (after the brightness lift), with
             * RECOMP_FB_DUMP_EVERY's spacing, as PPM */
            static const char *pd = (const char *)-1;
            static int seq;
            if (pd == (const char *)-1) pd = getenv("RECOMP_PRESENT_DUMP");
            static uint32_t pd_every;           /* RECOMP_PRESENT_DUMP_EVERY=<frames> (150) */
            if (!pd_every) { const char *e = getenv("RECOMP_PRESENT_DUMP_EVERY"); pd_every = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 150u; }
            if (pd && ((s_gpu_frame % pd_every) == 0 || ((s_gpu_frame % pd_every) == 1 && getenv("RECOMP_GPU_DBGVIEW_ALT")))) {
                uint8_t *px = (uint8_t *)malloc((size_t)s_scr_w * s_scr_h * 3);
                if (px) {
                    char path[512];
                    FILE *f;
                    int y;
                    glPixelStorei(GL_PACK_ALIGNMENT, 1);
                    glReadPixels(0, 0, s_scr_w, s_scr_h, GL_RGB, GL_UNSIGNED_BYTE, px);
                    snprintf(path, sizeof path, "%s%04d_f%05u.ppm", pd, seq++, s_gpu_frame);
                    if ((f = fopen(path, "wb"))) {
                        fprintf(f, "P6\n%d %d\n255\n", s_scr_w, s_scr_h);
                        for (y = s_scr_h - 1; y >= 0; y--) fwrite(px + (size_t)y * s_scr_w * 3, 1, (size_t)s_scr_w * 3, f);
                        fclose(f);
                    }
                    free(px);
                }
            }
        }
#endif
        if (s_dbg_period > 0) {        /* RECOMP_GPU_DBGVIEW: next mode, and its marker */
            static uint64_t t_start;
            static uint32_t draws_last;
            uint64_t tn = gpu_now_us();
            int k, mode = 0;
            if (!t_start && s_gpu_draws - draws_last >= 300) t_start = tn;
            draws_last = s_gpu_draws;
            static int ml[8], nml = -1;
            if (nml < 0) {     /* build 120: RECOMP_GPU_DBGVIEW_MODES="0,6" -- only these, in turn */
                const char *e = getenv("RECOMP_GPU_DBGVIEW_MODES");
                nml = 0;
                while (e && *e && nml < 8) { ml[nml++] = atoi(e) % 10; e = strchr(e, ','); if (!e) break; e++; }
            }
            if (t_start) {
                const uint64_t step = (tn - t_start) / 1000000u / (uint64_t)s_dbg_period;
                mode = nml ? ml[step % (uint64_t)nml] : (int)(step % 7u);
                /* RECOMP_GPU_DBGVIEW_ALT=1 (desktop A/B): even frames the first listed mode, odd the second */
                { static int alt = -1; if (alt < 0) alt = getenv("RECOMP_GPU_DBGVIEW_ALT") != NULL;
                  if (alt && nml >= 2) mode = ml[(s_gpu_frame + 1u) & 1u]; }
            }
            if ((float)mode != s_dbg_mode) {
                fprintf(stderr, "[GPU] debug view %d\n", mode);
                s_dbg_mode = (float)mode;
            }
            glEnable(GL_SCISSOR_TEST);
            glClearColor(1, 1, 1, 1);
            for (k = 0; k < mode; k++) {
                glScissor(dx + 8 + k * 24, s_scr_h - 26, 16, 16);
                glClear(GL_COLOR_BUFFER_BIT);
            }
            glDisable(GL_SCISSOR_TEST);
            glClearColor(0, 0, 0, 1);
        }
    }
    if (s_expt_period < 0) {
        const char *e = getenv("RECOMP_GPU_EXPT");
        s_expt_period = e ? atoi(e) : 0;
    }
    if (s_expt_period > 0) {                /* RECOMP_GPU_EXPT: next experiment */
        static const char *names[6] = { "normal", "no textures", "plain fragment shader",
                                        "no alpha-test discard", "draws scissored to 1 pixel", "no draws" };
        static uint64_t t_start;
        static uint32_t draws_last;
        uint64_t tn = gpu_now_us();
        int mode = 0;
        if (!t_start && s_gpu_draws - draws_last >= 300) t_start = tn;
        draws_last = s_gpu_draws;
        if (t_start)
            mode = (int)(((tn - t_start) / 1000000u / (uint64_t)s_expt_period) % 6u);
        {   /* RECOMP_GPU_EXPT_MODE=<n>: stay in one experiment once it starts */
            static int fixed = -2;
            if (fixed == -2) fixed = getenv("RECOMP_GPU_EXPT_MODE") ? atoi(getenv("RECOMP_GPU_EXPT_MODE")) : -1;
            if (fixed >= 0 && t_start) mode = fixed % 6;
        }
        {   /* one frame's draws logged in the first normal period */
            static int logged;
            if (t_start && !logged && tn - t_start >= 10000000u) {
                logged = 1;
                s_plog_request = 1;
            }
        }
        if (mode != s_expt_mode) {
            fprintf(stderr, "[EXPT] mode %d: %s\n", mode, names[mode]);
            s_expt_mode = mode;
        }
    }
    /* How far behind is the GPU? A glFinish -- through the GL queue a sync plus vitaGL's finish: the
     * executor waits for the GL thread to make every queued call and the GPU to draw them, and the
     * whole pipeline starts again from empty. Build 108: only with stage timing on (test runs). */
    if (s_tmeasure_on > 0 && (s_gpu_frame & 255u) == 7u) {
        uint64_t tw = gpu_now_us();
        glFinish();
        s_t_gpuwait += gpu_now_us() - tw;
        s_gpuwait_n++;
    }
#if defined(__vita__) || defined(GLQ_DESKTOP)
    vglSwapBuffers(GL_FALSE);              /* (the GL queue's swap record) */
#else
    vis_exec_poll();                       /* (build 126: the GL queue polls at its swap record) */
    SDL_GL_SwapWindow(s_win);
#endif
    rs_tick();                             /* the next frame's drawn width (dynamic resolution) */
    s_cur_fbo = 0xFFFFFFFFu;               /* the present above set state directly */
    gpu_state_forget();
    {   /* Real frame rate, every 5 seconds of wall time, with the share of
         * that time the pushbuffer executor was busy -- if it is near 100%,
         * the GPU thread is the bottleneck; if low, the game's own code is. */
        extern volatile uint64_t g_pb_busy_us;
        static uint64_t t0, busy0;
        static uint32_t frames, draws0;
        struct timespec ts;
        uint64_t now;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        now = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
        frames++;
        static uint64_t game0;
        if (!t0) { t0 = now; busy0 = g_pb_busy_us; draws0 = s_gpu_draws; frames = 0; game0 = host_game_thread_cpu_us(); }
        else if (now - t0 >= 5000000u) {
            const uint64_t t_rep = gpu_now_us();     /* build 108: what this report costs the GPU thread */
            double secs = (double)(now - t0) / 1e6;
            uint64_t game1 = glq_game_cpu_us(secs, frames);     /* (prints the GL thread's line first) */
            fprintf(stderr, "[FPS] %.1f fps | %u draws/frame | GPU thread busy %.0f%% | game thread busy %.0f%% (%.1f ms/frame) | "
                            "%d shaders, %d textures\n",
                    frames / secs, frames ? (s_gpu_draws - draws0) / frames : 0,
                    (double)(g_pb_busy_us - busy0) / (double)(now - t0) * 100.0,
                    (double)(game1 - game0) / (double)(now - t0) * 100.0,
                    frames ? (double)(game1 - game0) / 1000.0 / frames : 0.0,
                    s_nprogs, s_ntexs);
            game0 = game1;
            {   /* build 94: the pushbuffer prefetch distance (RECOMP_PB_PF, RECOMP_PB_PF_AB) */
                extern uint32_t g_pb_pf_dist;
                static int ab = -1;
                static uint64_t t_ab;
                static int ab_i;
                if (ab < 0) {
                    const char *e = getenv("RECOMP_PB_PF");
                    if (e) g_pb_pf_dist = (uint32_t)atoi(e) & ~31u;
                    e = getenv("RECOMP_PB_PF_AB");
                    ab = e ? atoi(e) : 0;
                    t_ab = now;
                }
                fprintf(stderr, "[FPS]   pushbuffer prefetch: %u bytes ahead\n", (unsigned)g_pb_pf_dist);
                {   /* build 96: RECOMP_GPU_VC_STAGGER_AB */
                    static int vab = -1;
                    static uint64_t t_vab;
                    if (vab < 0) { const char *e = getenv("RECOMP_GPU_VC_STAGGER_AB"); vab = e ? atoi(e) : 0; t_vab = now; }
                    fprintf(stderr, "[FPS]   vertex cache checks: %s\n", s_vc_stagger > 0 ? "staggered" : "every draw");
                    if (vab > 0 && now - t_vab >= (uint64_t)vab * 1000000u) {
                        t_vab = now;
                        s_vc_stagger = s_vc_stagger > 0 ? 0 : 1;
                        fprintf(stderr, "[VCAB] staggered vertex cache checks %s from now\n", s_vc_stagger ? "on" : "off");
                    }
                }
                {   /* build 98: RECOMP_GPU_RCMEMO (default 1), RECOMP_GPU_RCMEMO_AB=<s> */
                    static int rab = -1;
                    static uint64_t t_rab;
                    if (rab < 0) {
                        const char *e = getenv("RECOMP_GPU_RCMEMO");
                        if (e) s_rcm_on = e[0] != '0';
                        e = getenv("RECOMP_GPU_RCMEMO_AB");
                        rab = e ? atoi(e) : 0;
                        t_rab = now;
                    }
                    fprintf(stderr, "[FPS]   combiner answers: %s\n", s_rcm_on ? "remembered" : "worked out each time");
                    if (rab > 0 && now - t_rab >= (uint64_t)rab * 1000000u) {
                        t_rab = now;
                        s_rcm_on = !s_rcm_on;
                        fprintf(stderr, "[RCAB] remembered combiner answers %s from now\n", s_rcm_on ? "on" : "off");
                    }
                }
                {   /* build 97: RECOMP_PB_FASTRUN (default 1), RECOMP_PB_FASTRUN_AB=<s> */
                    extern int g_pb_fastrun;
                    static int fab = -1;
                    static uint64_t t_fab;
                    if (fab < 0) {
                        const char *e = getenv("RECOMP_PB_FASTRUN");
                        if (e) g_pb_fastrun = e[0] != '0';
                        e = getenv("RECOMP_PB_FASTRUN_AB");
                        fab = e ? atoi(e) : 0;
                        t_fab = now;
                    }
                    fprintf(stderr, "[FPS]   pushbuffer state runs: %s\n", g_pb_fastrun ? "one call" : "a call per command");
                    if (frames)
                        fprintf(stderr, "[FPS]   texture binds per frame: %u sent, %u already bound%s\n", s_tb_sent / frames,
                                s_tb_kept / frames, s_tb_on > 0 ? "" : " (RECOMP_GPU_TEXBIND=0)");
                    s_tb_sent = s_tb_kept = 0;
                    if (fab > 0 && now - t_fab >= (uint64_t)fab * 1000000u) {
                        t_fab = now;
                        g_pb_fastrun = !g_pb_fastrun;
                        fprintf(stderr, "[PBFR] pushbuffer state runs %s from now\n", g_pb_fastrun ? "on" : "off");
                    }
                }
                if (ab > 0 && now - t_ab >= (uint64_t)ab * 1000000u) {
                    static const uint32_t dist[3] = { 0, 512, 1024 };
                    t_ab = now;
                    ab_i = (ab_i + 1) % 3;
                    g_pb_pf_dist = dist[ab_i];
                    fprintf(stderr, "[PBPF] prefetch distance %u from now\n", (unsigned)g_pb_pf_dist);
                } else if (ab > 0 && ab_i == 0 && g_pb_pf_dist != 0 && now - t_ab < 6000000u) {
                    g_pb_pf_dist = 0;          /* the A/B starts with the old behaviour */
                    fprintf(stderr, "[PBPF] prefetch distance 0 from now\n");
                }
            }
            if (s_tframes) {
                /* Milliseconds per frame on the GPU thread, by stage. */
                double f = 1000.0 * s_tframes;
                fprintf(stderr, "[FPS]   ms/frame: vsh %.2f  state %.2f (textures %.2f)  uniforms %.2f"
                                "  attribs %.2f  draw %.2f  cpu-raster %.2f  present %.2f  | executor total %.2f\n",
                        s_t_vsh / f, (s_t_prep - s_t_tex) / f, s_t_tex / f, s_t_unif / f,
                        s_t_attr / f, s_t_draw / f, s_t_flush / f, s_t_flip / f,
                        (double)(g_pb_busy_us - busy0) / (1000.0 * frames));
                fprintf(stderr, "[FPS]   draw stage: index upload %.2f  GL draw call %.2f ms/frame | GPU behind at flip: %.1f ms"
                                " | %.1f target switches, %.1f scissor changes, %.1f clears/frame%s%s\n",
                        s_t_idx / f, s_t_gldraw / f, s_gpuwait_n ? (double)s_t_gpuwait / 1000.0 / s_gpuwait_n : 0.0,
                        frames ? (double)s_fbo_switches / frames : 0.0,
                        frames ? (double)s_scissor_changes / frames : 0.0,
                        frames ? (double)s_gpu_clears / frames : 0.0,
                        s_expt_period > 0 ? " | experiment " : "",
                        s_expt_period > 0 ? (const char *[]){ "0", "1", "2", "3", "4", "5" }[s_expt_mode] : "");
            }
            {
                extern uint32_t g_pb_words_idx, g_pb_words_const, g_pb_words_prog, g_pb_words_other, g_pb_cmds;
                if (frames)
                    fprintf(stderr, "[FPS]   pushbuffer per frame: %u commands; words: %u index, %u constants, %u program, %u other\n",
                            g_pb_cmds / frames, g_pb_words_idx / frames, g_pb_words_const / frames,
                            g_pb_words_prog / frames, g_pb_words_other / frames);
                g_pb_words_idx = g_pb_words_const = g_pb_words_prog = g_pb_words_other = g_pb_cmds = 0;
                if (frames && s_vc_on > 0)
                    fprintf(stderr, "[FPS]   vertex cache per frame: %u reused, %u stored, %u dynamic, %u no room, %u no slot;"
                                    " %u records, allocation at %u KB (%u record-table fulls)"
                                    " | textures uploaded: %.1f/frame, %u KB/frame\n",
                            s_vc_hits / frames, s_vc_miss / frames, s_vc_dyn / frames, s_vc_nofit / frames,
                            s_vc_noentry / frames, s_vc_rec_n, (unsigned)(s_vc_head >> 10), s_vc_recs_full,
                            (double)s_tex_up_n / frames, s_tex_up_kb / frames);
                s_tex_up_n = s_tex_up_kb = 0;
                s_vc_hits = s_vc_miss = s_vc_dyn = 0;
                s_vc_nofit = s_vc_noentry = s_vc_recs_full = 0;
                if (s_ic_hits + s_ic_miss)
                    fprintf(stderr, "[FPS]   index cache per frame: %u reused, %u stored or changed (%u changed since stored), %u left uncached as changing, %u no room\n",
                            s_ic_hits / frames, s_ic_miss / frames, s_ic_changed / frames, s_ic_dyn / frames, s_ic_nofit / frames);
                s_ic_hits = s_ic_miss = s_ic_changed = s_ic_dyn = s_ic_nofit = 0;
                if (frames)
                    fprintf(stderr, "[FPS]   vertex packing per frame: %u draws (%u inline, %u sent as they are), %u vertices (%u indices), %u KB; largest %u vertices\n",
                            s_pk_draws / frames, s_pk_inline / frames, s_pk_direct / frames, s_pk_verts / frames, s_pk_used / frames,
                            (s_pk_bytes / frames) >> 10, s_pk_max);
                s_pk_draws = s_pk_inline = s_pk_verts = s_pk_bytes = s_pk_used = s_pk_max = s_pk_direct = 0;
            }
#if defined(__vita__)
            {   /* vitaGL's uniform pool (one 4 MB segment per display buffer) */
                extern uint32_t vgl_unif_frame_peak, vgl_unif_overflows;
                extern uint32_t vgl_layout_hits, vgl_layout_misses;   /* vitaGL's vertex layout cache */
                fprintf(stderr, "[FPS]   uniform data: peak %u KB/frame, %u overflows | vertex layouts: %u reused, %u rebuilt per frame\n",
                        vgl_unif_frame_peak >> 10, vgl_unif_overflows,
                        frames ? vgl_layout_hits / frames : 0, frames ? vgl_layout_misses / frames : 0);
                vgl_unif_frame_peak = 0;
                vgl_layout_hits = vgl_layout_misses = 0;
            }
#endif
            s_t_vsh = s_t_prep = s_t_tex = s_t_unif = s_t_attr = s_t_draw = s_t_flip = s_t_flush = 0;
            if (frames && s_at_tested)
                fprintf(stderr, "[FPS]   alpha test: %u draws/frame have it, %u drop it as blended effects, %u as provably passing; vertex range scans %u/frame (%u vertices; %u reused, %u rescanned after a change); slice evaluations %u/frame (%u remembered); settled early %u pass / %u fail, %u without reading vertices\n",
                        s_at_tested / frames, s_at_skip_blend / frames, s_at_skip_proof / frames,
                        s_range_scans / frames, s_range_verts / frames, s_range_hits / frames, s_range_changed / frames,
                        s_slm_miss / frames, s_slm_hits / frames, s_at_early_pass / frames, s_at_early_fail / frames, s_at_noscan / frames);
            if (frames && s_at_glow)
                fprintf(stderr, "[FPS]   glow passes drawn without an alpha test that discards them whole: %.2f/frame\n",
                        (double)s_at_glow / frames);
            s_at_glow = 0;
            if (frames && (s_rcm_hits + s_rcm_miss))
                fprintf(stderr, "[FPS]   alpha test combiner range evaluations: %u/frame (%u remembered); material answers %u remembered, %u worked out\n",
                        (s_rcm_hits + s_rcm_miss) / frames, s_rcm_hits / frames, s_atm_hits / frames, s_atm_miss / frames);
            s_rcm_hits = s_rcm_miss = 0;
            s_atm_hits = s_atm_miss = 0;
            if (frames && s_vis_tests) {   /* build 126: the title's visibility tests (flares, glare) */
                uint32_t vs[3];
                glq_vis_stats(vs);
                fprintf(stderr, "[FPS]   visibility tests: %u/frame, %u%% answered (mean %u px); queries made %u, read %u, none free %u\n",
                        s_vis_tests / frames, s_vis_known * 100u / s_vis_tests, s_vis_known ? s_vis_px / s_vis_known : 0,
                        vs[0], vs[1], vs[2]);
                s_vis_tests = s_vis_known = s_vis_px = 0;
            }
            shc_report();          /* build 130 */
            s_at_tested = s_at_skip_blend = s_at_skip_proof = 0;
            s_at_early_pass = s_at_early_fail = s_at_noscan = 0;
            s_range_scans = s_range_hits = s_range_changed = 0; s_slm_hits = s_slm_miss = 0; s_range_verts = 0;
            if (s_tframes) {
                double f2 = (double)s_tframes * 1000.0;
                fprintf(stderr, "[FPS]   state detail ms/frame: surface %.2f  alpha-test analysis %.2f  program lookup %.2f  fixed-function %.2f  pair %.2f\n",
                        s_t_surf / f2, s_t_atest / f2, s_t_progf / f2, s_t_ff / f2, s_t_pair / f2);
            }
            s_t_surf = s_t_atest = s_t_progf = s_t_ff = s_t_pair = 0;
            s_t_idx = s_t_gldraw = s_t_gpuwait = 0; s_gpuwait_n = 0; s_fbo_switches = 0;
            s_scissor_changes = 0; s_gpu_clears = 0;
            s_tframes = 0;
#if defined(__linux__)
            { extern void thread_prof_dump_now(void); thread_prof_dump_now(); }
#endif
#if !defined(__vita__)
            slowm_report(frames);
#endif
            t0 = now; busy0 = g_pb_busy_us; draws0 = s_gpu_draws; frames = 0;
            /* (build 108: the auto-suspend tick moved to the log writer, vita_main.c -- off this thread) */
            {
                const uint32_t d = (uint32_t)(gpu_now_us() - t_rep);
                g_gpu_report_us += d;
                fprintf(stderr, "[FPS]   (this report: %.2f ms on the GPU thread)\n", d / 1000.0);
            }
        }
    }
    return 1;
}

/* ======================================================================
 * Vertex programs on the GPU (RECOMP_GPU_VSH, default on with RECOMP_GPU)
 *
 * The NV2A vertex program is translated to a GLSL vertex shader -- the same
 * decode as nv2a_vsh_interp.c, emitted as code instead of executed -- and
 * the title's vertex arrays go to the GPU as they are. The program's own
 * epilogue leaves oPos in screen space divided by w; multiplying back by w
 * (as the fragment path's vertex shader does) gives the GPU homogeneous
 * coordinates, so it clips and interpolates perspective-correctly by itself.
 * ====================================================================== */

typedef struct GpuVsh {
    uint32_t hash, gen, attr_fmt, fog_key, attr_sz;
    GLuint vs;                 /* compiled vertex shader */
    int used_inputs;
    /* Constants the program reads, in the order of its c[] array: a program
     * that indexes c[] relative to a0 gets all 192 (ncon < 0). The rest get
     * only what they read -- typically a dozen vec4s instead of 192, which
     * is what the Vita copies into its uniform ring for every draw. */
    int ncon;
    uint8_t con[192];
    uint8_t tw_written;        /* bit n: the program writes oTn.w (else it stays 1: see s_tdirect) */
    /* build 127: an oTn.w that is 1 for some constant values (vsh_alpha_analyze): form 1 = c[tw_c].comp
     * (1 when that is 1.0), form 2 = 1 + c[tw_c].comp (1 when that is 0) -- the game's bloom passes write
     * oTn = (uv, 0, 1) + c[n] with c[n].w = 0; checked per draw (gpu_draw_program) */
    uint8_t tw_f[4], tw_c[4], tw_comp[4];
    uint8_t d1_zero;           /* build 127: oD1 is (0,0,0,1) whatever the inputs (vsh_alpha_analyze) */
    int vs_job;                /* build 130: vs still compiling on the compiler thread (nv2a_shc.inc) */
    /* Where oD0.w and oD1.w (diffuse and specular alpha) come from, worked
     * out once per program (vsh_alpha_analyze): for skipping an alpha test
     * that cannot fail. kind: 0 never written (1.0), 1 a constant c[a].comp b,
     * 2 input V[a] component b, 3 anything else. neg: negated on the way. */
    uint8_t dw_kind[2], dw_a[2], dw_b[2], dw_neg[2];
    /* The same for the blue of oD0 and oB0 (front and back diffuse): what a
     * shadow-volume pass adds to the stencil byte (gpu_sv_ops). */
    uint8_t sb_kind[2], sb_a[2], sb_b[2], sb_neg[2];
    /* The instructions oD0.w/oD1.w depend on (program slots, in order), for
     * evaluating them over value ranges per draw (vsh_alpha_slice_eval). */
    uint8_t slice[NV2A_VSH_SLOTS];
    uint8_t slice_need[NV2A_VSH_SLOTS];  /* result components wanted: MAC low nibble, ILU high */
    uint8_t noscan_fail, noscan_skip;  /* gpu_atest_never_fails: how the no-scan try has gone */
    uint8_t nslice, slice_ok, dw_set[2];
    /* What the slice reads, for memoising its evaluation: constant slots
     * and input (register << 2 | component) pairs. sl_state: 0 not listed
     * yet, 1 listed, 2 not memoisable (relative addressing, too many). */
    uint8_t sl_state, nsl_c, nsl_in;
    uint8_t sl_c[48], sl_in[48];
    /* The slice decoded once (build 26): its evaluation used to take every
     * field out of the instruction words again for every draw, and work
     * out all four components of every result where one was wanted. */
    uint8_t sl_ncomp;                    /* instructions in sl_ins, 0: use the words */
    struct GpuSlIns {
        uint8_t mac, ilu, mac_mask, ilu_mask, tdst, it, oslot, omask, out_il;
        uint8_t need_m, need_il;          /* components wanted from MAC and ILU */
        uint8_t sm[3];                    /* source components read */
        uint8_t mux[3], reg[3], neg[3], vin[3], rel[3];
        uint8_t swz[3][4];
        uint8_t ci[3];
    } sl_ins[48];
} GpuVsh;

/* The blue of oD0 (i 0) or oB0 (i 1) when it is a constant (gpu_sv_ops). */
static int gpu_sv_blue(const struct GpuVsh *v, int i, float *out)
{
    float x;
    if (!v) return 0;
    switch (v->sb_kind[i]) {
    case 0: x = 1.0f; break;
    case 1: x = v->sb_a[i] == 0xFF ? 0.0f : nv2a_vsh_constant(v->sb_a[i])[v->sb_b[i] & 3]; break;
    default: return 0;
    }
    *out = v->sb_neg[i] ? -x : x;
    return 1;
}
static int s_vsh_cmap[192];    /* constant -> slot while a program is translated */
static int s_vsh_cfull;        /* ... or 1: the program keeps all 192 */
/* Relative constants (c[a0.x + K]): the offsets K the program uses, and whether a0 is clamped once
 * where it is set, so that every c[areg + K] is in range, instead of clamping each access (build
 * 88: the skinned programs' palette reads spent ~230 of their 340-387 Vita instructions on
 * per-access float clamps; 106-151 with one clamp). The same values for every in-range index.
 * RECOMP_GPU_RELONCE=0: per access as before. */
static int s_vsh_kmin, s_vsh_kmax, s_vsh_relonce;
#define GPU_MAX_VSH 256
static GpuVsh s_vshs[GPU_MAX_VSH];
#define GPU_VSH_HT 1024
static int16_t s_vsh_ht[GPU_VSH_HT];     /* index + 1 into s_vshs */
static int s_nvshs;
static uint32_t s_vsh_cur_gen = 0xFFFFFFFFu, s_vsh_cur_hash;

static int gpu_vsh_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_VSH");
        on = e ? atoi(e) > 0 : 1;
    }
    return on;
}

static uint32_t vfield(const uint32_t *ins, int dw, int lo, int width)
{
    return (ins[dw] >> lo) & ((1u << width) - 1u);
}

static void vsh_src(Sb *b, const uint32_t *ins, int which)
{
    static const char sw[] = "xyzw";
    uint32_t neg, swz, mux, reg;
    if (which == 0) {
        neg = vfield(ins, 1, 8, 1); swz = vfield(ins, 1, 0, 8);
        mux = vfield(ins, 2, 26, 2); reg = vfield(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = vfield(ins, 2, 25, 1); swz = vfield(ins, 2, 17, 8);
        mux = vfield(ins, 2, 11, 2); reg = vfield(ins, 2, 13, 4);
    } else {
        neg = vfield(ins, 2, 10, 1); swz = vfield(ins, 2, 2, 8);
        mux = vfield(ins, 3, 28, 2);
        reg = (vfield(ins, 2, 0, 2) << 2) | vfield(ins, 3, 30, 2);
    }
    sb_add(b, neg ? "(-" : "(");
    if (mux == 1)
        sb_add(b, reg == 12 ? "oPos" : "R%u", reg < 12 ? reg : 0);
    else if (mux == 2)
        sb_add(b, "V%u", vfield(ins, 1, 9, 4));
    else {
        uint32_t ci = vfield(ins, 1, 13, 8);
        if (vfield(ins, 3, 1, 1)) {
            if (s_vsh_relonce)          /* areg is clamped where it is set (case 13) */
                sb_add(b, "c[areg + %u]", ci);
            else
                sb_add(b, "c[int(clamp(float(areg + %u), 0.0, 191.0))]", ci);
        }
        else if (s_vsh_cfull)
            sb_add(b, "c[%u]", ci < 192 ? ci : 0);
        else
            sb_add(b, "c[%d]", s_vsh_cmap[ci < 192 ? ci : 0]);
    }
    sb_add(b, ".%c%c%c%c)", sw[(swz >> 6) & 3], sw[(swz >> 4) & 3], sw[(swz >> 2) & 3], sw[swz & 3]);
}

static const char *k_vreg[13] = { "R0","R1","R2","R3","R4","R5","R6","R7","R8","R9","R10","R11","oPos" };

static const char *vsh_mask(uint32_t m)
{
    static char s[6];
    int n = 0;
    if (m & 8) s[n++] = 'x';
    if (m & 4) s[n++] = 'y';
    if (m & 2) s[n++] = 'z';
    if (m & 1) s[n++] = 'w';
    s[n] = 0;
    return s;
}

/* Which of an instruction's three sources its operations actually read
 * (bit 0 = A, 1 = B, 2 = C). The others are not emitted at all, so a stale
 * register or constant field in an unused source costs nothing. */
static unsigned vsh_reads(const uint32_t *ins)
{
    uint32_t mac = vfield(ins, 1, 21, 4), ilu = vfield(ins, 1, 25, 3);
    unsigned r = 0;
    if (mac >= 1 && mac <= 13) r |= 1;
    if (mac == 2 || (mac >= 4 && mac <= 12)) r |= 2;
    if (mac == 3 || mac == 4 || ilu) r |= 4;
    return r;
}

static uint32_t vsh_src_mux(const uint32_t *ins, int which)
{
    return which == 0 ? vfield(ins, 2, 26, 2) : which == 1 ? vfield(ins, 2, 11, 2) : vfield(ins, 3, 28, 2);
}

static GLuint gpu_vsh_compile(uint32_t start, uint32_t attr_fmt, uint32_t fog_key, uint32_t attr_sz, int *used,
                              GpuVsh *vo)
{
    static const char *outs[13] = { "oPos", 0, 0, "oD0", "oD1", "oFog", "oPts", "oB0", "oB1",
                                    "oT0", "oT1", "oT2", "oT3" };
    Sb b = {0};
    gpu_tc_flags();
    vo->tw_written = 0;
    uint32_t s, used_in = 0;
    GLuint sh;
    int i;

    /* which inputs and constants are read */
    s_vsh_kmin = 1 << 20; s_vsh_kmax = -1;
    {
        int rel = 0, w;
        uint8_t usedc[192];
        memset(usedc, 0, sizeof usedc);
        for (s = start; s < NV2A_VSH_SLOTS; s++) {
            const uint32_t *ins = nv2a_vsh_slot(s);
            unsigned rd = vsh_reads(ins);
            for (w = 0; w < 3; w++) {
                uint32_t mux = vsh_src_mux(ins, w);
                if (!(rd & (1u << w)))
                    continue;
                if (mux == 2)
                    used_in |= 1u << vfield(ins, 1, 9, 4);
                else if (mux != 1) {
                    uint32_t ci = vfield(ins, 1, 13, 8);
                    if (vfield(ins, 3, 1, 1)) {
                        rel = 1;
                        if ((int)ci < s_vsh_kmin) s_vsh_kmin = (int)ci;
                        if ((int)ci > s_vsh_kmax) s_vsh_kmax = (int)ci;
                    }
                    else usedc[ci < 192 ? ci : 0] = 1;
                }
            }
            if (vfield(ins, 3, 0, 1)) break;
        }
        vo->ncon = 0;
        s_vsh_cfull = rel;
        {
            const char *e = getenv("RECOMP_GPU_RELONCE");
            s_vsh_relonce = rel && (!e || e[0] != '0') && s_vsh_kmax >= s_vsh_kmin && s_vsh_kmax - s_vsh_kmin <= 191;
        }
        if (rel)
            vo->ncon = -1;
        else
            for (i = 0; i < 192; i++)
                if (usedc[i]) {
                    s_vsh_cmap[i] = vo->ncon;
                    vo->con[vo->ncon++] = (uint8_t)i;
                }
    }
    *used = (int)used_in;
    for (i = 0; i < 16; i++)
        if (used_in & (1u << i))
            sb_add(&b, "attribute vec4 a%d;\n", i);
    sb_add(&b, "uniform vec4 c[%d];\n", vo->ncon < 0 ? 192 : vo->ncon > 0 ? vo->ncon : 1);
    if (s_dbg_period > 0) sb_add(&b, "uniform vec4 u_vdbg;\n");    /* build 121: the probe's register view */
    sb_add(&b, "uniform vec4 u_vp;\nuniform vec4 u_fogp;\nuniform vec4 u_tsv[4];\n"
               "varying vec4 v_d0; varying vec4 v_d1; varying float v_fog;\n"
               "varying vec4 v_t0; varying vec4 v_t1; varying vec4 v_t2; varying vec4 v_t3;\n"
               "void main() {\n"
               "  vec4 R0=vec4(0.0),R1=vec4(0.0),R2=vec4(0.0),R3=vec4(0.0),R4=vec4(0.0),R5=vec4(0.0);\n"
               "  vec4 R6=vec4(0.0),R7=vec4(0.0),R8=vec4(0.0),R9=vec4(0.0),R10=vec4(0.0),R11=vec4(0.0);\n"
               "  vec4 oPos=vec4(0.0), oD0=vec4(0.0,0.0,0.0,1.0), oD1=vec4(0.0,0.0,0.0,1.0), oFog=vec4(0.0);\n"
               "  vec4 oPts=vec4(0.0), oB0=vec4(0.0), oB1=vec4(0.0);\n"
               "  vec4 oT0=vec4(0.0,0.0,0.0,1.0), oT1=vec4(0.0,0.0,0.0,1.0), oT2=vec4(0.0,0.0,0.0,1.0), oT3=vec4(0.0,0.0,0.0,1.0);\n"
               "  int areg = 0;\n");
    for (i = 0; i < 16; i++)
        if (used_in & (1u << i))
        {
            /* Components the vertex buffer does not supply read as 0,0,0,1
             * in GL. The Vita's GPU leaves them undefined, and a position
             * fed as xyz with a stray w makes every 4x4 transform wrong --
             * the "exploded" world of build 6 -- so pad them here. */
            uint32_t sz = ((attr_sz >> (2 * i)) & 3u) + 1u;
            if ((attr_fmt >> i) & 1)
                sb_add(&b, "  vec4 V%d = a%d.bgra;\n", i, i);
            else if (sz == 1)
                sb_add(&b, "  vec4 V%d = vec4(a%d.x, 0.0, 0.0, 1.0);\n", i, i);
            else if (sz == 2)
                sb_add(&b, "  vec4 V%d = vec4(a%d.xy, 0.0, 1.0);\n", i, i);
            else if (sz == 3)
                sb_add(&b, "  vec4 V%d = vec4(a%d.xyz, 1.0);\n", i, i);
            else
                sb_add(&b, "  vec4 V%d = a%d;\n", i, i);
        }
    for (s = start; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = nv2a_vsh_slot(s);
        uint32_t mac = vfield(ins, 1, 21, 4), ilu = vfield(ins, 1, 25, 3);
        uint32_t mac_mask = vfield(ins, 3, 24, 4), ilu_mask = vfield(ins, 3, 16, 4);
        uint32_t tdst = vfield(ins, 3, 20, 4);
        uint32_t omask = vfield(ins, 3, 12, 4), oaddr = vfield(ins, 3, 3, 8);
        unsigned rd = vsh_reads(ins);
        sb_add(&b, "  { vec4 A="); if (rd & 1) vsh_src(&b, ins, 0); else sb_add(&b, "vec4(0.0)");
        sb_add(&b, "; vec4 B="); if (rd & 2) vsh_src(&b, ins, 1); else sb_add(&b, "vec4(0.0)");
        sb_add(&b, "; vec4 C="); if (rd & 4) vsh_src(&b, ins, 2); else sb_add(&b, "vec4(0.0)");
        sb_add(&b, ";\n    vec4 m = A; vec4 il = C; float x = C.x;\n");
        switch (mac) {
        case 2: sb_add(&b, "    m = A*B;\n"); break;
        case 3: sb_add(&b, "    m = A+C;\n"); break;
        case 4: sb_add(&b, "    m = A*B+C;\n"); break;
        case 5: sb_add(&b, "    m = vec4(dot(A.xyz,B.xyz));\n"); break;
        case 6: sb_add(&b, "    m = vec4(dot(A.xyz,B.xyz)+B.w);\n"); break;
        case 7: sb_add(&b, "    m = vec4(dot(A,B));\n"); break;
        case 8: sb_add(&b, "    m = vec4(1.0, A.y*B.y, A.z, B.w);\n"); break;
        case 9: sb_add(&b, "    m = min(A,B);\n"); break;
        case 10: sb_add(&b, "    m = max(A,B);\n"); break;
        case 11: sb_add(&b, "    m = vec4(1.0)-step(B,A);\n"); break;
        case 12: sb_add(&b, "    m = step(B,A);\n"); break;
        case 13:
        {   /* build 136: RECOMP_GPU_ARL_EPS=<x> -- the margin added before the floor (default 0.001) */
            static char eps[24];
            if (!eps[0]) {
                const char *e = getenv("RECOMP_GPU_ARL_EPS");
                snprintf(eps, sizeof eps, "%s", e && atof(e) > 0.0 && atof(e) < 1.0 ? e : "0.001");
            }
            if (s_vsh_relonce)
                sb_add(&b, "    areg = int(clamp(floor(A.x+%s), %d.0, %d.0));\n", eps, -s_vsh_kmin, 191 - s_vsh_kmax);
            else
                sb_add(&b, "    areg = int(floor(A.x+%s));\n", eps);
        }
            break;
        default: break;
        }
        switch (ilu) {
        case 2: sb_add(&b, "    il = vec4(1.0/x);\n"); break;
        case 3: sb_add(&b, "    { float f = 1.0/x; il = vec4(sign(f)*clamp(abs(f), 5.42101e-20, 1.884467e19)); }\n"); break;
        case 4: sb_add(&b, "    il = vec4(inversesqrt(abs(x)));\n"); break;
        case 5: sb_add(&b, "    il = vec4(exp2(floor(x)), x-floor(x), exp2(x), 1.0);\n"); break;
        case 6: sb_add(&b, "    { float ax = abs(x); float e = floor(log2(ax)); il = vec4(e, ax/exp2(e), log2(ax), 1.0); }\n"); break;
        case 7: sb_add(&b, "    il = vec4(1.0, max(C.x,0.0), C.x > 0.0 ? pow(max(C.y,0.0), clamp(C.w,-127.9961,127.9961)) : 0.0, 1.0);\n"); break;
        default: break;
        }
        if (mac && mac != 13 && mac_mask && tdst <= 12)
            sb_add(&b, "    %s.%s = m.%s;\n", k_vreg[tdst], vsh_mask(mac_mask), vsh_mask(mac_mask));
        if (ilu && ilu_mask) {
            uint32_t it = mac ? 1u : tdst;
            if (it <= 12)
                sb_add(&b, "    %s.%s = il.%s;\n", k_vreg[it], vsh_mask(ilu_mask), vsh_mask(ilu_mask));
        }
        if (omask && vfield(ins, 3, 11, 1) && oaddr < 13 && outs[oaddr]) {
            const char *src = vfield(ins, 3, 2, 1) ? "il" : "m";
            if (oaddr >= 9 && (omask & 1)) vo->tw_written |= (uint8_t)(1u << (oaddr - 9));
            sb_add(&b, "    %s.%s = %s.%s;\n", outs[oaddr], vsh_mask(omask), src, vsh_mask(omask));
        }
        sb_add(&b, "  }\n");
        if (vfield(ins, 3, 0, 1)) break;
    }
    /* fog factor as fog_factor() computes it: u_fogp = (enable, px, py, -) */
    sb_add(&b, "  float d = oFog.x, f;\n");
    switch (fog_key) {
    case 0x800: case 0x802: sb_add(&b, "  f = u_fogp.y + exp2(d*u_fogp.z*16.0) - 1.5;\n"); break;
    case 0x801: case 0x803: sb_add(&b, "  f = u_fogp.y + exp2(-d*d*u_fogp.z*u_fogp.z*32.0) - 1.5;\n"); break;
    default:                sb_add(&b, "  f = u_fogp.y + d*u_fogp.z - 1.0;\n"); break;
    }
    if (fog_key == 0x802 || fog_key == 0x803 || fog_key == 0x804)
        sb_add(&b, "  f = abs(f);\n");
    char vdbg[640] = "";
    if (s_dbg_period > 0)              /* build 121: u_vdbg.x = 1 + register (R0..R11; 13 = input 1) as v_d0 */
        snprintf(vdbg, sizeof vdbg,
                 "  if (u_vdbg.x > 0.5) { float k_ = u_vdbg.x - 1.0;\n"
                 "    vec4 r_ = k_ < 0.5 ? R0 : k_ < 1.5 ? R1 : k_ < 2.5 ? R2 : k_ < 3.5 ? R3 : k_ < 4.5 ? R4 : k_ < 5.5 ? R5 :\n"
                 "              k_ < 6.5 ? R6 : k_ < 7.5 ? R7 : k_ < 8.5 ? R8 : k_ < 9.5 ? R9 : k_ < 10.5 ? R10 : k_ < 11.5 ? R11 : %s;\n"
                 "    oD0 = vec4(clamp(r_.xyz*0.5+0.5, 0.0, 1.0), clamp(length(r_.xyz)*0.25, 0.004, 1.0)); }\n",
                 (used_in & 2u) ? "V1" : "vec4(0.0)");
    sb_add(&b, "  v_fog = u_fogp.x > 0.5 ? clamp(f, 0.0, 1.0) : 1.0;\n"
               "  float w = oPos.w;\n"
               "  gl_Position = vec4((oPos.x * u_vp.x - 1.0) * w, (oPos.y * u_vp.y - 1.0) * w,\n"
               "                     (oPos.z * u_vp.z * 2.0 - 1.0) * w, w);\n"
               "%s"
               "  v_d0 = oD0; v_d1 = oD1;\n"
               "  v_t0 = vec4(oT0.xy*u_tsv[0].xy, oT0.zw); v_t1 = vec4(oT1.xy*u_tsv[1].xy, oT1.zw);\n"
               "  v_t2 = vec4(oT2.xy*u_tsv[2].xy, oT2.zw); v_t3 = vec4(oT3.xy*u_tsv[3].xy, oT3.zw);\n}\n",
               vdbg);
    sh = gpu_compile_or_queue(GL_VERTEX_SHADER, b.p, vo ? &vo->vs_job : NULL);
    free(b.p);
    return sh;
}

/* Symbolic run of the vertex program for the w components of oD0/oD1: each
 * register component is "zero", "one", "constant c[i].j", "input V[n].j" or
 * "unknown"; moves carry them, a multiply by one or zero and an add of zero
 * are seen through, everything else is unknown. Most programs set the
 * diffuse alpha from a material constant or from the vertex colour, which
 * this follows; a lit or computed alpha comes out unknown. */
enum { VS_ZERO, VS_ONE, VS_CREF, VS_ATTR, VS_UNK };
typedef struct { uint8_t k, a, b, neg; } VSym;
static VSym vsym_mul(VSym x, VSym y)
{
    VSym u = { VS_UNK, 0, 0, 0 };
    if (x.k == VS_ZERO || y.k == VS_ZERO) { VSym z = { VS_ZERO, 0, 0, 0 }; return z; }
    if (x.k == VS_ONE && !x.neg) return y;
    if (y.k == VS_ONE && !y.neg) return x;
    return u;
}
static VSym vsym_add(VSym x, VSym y)
{
    VSym u = { VS_UNK, 0, 0, 0 };
    if (x.k == VS_ZERO) return y;
    if (y.k == VS_ZERO) return x;
    return u;
}
static void vsh_alpha_analyze(uint32_t start, uint32_t attr_fmt, uint32_t attr_sz, GpuVsh *vo)
{
    VSym R[13][4], od[3][4], otw[4];
    uint32_t s;
    int i, j;
    memset(R, 0, sizeof R);                              /* VS_ZERO */
    for (i = 0; i < 4; i++) { otw[i].k = VS_ONE; otw[i].a = otw[i].b = otw[i].neg = 0; }   /* oTn.w starts at 1 */
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 4; j++) { od[i][j].k = VS_ZERO; od[i][j].a = od[i][j].b = od[i][j].neg = 0; }
        if (i < 2) od[i][3].k = VS_ONE;                  /* oD0/oD1 start at (0,0,0,1), oB0 at 0 */
    }
    for (j = 0; j < 4; j++) R[12][j].k = VS_UNK;         /* oPos */
    for (s = start; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = nv2a_vsh_slot(s);
        uint32_t mac = vfield(ins, 1, 21, 4), ilu = vfield(ins, 1, 25, 3);
        uint32_t mac_mask = vfield(ins, 3, 24, 4), ilu_mask = vfield(ins, 3, 16, 4);
        uint32_t tdst = vfield(ins, 3, 20, 4);
        uint32_t omask = vfield(ins, 3, 12, 4), oaddr = vfield(ins, 3, 3, 8);
        VSym src[3][4], m[4], il[4];
        int w;
        for (w = 0; w < 3; w++) {
            uint32_t neg, swz, mux, reg;
            if (w == 0) { neg = vfield(ins, 1, 8, 1); swz = vfield(ins, 1, 0, 8); mux = vfield(ins, 2, 26, 2); reg = vfield(ins, 2, 28, 4); }
            else if (w == 1) { neg = vfield(ins, 2, 25, 1); swz = vfield(ins, 2, 17, 8); mux = vfield(ins, 2, 11, 2); reg = vfield(ins, 2, 13, 4); }
            else { neg = vfield(ins, 2, 10, 1); swz = vfield(ins, 2, 2, 8); mux = vfield(ins, 3, 28, 2);
                   reg = (vfield(ins, 2, 0, 2) << 2) | vfield(ins, 3, 30, 2); }
            for (j = 0; j < 4; j++) {
                uint32_t c = (swz >> (6 - 2 * j)) & 3;
                VSym x = { VS_UNK, 0, 0, 0 };
                if (mux == 1)
                    x = R[reg < 12 ? reg : 12][c];
                else if (mux == 2) {
                    uint32_t n = vfield(ins, 1, 9, 4), sz = ((attr_sz >> (2 * n)) & 3u) + 1u;
                    if ((attr_fmt >> n) & 1) {            /* D3DCOLOR: V = a.bgra */
                        static const uint8_t bgra[4] = { 2, 1, 0, 3 };
                        x.k = VS_ATTR; x.a = (uint8_t)n; x.b = bgra[c];
                    } else if (c >= sz)
                        x.k = c == 3 ? VS_ONE : VS_ZERO;
                    else { x.k = VS_ATTR; x.a = (uint8_t)n; x.b = (uint8_t)c; }
                } else if (!vfield(ins, 3, 1, 1)) {
                    x.k = VS_CREF; x.a = (uint8_t)vfield(ins, 1, 13, 8); x.b = (uint8_t)c;
                }
                if (neg && x.k != VS_ZERO) {
                    if (x.k == VS_ONE) x.k = VS_UNK; else x.neg ^= 1;
                }
                src[w][j] = x;
            }
        }
        for (j = 0; j < 4; j++) {
            VSym u = { VS_UNK, 0, 0, 0 };
            switch (mac) {
            case 1: m[j] = src[0][j]; break;
            case 2: m[j] = vsym_mul(src[0][j], src[1][j]); break;
            case 3: m[j] = vsym_add(src[0][j], src[2][j]); break;
            case 4: m[j] = vsym_add(vsym_mul(src[0][j], src[1][j]), src[2][j]); break;
            default: m[j] = u; break;
            }
            il[j] = ilu == 1 ? src[2][j] : u;          /* ILU MOV passes C through */
        }
        if (mac && mac != 13 && mac_mask && tdst <= 12)
            for (j = 0; j < 4; j++) if (mac_mask & (8u >> j)) R[tdst][j] = m[j];
        if (ilu && ilu_mask) {
            uint32_t it = mac ? 1u : tdst;
            if (it <= 12)
                for (j = 0; j < 4; j++) if (ilu_mask & (8u >> j)) R[it][j] = il[j];
        }
        if (omask && vfield(ins, 3, 11, 1) && (oaddr == 3 || oaddr == 4 || oaddr == 7)) {
            const VSym *sv = vfield(ins, 3, 2, 1) ? il : m;
            int o = oaddr == 7 ? 2 : (int)oaddr - 3;
            for (j = 0; j < 4; j++) if (omask & (8u >> j)) od[o][j] = sv[j];
        }
        if (omask && vfield(ins, 3, 11, 1) && oaddr >= 9 && oaddr <= 12 && (omask & 1)) {
            const int from_il = vfield(ins, 3, 2, 1) != 0, t = (int)oaddr - 9;
            VSym x = { VS_UNK, 0, 0, 0 }, y = { VS_UNK, 0, 0, 0 };
            otw[t] = (from_il ? il : m)[3];
            vo->tw_f[t] = 0;
            if (from_il ? ilu == 1 : mac == 1) {               /* MOV */
                x = from_il ? src[2][3] : src[0][3];
                if (x.k == VS_CREF && !x.neg) { vo->tw_f[t] = 1; vo->tw_c[t] = x.a; vo->tw_comp[t] = x.b; }
            } else if (!from_il && (mac == 3 || mac == 4)) {    /* ADD, MAD: one + a constant */
                x = mac == 3 ? src[0][3] : vsym_mul(src[0][3], src[1][3]);
                y = src[2][3];
                if (y.k == VS_ONE && !y.neg) { VSym z = x; x = y; y = z; }
                if (x.k == VS_ONE && !x.neg && y.k == VS_CREF && !y.neg) {
                    vo->tw_f[t] = 2; vo->tw_c[t] = y.a; vo->tw_comp[t] = y.b;
                }
            }
        }

        if (vfield(ins, 3, 0, 1)) break;
    }
    for (i = 0; i < 2; i++) {
        VSym x = od[i][3];
        vo->dw_neg[i] = x.neg; vo->dw_a[i] = x.a; vo->dw_b[i] = x.b;
        vo->dw_kind[i] = x.k == VS_ONE && !x.neg ? 0 : x.k == VS_CREF ? 1 : x.k == VS_ATTR ? 2 : 3;
        if (x.k == VS_ZERO) { vo->dw_kind[i] = 1; vo->dw_a[i] = 0xFF; }   /* constant 0 */
    }
    vo->d1_zero = od[1][0].k == VS_ZERO && od[1][1].k == VS_ZERO && od[1][2].k == VS_ZERO
               && od[1][3].k == VS_ONE && !od[1][3].neg;          /* build 127: oD1 left at (0,0,0,1) */
    /* oTn.w that is 1 whatever the program writes there (a mov of an input padded to w = 1, ...):
     * the stage can be sampled directly (s_tdirect). Refines gpu_vsh_compile's "written at all". */
    for (i = 0; i < 4; i++)
        if (otw[i].k == VS_ONE && !otw[i].neg) vo->tw_written &= (uint8_t)~(1u << i);
    for (i = 0; i < 2; i++) {
        VSym x = od[i ? 2 : 0][2];
        vo->sb_neg[i] = x.neg; vo->sb_a[i] = x.a; vo->sb_b[i] = x.b;
        vo->sb_kind[i] = x.k == VS_ONE && !x.neg ? 0 : x.k == VS_CREF ? 1 : x.k == VS_ATTR ? 2 : 3;
        if (x.k == VS_ZERO) { vo->sb_kind[i] = 1; vo->sb_a[i] = 0xFF; }
    }
}

/* Per result component j of an instruction, which components of its sources
 * A, B, C it reads (bitmask over x=8,y=4,z=2,w=1 of the *swizzled* source). */
static void vsh_comp_reads(uint32_t mac, uint32_t ilu, int from_ilu, int j, unsigned rd[3])
{
    unsigned b = 8u >> j;
    rd[0] = rd[1] = rd[2] = 0;
    if (from_ilu) {
        if (ilu == 1) rd[2] = b;                     /* MOV */
        else if (ilu == 7) rd[2] = 8 | 4 | 1;        /* LIT: x, y, w */
        else rd[2] = 8;                              /* scalar ops read C.x */
        return;
    }
    switch (mac) {
    case 1: rd[0] = b; break;
    case 2: rd[0] = rd[1] = b; break;
    case 3: rd[0] = rd[2] = b; break;
    case 4: rd[0] = rd[1] = rd[2] = b; break;
    case 5: rd[0] = rd[1] = 14; break;               /* DP3 */
    case 6: rd[0] = 14; rd[1] = 15; break;           /* DPH */
    case 7: rd[0] = rd[1] = 15; break;               /* DP4 */
    case 8: rd[0] = 6; rd[1] = 5; break;             /* DST: A.yz, B.yw */
    case 9: case 10: case 11: case 12: rd[0] = rd[1] = b; break;
    default: break;
    }
}
static uint32_t vsh_src_swz(const uint32_t *ins, int w)
{
    return w == 0 ? vfield(ins, 1, 0, 8) : w == 1 ? vfield(ins, 2, 17, 8) : vfield(ins, 2, 2, 8);
}
static uint32_t vsh_src_reg(const uint32_t *ins, int w)
{
    return w == 0 ? vfield(ins, 2, 28, 4) : w == 1 ? vfield(ins, 2, 13, 4)
                  : ((vfield(ins, 2, 0, 2) << 2) | vfield(ins, 3, 30, 2));
}
/* Decode the slice for vsh_alpha_slice_eval_full (fields as it reads them). */
static void vsh_slice_compile(GpuVsh *v)
{
    uint32_t k;
    int w, j;
    v->sl_ncomp = 0;
    if (v->nslice > sizeof v->sl_ins / sizeof v->sl_ins[0])
        return;
    for (k = 0; k < v->nslice; k++) {
        const uint32_t *ins = nv2a_vsh_slot(v->slice[k]);
        struct GpuSlIns *q = &v->sl_ins[k];
        uint8_t nd = v->slice_need[k];
        unsigned rd[3];
        uint32_t omask = vfield(ins, 3, 12, 4), oaddr = vfield(ins, 3, 3, 8);
        memset(q, 0, sizeof *q);
        q->mac = (uint8_t)vfield(ins, 1, 21, 4);
        q->ilu = (uint8_t)vfield(ins, 1, 25, 3);
        q->mac_mask = (uint8_t)vfield(ins, 3, 24, 4);
        q->ilu_mask = (uint8_t)vfield(ins, 3, 16, 4);
        q->tdst = (uint8_t)vfield(ins, 3, 20, 4);
        q->it = q->mac ? 1u : q->tdst;
        q->out_il = (uint8_t)vfield(ins, 3, 2, 1);
        if (omask && vfield(ins, 3, 11, 1) && (oaddr == 3 || oaddr == 4)) {
            q->omask = (uint8_t)omask;
            q->oslot = (uint8_t)(oaddr - 3);
        }
        q->need_m = nd & 0xF;
        q->need_il = nd >> 4;
        for (j = 0; j < 4; j++) {
            if (nd & (8u >> j)) { vsh_comp_reads(q->mac, q->ilu, 0, j, rd); q->sm[0] |= rd[0]; q->sm[1] |= rd[1]; q->sm[2] |= rd[2]; }
            if ((nd >> 4) & (8u >> j)) { vsh_comp_reads(q->mac, q->ilu, 1, j, rd); q->sm[0] |= rd[0]; q->sm[1] |= rd[1]; q->sm[2] |= rd[2]; }
        }
        for (w = 0; w < 3; w++) {
            uint32_t swz = vsh_src_swz(ins, w), reg = vsh_src_reg(ins, w), ci = vfield(ins, 1, 13, 8);
            q->neg[w] = (uint8_t)(w == 0 ? vfield(ins, 1, 8, 1) : w == 1 ? vfield(ins, 2, 25, 1) : vfield(ins, 2, 10, 1));
            q->mux[w] = (uint8_t)vsh_src_mux(ins, w);
            q->reg[w] = (uint8_t)(reg < 12 ? reg : 12);
            q->vin[w] = (uint8_t)vfield(ins, 1, 9, 4);
            q->rel[w] = (uint8_t)vfield(ins, 3, 1, 1);
            q->ci[w] = (uint8_t)(ci < 192 ? ci : 255);
            for (j = 0; j < 4; j++)
                q->swz[w][j] = (uint8_t)((swz >> (6 - 2 * j)) & 3);
        }
    }
    v->sl_ncomp = v->nslice;
}

/* Backward slice from oD0.w and oD1.w. */
static void vsh_alpha_slice(uint32_t start, GpuVsh *vo)
{
    uint8_t need[13] = { 0 }, outneed[2] = { 1, 1 }, order[NV2A_VSH_SLOTS], oneed[NV2A_VSH_SLOTS];
    uint32_t s, end = start, n = 0;
    int k;
    for (s = start; s < NV2A_VSH_SLOTS; s++) { end = s; if (vfield(nv2a_vsh_slot(s), 3, 0, 1)) break; }
    vo->dw_set[0] = vo->dw_set[1] = 0;
    for (k = (int)end; k >= (int)start; k--) {
        const uint32_t *ins = nv2a_vsh_slot((uint32_t)k);
        uint32_t mac = vfield(ins, 1, 21, 4), ilu = vfield(ins, 1, 25, 3);
        uint32_t mac_mask = vfield(ins, 3, 24, 4), ilu_mask = vfield(ins, 3, 16, 4);
        uint32_t tdst = vfield(ins, 3, 20, 4), it = mac ? 1u : tdst;
        uint32_t omask = vfield(ins, 3, 12, 4), oaddr = vfield(ins, 3, 3, 8);
        int out_il = vfield(ins, 3, 2, 1), used = 0, j, w;
        unsigned need_m = 0, need_il = 0;               /* result components wanted */
        if (omask && vfield(ins, 3, 11, 1) && (oaddr == 3 || oaddr == 4) && (omask & 1) && outneed[oaddr - 3]) {
            outneed[oaddr - 3] = 0;
            vo->dw_set[oaddr - 3] = 1;
            if (out_il) need_il |= 1; else need_m |= 1;
        }
        if (mac && mac != 13 && mac_mask && tdst <= 12 && (need[tdst] & mac_mask)) {
            need_m |= need[tdst] & mac_mask;
            need[tdst] &= (uint8_t)~mac_mask;
        }
        if (ilu && ilu_mask && it <= 12 && (need[it] & ilu_mask)) {
            need_il |= need[it] & ilu_mask;
            need[it] &= (uint8_t)~ilu_mask;
        }
        if (!need_m && !need_il)
            continue;
        if (mac == 13 || (mac >= 8 && mac != 9 && mac != 10 && mac != 11 && mac != 12) || (need_il && ilu >= 2 && ilu != 7))
            used = 1;                                 /* still evaluated (as unknown where it must be) */
        for (j = 0; j < 4; j++) {
            unsigned rd[3];
            int pass;
            for (pass = 0; pass < 2; pass++) {
                if (!(((pass ? need_il : need_m) >> (3 - j)) & 1)) continue;
                vsh_comp_reads(mac, ilu, pass, j, rd);
                for (w = 0; w < 3; w++) {
                    uint32_t c, swz = vsh_src_swz(ins, w);
                    if (!rd[w] || vsh_src_mux(ins, w) != 1) continue;
                    for (c = 0; c < 4; c++)
                        if (rd[w] & (8u >> c)) {
                            uint32_t reg = vsh_src_reg(ins, w), comp = (swz >> (6 - 2 * c)) & 3;
                            if (reg < 13) need[reg] |= (uint8_t)(8u >> comp);
                        }
                }
            }
        }
        (void)used;
        oneed[n] = (uint8_t)(need_m | need_il << 4);
        order[n++] = (uint8_t)k;
    }
    vo->nslice = (uint8_t)n;
    for (k = 0; k < (int)n; k++) {                    /* program order */
        vo->slice[k] = order[n - 1 - (uint32_t)k];
        vo->slice_need[k] = oneed[n - 1 - (uint32_t)k];
    }
    vo->slice_ok = 1;
    vsh_slice_compile(vo);
}

/* Evaluate the slice over value ranges: constants exact, vertex inputs the
 * range this draw's vertices span, registers starting at zero. Returns the
 * range of oD0.w (which 0) or oD1.w (1). */
typedef struct { float lo, hi; } VIv;
#define VIV_BIG 1e30f
static VIv viv(float lo, float hi) { VIv r; r.lo = lo; r.hi = hi; return r; }
static VIv viv_sane(VIv a)
{
    if (!(a.lo >= -VIV_BIG)) a.lo = -VIV_BIG;
    if (!(a.hi <= VIV_BIG)) a.hi = VIV_BIG;
    if (a.lo > a.hi) { a.lo = -VIV_BIG; a.hi = VIV_BIG; }
    return a;
}
static VIv viv_add(VIv a, VIv b) { return viv_sane(viv(a.lo + b.lo, a.hi + b.hi)); }
static VIv viv_mul(VIv a, VIv b)
{
    float p[4] = { a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi }, lo = p[0], hi = p[0];
    int i;
    if (a.lo == 0 && a.hi == 0) return viv(0, 0);
    if (b.lo == 0 && b.hi == 0) return viv(0, 0);
    for (i = 1; i < 4; i++) { if (!(p[i] >= lo)) lo = p[i]; if (!(p[i] <= hi)) hi = p[i]; }
    return viv_sane(viv(lo, hi));
}
static VIv s_vin[16][4];          /* this draw's input ranges, filled on demand */
#define RANGE_SLOTS 4096
typedef struct { uint32_t key[5], chk; VIv r; uint8_t used; } RangeEnt;
static RangeEnt s_range[RANGE_SLOTS];
static RangeEnt *s_range_pending;
static uint32_t s_range_key[5], s_range_chk;
static uint32_t s_vin_have[16];
static int s_vin_noscan;          /* inputs read as unknown, without scanning (first try) */
static int s_at_reference;        /* debug (RECOMP_ATEST_VERIFY): the plain analysis, for comparison */
static VIv vsh_input_range_x(uint32_t n, uint32_t comp, const GpuVsh *v);
static VIv vsh_input_range(uint32_t n, uint32_t comp, const GpuVsh *v)
{
    uint32_t _ph = g_gpu_phase;
    VIv _r;
    g_gpu_phase = GPU_PH_AT_SCAN;
    _r = vsh_input_range_x(n, comp, v);
    g_gpu_phase = _ph;
    return _r;
}
static VIv vsh_input_range_x(uint32_t n, uint32_t comp, const GpuVsh *v)
{
    const VertexAttr *a = &s_gpu.attr[n & 15];
    uint32_t sz = ((v->attr_sz >> (2 * n)) & 3u) + 1u, c = comp, i, cnt;
    const uint8_t *base;
    if (s_vin_noscan) return viv(-VIV_BIG, VIV_BIG);
    if (s_vin_have[n] & (1u << comp)) return s_vin[n][comp];
    s_vin_have[n] |= 1u << comp;
    s_vin[n][comp] = viv(-VIV_BIG, VIV_BIG);
    if (!a->size) {                                    /* the current-value register */
        float f = s_gpu.imm_attr[n & 15][comp];
        s_vin[n][comp] = viv(f, f);
        return s_vin[n][comp];
    }
    if ((v->attr_fmt >> n) & 1) {                      /* D3DCOLOR, V = a.bgra */
        static const uint8_t bgra[4] = { 2, 1, 0, 3 };
        c = bgra[comp];
    } else if (comp >= sz) {
        s_vin[n][comp] = comp == 3 ? viv(1, 1) : viv(0, 0);
        return s_vin[n][comp];
    }
    if (s_at_range_due) {
        uint32_t lo, hi;
        idx_range(s_at_idx, s_at_nidx, &lo, &hi);
        s_at_mini = lo; s_at_maxi = hi;
        s_at_range_due = 0;
    }
    if (!a->stride || (!s_gpu.inline_active && !a->offset) || s_at_maxi < s_at_mini || s_at_maxi - s_at_mini > 8192)
        return s_vin[n][comp];
    base = s_gpu.inline_active ? (const uint8_t *)s_gpu.inline_buf + a->offset : XBOX_HOSTPTR(a->offset);
    base += (size_t)s_at_mini * a->stride;
    cnt = s_at_maxi - s_at_mini + 1;
    /* The same static mesh is scanned every frame: remember each scan,
     * keyed by where and how it read, and checked against a few sampled
     * values so a rewritten buffer is scanned again. On the Vita a scan is
     * one cache miss per vertex -- thousands per alpha-tested draw. */
    {
        uint32_t key[5], chk = 2166136261u, slot, w, step = cnt > 8 ? cnt / 8 : 1, bytes;
        RangeEnt *e;
        bytes = (a->type == 2) ? 4u : (a->type == 1 ? 2u : 1u);
        key[0] = s_gpu.inline_active ? 0xFFFFFFFFu : a->offset;
        key[1] = a->stride | (uint32_t)a->type << 16 | c << 24;
        key[2] = s_at_mini; key[3] = cnt; key[4] = 0;
        for (i = 0; i < cnt; i += step) {
            uint32_t x = 0;
            memcpy(&x, base + (size_t)i * a->stride + c * bytes, bytes);
            chk = (chk ^ x) * 16777619u;
        }
        { uint32_t x = 0; memcpy(&x, base + (size_t)(cnt - 1) * a->stride + c * bytes, bytes); chk = (chk ^ x) * 16777619u; }
        {   /* aligned offsets and similar meshes differ only in a few
             * bits: mix everything, take the top bits */
            uint32_t hh = 2166136261u;
            for (w = 0; w < 4; w++) { hh ^= key[w]; hh *= 16777619u; hh ^= hh >> 13; }
            hh *= 2654435761u;
            slot = hh >> (32 - 12);
        }
        for (w = 0; w < 4; w++) {
            e = &s_range[(slot + w) & (RANGE_SLOTS - 1)];
            if (e->used && gpu_weq(e->key, key, sizeof key)) {
                if (e->chk == chk && !s_gpu.inline_active) {
                    s_range_hits++;
                    s_vin[n][comp] = e->r;
                    return e->r;
                }
                s_range_changed++;
                break;
            }
            if (!e->used) break;
        }
        if (w == 4) e = &s_range[slot];
        s_range_pending = e;
        memcpy(s_range_key, key, sizeof key);
        s_range_chk = chk;
        s_range_verts += cnt;
#if !defined(__vita__)
        {   static int dbg = -1; static uint32_t lastf, nf;
            if (dbg < 0) dbg = getenv("RECOMP_RANGE_DBG") ? atoi(getenv("RECOMP_RANGE_DBG")) : 0;
            if (dbg && s_gpu_frame >= (uint32_t)dbg && s_gpu_frame < (uint32_t)dbg + 2) {
                if (lastf != s_gpu_frame) { lastf = s_gpu_frame; nf = 0; }
                if (nf++ < 12)
                    fprintf(stderr, "[RANGE] f%u miss key %08X %08X %u %u inline %d chk %08X slot %u used %d\n",
                            s_gpu_frame, key[0], key[1], key[2], key[3], s_gpu.inline_active, chk, slot, e->used);
            }
        }
#endif
    }
    /* Each vertex is usually a cache line of its own, so the scans below
     * ask for the line eight vertices ahead while they read this one: the
     * misses overlap instead of following each other (a prefetch past the
     * end of the buffer is only a hint and never faults). */
#define RANGE_PF(p) __builtin_prefetch((const void *)((p) + 8u * a->stride))
    if (a->type == 0 || a->type == 4) {                /* unsigned bytes, normalised */
        uint32_t bl = 255, bh = 0;
        const uint8_t *p = base + c;
        for (i = 0; i < cnt; i++, p += a->stride) { RANGE_PF(p); if (*p < bl) bl = *p; if (*p > bh) bh = *p; }
        s_vin[n][comp] = viv(bl / 255.0f, bh / 255.0f);
    } else if (a->type == 2) {
        float lo = VIV_BIG, hi = -VIV_BIG;
        const uint8_t *p = base + c * 4;
        for (i = 0; i < cnt; i++, p += a->stride) {
            float f;
            RANGE_PF(p);
            memcpy(&f, p, 4);
            if (!(f >= lo)) lo = f;
            if (!(f <= hi)) hi = f;
        }
        s_vin[n][comp] = viv_sane(viv(lo, hi));
    } else if (a->type == 1) {                         /* signed shorts, normalised */
        int lo = 32767, hi = -32768;
        const uint8_t *p = base + c * 2;
        for (i = 0; i < cnt; i++, p += a->stride) {
            int16_t q;
            RANGE_PF(p);
            memcpy(&q, p, 2);
            if (q < lo) lo = q;
            if (q > hi) hi = q;
        }
        s_vin[n][comp] = viv(lo / 32767.0f, hi / 32767.0f);
    }
#undef RANGE_PF
    if (s_range_pending) {
        RangeEnt *e = s_range_pending;
        e->used = 1;
        memcpy(e->key, s_range_key, sizeof e->key);
        e->chk = s_range_chk;
        e->r = s_vin[n][comp];
        s_range_pending = NULL;
        s_range_scans++;
    }
    return s_vin[n][comp];
}
/* The slice's result depends only on the constants and input ranges it
 * reads; the same mesh drawn with the same material gives the same answer
 * every frame, so remember it. */
#define SLM_SLOTS 2048
typedef struct { uint32_t key, chk; const GpuVsh *v; VIv r; } SliceMemo;
static SliceMemo s_slm[SLM_SLOTS];
static void vsh_slice_list(GpuVsh *v)
{
    uint32_t k;
    int w, j;
    v->sl_state = 2;
    v->nsl_c = v->nsl_in = 0;
    for (k = 0; k < v->nslice; k++) {
        const uint32_t *ins = nv2a_vsh_slot(v->slice[k]);
        for (w = 0; w < 3; w++) {
            uint32_t swz = vsh_src_swz(ins, w), mux = vsh_src_mux(ins, w);
            if (mux == 2) {
                uint32_t n = vfield(ins, 1, 9, 4);
                for (j = 0; j < 4; j++) {
                    uint8_t e = (uint8_t)(n << 2 | ((swz >> (6 - 2 * j)) & 3));
                    int q, have = 0;
                    for (q = 0; q < v->nsl_in; q++) if (v->sl_in[q] == e) have = 1;
                    if (!have) { if (v->nsl_in >= 48) return; v->sl_in[v->nsl_in++] = e; }
                }
            } else if (mux != 1) {
                uint32_t ci = vfield(ins, 1, 13, 8);
                int q, have = 0;
                if (vfield(ins, 3, 1, 1)) continue;          /* relative: unknown range anyway */
                if (ci >= 192) continue;
                for (q = 0; q < v->nsl_c; q++) if (v->sl_c[q] == ci) have = 1;
                if (!have) { if (v->nsl_c >= 48) return; v->sl_c[v->nsl_c++] = (uint8_t)ci; }
            }
        }
    }
    v->sl_state = 1;
}
static VIv vsh_alpha_slice_eval_full(const GpuVsh *v, int which);
static VIv vsh_alpha_slice_eval_x(const GpuVsh *v, int which);
static VIv vsh_alpha_slice_eval(const GpuVsh *v, int which)
{
    uint32_t _ph = g_gpu_phase;
    VIv _r;
    g_gpu_phase = GPU_PH_AT_KEY;
    _r = vsh_alpha_slice_eval_x(v, which);
    g_gpu_phase = _ph;
    return _r;
}
static VIv vsh_alpha_slice_eval_x(const GpuVsh *v, int which)
{
    uint32_t h = 2166136261u ^ (uint32_t)which, chk = 0x9E3779B9u, q;
    const float *cst = nv2a_vsh_constants();
    SliceMemo *e;
    VIv r;
    if (!v->sl_state)
        vsh_slice_list((GpuVsh *)v);
    if (v->sl_state != 1)
        return vsh_alpha_slice_eval_full(v, which);
    memset(s_vin_have, 0, sizeof s_vin_have);
    h = (h ^ (uint32_t)(uintptr_t)v) * 16777619u;
    for (q = 0; q < v->nsl_c; q++) {
        uint32_t w[4];
        memcpy(w, &cst[v->sl_c[q] * 4], 16);
        h = (h ^ w[0]) * 16777619u; h = (h ^ w[1]) * 16777619u;
        h = (h ^ w[2]) * 16777619u; h = (h ^ w[3]) * 16777619u;
        chk = (chk + w[0] + w[1] * 3u + w[2] * 5u + w[3] * 7u) * 2654435761u;
    }
    h = (h ^ (uint32_t)s_vin_noscan ^ ((uint32_t)s_at_reference << 1)) * 16777619u;
    for (q = 0; q < v->nsl_in && !s_vin_noscan; q++) {
        VIv x = vsh_input_range(v->sl_in[q] >> 2, v->sl_in[q] & 3, v);
        uint32_t w[2];
        memcpy(w, &x, 8);
        h = (h ^ w[0]) * 16777619u; h = (h ^ w[1]) * 16777619u;
        chk = (chk + w[0] + w[1] * 3u) * 2654435761u;
    }
    e = &s_slm[h & (SLM_SLOTS - 1)];
    if (e->v == v && e->key == h && e->chk == chk) {
        s_slm_hits++;
        return e->r;
    }
    s_slm_miss++;
    r = vsh_alpha_slice_eval_full(v, which);
    e->v = v; e->key = h; e->chk = chk; e->r = r;
    return r;
}
static VIv vsh_alpha_slice_eval_full_x(const GpuVsh *v, int which);
static VIv vsh_alpha_slice_eval_fast(const GpuVsh *v, int which);
static int s_slice_slow;          /* RECOMP_SLICE_CHECK: the word-decoding evaluation, for comparison */
static VIv vsh_alpha_slice_eval_full(const GpuVsh *v, int which)
{
    uint32_t _ph = g_gpu_phase;
    VIv _r;
    g_gpu_phase = GPU_PH_AT_SLICE;
    _r = (v->sl_ncomp && v->sl_ncomp == v->nslice && !s_at_reference && !s_slice_slow)
         ? vsh_alpha_slice_eval_fast(v, which) : vsh_alpha_slice_eval_full_x(v, which);
#if !defined(__vita__)
    {   /* RECOMP_SLICE_CHECK: the decoded evaluation against the original */
        static int chk = -1;
        static uint32_t n, bad;
        if (chk < 0) chk = getenv("RECOMP_SLICE_CHECK") != NULL;
        if (chk && v->sl_ncomp && !s_at_reference) {
            VIv r2 = vsh_alpha_slice_eval_full_x(v, which);
            n++;
            if (memcmp(&r2, &_r, sizeof r2)) {
                if (bad++ < 10)
                    fprintf(stderr, "[SLICE] mismatch: fast %g..%g, words %g..%g (vsh %d, %u instructions)\n",
                            _r.lo, _r.hi, r2.lo, r2.hi, (int)(v - s_vshs), v->nslice);
            }
            if ((n & 0x3FFF) == 0)
                fprintf(stderr, "[SLICE] check: %u evaluations, %u mismatches\n", n, bad);
        }
    }
#endif
    g_gpu_phase = _ph;
    return _r;
}
static VIv vsh_alpha_slice_eval_fast(const GpuVsh *v, int which)
{
    VIv R[13][4], od[2][4];
    const float *cst = nv2a_vsh_constants();
    const VIv big = viv(-VIV_BIG, VIV_BIG);
    uint32_t k;
    int i, j;
    for (i = 0; i < 12; i++) for (j = 0; j < 4; j++) R[i][j] = viv(0, 0);
    for (j = 0; j < 4; j++) R[12][j] = big;
    for (i = 0; i < 2; i++) { for (j = 0; j < 3; j++) od[i][j] = viv(0, 0); od[i][3] = viv(1, 1); }
    memset(s_vin_have, 0, sizeof s_vin_have);
    for (k = 0; k < v->sl_ncomp; k++) {
        const struct GpuSlIns *q = &v->sl_ins[k];
        VIv src[3][4], m[4], il[4];
        int w;
        for (w = 0; w < 3; w++) {
            unsigned sm = q->sm[w];
            for (j = 0; j < 4; j++) {
                uint32_t c = q->swz[w][j];
                VIv x;
                if (!(sm & (8u >> j))) { src[w][j] = big; continue; }
                if (q->mux[w] == 1) x = R[q->reg[w]][c];
                else if (q->mux[w] == 2) x = vsh_input_range(q->vin[w], c, v);
                else if (q->rel[w]) x = big;
                else { float f = q->ci[w] != 255 ? cst[q->ci[w] * 4 + c] : 0; x = viv_sane(viv(f, f)); }
                if (q->neg[w]) x = viv(-x.hi, -x.lo);
                src[w][j] = x;
            }
        }
        /* only the components the slice wants; a dot product once */
        if (q->need_m) {
            switch (q->mac) {
            case 5: case 6: case 7: {
                VIv d = viv_add(viv_add(viv_mul(src[0][0], src[1][0]), viv_mul(src[0][1], src[1][1])), viv_mul(src[0][2], src[1][2]));
                if (q->mac == 6) d = viv_add(d, src[1][3]);
                else if (q->mac == 7) d = viv_add(d, viv_mul(src[0][3], src[1][3]));
                for (j = 0; j < 4; j++) m[j] = d;
                break;
            }
            default:
                for (j = 0; j < 4; j++) {
                    if (!(q->need_m & (8u >> j))) { m[j] = big; continue; }
                    switch (q->mac) {
                    case 1: m[j] = src[0][j]; break;
                    case 2: m[j] = viv_mul(src[0][j], src[1][j]); break;
                    case 3: m[j] = viv_add(src[0][j], src[2][j]); break;
                    case 4: m[j] = viv_add(viv_mul(src[0][j], src[1][j]), src[2][j]); break;
                    case 9:  m[j] = viv(src[0][j].lo < src[1][j].lo ? src[0][j].lo : src[1][j].lo, src[0][j].hi < src[1][j].hi ? src[0][j].hi : src[1][j].hi); break;
                    case 10: m[j] = viv(src[0][j].lo > src[1][j].lo ? src[0][j].lo : src[1][j].lo, src[0][j].hi > src[1][j].hi ? src[0][j].hi : src[1][j].hi); break;
                    case 11: case 12: m[j] = viv(0, 1); break;
                    default: m[j] = big; break;
                    }
                }
                break;
            }
        } else
            for (j = 0; j < 4; j++) m[j] = big;
        for (j = 0; j < 4; j++) il[j] = q->ilu == 1 ? src[2][j] : big;
        if (q->mac && q->mac != 13 && q->mac_mask && q->tdst <= 12)
            for (j = 0; j < 4; j++) if (q->mac_mask & (8u >> j)) R[q->tdst][j] = m[j];
        if (q->ilu && q->ilu_mask && q->it <= 12)
            for (j = 0; j < 4; j++) if (q->ilu_mask & (8u >> j)) R[q->it][j] = il[j];
        if (q->omask) {
            const VIv *sv = q->out_il ? il : m;
            for (j = 0; j < 4; j++) if (q->omask & (8u >> j)) od[q->oslot][j] = sv[j];
        }
    }
    return od[which][3];
}

static VIv vsh_alpha_slice_eval_full_x(const GpuVsh *v, int which)
{
    VIv R[13][4], od[2][4];
    const float *cst = nv2a_vsh_constants();
    uint32_t k;
    int i, j;
    for (i = 0; i < 13; i++) for (j = 0; j < 4; j++) R[i][j] = viv(0, 0);
    for (j = 0; j < 4; j++) R[12][j] = viv(-VIV_BIG, VIV_BIG);
    for (i = 0; i < 2; i++) { for (j = 0; j < 3; j++) od[i][j] = viv(0, 0); od[i][3] = viv(1, 1); }
    memset(s_vin_have, 0, sizeof s_vin_have);
    for (k = 0; k < v->nslice; k++) {
        const uint32_t *ins = nv2a_vsh_slot(v->slice[k]);
        uint32_t mac = vfield(ins, 1, 21, 4), ilu = vfield(ins, 1, 25, 3);
        uint32_t mac_mask = vfield(ins, 3, 24, 4), ilu_mask = vfield(ins, 3, 16, 4);
        uint32_t tdst = vfield(ins, 3, 20, 4);
        uint32_t omask = vfield(ins, 3, 12, 4), oaddr = vfield(ins, 3, 3, 8);
        VIv src[3][4], m[4], il[4];
        unsigned sm[3] = { 0, 0, 0 };
        int w;
        {   /* which source components the wanted results read: an input
             * component nobody needs is never scanned */
            uint8_t nd = v->slice_need[k];
            unsigned rd[3];
            for (j = 0; j < 4; j++) {
                if (nd & (8u >> j)) { vsh_comp_reads(mac, ilu, 0, j, rd); sm[0] |= rd[0]; sm[1] |= rd[1]; sm[2] |= rd[2]; }
                if ((nd >> 4) & (8u >> j)) { vsh_comp_reads(mac, ilu, 1, j, rd); sm[0] |= rd[0]; sm[1] |= rd[1]; sm[2] |= rd[2]; }
            }
        }
        for (w = 0; w < 3; w++) {
            uint32_t neg = w == 0 ? vfield(ins, 1, 8, 1) : w == 1 ? vfield(ins, 2, 25, 1) : vfield(ins, 2, 10, 1);
            uint32_t swz = vsh_src_swz(ins, w), mux = vsh_src_mux(ins, w), reg = vsh_src_reg(ins, w);
            for (j = 0; j < 4; j++) {
                uint32_t c = (swz >> (6 - 2 * j)) & 3;
                VIv x;
                if (!(sm[w] & (8u >> j)) && !s_at_reference) { src[w][j] = viv(-VIV_BIG, VIV_BIG); continue; }
                if (mux == 1) x = R[reg < 12 ? reg : 12][c];
                else if (mux == 2) x = vsh_input_range(vfield(ins, 1, 9, 4), c, v);
                else if (vfield(ins, 3, 1, 1)) x = viv(-VIV_BIG, VIV_BIG);
                else { uint32_t ci = vfield(ins, 1, 13, 8); float f = ci < 192 ? cst[ci * 4 + c] : 0; x = viv_sane(viv(f, f)); }
                if (neg) x = viv(-x.hi, -x.lo);
                src[w][j] = x;
            }
        }
        for (j = 0; j < 4; j++) {
            VIv u = viv(-VIV_BIG, VIV_BIG);
            switch (mac) {
            case 1: m[j] = src[0][j]; break;
            case 2: m[j] = viv_mul(src[0][j], src[1][j]); break;
            case 3: m[j] = viv_add(src[0][j], src[2][j]); break;
            case 4: m[j] = viv_add(viv_mul(src[0][j], src[1][j]), src[2][j]); break;
            case 5: m[j] = viv_add(viv_add(viv_mul(src[0][0], src[1][0]), viv_mul(src[0][1], src[1][1])), viv_mul(src[0][2], src[1][2])); break;
            case 6: m[j] = viv_add(viv_add(viv_add(viv_mul(src[0][0], src[1][0]), viv_mul(src[0][1], src[1][1])), viv_mul(src[0][2], src[1][2])), src[1][3]); break;
            case 7: m[j] = viv_add(viv_add(viv_add(viv_mul(src[0][0], src[1][0]), viv_mul(src[0][1], src[1][1])), viv_mul(src[0][2], src[1][2])), viv_mul(src[0][3], src[1][3])); break;
            case 9:  m[j] = viv(src[0][j].lo < src[1][j].lo ? src[0][j].lo : src[1][j].lo, src[0][j].hi < src[1][j].hi ? src[0][j].hi : src[1][j].hi); break;
            case 10: m[j] = viv(src[0][j].lo > src[1][j].lo ? src[0][j].lo : src[1][j].lo, src[0][j].hi > src[1][j].hi ? src[0][j].hi : src[1][j].hi); break;
            case 11: case 12: m[j] = viv(0, 1); break;
            default: m[j] = u; break;
            }
            il[j] = ilu == 1 ? src[2][j] : u;
        }
        if (mac && mac != 13 && mac_mask && tdst <= 12)
            for (j = 0; j < 4; j++) if (mac_mask & (8u >> j)) R[tdst][j] = m[j];
        if (ilu && ilu_mask) {
            uint32_t it = mac ? 1u : tdst;
            if (it <= 12) for (j = 0; j < 4; j++) if (ilu_mask & (8u >> j)) R[it][j] = il[j];
        }
        if (omask && vfield(ins, 3, 11, 1) && (oaddr == 3 || oaddr == 4)) {
            const VIv *sv = vfield(ins, 3, 2, 1) ? il : m;
            for (j = 0; j < 4; j++) if (omask & (8u >> j)) od[oaddr - 3][j] = sv[j];
        }
    }
    return od[which][3];
}

static GpuVsh *gpu_vsh_current(uint32_t attr_fmt, uint32_t attr_sz)
{
    uint32_t gen = nv2a_vsh_program_gen(), start = nv2a_vsh_start(), s;
    uint32_t fog_key = s_gpu.fog_mode;
    GpuVsh *v;
    int i, found_final = 0;

    if (gen != s_vsh_cur_gen) {
        uint32_t h = 2166136261u ^ start;
        for (s = start; s < NV2A_VSH_SLOTS; s++) {
            const uint32_t *ins = nv2a_vsh_slot(s);
            for (i = 0; i < 4; i++) h = (h ^ ins[i]) * 16777619u;
            if (vfield(ins, 3, 0, 1)) { found_final = 1; break; }
        }
        s_vsh_cur_hash = found_final ? h : 0;
        s_vsh_cur_gen = gen;
    }
    if (!s_vsh_cur_hash)
        return NULL;
    {
        static GpuVsh *last;
        static uint32_t slot;
        if (last && last->hash == s_vsh_cur_hash && last->attr_fmt == attr_fmt && last->fog_key == fog_key
            && last->attr_sz == attr_sz)
            return last;
        slot = (s_vsh_cur_hash ^ attr_fmt * 2654435761u ^ fog_key * 40503u ^ attr_sz * 97u) & (GPU_VSH_HT - 1);
        while (s_vsh_ht[slot]) {
            v = &s_vshs[s_vsh_ht[slot] - 1];
            if (v->hash == s_vsh_cur_hash && v->attr_fmt == attr_fmt && v->fog_key == fog_key
                && v->attr_sz == attr_sz)
                return last = v;
            slot = (slot + 1) & (GPU_VSH_HT - 1);
        }
        if (s_nvshs >= GPU_MAX_VSH)
            return NULL;
        s_vsh_ht[slot] = (int16_t)(s_nvshs + 1);
        last = &s_vshs[s_nvshs];
    }
    v = &s_vshs[s_nvshs++];
    memset(v, 0, sizeof *v);
    v->hash = s_vsh_cur_hash;
    v->attr_fmt = attr_fmt;
    v->fog_key = fog_key;
    v->attr_sz = attr_sz;
    snprintf(s_dump_tag, sizeof s_dump_tag, "vsh%d", (int)(v - s_vshs));
    v->vs = gpu_vsh_compile(start, attr_fmt, fog_key, attr_sz, &v->used_inputs, v);
    vsh_alpha_analyze(start, attr_fmt, attr_sz, v);
    vsh_alpha_slice(start, v);
    if (s_nvshs % 16 == 1)
        fprintf(stderr, "  [GPU] %d vertex programs translated\n", s_nvshs);
    return v;
}

/* ---- alpha tests that cannot fail ----------------------------------------
 *
 * The title leaves the alpha test on for nearly everything it draws (GREATER
 * 64 for solid geometry, GREATER 1 for blended effects). On the Vita's GPU a
 * shader that may discard defeats its hidden-surface removal: every such
 * fragment is shaded, hidden or not, and build 11 measured the GPU's backlog
 * at ~250 ms with the discard and ~30 ms without. So a draw whose alpha test
 * provably always passes is drawn with a shader that has none. Two proofs:
 *
 *  - blended with SRC_ALPHA (over or additive), no depth writes, testing
 *    only for alpha above 1/255: a discarded fragment would have added
 *    nothing to the target anyway;
 *  - the combiners' alpha arithmetic evaluated over value ranges -- texture
 *    alpha from what was uploaded (an opaque DXT1 is 1.0 everywhere), vertex
 *    alpha from where the vertex program takes it (a constant, or the alpha
 *    byte of this draw's vertex colours) -- giving an output range that
 *    always passes the test.
 *
 * RECOMP_GPU_ATEST_ELIM=0 turns it off. */
typedef struct { float lo, hi; } AIv;
/* s_at_vsh (declared above gpu_sv_ops): this draw's vertex program (NULL: not known) */
static AIv aiv(float lo, float hi) { AIv r; r.lo = lo; r.hi = hi; return r; }
static AIv aiv_mul(AIv a, AIv b)
{
    float p[4] = { a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi }, lo = p[0], hi = p[0];
    int i;
    for (i = 1; i < 4; i++) { if (p[i] < lo) lo = p[i]; if (p[i] > hi) hi = p[i]; }
    return aiv(lo, hi);
}
static AIv aiv_clamp(AIv a, float lo, float hi)
{
    a.lo = a.lo < lo ? lo : a.lo > hi ? hi : a.lo;
    a.hi = a.hi < lo ? lo : a.hi > hi ? hi : a.hi;
    return a;
}
static AIv aiv_map_in(AIv x, uint32_t byte)
{
    float l0 = x.lo > 0 ? x.lo : 0, h0 = x.hi > 0 ? x.hi : 0;
    AIv c = aiv_clamp(x, 0, 1);
    switch ((byte >> 5) & 7) {
    case 0: return aiv(l0, h0);
    case 1: return aiv(1 - c.hi, 1 - c.lo);
    case 2: return aiv(2 * l0 - 1, 2 * h0 - 1);
    case 3: return aiv(-2 * h0 + 1, -2 * l0 + 1);
    case 4: return aiv(l0 - 0.5f, h0 - 0.5f);
    case 5: return aiv(-h0 + 0.5f, -l0 + 0.5f);
    case 6: return x;
    default: return aiv(-x.hi, -x.lo);
    }
}
static AIv aiv_map_out(AIv x, uint32_t mapping)
{
    switch (mapping) {
    case 0x08: x = aiv(x.lo - 0.5f, x.hi - 0.5f); break;
    case 0x10: x = aiv(x.lo * 2, x.hi * 2); break;
    case 0x18: x = aiv((x.lo - 0.5f) * 2, (x.hi - 0.5f) * 2); break;
    case 0x20: x = aiv(x.lo * 4, x.hi * 4); break;
    case 0x30: x = aiv(x.lo * 0.5f, x.hi * 0.5f); break;
    default: break;
    }
    return aiv_clamp(x, -1, 1);
}
/* Range of the diffuse (which 0) or specular (1) alpha the vertex program
 * hands the fragment stage for this draw. */
static AIv at_vertex_alpha(int which)
{
    const GpuVsh *v = s_at_vsh;
    AIv r = aiv(0, 1);
    float sg;
    if (!v)
        return r;
    if (v->slice_ok && v->dw_kind[which] == 3) {      /* computed: evaluate it */
        VIv x = vsh_alpha_slice_eval(v, which);
        float lo = x.lo < 0.0f ? 0.0f : x.lo, hi = x.hi > 1.0f ? 1.0f : x.hi;   /* outputs are clamped */
        return lo <= hi ? aiv(lo, hi) : r;
    }
    sg = v->dw_neg[which] ? -1.0f : 1.0f;
    switch (v->dw_kind[which]) {
    case 0:
        return aiv(1, 1);
    case 1: {
        float c;
        if (v->dw_a[which] == 0xFF) return aiv(0, 0);
        c = sg * nv2a_vsh_constants()[v->dw_a[which] * 4 + v->dw_b[which]];
        return aiv(c, c);
    }
    case 2: {
        /* a vertex attribute passed through: its range over this draw's
         * vertices, from the same remembered scans the slices use (this
         * used to read every vertex again for every draw) */
        VIv x = vsh_input_range(v->dw_a[which] & 15, v->dw_b[which] & 3, v);
        float lo = sg > 0 ? x.lo : -x.hi, hi = sg > 0 ? x.hi : -x.lo;
        if (lo < 0.0f) lo = 0.0f;
        if (hi > 1.0f) hi = 1.0f;
        return lo <= hi ? aiv(lo, hi) : r;
    }
    default:
        return r;
    }
}
/* The combiners' alpha output range, given the vertex colours' alpha
 * ranges va[0] (diffuse) and va[1] (specular). */
static AIv at_rc_eval_x(AIv va0, AIv va1);
/* build 97: the combiners' answer for given vertex alpha ranges, remembered. at_rc_eval_x reads
 * only the combiner words and the stages' lowest texture alpha -- all in the material hash
 * gpu_atest_never_fails_x makes for the draw (s_atk_*) -- and the two ranges. The same materials
 * and ranges come back every frame: ~250 evaluations a frame, ~3% of the GPU thread (95-2). */
static uint32_t s_atk_h1, s_atk_h2;
static int s_atk_ok;               /* the hash above is this draw's (set per draw, never for the reference) */
#define RCM_SLOTS 1024
typedef struct { uint32_t h1, h2, v[4]; AIv r; uint8_t used; } RcMemo;
static RcMemo s_rcm[RCM_SLOTS];
static AIv at_rc_eval(AIv va0, AIv va1)
{
    uint32_t _ph = g_gpu_phase, v[4], k = 0, i;
    RcMemo *e = NULL;
    AIv _r;
    if (s_atk_ok) {
        memcpy(&v[0], &va0, 8);
        memcpy(&v[2], &va1, 8);
        k = s_atk_h1 ^ (s_atk_h2 * 0x9E3779B1u);
        for (i = 0; i < 4; i++) k = (k ^ v[i]) * 16777619u;
        e = &s_rcm[(k ^ (k >> 15)) & (RCM_SLOTS - 1)];
        if (e->used && e->h1 == s_atk_h1 && e->h2 == s_atk_h2 && !memcmp(e->v, v, 16)) {
            s_rcm_hits++;
#if !defined(__vita__)
            {   /* desktop: RECOMP_RCM_VERIFY=1 works it out again and compares */
                static int vf = -1;
                static uint32_t n, bad;
                if (vf < 0) vf = getenv("RECOMP_RCM_VERIFY") != NULL;
                if (vf) {
                    AIv r2 = at_rc_eval_x(va0, va1);
                    if (memcmp(&r2, &e->r, sizeof r2) && bad++ < 20)
                        fprintf(stderr, "[RCMVERIFY] remembered %g..%g, worked out %g..%g\n", e->r.lo, e->r.hi, r2.lo, r2.hi);
                    if ((++n & 0xFFFFu) == 0)
                        fprintf(stderr, "[RCMVERIFY] %u remembered answers checked, %u wrong\n", n, bad);
                }
            }
#endif
            return e->r;
        }
    }
    g_gpu_phase = GPU_PH_AT_RC;
    s_rcm_miss++;
    _r = at_rc_eval_x(va0, va1);
    g_gpu_phase = _ph;
    if (e) {
        e->h1 = s_atk_h1; e->h2 = s_atk_h2; memcpy(e->v, v, 16); e->r = _r; e->used = 1;
    }
    return _r;
}
static AIv at_rc_eval_x(AIv va0, AIv va1)
{
    const Nv2aCombiner *rc = &s_gpu.rc;
    uint32_t n = rc->control & 0xFF, flags = rc->control >> 8, st, sidx;
    AIv A[16], B[16];
    float c[4];
    int i;
    if (n > 8) n = 8;
    for (i = 0; i < 16; i++) { A[i] = aiv(0, 0); B[i] = aiv(0, 0); }
    A[3] = aiv(0, 1);
    B[3] = aiv(0, 1);
    A[4] = va0; B[4] = aiv(-1, 1);
    A[5] = va1; B[5] = aiv(-1, 1);
    for (st = 0; st < 4; st++) {
        uint32_t mode = (rc->stage_program >> (st * 5)) & 0x1F;
        switch (mode) {
        case 0: A[8 + st] = aiv(1, 1); B[8 + st] = aiv(0, 0); break;
        case 1: case 2: case 3:
            A[8 + st] = aiv(s_stage_amin[st] / 255.0f, 1); B[8 + st] = aiv(0, 1); break;
        case 4: A[8 + st] = aiv(0, 1); B[8 + st] = aiv(0, 1); break;
        default: A[8 + st] = aiv(0, 0); B[8 + st] = aiv(0, 0); break;
        }
    }
    A[12] = (rc->stage_program & 0x1F) ? A[8] : aiv(1, 1);
    B[12] = aiv(0, 0);
    for (sidx = 0; sidx < n; sidx++) {
        uint32_t aicw = rc->alpha_icw[sidx], aocw = rc->alpha_ocw[sidx], ocw = rc->color_ocw[sidx];
        uint32_t fl = ocw >> 12, afl = aocw >> 12, k;
        AIv in[4], qab, qcd, qs;
        nv2a_rc_unpack(rc->factor0[(flags & 0x010) ? sidx : 0], c); A[1] = aiv(c[3], c[3]); B[1] = aiv(-1, 1);
        nv2a_rc_unpack(rc->factor1[(flags & 0x100) ? sidx : 0], c); A[2] = aiv(c[3], c[3]); B[2] = aiv(-1, 1);
        for (k = 0; k < 4; k++) {
            uint32_t byte = (aicw >> (24 - 8 * k)) & 0xFF, reg = byte & 0xF;
            in[k] = aiv_map_in((byte & 0x10) ? A[reg] : B[reg], byte);
        }
        qab = aiv_mul(in[0], in[1]);
        qcd = aiv_mul(in[2], in[3]);
        if (afl & 4)
            qs = aiv(qab.lo < qcd.lo ? qab.lo : qcd.lo, qab.hi > qcd.hi ? qab.hi : qcd.hi);
        else
            qs = aiv(qab.lo + qcd.lo, qab.hi + qcd.hi);
        qab = aiv_map_out(qab, afl & 0x38);
        qcd = aiv_map_out(qcd, afl & 0x38);
        qs = aiv_map_out(qs, afl & 0x38);
        /* the colour half: its destinations' blue is no longer known,
         * nor their alpha where a blue-to-alpha flag copies it there */
        if ((ocw >> 4) & 0xF) { B[(ocw >> 4) & 0xF] = aiv(-1, 1); if (fl & 0x80) A[(ocw >> 4) & 0xF] = aiv(-1, 1); }
        if (ocw & 0xF) { B[ocw & 0xF] = aiv(-1, 1); if (fl & 0x40) A[ocw & 0xF] = aiv(-1, 1); }
        if ((ocw >> 8) & 0xF) B[(ocw >> 8) & 0xF] = aiv(-1, 1);
        if ((aocw >> 4) & 0xF) A[(aocw >> 4) & 0xF] = qab;
        if (aocw & 0xF) A[aocw & 0xF] = qcd;
        if ((aocw >> 8) & 0xF) A[(aocw >> 8) & 0xF] = qs;
        A[0] = aiv(0, 0); B[0] = aiv(0, 0);
    }
    if (rc->final0 || rc->final1) {
        uint32_t g = (rc->final1 >> 8) & 0xFF, reg = g & 0xF;
        nv2a_rc_unpack(rc->final_c0, c); A[1] = aiv(c[3], c[3]); B[1] = aiv(-1, 1);
        nv2a_rc_unpack(rc->final_c1, c); A[2] = aiv(c[3], c[3]); B[2] = aiv(-1, 1);
        A[14] = A[15] = aiv(0, 0);
        return aiv_map_in((g & 0x10) ? A[reg] : B[reg], g);
    }
    return A[12];
}

/* Whether an alpha output range always passes the test. */
static int at_passes(AIv out, uint32_t func, uint32_t ref)
{
    float qlo, qhi;
    out = aiv_clamp(out, 0, 1);
    qlo = floorf(out.lo * 255.0f + 0.5f);
    qhi = floorf(out.hi * 255.0f + 0.5f);
    return (func == 4 && qlo > (float)ref) || (func == 6 && qlo >= (float)ref)
        || (func == 1 && qhi < (float)ref) || (func == 3 && qhi <= (float)ref)
        || (func == 5 && (qlo > (float)ref || qhi < (float)ref));
}

#define AT_MEMO_SLOTS 2048
typedef struct { uint32_t h1, h2; uint8_t used, pass_unknown, can_pass; } AtMemo;
static AtMemo s_atm[AT_MEMO_SLOTS];
/* Build 139: a character's glow pass that its own alpha test would discard whole.
 * The title draws glowing parts of a skinned model a second time, additively (ONE/ONE, no depth write),
 * colour = 2 x the model's texture x a pulsing constant, alpha = vertex alpha x the texture's alpha, with
 * the transparent pass's alpha test (GREATER 1). Its glow textures are DXT1 (alpha 1 everywhere). The
 * player's suit is DXT5 with a gloss mask in its alpha, 0 over the yellow lining of the collar -- the part
 * its glow mesh (30 indices) covers -- so the test discards every pixel and the lining stays unlit: the
 * dark opening under the chin (the user, 134-138, with captures of the game where it glows).
 * Where the texture's alpha is too low to pass anywhere on the mesh -- the draw would draw nothing at
 * all -- it is drawn without the test, the glow the mesh was made for. Only such draws: one that can
 * pass somewhere keeps its test and its mask.
 * On by default (off in 143 only); RECOMP_GPU_GLOW_PASS=0 turns it off.
 * RECOMP_GPU_GLOW_PASS=2: such a pass drawn opaque (blending off; 141's default, a dark collar -- 142 back to
 * 140's additive draw). */
static int gpu_glow_pass_dead(uint32_t func, uint32_t ref)
{
    static int on = -1;
    const Nv2aCombiner *rc = &s_gpu.rc;
    const Texture *t = &s_gpu.texs[0];
    const VertexAttr *uv = &s_gpu.attr[4];
    const float *c;
    float u0 = 2.0f, u1 = -1.0f, v0 = 2.0f, v1 = -1.0f;
    uint32_t i, bx0, bx1, by0, by1, bx, by, amax = 0;
    const uint8_t *px;
    /* build 143 turned it off (the yellow inside the collar was the suit's last 161 indices, dropped by the
     * executor's old 4096-index limit, not this pass); 144: on again by default, additive -- the user wants the
     * glow round the neck it gives (Dec 2, 143-1). RECOMP_GPU_GLOW_PASS=0 off, 2 opaque (141). */
    if (on < 0) { const char *e = getenv("RECOMP_GPU_GLOW_PASS"); on = !(e && e[0] == '0'); }
    if (!on || !s_gpu.blend_enable || s_gpu.blend_sfactor != 1 || s_gpu.blend_dfactor != 1 || s_gpu.depth_mask
        || func != 4 || ref > 1 || s_gpu.inline_active || !s_at_vsh || s_at_vsh->ncon >= 0)
        return 0;                       /* (ncon < 0: c[] read relative to a0 -- a skinned mesh) */
    /* one combiner stage, alpha = diffuse alpha x texture 0 alpha, out through the final combiner */
    if ((rc->control & 0xFF) != 1 || (rc->alpha_icw[0] & 0x1F1FFFFFu) != 0x14181010u
        || ((rc->final1 >> 8) & 0x1F) != 0x1C)
        return 0;
    if (((rc->alpha_icw[0] >> 24) & 0xE0) != 0xC0 && ((rc->alpha_icw[0] >> 24) & 0xE0) != 0x00)
        return 0;                       /* (the inputs as they are: unsigned or signed identity) */
    if (((rc->alpha_icw[0] >> 16) & 0xE0) != 0xC0 && ((rc->alpha_icw[0] >> 16) & 0xE0) != 0x00)
        return 0;
    if (!t->valid || !t->offset || t->color != 0x0F || t->cube || t->width < 4 || t->height < 4
        || t->width > 1024 || t->height > 1024)
        return 0;
    /* the texture coordinates: input 4, two floats, through c[78]/c[79] left at the identity */
    if (uv->type != 2 || uv->size != 2 || !uv->stride || !uv->offset || !s_at_idx || !s_at_nidx || s_at_nidx > 1024)
        return 0;
    c = nv2a_vsh_constants();
    if (c[78 * 4] != 1.0f || c[78 * 4 + 1] != 0.0f || c[78 * 4 + 3] != 0.0f
        || c[79 * 4] != 0.0f || c[79 * 4 + 1] != 1.0f || c[79 * 4 + 3] != 0.0f)
        return 0;
    for (i = 0; i < s_at_nidx; i++) {
        const float *q = (const float *)XBOX_HOSTPTR(uv->offset + (uint32_t)s_at_idx[i] * uv->stride);
        if (!(q[0] >= 0.0f && q[0] <= 1.0f && q[1] >= 0.0f && q[1] <= 1.0f)) return 0;
        if (q[0] < u0) u0 = q[0];
        if (q[0] > u1) u1 = q[0];
        if (q[1] < v0) v0 = q[1];
        if (q[1] > v1) v1 = q[1];
    }
    /* the texels inside the mesh's rectangle of the texture; small patches only -- a mesh that spans the
     * texture is no glow patch. "Would draw nothing": at most one texel in 16 there can pass (the player's
     * lining: 3 of 182, gloss on the rim of the neighbouring part at one corner of the rectangle). */
    {
        int x0 = (int)(u0 * (float)t->width), x1 = (int)(u1 * (float)t->width);
        int y0 = (int)(v0 * (float)t->height), y1 = (int)(v1 * (float)t->height);
        int x, y;
        if (x1 > (int)t->width - 1) x1 = (int)t->width - 1;
        if (y1 > (int)t->height - 1) y1 = (int)t->height - 1;
        if (x1 - x0 > 96 || y1 - y0 > 96) return 0;
        px = XBOX_HOSTPTR(t->offset);
        bx0 = (uint32_t)x0 / 4; bx1 = (uint32_t)x1 / 4; by0 = (uint32_t)y0 / 4; by1 = (uint32_t)y1 / 4;
        for (by = by0; by <= by1; by++)
            for (bx = bx0; bx <= bx1; bx++) {
                const uint8_t *b = px + ((size_t)by * ((t->width + 3) / 4) + bx) * 16;
                const uint32_t a0 = b[0], a1 = b[1];
                uint64_t bits = (uint64_t)b[2] | (uint64_t)b[3] << 8 | (uint64_t)b[4] << 16 | (uint64_t)b[5] << 24
                              | (uint64_t)b[6] << 32 | (uint64_t)b[7] << 40;
                uint32_t k;
                for (k = 0; k < 16; k++, bits >>= 3) {
                    const uint32_t ix = (uint32_t)(bits & 7u);
                    uint32_t a;
                    x = (int)(bx * 4 + (k & 3)); y = (int)(by * 4 + (k >> 2));
                    if (x < x0 || x > x1 || y < y0 || y > y1) continue;
                    if (ix == 0) a = a0;
                    else if (ix == 1) a = a1;
                    else if (a0 > a1) a = ((8 - ix) * a0 + (ix - 1) * a1) / 7;
                    else if (ix < 6) a = ((6 - ix) * a0 + (ix - 1) * a1) / 5;
                    else a = ix == 6 ? 0 : 255;
                    if (a > ref) amax++;             /* (amax: the texels that can pass) */
                }
            }
        if (amax * 16u > (uint32_t)((x1 - x0 + 1) * (y1 - y0 + 1)))
            return 0;                                /* a real mask: the test and the mask stay */
    }
    {   /* each mesh once in the log (the first 16) */
        static uint32_t seen[16][2]; static int nseen;
        int k;
        for (k = 0; k < nseen && !(seen[k][0] == uv->offset && seen[k][1] == s_at_nidx); k++) { }
        if (k == nseen && nseen < 16) {
            seen[nseen][0] = uv->offset; seen[nseen][1] = s_at_nidx; nseen++;
            fprintf(stderr, "[GPU] glow pass drawn without its alpha test: vsh %08X, %u indices, texture %08X %ux%u, "
                            "u %.3f..%.3f v %.3f..%.3f (texels there that could pass: %u)\n", s_at_vsh->hash, s_at_nidx,
                    t->offset, t->width, t->height, (double)u0, (double)u1, (double)v0, (double)v1, amax);
        }
    }
    return 1;
}

static int gpu_atest_never_fails_x(int use_rc)
{
    static int on = -1;
    uint32_t ref = s_gpu.alpha_ref & 0xFF, func = s_gpu.alpha_func & 7;
    AIv out;
    int ok;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_ATEST_ELIM");
        on = !e || e[0] != '0';
    }
    s_atk_ok = 0;
    if (!on || !s_gpu.alpha_test)
        return 0;
    s_at_tested++;
    memset(s_vin_have, 0, sizeof s_vin_have);       /* this draw's input ranges */
    if (func == 7)
        return 1;
    /* blended effects: a discarded fragment would not have changed anything */
    if (s_gpu.blend_enable && s_gpu.blend_sfactor == 0x302
        && (s_gpu.blend_dfactor == 0x303 || s_gpu.blend_dfactor == 1)
        && (s_gpu.blend_equation == 0 || s_gpu.blend_equation == 0x8006)
        && !s_gpu.depth_mask && ((func == 4 && ref <= 1) || (func == 6 && ref <= 1))) {
        s_at_skip_blend++;
        return 1;
    }
    if (gpu_glow_pass_dead(func, ref)) {
        static int opaque = -1;
        if (opaque < 0) {   /* build 141 drew it opaque by default; 142: only with =2 (the texture there is a
                             * dark khaki, so opaque it was a black collar on the Vita -- the user, 141) */
            const char *e = getenv("RECOMP_GPU_GLOW_PASS");
            opaque = e && e[0] == '2';
        }
        s_glow_opaque_now = opaque;
        s_at_glow++;
        return 1;
    }
    /* Before the vertex colours' alpha is worked out -- scanning vertices
     * and running the vertex program over value ranges, most of this
     * analysis's cost on the Vita -- see whether it can matter. With it
     * unknown (0..1) the output may already always pass; and if it fails
     * even with the vertex alpha pinned at 0 and at 1 (a cut-out texture
     * with fully transparent texels, say), no range of it will do better.
     * Both shortcuts only ever give up a proof or skip work: an alpha
     * test is never dropped that the full analysis would have kept. */
    if (s_at_reference) {
        if (!use_rc) {
            AIv t = s_gpu.texs[0].valid ? aiv(s_stage_amin[0] / 255.0f, 1) : aiv(1, 1);
            return at_passes(aiv_mul(at_vertex_alpha(0), t), func, ref);
        }
        return at_passes(at_rc_eval(at_vertex_alpha(0), at_vertex_alpha(1)), func, ref);
    }
    if (!use_rc) {
        AIv t = s_gpu.texs[0].valid ? aiv(s_stage_amin[0] / 255.0f, 1) : aiv(1, 1);
        if (at_passes(aiv_mul(aiv(0, 1), t), func, ref)) { s_at_early_pass++; s_at_skip_proof++; return 1; }
        if (!at_passes(aiv_mul(aiv(1, 1), t), func, ref)) { s_at_early_fail++; return 0; }
        out = aiv_mul(at_vertex_alpha(0), t);
    } else {
        const Nv2aCombiner *rc = &s_gpu.rc;
        uint32_t n = rc->control & 0xFF, sidx, i;
        int need4 = 0, need5 = 0;
        uint32_t g = (rc->final1 >> 8) & 0xFF;
        if (n > 8) n = 8;
        /* the vertex colours' alpha only where the alpha combiners read it */
        for (sidx = 0; sidx < n; sidx++)
            for (i = 0; i < 4; i++) {
                uint32_t byte = (rc->alpha_icw[sidx] >> (24 - 8 * i)) & 0xFF;
                if (byte & 0x10) { if ((byte & 0xF) == 4) need4 = 1; if ((byte & 0xF) == 5) need5 = 1; }
            }
        if ((rc->final0 || rc->final1) && (g & 0x10)) {
            if ((g & 0xF) == 4) need4 = 1;
            if ((g & 0xF) == 5) need5 = 1;
        }
        {   /* What does not depend on this draw's vertices -- does it pass
             * with the vertex alpha unknown, and can it pass at all -- depends
             * only on the combiners, the textures' lowest alpha and the test.
             * The same materials come back every frame, so remember it
             * (build 26: these were most of the combiner evaluations). */
            uint32_t h1 = 2166136261u, h2 = 0x9E3779B9u, wd[8], nw = 0, q;
            AtMemo *am;
            int pass_unknown, can_pass = 1;
            wd[nw++] = rc->control; wd[nw++] = rc->stage_program;
            wd[nw++] = rc->final0; wd[nw++] = rc->final1;
            wd[nw++] = rc->final_c0; wd[nw++] = rc->final_c1;
            wd[nw++] = func | ref << 8 | (uint32_t)(need4 | need5 << 1) << 16;
            wd[nw++] = (uint32_t)s_stage_amin[0] | (uint32_t)s_stage_amin[1] << 8
                     | (uint32_t)s_stage_amin[2] << 16 | (uint32_t)s_stage_amin[3] << 24;
            {   /* build 100: the words hashed, in one array; the same as the draw before's (combiners
                 * and the alpha test unchanged in ~90% of draws): its hashes */
                static uint32_t lin[48], lh1, lh2, lnin;
                uint32_t in[48], nin = 0;
                for (q = 0; q < nw; q++) in[nin++] = wd[q];
                for (sidx = 0; sidx < n; sidx++) {
                    in[nin++] = rc->alpha_icw[sidx]; in[nin++] = rc->alpha_ocw[sidx]; in[nin++] = rc->color_ocw[sidx];
                    in[nin++] = rc->factor0[((rc->control >> 8) & 0x010) ? sidx : 0];
                    in[nin++] = rc->factor1[((rc->control >> 8) & 0x100) ? sidx : 0];
                }
                if (lnin && lnin == nin && gpu_weq(lin, in, nin * 4u)) {
                    h1 = lh1; h2 = lh2;
                } else {
                    for (q = 0; q < nin; q++) { h1 = (h1 ^ in[q]) * 16777619u; h2 = (h2 + in[q]) * 2654435761u; h2 ^= h2 >> 15; }
                    memcpy(lin, in, nin * 4u); lnin = nin; lh1 = h1; lh2 = h2;
                }
            }
            s_atk_h1 = h1; s_atk_h2 = h2; s_atk_ok = !s_at_reference && s_rcm_on;
            am = &s_atm[(h1 ^ (h1 >> 16)) & (AT_MEMO_SLOTS - 1)];
            if (am->used && am->h1 == h1 && am->h2 == h2) {
                s_atm_hits++;
                pass_unknown = am->pass_unknown;
                can_pass = am->can_pass;
            } else {
                s_atm_miss++;
                out = at_rc_eval(aiv(0, 1), aiv(0, 1));
                pass_unknown = at_passes(out, func, ref);
                if (!pass_unknown && (need4 || need5)) {
                    int best = 0, a, b;
                    for (a = 0; a < 2 && !best; a++)
                        for (b = 0; b < 2 && !best; b++)
                            if ((need4 || !a) && (need5 || !b))
                                best = at_passes(at_rc_eval(need4 ? aiv((float)a, (float)a) : aiv(0, 1),
                                                            need5 ? aiv((float)b, (float)b) : aiv(0, 1)), func, ref);
                    can_pass = best;
                }
                am->used = 1; am->h1 = h1; am->h2 = h2;
                am->pass_unknown = (uint8_t)pass_unknown; am->can_pass = (uint8_t)can_pass;
            }
            if (pass_unknown) { s_at_early_pass++; s_at_skip_proof++; return 1; }
            if (!need4 && !need5) return 0;      /* nothing more to know */
            if (!can_pass) { s_at_early_fail++; return 0; }
        }
        /* First without reading any vertices: a vertex program whose alpha
         * is a material constant, its lighting terms multiplied away by
         * zero constants, settles here. Programs for which that never
         * works stop being tried (retried now and then). */
        if (s_at_vsh) {
            GpuVsh *vw = (GpuVsh *)s_at_vsh;
            int tryit = vw->noscan_fail < 16;
            if (!tryit && ++vw->noscan_skip == 0) { vw->noscan_fail = 15; tryit = 1; }
            if (tryit) {
                s_vin_noscan = 1;
                out = at_rc_eval(need4 ? at_vertex_alpha(0) : aiv(0, 1), need5 ? at_vertex_alpha(1) : aiv(0, 1));
                s_vin_noscan = 0;
                if (at_passes(out, func, ref)) { vw->noscan_fail = 0; s_at_noscan++; s_at_skip_proof++; return 1; }
                if (vw->noscan_fail < 255) vw->noscan_fail++;
            }
        }
        out = at_rc_eval(need4 ? at_vertex_alpha(0) : aiv(0, 1), need5 ? at_vertex_alpha(1) : aiv(0, 1));
    }
    ok = at_passes(out, func, ref);
    if (ok) s_at_skip_proof++;
    return ok;
}

static int gpu_atest_never_fails(int use_rc)
{
    int r;
    {   /* build 129: RECOMP_GPU_ATEST=0 -- no analysis (every alpha test kept: a discard in the shader);
         * RECOMP_GPU_ATEST_AB=<s> -- the analysis on and off every s seconds (the 127 profile: ~10% of the
         * executor's time; what it buys is the SGX's hidden surface removal on those draws) */
        static int mode = -1, ab;
        static uint64_t t0;
        if (mode < 0) {
            const char *e = getenv("RECOMP_GPU_ATEST"), *a = getenv("RECOMP_GPU_ATEST_AB");
            mode = !(e && e[0] == '0');
            ab = a ? atoi(a) : 0;
            if (!mode || ab > 0) fprintf(stderr, "[GPU] alpha-test analysis: %s\n", ab > 0 ? "A/B" : "off");
        }
        if (ab > 0) {
            const uint64_t now = gpu_now_us();
            int on;
            if (!t0) t0 = now;
            on = (((now - t0) / 1000000u / (uint64_t)ab) & 1u) == 0;
            if (on != mode) { mode = on; fprintf(stderr, "[GPU] alpha-test analysis %s from now (t=%.1f s)\n", on ? "on" : "off", now / 1e6); }
        }
        if (!mode) return 0;
    }
    r = gpu_atest_never_fails_x(use_rc);
#if !defined(__vita__)
    {   /* RECOMP_ATEST_VERIFY: run the plain analysis too and count where
         * the shortcuts disagree with it (lost proofs, and -- never
         * acceptable -- proofs it would not have given) */
        static int vf = -1;
        static uint32_t n, lost, extra;
        if (vf < 0) vf = getenv("RECOMP_ATEST_VERIFY") != NULL;
        if (vf && s_gpu.alpha_test) {
            int r2;
            uint32_t t = s_at_tested, sb = s_at_skip_blend, sp = s_at_skip_proof;
            s_at_reference = 1;
            r2 = gpu_atest_never_fails_x(use_rc);
            s_at_reference = 0;
            s_at_tested = t; s_at_skip_blend = sb; s_at_skip_proof = sp;
            n++;
            if (r2 && !r) lost++;
            if (r && !r2) {
                extra++;
                if (extra < 10) fprintf(stderr, "[ATEST] extra proof: vsh %d func %u ref %u\n",
                                        s_at_vsh ? (int)(s_at_vsh - s_vshs) : -1, s_gpu.alpha_func & 7, s_gpu.alpha_ref & 0xFF);
            }
            if ((n & 0xFFFF) == 0)
                fprintf(stderr, "[ATEST] verify: %u draws, %u proofs lost, %u extra\n", n, lost, extra);
        }
    }
#endif
    return r;
}

typedef struct { GpuVsh *v; GpuProg *f; GLuint prog; GpuLocs l; uint32_t const_gen; float *clast; } GpuPair;
#define GPU_MAX_PAIR 2048
static GpuPair s_pairs[GPU_MAX_PAIR];
static int s_npairs;

#define GPU_PAIR_HT 4096
static int16_t s_pair_ht[GPU_PAIR_HT];      /* index + 1 into s_pairs, by (v, f) */
/* build 130: the shaders of v and f when one was still compiling (nv2a_shc.inc): taken once done, and
 * waited for while many compiles are waiting (a level's first frame wants dozens) or once a draw has been
 * left out for RECOMP_SHC_MAXSKIP ms (build 131, 1000); otherwise 0, and the draw is left out */
static int gpu_shc_ready(struct GpuVsh *v, GpuProg *f)
{
    const int wait = (int)shc_pending() >= s_shc_burst;
    if (v && v->vs_job) v->vs = shc_take(GL_VERTEX_SHADER, &v->vs_job, wait || shc_overdue(v->vs_job));
    if (f && f->fs_job) f->fs = shc_take(GL_FRAGMENT_SHADER, &f->fs_job, wait || shc_overdue(f->fs_job));
    if ((v && v->vs_job) || (f && f->fs_job)) { s_shc_n_skip++; return 0; }
    return 1;
}

static GpuPair *gpu_pair_for(GpuVsh *v, GpuProg *f)
{
    GpuPair *pr;
    static GpuPair *last;                  /* build 100: the draw before's pair */
    if (last && last->v == v && last->f == f)
        return last;
    uint32_t slot = ((uint32_t)(v - s_vshs) * 2654435761u ^ (uint32_t)(f - s_progs) * 40503u) & (GPU_PAIR_HT - 1);
    while (s_pair_ht[slot]) {
        pr = &s_pairs[s_pair_ht[slot] - 1];
        if (pr->v == v && pr->f == f)
            return last = pr;
        slot = (slot + 1) & (GPU_PAIR_HT - 1);
    }
    if (s_npairs >= GPU_MAX_PAIR)
        return NULL;
    s_pair_ht[slot] = (int16_t)(s_npairs + 1);
    pr = &s_pairs[s_npairs++];
    pr->v = v;
    pr->f = f;
    pr->prog = gpu_link(v->vs, f->fs);
    pr->const_gen = 0xFFFFFFFFu;
    gpu_get_locs(pr->prog, &pr->l);
    return last = pr;
}

static uint16_t s_gidx[NV_MAX_INDICES * 2];

/* The vertex program's constants, as its c[] array holds them. Sent only
 * when they differ from what this program last had.
 * build 97: pr->clast is the program's copy (what it last sent). Only the constants in blocks of 8
 * written since that send (nv2a_vsh_const_blk_gen) are compared, and copied into it when they
 * differ, in one pass; the copy is what is sent. Before: every constant gathered into a temporary,
 * the whole of it compared with the copy, copied again and sent from the temporary -- 3 KB four
 * times a draw for a program that reads all 192 (the indexed ones). */
static inline int gpu_c4_update(float *dst, const float *src)
{
    uint32_t a[4], b[4];
    memcpy(a, dst, 16);
    memcpy(b, src, 16);
    if (!((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3])))
        return 0;
    memcpy(dst, b, 16);
    return 1;
}
static void gpu_vsh_constants_upload(GpuPair *pr)
{
    const GpuVsh *v = pr->v;
    const float *all;
    const uint32_t *bg;
    uint32_t g = nv2a_vsh_const_gen(), pg = pr->const_gen;
    int n, i, diff = 0, every;
    if (pr->l.u_c < 0 || pg == g)
        return;
    pr->const_gen = g;
    all = nv2a_vsh_constants();
    n = v->ncon < 0 ? 192 : v->ncon;
    if (!n)
        return;
    if (!pr->clast) {
        pr->clast = (float *)malloc(sizeof(float) * 4 * (size_t)n);
        if (!pr->clast) {
            static float tmp[192 * 4];
            if (v->ncon < 0) { glUniform4fv(pr->l.u_c, n, all); return; }
            for (i = 0; i < n; i++)
                memcpy(&tmp[i * 4], &all[v->con[i] * 4], sizeof(float) * 4);
            glUniform4fv(pr->l.u_c, n, tmp);
            return;
        }
        if (v->ncon < 0)
            memcpy(pr->clast, all, sizeof(float) * 4 * 192);
        else
            for (i = 0; i < n; i++)
                memcpy(&pr->clast[i * 4], &all[v->con[i] * 4], sizeof(float) * 4);
        glUniform4fv(pr->l.u_c, n, pr->clast);
        return;
    }
    bg = nv2a_vsh_const_blk_gen();
    /* a copy from long ago (generations wrap): compare everything */
    every = pg == 0xFFFFFFFFu || g - pg >= 0x40000000u;
#define CBLK_NEW(b) (every || (int32_t)(bg[b] - pg) > 0)
    if (v->ncon < 0) {
        int b, c;
        for (b = 0; b < 192 / 8; b++)
            if (CBLK_NEW(b))
                for (c = b * 8; c < b * 8 + 8; c++)
                    diff |= gpu_c4_update(&pr->clast[c * 4], &all[c * 4]);
    } else {
        for (i = 0; i < n; i++) {
            const int k = v->con[i];
            if (CBLK_NEW(k >> 3))
                diff |= gpu_c4_update(&pr->clast[i * 4], &all[k * 4]);
        }
    }
#undef CBLK_NEW
#if !defined(__vita__)
    {   /* desktop: the copy must now hold exactly what the program reads (RECOMP_CONST_VERIFY=1) */
        static int vf = -1;
        static uint32_t bad, checked;
        if (vf < 0) vf = getenv("RECOMP_CONST_VERIFY") != NULL;
        if (vf) {
            for (i = 0; i < n; i++) {
                const int k = v->ncon < 0 ? i : v->con[i];
                if (memcmp(&pr->clast[i * 4], &all[k * 4], 16) && bad++ < 20)
                    fprintf(stderr, "[CVERIFY] pair %d constant %d differs after the update\n", (int)(pr - s_pairs), k);
            }
            if ((++checked & 0x3FFFu) == 0)
                fprintf(stderr, "[CVERIFY] %u uploads checked, %u constants wrong\n", checked, bad);
        }
    }
#endif
    if (diff)
        glUniform4fv(pr->l.u_c, n, pr->clast);
}

/* Vertex data for one draw, gathered into a single interleaved buffer: only
 * the attributes the program reads, only the vertices the indices reach
 * (rebased to start at 0), each attribute at its own size. The title's
 * arrays come from several streams with wide strides; handed to vitaGL as
 * they are, each attribute was copied whole-stride from vertex 0 to the
 * highest index -- several MB a frame -- and its "one interleaved buffer"
 * guess got multi-stream layouts wrong (the spiky world of builds 6-7).
 * One stream-draw buffer in the GPU's scratch ring needs no further copy. */
static uint8_t *s_vpack;
static size_t s_vpack_cap;
static GLuint s_vbo, s_ibo;

typedef struct {
    const uint8_t *src;
    uint32_t sstride, bytes, off;
    GLenum type;
    GLint size;
    GLboolean norm;
    int cmp;
    uint32_t sbytes;     /* bytes read per vertex when the attribute is widened */
} GpuPackAttr;

#if defined(__vita__)
/* One vertex array object per packed layout, its attribute pointers set
 * once. Re-pointing the default VAO for every draw made vitaGL treat each
 * draw as a new layout and re-patch the vertex program; a VAO that never
 * changes lets its layout cache hit. */
typedef struct { uint32_t key[17]; GLuint vao; } GpuVao;
#define GPU_MAX_VAO 256
static GpuVao s_vaos[GPU_MAX_VAO];
static int s_nvaos;
#define GPU_VAO_SLOTS 1024
static int16_t s_vao_slot[GPU_VAO_SLOTS];
#endif

/* ---- static vertex data cache --------------------------------------------
 *
 * Most of what a frame draws is the same vertex buffers at the same guest
 * addresses as the frame before. Each draw's packed vertices are kept in a
 * GPU-visible arena keyed by where they came from (attribute addresses,
 * formats, vertex range), checked each use against a few sampled vertices,
 * and reused without being repacked or copied. On the Vita that removed
 * ~50 ms a frame of uncached memory writes. Data that changes between uses
 * is marked dynamic after a few misses and repacked every draw instead.
 * The arena is a ring: allocation evicts the oldest entries, never one the
 * GPU may still be reading (used in the last few frames). */
typedef struct {
    uint32_t key[5];          /* layout hash, first attribute address, nv, pstride, na */
    uint32_t check;           /* sampled content hash of the copy */
    int32_t rec;              /* its arena record, -1 = none */
    uint32_t last_frame;
    uint8_t used, dyn;
    uint8_t stable;           /* build 96: uses in a row whose sampled check matched */
    uint32_t check2;          /* build 115: index entries -- the second half of their content hash */
    uint16_t imin, imax;      /*   and the index range (the copy is rebased by imin) */
} VcEntry;
/* build 96 (RECOMP_GPU_VC_STAGGER, default 1): an entry whose sampled vertices matched 16 uses in a row
 * is sampled on every fourth frame only (staggered by slot), as textures are: the samples are cache
 * misses in the title's vertex buffers, ~5 a draw per attribute. RECOMP_GPU_VC_STAGGER_AB=<s>: on and
 * off every s seconds ([FPS] "vertex cache checks:" says which). s_vc_stagger: near the top. */
typedef struct {              /* one arena allocation, in allocation order */
    uint32_t off, bytes, last_frame;
    int32_t entry;            /* -1 once the entry moved on */
} VcRec;
#define VC_SLOTS 8192
#define VC_RECS 32768
static VcEntry s_vc[VC_SLOTS];
static VcRec s_vc_rec[VC_RECS];
static uint8_t *s_vc_arena;
static uint32_t s_vc_size;

static uint32_t vc_fnv(uint32_t h, const uint8_t *p, uint32_t n)
{
    /* a word at a time (FNV-style mixing): this runs for every attribute of
     * every draw, and a byte at a time was a visible share of the GPU thread */
    while (n >= 4) {
        uint32_t w;
        memcpy(&w, p, 4);
        h = (h ^ w) * 16777619u;
        h ^= h >> 13;
        p += 4; n -= 4;
    }
    while (n--) h = (h ^ *p++) * 16777619u;
    return h;
}

static void vc_init(void)
{
    const char *e = getenv("RECOMP_GPU_VCACHE");
    s_vc_on = e ? atoi(e) != 0 : 1;
    {
        const char *d = getenv("RECOMP_GPU_VDIRECT");
        s_vdirect = !(d && d[0] == '0');
    }
    if (!s_vc_on)
        return;
    s_vc_size = 16u << 20;
    {   /* RECOMP_GPU_VCACHE_MB: arena size (testing the ring under pressure) */
        const char *m = getenv("RECOMP_GPU_VCACHE_MB");
        if (m && atoi(m) > 0 && atoi(m) <= 64) s_vc_size = (uint32_t)atoi(m) << 20;
    }
#if defined(__vita__)
    s_vc_arena = (uint8_t *)vglAlloc(s_vc_size, VGL_MEM_VRAM);
    if (!s_vc_arena) s_vc_arena = (uint8_t *)vglAlloc(s_vc_size, VGL_MEM_RAM);
#else
    s_vc_arena = (uint8_t *)malloc(s_vc_size);
#endif
    if (!s_vc_arena) { s_vc_on = 0; return; }
    fprintf(stderr, "  [GPU] static vertex cache: %u MB\n", s_vc_size >> 20);
}

/* The record at the front of the queue -- the next one in arena order from
 * the allocation point -- leaves it: a stale one (not drawn in the last
 * few frames, so the GPU is done with it) is retired; one still in use
 * stays where it is in the arena and goes to the back of the queue, the
 * allocation point moving past it. Records stay in arena order from the
 * allocation point either way.
 *
 * Retiring only, as before, stopped the ring at the first record still
 * in use: data drawn every frame (Crypto, the HUD, the sky) sat in front
 * of the allocation point for good, and once the ring had gone round once
 * nothing new was cached again -- after the first area of a level every
 * new mesh was repacked for every draw it made (half the draws of a frame
 * on the Vita). */
static void vc_front_leave(uint32_t *off)
{
    VcRec *r = &s_vc_rec[s_vc_rec_head];
    uint32_t i = s_vc_rec_head;
    if (s_gpu_frame - r->last_frame < 6) {     /* GPU may still read it (6: the GL thread is up to a frame behind) */
        uint32_t j = (s_vc_rec_head + s_vc_rec_n) % VC_RECS;     /* the back: free since n < VC_RECS */
        s_vc_rec[j] = *r;
        if (r->entry >= 0 && s_vc[r->entry].rec == (int32_t)i)
            s_vc[r->entry].rec = (int32_t)j;
        *off = r->off + r->bytes;
    } else {
        if (r->entry >= 0 && s_vc[r->entry].rec == (int32_t)i)
            s_vc[r->entry].rec = -1;
        s_vc_rec_n--;
    }
    s_vc_rec_head = (s_vc_rec_head + 1) % VC_RECS;
}

static uint8_t *vc_alloc(VcEntry *e, uint32_t bytes)
{
    uint32_t off, ri, moved = 0, n0;
    bytes = (bytes + 15u) & ~15u;
    if (bytes > s_vc_size / 8)
        return NULL;
    if (s_vc_rec_n >= VC_RECS - 1) {
        /* Every record slot taken. This used to give up straight away --
         * and since records only ever leave while an allocation goes
         * round the ring, nothing was cached again for the rest of the
         * session (build 25 on the Vita: 300 draws a frame repacked).
         * Let the front go instead, as an allocation would: retired if
         * the GPU is done with it, otherwise to the back with the
         * allocation point moved past it. */
        uint32_t o = s_vc_head, tries = 0, n1 = s_vc_rec_n;
        s_vc_recs_full++;
        while (s_vc_rec_n >= VC_RECS - 1 && tries++ <= n1) {
            if (s_vc_rec[s_vc_rec_head].off < o) {
                /* the front is behind the allocation point: the ring
                 * wrapped, so everything up to the end is free */
                o = 0;
            }
            vc_front_leave(&o);
        }
        s_vc_head = o;
        if (s_vc_rec_n >= VC_RECS - 1)
            return NULL;
    }
    off = s_vc_head;
    n0 = s_vc_rec_n;
    /* s_vc_head follows every record that leaves the front, so the queue
     * stays in arena order from it even when this gives up part way */
    for (;;) {
        VcRec *r;
        if (moved > n0 + 1)                     /* gone all the way round: all in use */
            return NULL;
        if (off + bytes > s_vc_size) {
            /* too little room before the end: everything recorded there
             * leaves the front, then the ring starts again at 0 */
            while (s_vc_rec_n && s_vc_rec[s_vc_rec_head].off >= off) {
                uint32_t o = off;
                vc_front_leave(&o);
                if (o > off) s_vc_head = off = o;
                if (++moved > n0 + 1) return NULL;
            }
            s_vc_head = off = 0;
            continue;
        }
        if (!s_vc_rec_n)
            break;
        r = &s_vc_rec[s_vc_rec_head];
        if (r->off >= off + bytes || r->off + r->bytes <= off)
            break;                              /* the front record is clear of it */
        vc_front_leave(&off);
        s_vc_head = off;
        moved++;
    }
    s_vc_head = off + bytes;
    ri = (s_vc_rec_head + s_vc_rec_n) % VC_RECS;
    s_vc_rec[ri].off = off;
    s_vc_rec[ri].bytes = bytes;
    s_vc_rec[ri].last_frame = s_gpu_frame;
    s_vc_rec[ri].entry = (int32_t)(e - s_vc);
    s_vc_rec_n++;
    if (e->rec >= 0 && s_vc_rec[e->rec].entry == (int32_t)(e - s_vc))
        s_vc_rec[e->rec].entry = -1;            /* the old copy is orphaned */
    e->rec = (int32_t)ri;
    return s_vc_arena + off;
}

/* ---- build 115: index cache ------------------------------------------------
 * A draw whose indices are one IDXREF run (D3D's DrawIndexedVertices: an address in the title's
 * index buffer and a count) keeps its rebased copy in the vertex cache's arena, keyed by that address
 * and count, and checked each use against a hash of the whole run (any one changed index always
 * changes it): no copy into the draw's own index array, no range scan, no rebase, no copy into the GL
 * queue and none by vitaGL -- the Vita's element buffer is pointed at the arena copy. A run that
 * changes between uses three times is left uncached. RECOMP_GPU_ICACHE=0 turns it off. */
#if defined(__vita__)
static GLuint s_ibc;                  /* the element buffer pointed at a cached copy */
#endif
static void ic_hash(const uint16_t *p, uint32_t n, uint32_t *h1, uint32_t *h2)
{
    /* four lanes of h = (h ^ w) * K over 32-bit words (each step a bijection in h and in w) */
    uint32_t i = 0, nw = n >> 1, a0 = 0x811C9DC5u ^ n, a1 = 0x01000193u, a2 = 0x9E3779B9u, a3 = 0x85EBCA6Bu ^ n;
    const uint32_t K = 0x01000193u;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    {
        uint32x4_t h = { a0, a1, a2, a3 };
        const uint32x4_t k = vdupq_n_u32(K);
        for (; i + 8u <= nw; i += 8u) {
            const uint32x4_t w0 = vld1q_u32((const uint32_t *)p + i), w1 = vld1q_u32((const uint32_t *)p + i + 4);
            h = vmulq_u32(veorq_u32(h, w0), k);
            h = vmulq_u32(veorq_u32(h, w1), k);
        }
        a0 = vgetq_lane_u32(h, 0); a1 = vgetq_lane_u32(h, 1); a2 = vgetq_lane_u32(h, 2); a3 = vgetq_lane_u32(h, 3);
    }
#else
    for (; i + 8u <= nw; i += 8u) {
        const uint32_t *w = (const uint32_t *)p + i;
        a0 = (a0 ^ w[0]) * K; a1 = (a1 ^ w[1]) * K; a2 = (a2 ^ w[2]) * K; a3 = (a3 ^ w[3]) * K;
        a0 = (a0 ^ w[4]) * K; a1 = (a1 ^ w[5]) * K; a2 = (a2 ^ w[6]) * K; a3 = (a3 ^ w[7]) * K;
    }
#endif
    for (; i < nw; i++) a0 = (a0 ^ ((const uint32_t *)p)[i]) * K;
    if (n & 1u) a1 = (a1 ^ p[n - 1]) * K;
    a0 ^= a0 >> 15; a1 ^= a1 >> 13; a2 ^= a2 >> 16; a3 ^= a3 >> 14;
    *h1 = a0 ^ (a2 * 0x27D4EB2Du);
    *h2 = a1 ^ (a3 * 0x165667B1u);
}

static void gpu_pack_attr(uint8_t *dst, uint32_t dstride, const GpuPackAttr *pa, uint32_t nv)
{
    const uint8_t *sp = pa->src;
    uint8_t *dp = dst + pa->off;
    uint32_t k;
    if (pa->cmp) {                                   /* packed 11:11:10 -> float3 */
        for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) {
            uint32_t w;
            float f[3];
            memcpy(&w, sp, 4);
            f[0] = (float)((int32_t)(w << 21) >> 21) / 1023.0f;
            f[1] = (float)((int32_t)(w << 10) >> 21) / 1023.0f;
            f[2] = (float)((int32_t)w >> 22) / 511.0f;
            memcpy(dp, f, 12);
        }
        return;
    }
    if (pa->sbytes && pa->sbytes != pa->bytes) {      /* widen: copy, then fill */
        uint8_t fill[8];
        uint32_t sb = pa->sbytes, nb = pa->bytes;
        memset(fill, 0, sizeof fill);
        if (pa->type == GL_UNSIGNED_BYTE) fill[3] = 0xFF;                    /* w = 1.0 */
        else if (pa->norm) { fill[6] = 0xFF; fill[7] = 0x7F; }               /* w = 32767 -> 1.0 */
        else fill[6] = 1;                                                    /* w = 1 */
        for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) {
            memcpy(dp, fill, nb);
            memcpy(dp, sp, sb);
        }
        return;
    }
#define PACK_PF() __builtin_prefetch((const void *)(sp + 8u * pa->sstride))
    switch (pa->bytes) {
    case 4:  for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) { PACK_PF(); memcpy(dp, sp, 4); }  break;
    case 8:  for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) { PACK_PF(); memcpy(dp, sp, 8); }  break;
    case 12: for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) { PACK_PF(); memcpy(dp, sp, 12); } break;
    case 16: for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) { PACK_PF(); memcpy(dp, sp, 16); } break;
    default: for (k = 0; k < nv; k++, sp += pa->sstride, dp += dstride) memcpy(dp, sp, pa->bytes); break;
    }
#undef PACK_PF
}

/* Draw the current program batch with its vertex program on the GPU.
 * Returns 0 to fall back to the CPU path. */
/* build 121, RECOMP_PROBE=<vertex program hash, hex>[:<every s, default 15>] (both platforms; needs
 * RECOMP_GPU_DBGVIEW on for the debug outputs, e.g. RECOMP_GPU_DBGVIEW=60 RECOMP_GPU_DBGVIEW_MODES=0):
 * right after a draw of that vertex program, the same draw again into a scratch target of the render
 * target's size, with no depth, stencil, blending or scissor, once per debug output -- the picture,
 * v_d0, texture 0, texture 1, r1 and the fog factor -- each read back and averaged over the pixels the
 * draw covered: "[PROBE]" numbers the Vita and the desktop can be compared by, for one draw with the
 * same inputs (the player looks dark on the Vita only). */
static uint32_t s_probe_hash;        /* (the one being probed, for the log) */
static const GpuVsh *s_probe_vp;      /* (and its program: the constants it reads) */
static uint32_t s_probe_hh[4], s_probe_t[4], s_probe_nidx[4];   /* hash@t0#indices */   /* RECOMP_PROBE=hash[@t0][,hash[@t0]...][:every] */
static int s_probe_nh;
static int s_probe_every = -2;
static uint64_t s_probe_next[4];
static GLuint s_probe_fbo, s_probe_tex;
static int s_probe_w, s_probe_h;
static uint8_t *s_probe_px;
static double s_probe_sum[8][4];
static uint32_t s_probe_n[8];
static uint8_t *s_probe_mask;
static const int s_probe_modes[8] = { 1, 0, 3, 7, 8, 9, 1, 2 };  /* the last two: a VS register in v_d0 (xyz, length) */
static int s_probe_vreg = -2;           /* RECOMP_PROBE_VREG: 0-11 = R0-R11, 12 = input 1 (the normal) */
static int gpu_probe_want(const GpuVsh *v)
{
    if (s_probe_every == -2) {
        const char *e = getenv("RECOMP_PROBE");
        s_probe_every = -1;
        if (e && s_dbg_period > 0) {
            const char *c = strchr(e, ':');
            int i;
            s_probe_every = c ? atoi(c + 1) : 15;
            if (s_probe_every < 1) s_probe_every = 1;
            while (*e && *e != ':' && s_probe_nh < 4) {
                char *end;
                s_probe_hh[s_probe_nh] = (uint32_t)strtoul(e, &end, 16);
                s_probe_t[s_probe_nh] = *end == '@' ? (uint32_t)strtoul(end + 1, &end, 16) : 0;
                s_probe_nidx[s_probe_nh] = *end == '#' ? (uint32_t)strtoul(end + 1, &end, 10) : 0;
                s_probe_nh++;
                e = end;
                if (*e == ',') e++; else break;
            }
            for (i = 0; i < 4; i++) s_probe_next[i] = gpu_now_us() + 30000000u;
        }
    }
    if (s_probe_every < 0) return 0;
    {
        int i;
        for (i = 0; i < s_probe_nh; i++) {
            if (!s_probe_hh[i] && !s_probe_t[i]) continue;                  /* (0 alone: none) */
            if ((s_probe_hh[i] && v->hash != s_probe_hh[i]) || (s_probe_t[i] && s_gpu.texs[0].offset != s_probe_t[i])) continue;
            if (s_probe_nidx[i] && s_gpu.idx_count != s_probe_nidx[i]) continue;
            if (gpu_now_us() < s_probe_next[i]) return 0;
            s_probe_next[i] = gpu_now_us() + (uint64_t)s_probe_every * 1000000u;
            s_probe_hash = v->hash; s_probe_vp = v;
            s_probe_flipdump = 1;
            return 1;
        }
    }
    return 0;
}
static void gpu_probe_begin(const GpuRT *rt, const GpuPair *pr, int k)
{
    const int w = rt->tw, h = rt->th;
    if (k == 0 && (!s_probe_fbo || s_probe_w != w || s_probe_h != h)) {
        if (!s_probe_fbo) { glGenFramebuffers(1, &s_probe_fbo); glGenTextures(1, &s_probe_tex); }
        glActiveTexture(GL_TEXTURE0 + 7);      /* (not a unit the draw samples) */
        glBindTexture(GL_TEXTURE_2D, s_probe_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, s_probe_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_probe_tex, 0);
        glActiveTexture(GL_TEXTURE0);
        gpu_tb_forget();
        free(s_probe_px); free(s_probe_mask);
        s_probe_px = (uint8_t *)malloc((size_t)w * h * 4);
        s_probe_mask = (uint8_t *)malloc((size_t)w * h);
        s_probe_w = w; s_probe_h = h;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s_probe_fbo);
    glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND); glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    if (pr->l.u_dbg >= 0) glUniform1f(pr->l.u_dbg, (float)s_probe_modes[k]);
    if (pr->l.u_vdbg >= 0) {
        float vv[4] = { 0, 0, 0, 0 };
        if (s_probe_vreg == -2) { const char *e = getenv("RECOMP_PROBE_VREG"); s_probe_vreg = e ? atoi(e) : 9; }
        if (k >= 6) vv[0] = (float)(s_probe_vreg + 1);
        glUniform4fv(pr->l.u_vdbg, 1, vv);
    }
}
static void gpu_probe_end(int k)
{
    const int n = s_probe_w * s_probe_h;
    int i;
    if (!s_probe_px) return;
    glReadPixels(0, 0, s_probe_w, s_probe_h, GL_RGBA, GL_UNSIGNED_BYTE, s_probe_px);
    s_probe_sum[k][0] = s_probe_sum[k][1] = s_probe_sum[k][2] = s_probe_sum[k][3] = 0; s_probe_n[k] = 0;
    for (i = 0; i < n; i++) {
        const uint8_t *q = s_probe_px + 4 * i;
        int in;
        if (k == 0) s_probe_mask[i] = q[3] != 0;          /* v_d0 view writes alpha 1 wherever drawn */
        in = s_probe_mask[i] != 0;
        if (!in) continue;
        s_probe_sum[k][0] += q[0]; s_probe_sum[k][1] += q[1]; s_probe_sum[k][2] += q[2]; s_probe_sum[k][3] += q[3];
        s_probe_n[k]++;
    }
}

#if !defined(__vita__)
/* Desktop debugging (RECOMP_WATCH_FILL=1): find in guest memory the 16 bytes a skinned draw's c54
 * came from (fill colour + the int in its w) and log every write to that word: the faulting host
 * address, relative to the binary's load base, for nm. One page is write-protected at a time; a
 * helper thread re-protects it 20 ms after each fault. */
#include <signal.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
static uintptr_t s_watch_addr, s_watch_page, s_watch_addr2, s_watch_page2;
static volatile int s_watch_armed;
static int s_watch_read;          /* RECOMP_WATCH_READ: every access within 16 bytes, reads too */
static struct sigaction s_watch_prev;
static uint32_t s_watch_hits;
/* Each write fault in the watched page(s): unprotect, remember the word, single-step the store
 * (TF), and in SIGTRAP compare the word: a change names the instruction that made it. */
static __thread uint32_t s_watch_old, s_watch_stepping;
static __thread uintptr_t s_watch_rip;
static __thread void *s_watch_bt[8];
static __thread int s_watch_nbt;
static void watch_protect(int prot)
{
    mprotect((void *)s_watch_page, 4096, prot);
    if (s_watch_page2) mprotect((void *)s_watch_page2, 4096, prot);
}
static void watch_trap(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    (void)sig; (void)si;
    if (!s_watch_stepping) return;
    s_watch_stepping = 0;
    uc->uc_mcontext.gregs[REG_EFL] &= ~0x100;
    if (s_watch_read) { watch_protect(PROT_NONE); return; }
    {
        uint32_t now = *(volatile uint32_t *)s_watch_addr;
        if (now != s_watch_old && s_watch_hits < 300) {
            Dl_info di;
            int i;
            s_watch_hits++;
            fprintf(stderr, "[WATCH] %08X -> %08X", s_watch_old, now);
            if (dladdr((void *)s_watch_rip, &di))
                fprintf(stderr, " at rip off %lx (%s)", (unsigned long)(s_watch_rip - (uintptr_t)di.dli_fbase), di.dli_sname ? di.dli_sname : "?");
            for (i = 2; i < s_watch_nbt; i++)
                if (dladdr(s_watch_bt[i], &di))
                    fprintf(stderr, " <- %lx", (unsigned long)((uintptr_t)s_watch_bt[i] - (uintptr_t)di.dli_fbase));
            fprintf(stderr, "\n");
        }
    }
    watch_protect(PROT_READ);
}
static void watch_handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    uintptr_t a = (uintptr_t)si->si_addr;
    if ((s_watch_page && a >= s_watch_page && a < s_watch_page + 4096) ||
        (s_watch_page2 && a >= s_watch_page2 && a < s_watch_page2 + 4096)) {
        watch_protect(PROT_READ | PROT_WRITE);
        s_watch_old = *(volatile uint32_t *)s_watch_addr;
        s_watch_rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
        s_watch_nbt = backtrace(s_watch_bt, 8);
        if (s_watch_read && ((a >= s_watch_addr - 16 && a < s_watch_addr + 16) ||
                             (s_watch_addr2 && a >= s_watch_addr2 - 16 && a < s_watch_addr2 + 16))) {
            static uintptr_t seen[64][2]; static int ns;
            const uintptr_t k1 = s_watch_rip, k2 = s_watch_nbt > 3 ? (uintptr_t)s_watch_bt[3] : 0;
            int i;
            for (i = 0; i < ns && !(seen[i][0] == k1 && seen[i][1] == k2); i++) ;
            if (i == ns && ns < 64) {
                Dl_info di;
                seen[ns][0] = k1; seen[ns][1] = k2; ns++;
                fprintf(stderr, "[WATCH] access +%d (word %08X)", (int)((a >= s_watch_addr - 16 && a < s_watch_addr + 16) ? (intptr_t)(a - s_watch_addr) : (intptr_t)(a - s_watch_addr2)), s_watch_old);
                if (dladdr((void *)s_watch_rip, &di))
                    fprintf(stderr, " at rip off %lx (%s)", (unsigned long)(s_watch_rip - (uintptr_t)di.dli_fbase), di.dli_sname ? di.dli_sname : "?");
                for (i = 2; i < s_watch_nbt; i++)
                    if (dladdr(s_watch_bt[i], &di))
                        fprintf(stderr, " <- %lx", (unsigned long)((uintptr_t)s_watch_bt[i] - (uintptr_t)di.dli_fbase));
                fprintf(stderr, "\n");
            }
        }
        s_watch_stepping = 1;
        uc->uc_mcontext.gregs[REG_EFL] |= 0x100;
        return;
    }
    if (s_watch_prev.sa_flags & SA_SIGINFO) s_watch_prev.sa_sigaction(sig, si, ucv);
    else if (s_watch_prev.sa_handler != SIG_DFL && s_watch_prev.sa_handler != SIG_IGN) s_watch_prev.sa_handler(sig);
    else { signal(sig, SIG_DFL); raise(sig); }
}
static void *watch_thread(void *arg)
{
    (void)arg;
    for (;;) {
        struct timespec ts = { 0, 20000000 };
        nanosleep(&ts, NULL);
        if (!s_watch_armed && s_watch_page) {
            struct sigaction st;
            memset(&st, 0, sizeof st);
            st.sa_sigaction = watch_trap;
            st.sa_flags = SA_SIGINFO;
            sigaction(SIGTRAP, &st, NULL);
            s_watch_armed = 1;
            if (mprotect((void *)s_watch_page, 4096, s_watch_read ? PROT_NONE : PROT_READ)) { static int e; if (!e++) perror("[WATCH] mprotect"); }
            if (s_watch_page2) mprotect((void *)s_watch_page2, 4096, s_watch_read ? PROT_NONE : PROT_READ);
        }
    }
    return NULL;
}
void nv2a_dbg_watch_arm(uint32_t va);
void nv2a_dbg_watch_read_arm(uint32_t va);
void nv2a_dbg_watch_read_arm(uint32_t va) { s_watch_read = 1; nv2a_dbg_watch_arm(va); }
void nv2a_dbg_watch_arm(uint32_t va)
{
    pthread_t th;
    struct sigaction sa;
    if (s_watch_page) return;
    s_watch_addr = (uintptr_t)XBOX_HOSTPTR(va);
    s_watch_page = s_watch_addr & ~(uintptr_t)4095;
    if ((va & 0xF0000000u) == 0x80000000u) {   /* the contiguous window's low alias too */
        s_watch_addr2 = (uintptr_t)XBOX_HOSTPTR(va & 0x0FFFFFFFu);
        s_watch_page2 = s_watch_addr2 & ~(uintptr_t)4095;
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = watch_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, &s_watch_prev);
    pthread_create(&th, NULL, watch_thread, NULL);
    fprintf(stderr, "[WATCH] watching va %08X\n", va);
}
static void watch_find_fill(const float *c54)
{
    static int done;
    uint32_t want[3], va;
    int found = 0;
    if (done || !getenv("RECOMP_WATCH_FILL")) return;
    {   /* only once the int in w has settled at 8 (the copy in memory may be a frame ahead) */
        uint32_t w; memcpy(&w, c54 + 3, 4);
        if (w != 8u) return;
    }
    done = 1;
    memcpy(want, c54, 12);
    for (va = 0x00010000u; va < 0x04000000u - 16; va += 4) {
        const uint32_t *q = (const uint32_t *)(const void *)XBOX_HOSTPTR(va);
        if (q[0] == want[0] && q[1] == want[1] && q[2] == want[2]) {
            int k;
            found++;
            fprintf(stderr, "[WATCH] c54 found at va %08X (w %u):", va, q[3]);
            for (k = -24; k < 24; k++) {
                const uint32_t *r = (const uint32_t *)(const void *)XBOX_HOSTPTR(va + 4 * k);
                float f; memcpy(&f, r, 4);
                fprintf(stderr, "%s%d:%g", k == -24 ? " " : " ", k, (r[0] < 0x100u) ? (double)r[0] : (double)f);
            }
            fprintf(stderr, "\n");
            if (found == 1 && q[3] < 0x100u) {
                pthread_t th;
                struct sigaction sa;
                s_watch_addr = (uintptr_t)(q + 3);
                s_watch_page = s_watch_addr & ~(uintptr_t)4095;
                memset(&sa, 0, sizeof sa);
                sa.sa_sigaction = watch_handler;
                sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
                sigaction(SIGSEGV, &sa, &s_watch_prev);
                pthread_create(&th, NULL, watch_thread, NULL);
                fprintf(stderr, "[WATCH] watching va %08X\n", va + 12);
            }
        }
    }
    if (!found) fprintf(stderr, "[WATCH] c54 %08X %08X %08X not in guest memory\n", want[0], want[1], want[2]);
}
/* RECOMP_WATCH_VEC=<constant index> (desktop, Dec 1): find that constant's x,y,z in guest memory at the
 * probed draw and watch the first copy's x for writes (who computes it) */
static void watch_find_vec(const float *all)
{
    static int done, ci = -2;
    uint32_t want[3], va;
    int found = 0;
    if (ci == -2) { const char *e = getenv("RECOMP_WATCH_VEC"); ci = e ? atoi(e) : -1; }
    if (done || ci < 0 || ci > 191) return;
    memcpy(want, all + ci * 4, 12);
    if (!want[0] && !want[1] && !want[2]) return;
    done = 1;
    for (va = 0x00010000u; va < 0x04000000u - 16; va += 4) {
        const uint32_t *q = (const uint32_t *)(const void *)XBOX_HOSTPTR(va);
        if (q[0] == want[0] && q[1] == want[1] && q[2] == want[2]) {
            found++;
            fprintf(stderr, "[WATCH] c%d found at va %08X\n", ci, va);
            if (found == 1) {
                pthread_t th;
                struct sigaction sa;
                s_watch_addr = (uintptr_t)q;
                s_watch_page = s_watch_addr & ~(uintptr_t)4095;
                memset(&sa, 0, sizeof sa);
                sa.sa_sigaction = watch_handler;
                sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
                sigaction(SIGSEGV, &sa, &s_watch_prev);
                pthread_create(&th, NULL, watch_thread, NULL);
                fprintf(stderr, "[WATCH] watching va %08X\n", va);
            }
        }
    }
    if (!found) fprintf(stderr, "[WATCH] c%d %08X %08X %08X not in guest memory\n", ci, want[0], want[1], want[2]);
}
#else
static void watch_find_fill(const float *c54) { (void)c54; }
static void watch_find_vec(const float *all) { (void)all; }
#endif
static void gpu_probe_finish(const GpuRT *rt, GpuPair *pr)
{
    static const char *const nm[6] = { "v_d0", "picture", "texture0", "texture1", "r1", "fog" };
    char line[640];
    int o = 0, k;
    o += snprintf(line + o, sizeof line - (size_t)o, "[PROBE] f%u hash %08X t0 %08X %d px:", s_gpu_frame, s_probe_hash,
                  s_gpu.texs[0].offset, (int)s_probe_n[0]);
    for (k = 0; k < 6; k++) {
        const double d = s_probe_n[k] ? 255.0 * s_probe_n[k] : 1.0;
        o += snprintf(line + o, sizeof line - (size_t)o, " %s %.3f %.3f %.3f%s", nm[k], s_probe_sum[k][0] / d,
                      s_probe_sum[k][1] / d, s_probe_sum[k][2] / d, k < 5 ? " |" : "");
    }
    if (pr->l.u_vdbg >= 0 && s_probe_n[6]) {
        const double d = 255.0 * s_probe_n[6];
        o += snprintf(line + o, sizeof line - (size_t)o, " | VS %s%d mean %.3f %.3f %.3f length %.3f",
                      s_probe_vreg == 12 ? "input " : "R", s_probe_vreg == 12 ? 1 : s_probe_vreg,
                      2.0 * s_probe_sum[6][0] / d - 1.0, 2.0 * s_probe_sum[6][1] / d - 1.0, 2.0 * s_probe_sum[6][2] / d - 1.0,
                      s_probe_n[7] ? 4.0 * s_probe_sum[7][0] / (255.0 * s_probe_n[7]) : -1.0);
        { float z[4] = { 0, 0, 0, 0 }; glUniform4fv(pr->l.u_vdbg, 1, z); }
    }
    fprintf(stderr, "%s\n", line);
    if (s_probe_vp && s_probe_vp->ncon < 0) {   /* the skinned programs' lighting constants (0-191 numbering) */
        static const int ci[26] = { 19, 20, 46, 47, 52, 53, 54, 55, 76, 77, 187, 190, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 48, 86, 87, 88 };
        const float *all = nv2a_vsh_constants();
        watch_find_fill(all + 54 * 4);
        watch_find_vec(all);
        char cl[1600];
        int co = 0, q;
        co += snprintf(cl + co, sizeof cl - (size_t)co, "[PROBE]   constants:");
        for (q = 0; q < 26; q++)
            co += snprintf(cl + co, sizeof cl - (size_t)co, " c%d=%.4g,%.4g,%.4g,%.4g", ci[q], all[ci[q] * 4],
                           all[ci[q] * 4 + 1], all[ci[q] * 4 + 2], all[ci[q] * 4 + 3]);
        fprintf(stderr, "%s\n", cl);
        {
            const Nv2aCombiner *rc = &s_gpu.rc;
            int q2;
            fprintf(stderr, "[PROBE]   combiner: control %08X stages %08X final %08X %08X fc %08X %08X\n",
                    rc->control, rc->stage_program, rc->final0, rc->final1, rc->final_c0, rc->final_c1);
            for (q2 = 0; q2 < 8 && q2 < (int)(rc->control & 0xF); q2++)
                fprintf(stderr, "[PROBE]   stage %d: color icw %08X ocw %08X | alpha icw %08X ocw %08X | f0 %08X f1 %08X\n",
                        q2, rc->color_icw[q2], rc->color_ocw[q2], rc->alpha_icw[q2], rc->alpha_ocw[q2], rc->factor0[q2], rc->factor1[q2]);
        }
    }
    {   /* RECOMP_PROBE_DUMP=<prefix>: the probed draw's picture (pass 1) as a BMP, to see what was probed */
        static const char *pd = (const char *)-1;
        if (pd == (const char *)-1) pd = getenv("RECOMP_PROBE_DUMP");
        if (pd && s_probe_px) {
            static int seq;
            char path[512];
            FILE *f;
            snprintf(path, sizeof path, "%s%03d_%08X.ppm", pd, seq++, s_probe_hash);
            f = fopen(path, "wb");
            if (f) {
                int y, x;
                fprintf(f, "P6\n%d %d\n255\n", s_probe_w, s_probe_h);
                for (y = 0; y < s_probe_h; y++)
                    for (x = 0; x < s_probe_w; x++) {
                        const uint8_t m = s_probe_mask[y * s_probe_w + x] ? 255 : 0;
                        const uint8_t c[3] = { m, (uint8_t)(m / 2), m };
                        fwrite(c, 1, 3, f);
                    }
                fclose(f);
            }
        }
    }
    if (s_probe_n[0] && s_probe_n[0] < (uint32_t)(s_probe_w * s_probe_h / 4) && s_probe_fframe != s_gpu_frame) {
        if (!s_probe_fmask) s_probe_fmask = (uint8_t *)malloc((size_t)s_probe_w * s_probe_h);
        if (s_probe_fmask) {
            memcpy(s_probe_fmask, s_probe_mask, (size_t)s_probe_w * s_probe_h);
            s_probe_fframe = s_gpu_frame; s_probe_fhash = s_probe_hash; s_probe_ft0 = s_gpu.texs[0].offset;
            for (k = 0; k < 3; k++) s_probe_fpic[k] = s_probe_n[1] ? s_probe_sum[1][k] / (255.0 * s_probe_n[1]) : 0.0;
            s_probe_final = 1; s_probe_final_fbo = rt->fbo;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
    glClearColor(0, 0, 0, 1);
    if (pr->l.u_dbg >= 0) { glUniform1f(pr->l.u_dbg, 0.0f); pr->l.dbg_last = 0.0f; }
    gpu_state_forget();
}
/* build 122: at the frame's end (the flip), the same pixels of the render target the probed draw went
 * to -- with all that came after it (shadow volumes, effects, whatever covers it) -- averaged */
static void gpu_probe_final_read(GpuRT *rt)
{
    const int n = s_probe_w * s_probe_h;
    double sm[3] = { 0, 0, 0 };
    uint32_t c = 0;
    int i;
    s_probe_final = 0;
    if (!s_probe_px || !s_probe_fmask || rt->fbo != s_probe_final_fbo || rt->tw != s_probe_w || rt->th != s_probe_h) {
        fprintf(stderr, "[PROBE] final: the flipped target is another one (fbo %u, probed %u)\n", rt->fbo, s_probe_final_fbo);
        return;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
    s_cur_fbo = rt->fbo;
    glReadPixels(0, 0, s_probe_w, s_probe_h, GL_RGBA, GL_UNSIGNED_BYTE, s_probe_px);
    {   double a = 0; for (i = 0; i < n; i++) a += s_probe_px[4 * i + 1];
        fprintf(stderr, "[PROBE] final: whole target %dx%d mean green %.3f (rt %dx%d, cw %d ch %d)\n", s_probe_w, s_probe_h,
                a / (255.0 * n), rt->tw, rt->th, rt->cw, rt->ch); }
    for (i = 0; i < n; i++) {
        if (!s_probe_fmask[i]) continue;
        sm[0] += s_probe_px[4 * i]; sm[1] += s_probe_px[4 * i + 1]; sm[2] += s_probe_px[4 * i + 2]; c++;
    }
    if (c) fprintf(stderr, "[PROBE] final f%u: hash %08X t0 %08X drew %.3f %.3f %.3f; at the flip the frame there %.3f %.3f %.3f (%u px)\n",
                   s_gpu_frame, s_probe_fhash, s_probe_ft0, s_probe_fpic[0], s_probe_fpic[1], s_probe_fpic[2],
                   sm[0] / (255.0 * c), sm[1] / (255.0 * c), sm[2] / (255.0 * c), c);
}
/* build 122, RECOMP_PROBE_POINT=fx,fy (fractions of the target, y from the top; needs RECOMP_PROBE set,
 * e.g. RECOMP_PROBE=0): one frame every RECOMP_PROBE's period, every draw ending in the characters' final
 * combiner (130E0300) that covers that point of the screen -- where the player stands -- is probed */
static int s_probe_pt = -2;
static float s_probe_fx, s_probe_fy;
static uint32_t s_probe_pt_frame = 0xFFFFFFFFu;
static uint64_t s_probe_pt_next;
static int gpu_probe_pt_on(const GpuVsh *v)
{
    if (s_probe_pt == -2) {
        const char *e = getenv("RECOMP_PROBE_POINT");
        s_probe_pt = -1;
        if (e && s_dbg_period > 0 && strchr(e, ',')) {
            s_probe_fx = (float)atof(e); s_probe_fy = (float)atof(strchr(e, ',') + 1);
            s_probe_pt = 1;
            s_probe_pt_next = gpu_now_us() + 30000000u;
        }
    }
    if (s_probe_pt < 0 || s_gpu.rc.final0 != 0x130E0300u) return 0;
    if (s_probe_pt_frame != s_gpu_frame && gpu_now_us() >= s_probe_pt_next) {
        s_probe_pt_frame = s_gpu_frame;
        s_probe_pt_next = gpu_now_us() + (uint64_t)(s_probe_every > 0 ? s_probe_every : 15) * 1000000u;
        fprintf(stderr, "[PROBE] point %.2f,%.2f: frame %u\n", s_probe_fx, s_probe_fy, s_gpu_frame);
    }
    if (s_probe_pt_frame != s_gpu_frame) return 0;
    s_probe_hash = v->hash; s_probe_vp = v;
    return 1;
}
static int gpu_probe_covers(void)
{
    uint8_t box[9 * 9 * 4];
    const int x = (int)(s_probe_fx * s_probe_w) - 4, y = (int)(s_probe_fy * s_probe_h) - 4;
    int i;
    if (x < 0 || y < 0 || x + 9 > s_probe_w || y + 9 > s_probe_h) return 0;
    glReadPixels(x, y, 9, 9, GL_RGBA, GL_UNSIGNED_BYTE, box);
    for (i = 0; i < 81; i++) if (box[4 * i + 3]) return 1;
    return 0;
}
static void gpu_probe_restore(const GpuRT *rt, GpuPair *pr)
{
    glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
    glClearColor(0, 0, 0, 1);
    if (pr->l.u_dbg >= 0) { glUniform1f(pr->l.u_dbg, 0.0f); pr->l.dbg_last = 0.0f; }
    if (pr->l.u_vdbg >= 0) { float z[4] = { 0, 0, 0, 0 }; glUniform4fv(pr->l.u_vdbg, 1, z); }
    gpu_state_forget();
}
#define GPU_PROBE(stmt) do { \
        int pall_ = 0; \
        if (s_probe_every == -1) break; \
        if (gpu_probe_want(v)) pall_ = 1; \
        else if (s_probe_pt != -1 && gpu_probe_pt_on(v)) { \
            gpu_probe_begin(rt, pr, 0); stmt; \
            if (gpu_probe_covers()) pall_ = 1; else gpu_probe_restore(rt, pr); \
        } \
        if (pall_) { \
            int pk_; \
            for (pk_ = 0; pk_ < 8; pk_++) { gpu_probe_begin(rt, pr, pk_); stmt; gpu_probe_end(pk_); } \
            gpu_probe_finish(rt, pr); \
        } } while (0)

#if !defined(__vita__)
/* build 146, desktop: is reprojection a way to make in-between frames? RECOMP_REPRO_LOG=1: each frame, the
 * largest draw into a screen-sized target whose program is not skinned (c[] not indexed): 16 of its vertices
 * through the CPU vertex program (transform_vertex: screen x, y, z and clip w), logged at the flip as
 * "[REPRO] f<frame> key <program>/<vertex buffer>/<indices> x y z w x y z w ..." -- the camera's move between
 * frames is fitted offline from the same key's points (tools/repro_fit.py). RECOMP_REPRO_DUMP=<prefix>,<from>,
 * <count>: from frame <from>, <count> frames of the main target's colour and depth as they are when the main
 * scene ends (the first draw into a small target after it), raw: <prefix>c<frame>.bin / d<frame>.bin, each
 * with a 3-word header (width, height, bytes per pixel). */
static struct { uint32_t frame, key[3], have; float score, p[16][4]; } s_rp;
static int s_rp_on = -1;
static uint32_t s_rp_dfrom, s_rp_dn, s_rp_dumped = 0xFFFFFFFFu;
static char s_rp_pre[400];
static const GpuRT *s_rp_last;
static void gpu_repro_draw(const GpuVsh *v, const GpuRT *rt)
{
    uint32_t i, n = s_gpu.idx_count;
    if (s_rp_on < 0) {
        const char *e = getenv("RECOMP_REPRO_LOG"), *d = getenv("RECOMP_REPRO_DUMP");
        s_rp_on = (e && e[0] == '1') ? 1 : 0;
        if (d) {
            const char *c1 = strchr(d, ',');
            if (c1) {
                size_t l = (size_t)(c1 - d) < sizeof s_rp_pre - 1 ? (size_t)(c1 - d) : sizeof s_rp_pre - 1;
                memcpy(s_rp_pre, d, l); s_rp_pre[l] = 0;
                s_rp_dfrom = (uint32_t)atoi(c1 + 1);
                s_rp_dn = strchr(c1 + 1, ',') ? (uint32_t)atoi(strchr(c1 + 1, ',') + 1) : 1;
                s_rp_on |= 2;
            }
        }
    }
    if (s_rp_on && s_rp_on < 4) { fprintf(stderr, "[REPRO] on: mode %d, dumps of frames %u..%u to %s\n", s_rp_on, s_rp_dfrom, s_rp_dfrom + s_rp_dn, s_rp_pre); s_rp_on |= 4; }
    if (!s_rp_on) return;
    if ((s_rp_on & 2) && s_rp_last && rs_screen(s_rp_last->w) && !rs_screen(rt->w) && s_gpu_frame % 500u == 0u) {
        static uint32_t lastp; if (lastp != s_gpu_frame) { lastp = s_gpu_frame; fprintf(stderr, "[REPRO] change to a small target at f%u (dumps %u..%u)\n", s_gpu_frame, s_rp_dfrom, s_rp_dfrom + s_rp_dn); }
    }
    if ((s_rp_on & 2) && s_rp_last && rs_screen(s_rp_last->w) && !rs_screen(rt->w) && s_rp_dumped != s_gpu_frame
        && s_gpu_frame >= s_rp_dfrom && s_gpu_frame < s_rp_dfrom + s_rp_dn) {
        const GpuRT *m = s_rp_last;
        const int w = m->tw, h = m->th;
        void *buf = malloc((size_t)w * h * 4);
        char path[512];
        FILE *f;
        uint32_t hd[3];
        s_rp_dumped = s_gpu_frame;
        fprintf(stderr, "[REPRO] dump f%u: %dx%d (%s)\n", s_gpu_frame, w, h, buf ? "ok" : "no memory");
        if (buf) {
            glBindFramebuffer(GL_FRAMEBUFFER, m->fbo);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, buf);
            snprintf(path, sizeof path, "%sc%05u.bin", s_rp_pre, s_gpu_frame);
            if ((f = fopen(path, "wb"))) { hd[0] = (uint32_t)w; hd[1] = (uint32_t)h; hd[2] = 4; fwrite(hd, 4, 3, f); fwrite(buf, 4, (size_t)w * h, f); fclose(f); }
            glReadPixels(0, 0, w, h, GL_DEPTH_COMPONENT, GL_FLOAT, buf);
            snprintf(path, sizeof path, "%sd%05u.bin", s_rp_pre, s_gpu_frame);
            if ((f = fopen(path, "wb"))) { hd[0] = (uint32_t)w; hd[1] = (uint32_t)h; hd[2] = 4; fwrite(hd, 4, 3, f); fwrite(buf, 4, (size_t)w * h, f); fclose(f); }
            free(buf);
            glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
            s_cur_fbo = rt->fbo;
        }
    }
    if (s_rp_last && s_rp_last != rt) {   /* (each kind of target change once, to see the frame's order) */
        static uint32_t seen[32]; static int ns;
        const uint32_t k = ((uint32_t)s_rp_last->w << 16) | (uint32_t)rt->w;
        int q;
        for (q = 0; q < ns && seen[q] != k; q++) ;
        if (q == ns && ns < 32) { seen[ns++] = k; fprintf(stderr, "[REPRO] target change %dx%d -> %dx%d (frame %u)\n", s_rp_last->w, s_rp_last->h, rt->w, rt->h, s_gpu_frame); }
    }
    s_rp_last = rt;
    if (!(s_rp_on & 1) || !rs_screen(rt->w) || !v || v->ncon < 0 || n < 300 || s_gpu.inline_active) return;
    {   /* the frame's draw whose points spread most in depth (the sky, at one depth, tells nothing of a move) */
        Nv2aVshOutput o;
        float p[16][4], mw = 0.0f, sw = 0.0f, score;
        for (i = 0; i < 16; i++) {
            if (!transform_vertex(s_gpu.idx[(uint64_t)i * (n - 1) / 15u], &o)) return;
            memcpy(p[i], o.pos, sizeof p[i]);
            mw += o.pos[3];
        }
        mw /= 16.0f;
        if (!(mw > 0.0f)) return;
        for (i = 0; i < 16; i++) sw += (p[i][3] - mw) * (p[i][3] - mw);
        score = sqrtf(sw / 16.0f) / mw;
        if (s_rp.frame == s_gpu_frame && s_rp.have && s_rp.score >= score) return;
        s_rp.frame = s_gpu_frame; s_rp.have = 1; s_rp.score = score;
        s_rp.key[0] = v->hash; s_rp.key[1] = s_gpu.attr[0].offset; s_rp.key[2] = n;
        memcpy(s_rp.p, p, sizeof p);
    }
}
static void gpu_repro_flip(void)
{
    uint32_t i;
    if (s_rp_on <= 0 || !(s_rp_on & 1) || !s_rp.have || s_rp.frame + 1u < s_gpu_frame) return;
    fprintf(stderr, "[REPRO] f%u key %08X/%08X/%u", s_rp.frame, s_rp.key[0], s_rp.key[1], s_rp.key[2]);
    for (i = 0; i < 16; i++) fprintf(stderr, " %.6g %.6g %.8g %.6g", s_rp.p[i][0], s_rp.p[i][1], s_rp.p[i][2], s_rp.p[i][3]);
    fputc('\n', stderr);
    s_rp.have = 0;
}
#endif
static int gpu_draw_program(void)
{
    GpuRT *rt;
    GpuProg *f;
    GpuVsh *v;
    GpuPair *pr;
    float ts[4][4];
    uint32_t n = s_gpu.idx_count, i, attr_fmt = 0, attr_sz = 0, maxi = 0, gn = 0;
    GLenum mode;
    GPU_T_DECL(t0);

    if (n < 3)
        return 1;
    GPU_T_NOW(t0);
    for (i = 0; i < 16; i++) {
        const VertexAttr *a = &s_gpu.attr[i];
        uint32_t sz = a->size ? (a->size > 4 ? 4 : a->size) : 4;
        if (a->size && a->type == 0)
            attr_fmt |= 1u << i;
        if (a->type == 6) sz = 3;                  /* CMP arrives as float3 */
        attr_sz |= (sz - 1u) << (2 * i);
    }
    v = gpu_vsh_current(attr_fmt, attr_sz);
    if (!v)
        return 0;
#if !defined(__vita__)
    {   /* desktop RECOMP_STATE_SURVEY=1: how often each kind of state differs from the draw before
         * (what a per-group dirty flag would let a draw skip) */
        static int on = -1;
        static uint32_t last[8], nchg[8], ndraws;
        if (on < 0) on = getenv("RECOMP_STATE_SURVEY") != NULL;
        if (on) {
            uint32_t h[8], k;
            const uint32_t *w;
            static const char *nm[8] = { "combiners", "blend/depth/stencil/cull", "alpha test", "fog",
                                         "texture stages", "vertex program", "constants", "attr layout" };
#define SV_H(dst, ptr, bytes) do { uint32_t _h = 2166136261u, _i; w = (const uint32_t *)(const void *)(ptr); \
            for (_i = 0; _i < (bytes) / 4u; _i++) _h = (_h ^ w[_i]) * 16777619u; dst = _h; } while (0)
            SV_H(h[0], &s_gpu.rc, sizeof s_gpu.rc);
            {   uint32_t ff[16] = { s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor, s_gpu.blend_equation,
                    s_gpu.blend_color, s_gpu.color_mask, s_gpu.depth_test, s_gpu.depth_func, s_gpu.depth_mask,
                    s_gpu.stencil_enable, s_gpu.stencil_func ^ s_gpu.stencil_ref, s_gpu.stencil_zpass ^ s_gpu.stencil_fail,
                    s_gpu.cull_enable, s_gpu.cull_face, s_gpu.front_face, s_gpu.stencil_wmask };
                SV_H(h[1], ff, sizeof ff); }
            {   uint32_t at[3] = { s_gpu.alpha_test, s_gpu.alpha_func, s_gpu.alpha_ref }; SV_H(h[2], at, sizeof at); }
            {   uint32_t fg[5] = { s_gpu.fog_enable, s_gpu.fog_mode, s_gpu.fog_color, 0, 0 };
                memcpy(&fg[3], s_gpu.fog_param, 8); SV_H(h[3], fg, sizeof fg); }
            SV_H(h[4], s_gpu.texs, sizeof s_gpu.texs);
            h[5] = (uint32_t)(uintptr_t)v;
            h[6] = nv2a_vsh_const_gen();
            h[7] = attr_fmt * 31u + attr_sz;
#undef SV_H
            for (k = 0; k < 8; k++) { if (h[k] != last[k]) nchg[k]++; last[k] = h[k]; }
            if (++ndraws % 50000u == 0) {
                fprintf(stderr, "[SURVEY] %u draws, changed from the draw before:", ndraws);
                for (k = 0; k < 8; k++) fprintf(stderr, " %s %.0f%%%s", nm[k], 100.0 * nchg[k] / ndraws, k < 7 ? "," : "\n");
            }
        }
    }
#endif
    s_gv_screen = 0;
    GPU_T_ADD(t0, s_t_vsh);
    GPU_PH(GPU_PH_ARANGE);
    if (s_gpu.alpha_test) {        /* for gpu_atest_never_fails: vertex range, when it is read */
        s_at_idx = s_gpu.idx; s_at_nidx = n; s_at_range_due = 1;
    }
    s_at_vsh = v;
    s_cur_tw = v->tw_written;
    if (s_cur_tw & 0xFu) {     /* build 127: oTn.w = c.w or 1 + c.w, 1 with this draw's constants */
        int t;
        for (t = 0; t < 4; t++)
            if (((s_cur_tw >> t) & 1u) && v->tw_f[t]) {
                const float cw = nv2a_vsh_constant(v->tw_c[t])[v->tw_comp[t] & 3];
                if (v->tw_f[t] == 1 ? cw == 1.0f : cw == 0.0f) s_cur_tw &= (uint8_t)~(1u << t);
            }
    }
    s_cur_d1z = v->d1_zero;
    rt = gpu_prepare(&f, ts);
    s_at_range_due = 0;
    s_at_vsh = NULL;
    s_cur_tw = 0xFF;
    s_cur_d1z = 0;
    GPU_T_ADD(t0, s_t_prep);
    if (!rt)
        return 1;
#if !defined(__vita__)
    if (gpu_key_t0(rt))
        return 1;
    gpu_repro_draw(v, rt);
#endif
    if ((v->vs_job || f->fs_job) && !gpu_shc_ready(v, f))
        return 1;                  /* build 130: a shader still compiling: this draw is left out */
    GPU_PH(GPU_PH_PAIR);
    pr = gpu_pair_for(v, f);
    GPU_T_ADD(t0, s_t_pair);
    if (!pr)
        return 0;
    {   /* RECOMP_GPU_PASSLOG=<frame>: every draw of that frame, to see how
         * a frame is built (render targets, which textures each pass reads) */
        static int want = -2;
        static uint32_t last_frame, frame_draws, armed;
        static double at_secs = -1, t_start;
        static int range_to = -1;      /* RECOMP_GPU_PASSLOG=<a>-<b>: every frame a..b */
        if (want == -2) {
            const char *e = getenv("RECOMP_GPU_PASSLOG");
            want = e ? atoi(e) : -1;
            if (e && strchr(e, '-')) range_to = atoi(strchr(e, '-') + 1);
            /* RECOMP_GPU_PASSLOG=s<secs>: the first frame <secs> after this point */
            if (e && e[0] == 's') { at_secs = atof(e + 1); want = -1; t_start = (gpu_now_us() * 1e-6); }
        }
        if (at_secs >= 0 && (gpu_now_us() * 1e-6) - t_start >= at_secs) {
            want = (int)s_gpu_frame + 1;
            at_secs = -1;
        }
        {   /* RECOMP_GPU_PASSLOG_EVERY=<secs>: a logged frame every so often */
            static double every = -1, last_t;
            if (every < 0) { const char *e = getenv("RECOMP_GPU_PASSLOG_EVERY"); every = e ? atof(e) : 0; last_t = gpu_now_us() * 1e-6; }
            if (every > 0 && gpu_now_us() * 1e-6 - last_t >= every) { last_t = gpu_now_us() * 1e-6; s_plog_request = 1; }
        }
        if (s_plog_request) {
            want = (int)s_gpu_frame + 1;
            s_plog_request = 0;
        }
        /* RECOMP_GPU_PASSLOG=0: the first frame after one with 400+ draws */
        if (want == 0 && !armed) {
            if (s_gpu_frame != last_frame) {
                if (frame_draws >= 400) { want = (int)s_gpu_frame + 1; armed = 1; }
                frame_draws = 0;
                last_frame = s_gpu_frame;
            }
            frame_draws++;
        }
        s_plog = 0;
        if (range_to >= 0 && want >= 0 && (int)s_gpu_frame > want && (int)s_gpu_frame <= range_to)
            want = (int)s_gpu_frame;
        if (want >= 0 && (int)s_gpu_frame == want) {
            int st;
            s_plog = 1;
            {   /* build 136: RECOMP_GPU_PASSDUMP_VSH=<hash>[,<hash>] -- with RECOMP_GPU_PASSDUMP, only the draws of
                 * those vertex programs, and the surface once before the first of them in the frame (138: the Vita
                 * too -- each dump ends the GPU scene there and waits for it, so it changes the frame's timing) */
                static int pdv = -1; static uint32_t pdv_hash, pdv_hash2, pdv_frame = 0xFFFFFFFFu;
                if (pdv < 0) { const char *e = getenv("RECOMP_GPU_PASSDUMP_VSH"); pdv = e != NULL; pdv_hash = e ? (uint32_t)strtoul(e, NULL, 16) : 0;
                               pdv_hash2 = e && strchr(e, ',') ? (uint32_t)strtoul(strchr(e, ',') + 1, NULL, 16) : pdv_hash; }
                s_pdv_match = pdv ? (v->hash == pdv_hash || v->hash == pdv_hash2) : -1;
                {   /* (139) RECOMP_GPU_PASSDUMP_N=<indices>: only that program's draws of this many indices, each
                     * with the surface just before it */
                    static int pdn = -2;
                    if (pdn == -2) { const char *e = getenv("RECOMP_GPU_PASSDUMP_N"); pdn = e ? atoi(e) : -1; }
                    if (pdn >= 0 && s_pdv_match > 0) {
                        if ((int)n != pdn) s_pdv_match = 0;
                        else pdv_frame = 0xFFFFFFFFu;
                    }
                }
                if (pdv && s_pdv_match && pdv_frame != s_gpu_frame && getenv("RECOMP_GPU_PASSDUMP")) {
                    pdv_frame = s_gpu_frame;
                    gpu_dump_rt(rt, getenv("RECOMP_GPU_PASSDUMP"));
                    fprintf(stderr, "[PASS]   (dumped before the first %08X draw)\n", v->hash);
                }
            }
            if (s_sv_alias) {
                float b0 = -1, b1 = -1;
                gpu_sv_blue(v, 0, &b0); gpu_sv_blue(v, 1, &b1);
                fprintf(stderr, "[PASS]   stencil volume: blue %.4f/%.4f (kind %u/%u) ops %X/%X ref %d/%d two-side %u\n",
                        b0, b1, v->sb_kind[0], v->sb_kind[1], s_sv_op[0], s_sv_op[1], s_sv_ref[0], s_sv_ref[1],
                        s_gpu.two_side_light);
            }
            fprintf(stderr, "[PASS] f%u rt %08X %dx%d prog %d vsh %d (%08X) n %u prim %u blend %u %X/%X eq %X depth %u/%X z %08X mask %u cmask %08X atest %u/%X ref %u%s fog %u fogc %08X",
                    s_gpu_frame, rt->va, rt->w, rt->h, (int)(f - s_progs), (int)(v - s_vshs), v->hash, n, s_gpu.prim,
                    s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor, s_gpu.blend_equation,
                    s_gpu.depth_test, s_gpu.depth_func, s_gpu.zeta_offset, s_gpu.depth_mask, s_gpu.color_mask,
                    s_gpu.alpha_test, s_gpu.alpha_func, s_gpu.alpha_ref & 0xFF, s_atest_skip ? " (dropped)" : "",
                    s_gpu.fog_enable, s_gpu.fog_color);
            {   /* build 135: cull, front face and the pixel program's key on every line (the see-through
                 * player: compare a draw's lines between the Vita and the desktop) */
                uint32_t kh = 2166136261u;
                int ki;
                for (ki = 0; ki < f->nkey; ki++) kh = (kh ^ f->key[ki]) * 16777619u;
                fprintf(stderr, " cull %u/%X/%X%s fkey %08X aone %X d1z %u tw %02X screen %u", s_gpu.cull_enable,
                        s_gpu.cull_face, s_gpu.front_face, s_gpu.two_side_light ? " 2side" : "", kh, s_aone,
                        s_cur_d1z, s_cur_tw, s_gv_screen);
            }
            if (s_gpu.stencil_enable) fprintf(stderr, " stencil %X/%X/%X ops %X/%X/%X wm %X", s_gpu.stencil_func, s_gpu.stencil_ref,
                                              s_gpu.stencil_fmask, s_gpu.stencil_fail, s_gpu.stencil_zfail, s_gpu.stencil_zpass, s_gpu.stencil_wmask);
            for (st = 0; st < 4; st++) {
                const Texture *t = &s_gpu.texs[st];
                if (t->valid && t->offset) {
                    fprintf(stderr, " | t%d %08X f%02X %ux%u L%u%s", st, t->offset, t->color, t->width, t->height,
                            t->levels, gpu_rt_find(t->offset) ? " RT" : "");
                    if (t->color == 0x0C && !t->cube && t->width >= 4 && t->height >= 4) {
                        /* DXT1: how many 4x4 blocks have see-through texels */
                        const uint8_t *b = XBOX_HOSTPTR(t->offset);
                        uint32_t nb = (t->width / 4) * (t->height / 4), k, holes = 0;
                        for (k = 0; k < nb; k++, b += 8) {
                            uint32_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8, bits = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24, q;
                            if (c0 > c1) continue;
                            for (q = 0; q < 16; q++)
                                if (((bits >> (2 * q)) & 3) == 3) { holes++; break; }
                        }
                        fprintf(stderr, " (%u/%u blocks see-through)", holes, nb);
                    }
#if !defined(__vita__)
                    {   /* (139) RECOMP_GPU_RAWTEX=<address, hex>:<file> -- that texture's level 0 as the title
                         * holds it, once: 16 bytes (format, width, height, bytes) and the data */
                        static int rt_done; static uint32_t rt_va; static const char *rt_path = (const char *)-1;
                        if (rt_path == (const char *)-1) {
                            const char *e = getenv("RECOMP_GPU_RAWTEX");
                            rt_path = e && strchr(e, ':') ? strchr(e, ':') + 1 : NULL;
                            rt_va = e ? (uint32_t)strtoul(e, NULL, 16) : 0;
                        }
                        if (rt_path && !rt_done && t->offset == rt_va) {
                            const uint32_t blk = d3d8_format_dxt_block_bytes(t->color);
                            const uint32_t sz = blk ? ((t->width + 3) / 4) * ((t->height + 3) / 4) * blk : t->width * t->height * 4;
                            const uint32_t hd[4] = { t->color, t->width, t->height, sz };
                            FILE *rf = fopen(rt_path, "wb");
                            if (rf) { fwrite(hd, 1, sizeof hd, rf); fwrite(XBOX_HOSTPTR(t->offset), 1, sz, rf); fclose(rf); }
                            rt_done = 1;
                        }
                    }
#endif
                }
            }
            fprintf(stderr, " | in %04X:", (unsigned)v->used_inputs);
            for (st = 0; st < 16; st++)
                if (((uint32_t)v->used_inputs >> st) & 1u) {
                    if (s_gpu.attr[st].size) {
                        fprintf(stderr, " %d=t%u s%u/%u@%08X", st, s_gpu.attr[st].type, s_gpu.attr[st].size, s_gpu.attr[st].stride,
                                (unsigned)s_gpu.attr[st].offset);   /* (build 137: the array's address) */
                        if (s_gpu.attr[st].type == 0 && s_gpu.attr[st].offset && !s_gpu.inline_active)
                            fprintf(stderr, "[%08X %08X]", MEM32_HOST(s_gpu.attr[st].offset + s_gpu.idx[0] * s_gpu.attr[st].stride),
                                    MEM32_HOST(s_gpu.attr[st].offset + s_gpu.idx[1] * s_gpu.attr[st].stride));
                    }
                    else
                        fprintf(stderr, " %d=imm(%.2f %.2f %.2f %.2f)", st, s_gpu.imm_attr[st][0],
                                s_gpu.imm_attr[st][1], s_gpu.imm_attr[st][2], s_gpu.imm_attr[st][3]);
                }
            fprintf(stderr, "\n");
            {   /* build 138: RECOMP_GPU_PASSLOG_C=<i>[,<j>...] -- those vertex constants (c[0..191]) with each logged draw */
                static int nci = -1, ci[8];
                if (nci < 0) {
                    const char *e = getenv("RECOMP_GPU_PASSLOG_C");
                    nci = 0;
                    while (e && *e && nci < 8) { ci[nci++] = atoi(e); e = strchr(e, ','); if (!e) break; e++; }
                }
                if (nci) {
                    const float *cst = nv2a_vsh_constants();
                    int k;
                    fprintf(stderr, "[PASS]   c:");
                    for (k = 0; k < nci; k++)
                        if (ci[k] >= 0 && ci[k] < 192)
                            fprintf(stderr, " c%d=(%g %g %g %g)", ci[k], cst[ci[k] * 4], cst[ci[k] * 4 + 1], cst[ci[k] * 4 + 2], cst[ci[k] * 4 + 3]);
                    fprintf(stderr, "\n");
                }
            }
        }
    }
    {   /* RECOMP_GPU_FX_HIDE=<mask> (a look at what the effect draws are):
         * blended, depth-tested, no depth write, into a screen-sized target,
         * not reading a render target -- 1 the alpha-blended ones, 2 the
         * additive ones -- left out every other 10 s */
        static int hide = -2;
        static uint32_t post_frame = 0xFFFFFFFFu;
        if (hide == -2) hide = getenv("RECOMP_GPU_FX_HIDE") ? atoi(getenv("RECOMP_GPU_FX_HIDE")) : 0;
        if (hide && (!rs_screen(rt->w) || (s_gpu.texs[0].valid && gpu_rt_find(s_gpu.texs[0].offset))))
            post_frame = s_gpu_frame;                 /* post-processing has begun: the HUD follows */
        if (hide && post_frame != s_gpu_frame && s_gpu.blend_enable && s_gpu.depth_test && !s_gpu.depth_mask && rs_screen(rt->w)
                && !(s_gpu.texs[0].valid && gpu_rt_find(s_gpu.texs[0].offset))
                && ((gpu_now_us() / 10000000u) & 1u)) {
            const int add = s_gpu.blend_dfactor == 1u;
            if (hide & 8) {                           /* 8: drawn opaque instead, to show where they are */
                if (((hide & 1) && !add) || ((hide & 2) && add)) { glDisable(GL_BLEND); s_gls.blend = 0; }
            } else {
                if ((hide & 1) && !add) return 1;
                if ((hide & 2) && add) return 1;
            }
        }
    }
    {   /* RECOMP_GPU_SKIP_VSH=<n>: leave out every draw with vertex program n
         * (to see what a scene looks like without it) */
        static int skip = -2;
        /* build 119: a list "a,b,c" takes turns, RECOMP_GPU_SKIP_SECS (8) each, with nothing left out
         * between them; each change logged with its frame ("[SKIP]"), to match against frame dumps */
        static int list[16], nlist, phase = -1;
        static uint64_t t_phase;
        if (skip == -2) {
            const char *e = getenv("RECOMP_GPU_SKIP_VSH");
            skip = e ? atoi(e) : -1;
            if (e && strchr(e, ','))
                while (*e && nlist < 16) { list[nlist++] = atoi(e); e = strchr(e, ','); if (!e) break; e++; }
            if (nlist) skip = -1;
            t_phase = gpu_now_us();
        }
        if (nlist) {
            static int secs = -1;
            if (secs < 0) { const char *e = getenv("RECOMP_GPU_SKIP_SECS"); secs = e ? atoi(e) : 8; if (secs < 1) secs = 1; }
            if (gpu_now_us() - t_phase >= (uint64_t)secs * 1000000u) {
                t_phase = gpu_now_us();
                phase = (phase + 1) % (2 * nlist);
                skip = (phase & 1) ? -1 : list[phase / 2];
                fprintf(stderr, "[SKIP] f%u: %s %d\n", s_gpu_frame, skip >= 0 ? "leaving out vsh" : "nothing left out, after", skip >= 0 ? skip : list[phase / 2]);
            }
        }
        if (skip >= 0 && (int)(v - s_vshs) == skip) return 1;
    }
#if !defined(__vita__)
    {   /* desktop RECOMP_STAGESTAT=1: which vertex programs go with which combiner setups, and whether they
         * read c[] relative to a0 (ncon -1: the whole c[192] array indexed at run time -- the pattern the
         * Vita's selftest "uniform array c[i]" reads as 0) */
        static int on = -1, n;
        static uint32_t seen[512];
        if (on < 0) on = getenv("RECOMP_STAGESTAT") != NULL;
        if (on) {
            const uint32_t k = ((uint32_t)(v - s_vshs) << 20) ^ (s_gpu.rc.stage_program & 0xFFFFFu);
            int i;
            for (i = 0; i < n && seen[i] != k; i++) { }
            if (i == n && n < 512) {
                seen[n++] = k;
                fprintf(stderr, "[STAGESTAT] vsh %d (ncon %d%s) with prog %05X fin %08X\n", (int)(v - s_vshs), v->ncon,
                        v->ncon < 0 ? ": relative addressing" : "", s_gpu.rc.stage_program, s_gpu.rc.final0);
            }
        }
    }
#endif
    {   /* build 119, RECOMP_LIGHTSTAT=<secs> (both platforms): the inputs of the fogged character draws
         * (final combiner 130E0300 -- the player's suit and head) every <secs> per combiner setup: the
         * vertex colours' mean (D3DCOLOR attribute 2), fog state, and the constants the program reads.
         * The same scene on the Vita and the desktop then shows which input differs (the dark player). */
        static int secs = -2;
        static uint32_t prg[8]; static uint64_t last[8];
        if (secs == -2) { const char *e = getenv("RECOMP_LIGHTSTAT"); secs = e ? atoi(e) : -1; }
        if (secs > 0 && s_gpu.rc.final0 == 0x130E0300u && !s_gpu.inline_active) {
            const uint64_t now = gpu_now_us();
            int k;
            for (k = 0; k < 8 && prg[k] && prg[k] != s_gpu.rc.stage_program + 1u; k++) { }
            if (k < 8 && (!prg[k] || now - last[k] >= (uint64_t)secs * 1000000u)) {
                const VertexAttr *a2 = &s_gpu.attr[2], *a0 = &s_gpu.attr[0];
                const float *all = nv2a_vsh_constants();
                double sum[4] = { 0, 0, 0, 0 };
                uint32_t m = 0, j;
                char line[1600];
                int o = 0;
                prg[k] = s_gpu.rc.stage_program + 1u; last[k] = now;
                if (a2->size == 4 && a2->type == 0 && a2->offset)
                    for (j = 0; j < n && j < 4096; j++, m++) {
                        const uint8_t *c = XBOX_HOSTPTR(a2->offset + s_gpu.idx[j] * a2->stride);
                        sum[0] += c[2]; sum[1] += c[1]; sum[2] += c[0]; sum[3] += c[3];   /* B G R A in memory */
                    }
                o += snprintf(line + o, sizeof line - (size_t)o,
                              "[LIGHTSTAT] f%u prog %05X vsh %d (ncon %d, hash %08X) n %u | d0 attr t%u s%u/%u mean %.1f %.1f %.1f %.1f",
                              s_gpu_frame, s_gpu.rc.stage_program, (int)(v - s_vshs), v->ncon, v->hash, n,
                              a2->type, a2->size, a2->stride, m ? sum[0] / m : -1.0, m ? sum[1] / m : -1.0,
                              m ? sum[2] / m : -1.0, m ? sum[3] / m : -1.0);
                if (a0->offset && a0->type == 2 && a0->size >= 3) {
                    const float *p = (const float *)(const void *)XBOX_HOSTPTR(a0->offset + s_gpu.idx[0] * a0->stride);
                    o += snprintf(line + o, sizeof line - (size_t)o, " | pos0 %.3g %.3g %.3g", p[0], p[1], p[2]);
                }
                {   /* build 120: the normals (attribute 1) as the vertex program reads them -- their length
                     * (a lit surface wants 1) and mean, decoded the way the draw sends them */
                    const VertexAttr *a1 = &s_gpu.attr[1];
                    double ls = 0, lmin = 1e9, lmax = 0, ns[3] = { 0, 0, 0 };
                    uint32_t q = 0;
                    if (a1->offset && a1->size >= 3 && (a1->type == 1 || a1->type == 2 || a1->type == 6 || a1->type == 5))
                        for (j = 0; j < n && j < 4096; j++, q++) {
                            const uint8_t *b = XBOX_HOSTPTR(a1->offset + s_gpu.idx[j] * a1->stride);
                            float x, y, z;
                            double l;
                            if (a1->type == 2) { const float *f = (const float *)(const void *)b; x = f[0]; y = f[1]; z = f[2]; }
                            else if (a1->type == 1 || a1->type == 5) {
                                const int16_t *h = (const int16_t *)(const void *)b;
                                const float sc = a1->type == 1 ? 1.0f / 32767.0f : 1.0f;
                                x = h[0] * sc; y = h[1] * sc; z = h[2] * sc;
                            } else {
                                uint32_t w; memcpy(&w, b, 4);
                                x = (float)((int32_t)(w << 21) >> 21) / 1023.0f;
                                y = (float)((int32_t)(w << 10) >> 21) / 1023.0f;
                                z = (float)((int32_t)w >> 22) / 511.0f;
                            }
                            l = sqrt((double)x * x + (double)y * y + (double)z * z);
                            ls += l; if (l < lmin) lmin = l; if (l > lmax) lmax = l;
                            ns[0] += x; ns[1] += y; ns[2] += z;
                        }
                    {   int ai;
                        o += snprintf(line + o, sizeof line - (size_t)o, " | inputs");
                        for (ai = 0; ai < 16; ai++) {
                            const VertexAttr *aa = &s_gpu.attr[ai];
                            if (!aa->offset || !aa->size) continue;
                            o += snprintf(line + o, sizeof line - (size_t)o, " %d:t%u s%u @%+d/%u", ai, aa->type, aa->size,
                                          (int)(aa->offset - s_gpu.attr[0].offset), aa->stride);
                        }
                    }
                    o += snprintf(line + o, sizeof line - (size_t)o, " | n attr t%u s%u/%u", a1->type, a1->size, a1->stride);
                    if (q) o += snprintf(line + o, sizeof line - (size_t)o, " length mean %.3f min %.3f max %.3f, mean %.2f %.2f %.2f",
                                         ls / q, lmin, lmax, ns[0] / q, ns[1] / q, ns[2] / q);
                }
                o += snprintf(line + o, sizeof line - (size_t)o, " | fog %u mode %X colour %08X p %.4g %.4g | t0 %08X f%02X t1 %08X f%02X%s |",
                              s_gpu.fog_enable, s_gpu.fog_mode, s_gpu.fog_color, s_gpu.fog_param[0], s_gpu.fog_param[1],
                              s_gpu.texs[0].offset, s_gpu.texs[0].color, s_gpu.texs[1].offset, s_gpu.texs[1].color,
                              s_gpu.texs[1].cube ? " cube" : "");
                for (j = 0; v->ncon > 0 && j < (uint32_t)v->ncon && o < (int)sizeof line - 80; j++) {
                    const float *c = &all[v->con[j] * 4];
                    o += snprintf(line + o, sizeof line - (size_t)o, " c%d=%.3g,%.3g,%.3g,%.3g", v->con[j] - 96,
                                  c[0], c[1], c[2], c[3]);
                }
                if (v->ncon < 0) {   /* (Dec 1) the skinned programs' sun / fills (0-191 numbering) */
                    static const int lc[5] = { 46, 47, 54, 55, 76 };
                    for (j = 0; j < 5; j++)
                        o += snprintf(line + o, sizeof line - (size_t)o, " c%d=%.3g,%.3g,%.3g,%.3g", lc[j],
                                      all[lc[j] * 4], all[lc[j] * 4 + 1], all[lc[j] * 4 + 2], all[lc[j] * 4 + 3]);
                }
                fprintf(stderr, "%s\n", line);
            }
        }
        {   /* (Dec 1) RECOMP_LIGHTSTAT_HASH=<program hash>: that program's sun colour (c47) and shadow level
             * (c54.w's bits) every 15th frame it draws in -- the player's body is 85DCE688 */
            static int hs = -1; static uint32_t hh, lastf;
            if (hs < 0) { const char *e = getenv("RECOMP_LIGHTSTAT_HASH"); hs = e != NULL; hh = e ? (uint32_t)strtoul(e, NULL, 16) : 0; }
            if (hs && v->hash == hh && s_gpu_frame - lastf >= 15u) {
                const float *all = nv2a_vsh_constants();
                uint32_t w; memcpy(&w, &all[54 * 4 + 3], 4);
                lastf = s_gpu_frame;
                {   extern void nv2a_vsh_dump_loads(const char *tag);
                    static uint32_t nd;
                    if (nd++ < 4) nv2a_vsh_dump_loads("before the body draw"); }
                fprintf(stderr, "[BODYLIGHT] f%u t0 %08X sun c47 %.3f %.3f %.3f | fills c54 %.3f %.3f %.3f (w bits %08X) c55 %.3f %.3f %.3f | c46 %.3f %.3f %.3f | c76 %.3f\n",
                        s_gpu_frame, s_gpu.texs[0].offset, all[47 * 4], all[47 * 4 + 1], all[47 * 4 + 2],
                        all[54 * 4], all[54 * 4 + 1], all[54 * 4 + 2], w, all[55 * 4], all[55 * 4 + 1], all[55 * 4 + 2],
                        all[46 * 4], all[46 * 4 + 1], all[46 * 4 + 2], all[76 * 4]);
            }
        }
    }
    GPU_PH(GPU_PH_UNIF);
    gpu_use_program(pr->prog);
    gpu_set_uniforms(&pr->l, rt, ts);
    GPU_PH(GPU_PH_CONST);
    gpu_vsh_constants_upload(pr);
    GPU_T_ADD(t0, s_t_unif);
    GPU_PH(GPU_PH_IDX);

    switch (s_gpu.prim) {
    case NV_PRIM_TRIANGLES:      mode = GL_TRIANGLES;      n -= n % 3; break;
    case NV_PRIM_TRIANGLE_STRIP: mode = GL_TRIANGLE_STRIP; break;
    case NV_PRIM_QUAD_STRIP:     mode = GL_TRIANGLE_STRIP; n &= ~1u; break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:        mode = GL_TRIANGLE_FAN;   break;
    case NV_PRIM_QUADS:          mode = GL_TRIANGLES;      break;
    default:
        return 1;                                  /* points and lines: not yet */
    }
    {   /* build 115: the index cache (above vc_init's users: the arena must exist) */
        if (s_ic_on < 0) {
            const char *e = getenv("RECOMP_GPU_ICACHE");
            s_ic_on = !(e && e[0] == '0');
        }
        if (s_vc_on < 0) vc_init();
    }
    {
        const uint16_t *icp = NULL;           /* the cached, rebased copy this draw uses */
        VcEntry *ie = NULL;
        uint32_t ih1 = 0, ih2 = 0;
        if (s_ic_on && s_vc_on > 0 && s_gpu.iref_ok && s_gpu.iref_n == s_gpu.idx_count
                && s_gpu.prim != NV_PRIM_QUADS && n >= 3) {
            const uint32_t va = s_gpu.iref_va;
            uint32_t h = (va * 2654435761u) ^ (n * 40503u) ^ 0x1D1D1D1Du, probe;
            VcEntry *freee = NULL;
            ic_hash(s_gpu.idx, n, &ih1, &ih2);
            h ^= h >> 15;
            for (probe = 0; probe < 16; probe++) {
                VcEntry *e = &s_vc[(h + probe) & (VC_SLOTS - 1)];
                if (e->used && e->key[0] == h && e->key[1] == va && e->key[2] == n && e->key[3] == 0xFFFFFFFFu) { ie = e; break; }
                if (!freee && (!e->used || (e->rec < 0 && s_gpu_frame - e->last_frame > 120))) freee = e;
            }
            if (!ie && freee) {
                ie = freee;
                memset(ie, 0, sizeof *ie);
                ie->key[0] = h; ie->key[1] = va; ie->key[2] = n; ie->key[3] = 0xFFFFFFFFu; ie->key[4] = 0xFFFFFFFFu;
                ie->rec = -1; ie->used = 1;
            }
            if (ie) {
                ie->last_frame = s_gpu_frame;
                if (ie->rec >= 0 && s_vc_rec[ie->rec].entry == (int32_t)(ie - s_vc) && ie->check == ih1 && ie->check2 == ih2) {
                    icp = (const uint16_t *)(s_vc_arena + s_vc_rec[ie->rec].off);
                    s_vc_rec[ie->rec].last_frame = s_gpu_frame;
                    s_ic_hits++;
                } else {
                    if (ie->rec >= 0) { s_ic_changed++; if (ie->dyn < 255) ie->dyn++; }
                    s_ic_miss++;
                }
            }
        }
        if (icp) {
            gn = n;
        } else if (s_gpu.prim == NV_PRIM_QUADS) {
            for (i = 0; i + 3 < n; i += 4) {
                s_gidx[gn++] = s_gpu.idx[i];     s_gidx[gn++] = s_gpu.idx[i + 1]; s_gidx[gn++] = s_gpu.idx[i + 2];
                s_gidx[gn++] = s_gpu.idx[i];     s_gidx[gn++] = s_gpu.idx[i + 2]; s_gidx[gn++] = s_gpu.idx[i + 3];
            }
        } else {
            memcpy(s_gidx, s_gpu.idx, n * sizeof(uint16_t));
            gn = n;
        }
        if (gn < 3)
            return 1;
    {
        uint32_t mini = 0xFFFFu, nv, pstride = 0, na = 0, k;
        GpuPackAttr pa[16];
        int slot[16];
        uint8_t *dst, *base;
        if (icp) {
            mini = ie->imin;
            if (ie->imax > maxi) maxi = ie->imax;
        } else {
            uint32_t lo, hi;
            idx_range(s_gidx, gn, &lo, &hi);
            if (hi > maxi) maxi = hi;
            if (lo < mini) mini = lo;
        }
        nv = maxi - mini + 1;
        if (mini && !icp)
            idx_rebase(s_gidx, gn, (uint16_t)mini);
        if (ie && !icp && ie->dyn < 3) {      /* keep this run's rebased copy */
            uint8_t *cp = vc_alloc(ie, gn * (uint32_t)sizeof(uint16_t));
            if (cp) {
                memcpy(cp, s_gidx, gn * sizeof(uint16_t));
                ie->check = ih1; ie->check2 = ih2;
                ie->imin = (uint16_t)mini; ie->imax = (uint16_t)maxi;
                icp = (const uint16_t *)cp;
            } else
                s_ic_nofit++;
        } else if (ie && !icp)
            s_ic_dyn++;
        const uint16_t *const gidx = icp ? icp : s_gidx;   /* this draw's indices from here on */

        /* layout: ascending attribute index, each at a 4-byte boundary */
        GPU_PH(GPU_PH_LAYOUT);
        for (i = 0; i < 16; i++) {
            const VertexAttr *a = &s_gpu.attr[i];
            GpuPackAttr *q = &pa[na];
            uint32_t sz = a->size > 4 ? 4 : a->size;
            slot[i] = -1;
            if (!((uint32_t)v->used_inputs & (1u << i)))
                continue;
            {   /* build 138: RECOMP_GPU_DROP_INPUT=<vsh hash>:<input> -- that program's input read from the current
                 * value instead of its array (to see what a missing stream does) */
                static int dk = -2; static uint32_t dh;
                if (dk == -2) { const char *e = getenv("RECOMP_GPU_DROP_INPUT"); dk = -1;
                                if (e && strchr(e, ':')) { dh = (uint32_t)strtoul(e, NULL, 16); dk = atoi(strchr(e, ':') + 1); } }
                if (dk == i && v->hash == dh)
                    continue;
            }
            if (!a->size || !a->stride || (!s_gpu.inline_active && !a->offset)) {
                static int told;          /* build 137: a used input with no array (the current value instead) */
                if (a->size && told < 12) {
                    told++;
                    fprintf(stderr, "[GPU] vsh %08X reads input %u (t%u s%u/%u at %08X) with no array: the current value %.3g %.3g %.3g %.3g\n",
                            v->hash, (unsigned)i, (unsigned)a->type, (unsigned)a->size, (unsigned)a->stride, (unsigned)a->offset, s_gpu.imm_attr[i][0],
                            s_gpu.imm_attr[i][1], s_gpu.imm_attr[i][2], s_gpu.imm_attr[i][3]);
                }
                continue;
            }
            memset(q, 0, sizeof *q);
            q->src = (s_gpu.inline_active ? (const uint8_t *)s_gpu.inline_buf + a->offset
                                          : XBOX_HOSTPTR(a->offset)) + (size_t)mini * a->stride;
            q->sstride = a->stride;
            switch (a->type) {
            case 0: q->type = GL_UNSIGNED_BYTE; q->size = 4;  q->norm = GL_TRUE;  q->bytes = 4;      break;
            case 2: q->type = GL_FLOAT;         q->size = (GLint)sz; q->norm = GL_FALSE; q->bytes = sz * 4; break;
            /* Byte and short attributes are widened to a whole number of
             * words (the missing components filled the way GL fills them:
             * 0 for y and z, 1 for w). The Vita's GPU read the 3-component
             * NORMSHORT normals of every lit model as nothing -- Crypto,
             * trees and the pause-menu icons came out black. */
            case 4: q->type = GL_UNSIGNED_BYTE; q->size = 4; q->norm = GL_TRUE; q->bytes = 4;
                    q->sbytes = sz; break;
            case 1: q->type = GL_SHORT; q->size = sz == 1 ? 2 : sz == 3 ? 4 : (GLint)sz; q->norm = GL_TRUE;  q->bytes = q->size * 2;
                    q->sbytes = sz * 2; break;
            case 5: q->type = GL_SHORT; q->size = sz == 1 ? 2 : sz == 3 ? 4 : (GLint)sz; q->norm = GL_FALSE; q->bytes = q->size * 2;
                    q->sbytes = sz * 2; break;
            case 6: q->type = GL_FLOAT;         q->size = 3;  q->norm = GL_FALSE; q->bytes = 12; q->cmp = 1; break;
            default: continue;
            }
            q->off = pstride;
            pstride += (q->bytes + 3u) & ~3u;
            slot[i] = (int)na++;
        }
        if (!pstride)
            pstride = 4;

        {
            const uint8_t *data = NULL;          /* where this draw's packed vertices are */
            const uint8_t *vdirect = NULL;       /* or the guest's own block, sent as it is */
            uint32_t bytes = nv * pstride;
            VcEntry *ce = NULL;
            uint32_t check = 0;
            int vc_hit = 0;
            if (s_vc_on < 0) vc_init();
            GPU_PH(GPU_PH_VCACHE);
            if (s_vc_on && !s_gpu.inline_active && na) {
                /* key: layout and source addresses; check: sampled vertices */
                uint32_t h = 2166136261u, slotn, probe, kk;
                uint32_t samp[5] = { 0, nv - 1, nv / 2, nv / 4, (nv * 3) / 4 };
                int sample = 1;
                for (k = 0; k < na; k++) {
                    uint32_t w[5] = { (uint32_t)(uintptr_t)pa[k].src, pa[k].sstride, pa[k].bytes,
                                      (uint32_t)pa[k].type ^ ((uint32_t)pa[k].size << 16), pa[k].off };
                    h = vc_fnv(h, (const uint8_t *)w, sizeof w);
                }
                slotn = h % VC_SLOTS;
                for (probe = 0; probe < 16; probe++) {
                    VcEntry *e = &s_vc[(slotn + probe) % VC_SLOTS];
                    if (e->used && e->key[0] == h && e->key[1] == (uint32_t)(uintptr_t)pa[0].src
                        && e->key[2] == nv && e->key[3] == pstride && e->key[4] == na) { ce = e; break; }
                    if (!e->used || (e->rec < 0 && s_gpu_frame - e->last_frame > 120)) {
                        memset(e, 0, sizeof *e);
                        e->used = 1;
                        e->rec = -1;
                        e->key[0] = h; e->key[1] = (uint32_t)(uintptr_t)pa[0].src;
                        e->key[2] = nv; e->key[3] = pstride; e->key[4] = na;
                        ce = e;
                        break;
                    }
                }
                if (s_vc_stagger < 0) {
                    /* off by default: a desktop run with it on drew a stale translucent panel over
                     * gameplay (a quad's buffer reused for another element while its entry counted as
                     * stable); RECOMP_GPU_VC_STAGGER=1 to try it */
                    const char *e = getenv("RECOMP_GPU_VC_STAGGER");
                    s_vc_stagger = e && e[0] == '1';
                }
                if (ce && ce->rec >= 0 && ce->stable >= 16 && s_vc_stagger
                        && ((s_gpu_frame + (uint32_t)(ce - s_vc)) & 3u) != 0u)
                    sample = 0;                  /* build 96: a stable entry, not this frame */
                if (sample) {
                    /* the sampled vertices are usually all cache misses: ask
                     * for every line first, so they overlap */
                    for (k = 0; k < na; k++)
                        for (kk = 0; kk < 5; kk++)
                            __builtin_prefetch((const void *)(pa[k].src + (size_t)samp[kk] * pa[k].sstride));
                    for (k = 0; k < na; k++)
                        for (kk = 0; kk < 5; kk++)
                            check = vc_fnv(check ^ 0x9E3779B9u, pa[k].src + (size_t)samp[kk] * pa[k].sstride,
                                           pa[k].sbytes ? pa[k].sbytes : pa[k].bytes);
                }
                if (ce) {
                    ce->last_frame = s_gpu_frame;
                    if (ce->rec >= 0 && (!sample || ce->check == check)) {
                        data = s_vc_arena + s_vc_rec[ce->rec].off;
                        s_vc_rec[ce->rec].last_frame = s_gpu_frame;
                        s_vc_hits++;
                        vc_hit = 1;
                        if (sample && ce->stable < 255) ce->stable++;
                    } else if (ce->rec >= 0) {
                        /* changed since it was cached: stop caching it after a few */
                        if (ce->dyn < 3) ce->dyn++;
                        ce->stable = 0;
                    }
                }
            }
            if ((size_t)bytes > s_vpack_cap) {
                free(s_vpack);
                s_vpack_cap = (size_t)bytes * 2;
                s_vpack = (uint8_t *)malloc(s_vpack_cap);
            }
            if (!data && na && (!ce || ce->dyn >= 3) && s_vdirect) {
                /* Not cacheable (inline vertex data, or a buffer the game
                 * rewrites every frame): if the vertices are already in a
                 * form GL reads -- one stride, every attribute inside it at
                 * a 4-byte offset, nothing to widen or unpack -- send the
                 * block as it is, one copy, instead of packing attribute by
                 * attribute and copying again. */
                const uint8_t *lo = pa[0].src;
                uint32_t S = pa[0].sstride, end = 0;
                int ok = (S & 3u) == 0 && S <= 512;
                for (k = 0; k < na && ok; k++) {
                    if (pa[k].cmp || (pa[k].sbytes && pa[k].sbytes != pa[k].bytes) || pa[k].sstride != S)
                        ok = 0;
                    else if (pa[k].src < lo)
                        lo = pa[k].src;
                }
                for (k = 0; k < na && ok; k++) {
                    uint32_t o = (uint32_t)(pa[k].src - lo);
                    if ((o & 3u) || o + pa[k].bytes > S) ok = 0;
                    else if (o + pa[k].bytes > end) end = o + pa[k].bytes;
                }
                if (ok) {
                    for (k = 0; k < na; k++)
                        pa[k].off = (uint32_t)(pa[k].src - lo);
                    pstride = S;
                    bytes = (nv - 1) * S + end;          /* through the last attribute of the last vertex */
                    vdirect = lo;
                    s_pk_direct++;
                    s_pk_draws++; s_pk_verts += nv; s_pk_bytes += bytes; s_pk_used += gn;
                    if (s_gpu.inline_active) s_pk_inline++;
                    if (nv > s_pk_max) s_pk_max = nv;
                    if (ce) s_vc_dyn++;
                }
            }
            if (!data && !vdirect) {
                /* pack into cached memory first: strided small writes to the
                 * GPU's (uncached) memory were the slowest part of a draw */
                GPU_PH(GPU_PH_PACK);
                for (k = 0; k < na; k++)
                    gpu_pack_attr(s_vpack, pstride, &pa[k], nv);
                s_pk_draws++; s_pk_verts += nv; s_pk_bytes += bytes; s_pk_used += gn;
                if (s_gpu.inline_active) s_pk_inline++;
                if (nv > s_pk_max) s_pk_max = nv;
                if (ce && ce->dyn < 3) {
                    uint8_t *dstc = vc_alloc(ce, bytes);
                    if (dstc) {
                        memcpy(dstc, s_vpack, bytes);
                        ce->check = check;
                        data = dstc;
                        s_vc_miss++;
                    } else
                        s_vc_nofit++;
                } else if (ce)
                    s_vc_dyn++;
                else if (s_vc_on && !s_gpu.inline_active && na)
                    s_vc_noentry++;
            }
#if !defined(__vita__)
            if (s_plog && getenv("RECOMP_GPU_DRAWDUMP")) {   /* raw draw for offline replay */
                static int dn;
                char path[512];
                FILE *df;
                snprintf(path, sizeof path, "%s%04d.bin", getenv("RECOMP_GPU_DRAWDUMP"), dn++);
                if ((df = fopen(path, "wb"))) {
                    uint32_t hdr[8] = { 0x31444441u, gn, nv, pstride, na, (uint32_t)s_gpu.prim, (uint32_t)(v - s_vshs), s_gpu_frame };
                    fwrite(hdr, 4, 8, df);
                    for (k = 0; k < na; k++) { uint32_t q[4] = { pa[k].off, (uint32_t)pa[k].type, (uint32_t)pa[k].size, (uint32_t)pa[k].norm }; fwrite(q, 4, 4, df); }
                    fwrite(gidx, 2, gn, df);
                    fwrite(data ? data : vdirect ? vdirect : s_vpack, 1, (size_t)nv * pstride, df);
                    fwrite(nv2a_vsh_constants(), 4, 192 * 4, df);
                    { int32_t nc = v->ncon; fwrite(&nc, 4, 1, df);
                      for (k = 0; (int)k < v->ncon; k++) { uint32_t cc = (uint32_t)v->con[k]; fwrite(&cc, 4, 1, df); } }
                    fclose(df);
                }
            }
#endif
            if (s_plog) {            /* RECOMP_GPU_PASSLOG: the first vertex as the GPU receives it */
                const uint8_t *v0 = data ? data : vdirect ? vdirect : s_vpack;
                fprintf(stderr, "[PASS]   %s, stride %u, %u vertices, vertex 0:", data ? (vc_hit ? "cached" : "stored") : "packed",
                        pstride, nv);
                for (k = 0; k < na; k++) {
                    uint32_t kk;
                    fprintf(stderr, " [@%u t%04X x%d%s:", pa[k].off, (unsigned)pa[k].type, pa[k].size, pa[k].norm ? "n" : "");
                    for (kk = 0; kk < pa[k].bytes && kk < 16; kk++) fprintf(stderr, "%02X", v0[pa[k].off + kk]);
                    fprintf(stderr, "]");
                }
                fprintf(stderr, "\n");
            }
#if defined(__vita__)
            GPU_PH(GPU_PH_VUP);
            if (!s_vbo) {
                glGenBuffers(1, &s_vbo); glGenBuffers(1, &s_ibo);
                glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
                glBufferData(GL_ARRAY_BUFFER, 64, NULL, GL_STREAM_DRAW);
            }
            glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
            if (data) {
                /* The buffer object's storage is pointed straight at the
                 * cached copy (vitaGL keeps it as the vbo struct's first
                 * field and reads it when the draw is issued). The buffer
                 * stays flagged as scratch, so vitaGL never frees it. */
                glq_vbo_storage(s_vbo, data);
            } else {
                uint8_t *dst = NULL;     /* with the GL thread: a queue record the vertices go into */
                glq_vbo_begin(GL_ARRAY_BUFFER, (GLsizeiptr)bytes);
                dst = (uint8_t *)glq_vbo_dst();
                if (!dst) {
                    glBindBuffer(GL_ARRAY_BUFFER, 0);
                    return 1;
                }
                memcpy(dst, vdirect ? vdirect : s_vpack, bytes);
                glq_vbo_commit(GL_ARRAY_BUFFER);
            }
            base = NULL;                       /* offsets into the bound buffer */
            (void)dst;
#else
            base = data ? (uint8_t *)data : vdirect ? (uint8_t *)vdirect : s_vpack;   /* desktop GL: plain client arrays */
            (void)dst;
#endif
        }
#if defined(__vita__)
        GPU_PH(GPU_PH_VAO);
        {
            uint32_t key[17];
            int hit = -1, j;
            key[16] = pstride;
            for (i = 0; i < 16; i++)
                key[i] = slot[i] < 0 ? 0 : 0x80000000u | (pa[slot[i]].off << 12)
                       | (((uint32_t)pa[slot[i]].type - GL_BYTE) << 4) | ((uint32_t)pa[slot[i]].size << 1)
                       | (uint32_t)pa[slot[i]].norm;
            /* a direct-mapped index in front of the list: hundreds of draws
             * a frame each searched up to 256 VAOs by memcmp */
            uint32_t vh = 2166136261u, vi;
            for (vi = 0; vi < 17; vi++) vh = (vh ^ key[vi]) * 16777619u;
            vi = (vh ^ (vh >> 15)) & (GPU_VAO_SLOTS - 1);
            j = s_vao_slot[vi] - 1;
            if (j >= 0 && j < s_nvaos && gpu_weq(s_vaos[j].key, key, sizeof key))
                hit = j;
            else
                for (j = 0; j < s_nvaos; j++)
                    if (gpu_weq(s_vaos[j].key, key, sizeof key)) { hit = j; break; }
            if (hit < 0) {
                GpuVao *e;
                if (s_nvaos < GPU_MAX_VAO)
                    e = &s_vaos[s_nvaos++];
                else {
                    e = &s_vaos[(s_gpu_draws * 7u) % GPU_MAX_VAO];
                    glDeleteVertexArrays(1, &e->vao);
                }
                memcpy(e->key, key, sizeof key);
                glGenVertexArrays(1, &e->vao);
                glBindVertexArray(e->vao);
                glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
                for (i = 0; i < 16; i++) {
                    if (slot[i] < 0) {
                        glDisableVertexAttribArray(i);
                        continue;
                    }
                    glVertexAttribPointer(i, pa[slot[i]].size, pa[slot[i]].type, pa[slot[i]].norm,
                                          (GLsizei)pstride, base + pa[slot[i]].off);
                    glEnableVertexAttribArray(i);
                }
                hit = (int)(e - s_vaos);
            } else
                glBindVertexArray(s_vaos[hit].vao);
            s_vao_slot[vi] = (int16_t)(hit + 1);   /* a reused entry fails the memcmp next time */
            /* an input the program reads but no array supplies: the
             * current-value register (SET_VERTEX_DATA*), as the NV2A does */
            for (i = 0; i < 16; i++)
                if (slot[i] < 0 && ((uint32_t)v->used_inputs & (1u << i)))
                    glVertexAttrib4fv(i, s_gpu.imm_attr[i]);
        }
#else
        for (i = 0; i < 16; i++) {
            if (slot[i] < 0) {
                if ((uint32_t)v->used_inputs & (1u << i)) {
                    static int noimm = -1;
                    if (noimm < 0) noimm = getenv("RECOMP_GPU_NO_IMM") != NULL;
                    glDisableVertexAttribArray(i);
                    if (noimm) glVertexAttrib4f(i, 0, 0, 0, 0); else
                    glVertexAttrib4fv(i, s_gpu.imm_attr[i]);
                } else
                    glDisableVertexAttribArray(i);
                continue;
            }
            {
                const GpuPackAttr *q = &pa[slot[i]];
                glVertexAttribPointer(i, q->size, q->type, q->norm, (GLsizei)pstride,
                                      base + q->off);
                glEnableVertexAttribArray(i);
            }
        }
#endif
        GPU_T_ADD(t0, s_t_attr);
        {
            GPU_T_DECL(td);
            GPU_T_NOW(td);
#if defined(__vita__)
            GPU_PH(GPU_PH_IUP);
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            if (icp) {                         /* build 115: the element buffer pointed at the cached copy */
                if (!s_ibc) {
                    glGenBuffers(1, &s_ibc);
                    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibc);
                    glBufferData(GL_ELEMENT_ARRAY_BUFFER, 64, NULL, GL_STREAM_DRAW);
                } else
                    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibc);
                glq_buf_storage(s_ibc, icp);
            } else {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibo);
                glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(gn * sizeof(uint16_t)), s_gidx, GL_STREAM_DRAW);
            }
            GPU_T_ADD(td, s_t_idx);
            GPU_PH(GPU_PH_GLDRAW);
            if (s_expt_mode == 4) gpu_scissor(1, 0, 0, 1, 1);
            if (s_expt_mode != 5)
                GPU_SV_DRAW(glDrawRangeElements(mode, 0, nv - 1, (GLsizei)gn, GL_UNSIGNED_SHORT, (const void *)0));
            GPU_PROBE(glDrawRangeElements(mode, 0, nv - 1, (GLsizei)gn, GL_UNSIGNED_SHORT, (const void *)0));
            GPU_T_ADD(td, s_t_gldraw);
            glBindVertexArray(0);              /* the other paths use the default VAO */
#else
            GPU_PH(GPU_PH_GLDRAW);
            if (s_expt_mode == 4) gpu_scissor(1, 0, 0, 1, 1);
            {   /* RECOMP_GPU_PASSLOG (desktop): the fragments each logged draw made */
                static GLuint q;
                if (s_plog && !q) glGenQueries(1, &q);
                if (s_plog) glBeginQuery(GL_SAMPLES_PASSED, q);
                if (s_expt_mode != 5)
                    GPU_SV_DRAW(glDrawRangeElements(mode, 0, nv - 1, (GLsizei)gn, GL_UNSIGNED_SHORT, gidx));
                GPU_PROBE(glDrawRangeElements(mode, 0, nv - 1, (GLsizei)gn, GL_UNSIGNED_SHORT, gidx));
                if (s_plog) {
                    GLuint frags = 0;
                    glEndQuery(GL_SAMPLES_PASSED);
                    glGetQueryObjectuiv(q, GL_QUERY_RESULT, &frags);
                    fprintf(stderr, "[PASSFRAG] %u\n", frags);
                }
            }
            GPU_T_ADD(td, s_t_gldraw);
#endif
        }
    }
    }
    GPU_T_ADD(t0, s_t_draw);
    s_gpu_draws++;
    s_gpu.tris_drawn += gn / 3;
    if (s_plog && s_pdv_match > 0 && getenv("RECOMP_GPU_PASSDUMP")) {   /* RECOMP_GPU_PASSDUMP_VSH (138: both) */
        gpu_dump_rt(rt, getenv("RECOMP_GPU_PASSDUMP"));
        fprintf(stderr, "[PASS]   (dumped after it)\n");
    }
#if !defined(__vita__)
    if (s_plog && s_pdv_match < 0) {          /* RECOMP_GPU_PASSDUMP=<prefix>: the surface after each logged draw */
        static const char *pd = (const char *)-1;
        if (pd == (const char *)-1) pd = getenv("RECOMP_GPU_PASSDUMP");
        static int maxd = -2; static uint32_t dframe, dn;
        if (maxd == -2) maxd = getenv("RECOMP_GPU_PASSDUMP_MAX") ? atoi(getenv("RECOMP_GPU_PASSDUMP_MAX")) : -1;
        if (dframe != s_gpu_frame) { dframe = s_gpu_frame; dn = 0; }
        static int skipd = -2;
        if (skipd == -2) skipd = getenv("RECOMP_GPU_PASSDUMP_SKIP") ? atoi(getenv("RECOMP_GPU_PASSDUMP_SKIP")) : 0;
        if (pd && (int)dn++ >= skipd && (maxd < 0 || (int)dn <= skipd + maxd)) { gpu_dump_rt(rt, pd); fprintf(stderr, "[PASS]   (dumped %u)\n", dn - 1); }
    }
#endif
    note_drawn();
    return 1;
}
