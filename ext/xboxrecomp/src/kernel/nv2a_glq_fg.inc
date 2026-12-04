/*
 * nv2a_glq_fg.inc - frame generation on the GL thread (build 104, RECOMP_FG; included by
 * nv2a_glq.c after the record executor).
 *
 * The title's simulation and drawing cost ~30 ms a frame of the Vita's CPU, so it runs at 30
 * frames a second at best. The GL thread turns that into 60: it keeps each frame's records in
 * the ring until the frame's swap, and there draws the frame a second time with every
 * program's uniforms -- the transforms, bones, lights the vertex programs read -- halfway
 * between the frame before and this one. That in-between frame is shown first, then this
 * one, each for a refresh. Only the values change; everything else is the frame as recorded,
 * so the picture is the title's own (no warping, no holes, the HUD where it was).
 *
 *   frame N live : its records as they come; the present goes into an offscreen image (Nimg)
 *   swap of N    : the records of N again from the state N started in, each draw with its
 *                  uniforms interpolated against the matching draw of N-1, present to the
 *                  screen, swap; then Nimg to the screen, swap
 *
 * Which draw of N-1 matches: the one with the same key (program, vertex and index source,
 * textures, primitive and count) at about the same place among the draws with that key, whose
 * values are near enough (a draw that moved more than RECOMP_FG_TOL of its size between the two
 * frames, or has no match -- appeared, culled, rebuilt vertices -- is drawn with this frame's
 * values). A frame whose draws mostly jumped is a cut: shown once, for two refreshes.
 *
 * A frame is shown once (as before) when it cannot be drawn again faithfully: an attachment
 * changed on a framebuffer during it, it outgrew the ring, its uniform snapshots outgrew their
 * arena, or the governor (nv2a_gpu_gl.inc rs_tick) has frame generation off because the GPU
 * could not draw the extra frame in time even at its narrowest width.
 *
 * Draws into small render targets (glow, blur) are not drawn again (RECOMP_FG_SKIP=0 does):
 * the in-between frame uses this frame's results. Deletes are queued until the frame has been
 * drawn the second time (nv2a_glq.c fg_defer). The GL state the frame started in is kept
 * (GlShadow, plus the old value of every texture parameter it changed); programs' uniforms are
 * not part of it -- each draw again sets all of its program's uniforms from its snapshot, and
 * afterwards the uniforms go back to this frame's last values, which the executor's "unchanged
 * since the last upload" checks rely on.
 *
 * RECOMP_FG=0 off, 1 interpolate (default on the Vita), 2 extrapolate (this frame shown first,
 * then one half a frame further on: no added latency, overshoots), 3 duplicate (the frame
 * drawn twice unchanged: what the second drawing costs). RECOMP_FG_T (0.5), RECOMP_FG_TOL
 * (0.35), RECOMP_FG_AB=<secs> (on/off every secs), RECOMP_FG_LOG=<n> (the first n doubled
 * frames, one line each). Desktop: RECOMP_FG_DUMP=dir (+ _EVERY, _FROM) writes the frames shown
 * as PPM files, f<frame>_i (in-between) and f<frame>_n.
 */

#if defined(GLQ_TEST)
static int s_fg_keep;
static void fg_mode_init(void) { s_fg_mode = 0; }
static void fg_init(void) { s_fg_mode = 0; }
static void fg_track(const uint32_t *q) { (void)q; }
static void fg_unif(const uint32_t *q) { (void)q; }
static void fg_draw_live(const uint32_t *q) { (void)q; }
static GLuint fg_fbo_live(GLuint f) { return f; }
static void fg_swap(const uint32_t *q) { (void)q; }
static void fg_misc(const uint32_t *q) { (void)q; }
static void fg_frame_start(uint32_t r) { (void)r; }
static void fg_release(void) { }
static void fg_report(double secs, uint32_t frames) { (void)secs; (void)frames; }
int glq_fg_hold_pop(void) { return 0; }
#else

enum { FG_OFF = 0, FG_INTERP = 1, FG_EXTRAP = 2, FG_DUP = 3 };
#define FG_MAXDRAWS   4096
#if defined(GLQ_DESKTOP)
#define FG_ARENA      (512u * 1024u)       /* words (2 MB) of uniform snapshots a frame */
#else
#define FG_ARENA      (256u * 1024u)       /* (1 MB: the Vita's copies of vertex uniform buffers, ~300 KB a frame) */
#endif
#define FG_MAXPROG    2048
#define FG_NCAP       16

static int s_fg_skip = 1, s_fg_ab, s_fg_logn, s_fg_dump_every = 30, s_fg_dump_from;
static float s_fg_t = 0.5f, s_fg_tol = 0.35f;
static uint32_t s_fg_cmpn = 48; static int s_fg_nbr;   /* build 145: fg_match's compare length, old neighbour rule */
static const char *s_fg_dump;

/* ---- the GL state a frame starts in ---------------------------------------- */
typedef struct { uint32_t size, type, norm, stride; uintptr_t ptr; GLuint buf; uint8_t set, en, enset; } FgAttr;
typedef struct {
    GLenum cap[FG_NCAP]; uint8_t on[FG_NCAP]; int ncap;
    uint32_t seen;
    GLenum bsf, bdf, beq; uint32_t bcol[4];
    GLenum dfunc; uint32_t dmask; uint32_t cmask[4];
    GLenum sfunc; uint32_t sref, sfmask; GLenum sop[3]; uint32_t swmask;
    GLenum cull, front;
    int32_t vp[4], sc[4];
    uint32_t ccol[4], cdepth, cstencil;
    uint32_t unit;
    GLuint t2d[8], tcube[8]; uint32_t t2d_seen, tcube_seen;
    GLuint fbo, vao, abuf, ebuf, prog;
    FgAttr a0[16];
    uint32_t cur[16][4]; uint32_t cur_seen;
} GlShadow;
enum { SS_BF = 1, SS_BE = 2, SS_BC = 4, SS_DF = 8, SS_DM = 16, SS_CM = 32, SS_SF = 64, SS_SO = 128,
       SS_SM = 256, SS_CU = 512, SS_FR = 1024, SS_VP = 2048, SS_SC = 4096, SS_CC = 8192, SS_CD = 16384,
       SS_CS = 32768, SS_UNIT = 65536, SS_FBO = 131072, SS_VAO = 262144, SS_ABUF = 524288,
       SS_EBUF = 1048576, SS_PROG = 2097152 };
static GlShadow s_sh, s_sh0;           /* now; at the start of the frame being made */

/* texture parameters: their values (tex, pname -> value), and the frame's first change of each */
typedef struct { GLuint tex; GLenum pname; uint32_t val; } FgTp;
#define FG_TPN 8192
static FgTp s_tp[FG_TPN];
typedef struct { GLuint tex; GLenum target, pname; uint32_t old; } FgTpUndo;
static FgTpUndo s_tpu[512];
static uint32_t s_ntpu, s_tpu_over;

/* ---- programs' uniforms ------------------------------------------------------ */
typedef struct { GLint loc; uint16_t kind, n; uint32_t off; } FgU;   /* kind 4: 4fv, 1: 1i, 2: 1f; n words */
typedef struct {
    FgU *u; uint32_t nu, cu;
    uint32_t *val, *gl, nval, cval;
    uint32_t snap, snapgen;          /* arena offset of a snapshot of val made this frame */
    uint32_t glgen;                  /* the replay that set gl */
    uint32_t lastu;
} FgProg;
static FgProg s_fgp[FG_MAXPROG];

typedef struct { uint32_t key, prog, soff, sn; int32_t m; uint8_t skip, jumps; } FgDraw;

#if !defined(GLQ_DESKTOP)
/* build 106: on the Vita the second drawing is made from draw packets (vitaGL.h: what each draw gave
 * the GPU), not by making the GL calls again -- vitaGL's per-draw work (program patching, texture and
 * vertex set-up, uniform marshalling, buffer uploads) was ~30 us a draw, ~18 ms a frame, more than the
 * GL thread had (105-1: busy 97-99%, the game down to 18 fps). Per draw: the packet and, when its
 * vertex uniform buffer is new, a copy of the program's vertex uniforms (CPU memory). */
#define FG_PK 1
#include <arm_neon.h>
typedef struct { vglDrawPacket pk; uint32_t voff; uint8_t ok; } FgPk;
static FgPk *s_fp[2];
static void fg_pk_hook(const vglDrawPacket *pk);
static int32_t s_fg_pkslot = -1;
static const void *s_fg_lastv;
static uint32_t s_fg_lastvoff, s_fg_unsup;
static uint32_t s_fs_nopk, s_fs_unsupf;
#else
#define FG_PK 0
#endif
static uint64_t s_fs_match_us, s_fs_swap_us;
static FgDraw *s_fd[2];
static uint32_t *s_fa[2];
static uint32_t s_fnd[2], s_fna[2];
static int s_fcur;                    /* index of the frame being made; 1 - s_fcur: the frame before */
static int s_fprev_ok, s_fcur_ok;
static uint32_t s_fgen = 1, s_frep_gen = 1;
static uint32_t s_vsrc, s_isrc;       /* the vertex and index data the next draw reads */

/* the frame being made */
static int s_fg_keep, s_fg_on_frame, s_fg_redir, s_fg_pres_pending, s_fg_released;
static uint32_t s_fg_dirty, s_fg_f0;
static GLuint s_fg_pprog; static GLint s_fg_ploc; static int s_fg_pw, s_fg_ph;
static GLuint s_nimg_tex, s_nimg_fbo; static int s_nimg_w, s_nimg_h;
static GLuint s_fdel[4][256]; static uint32_t s_nfdel[4];

/* stats */
static uint32_t s_fs_frames, s_fs_doubled, s_fs_notkept, s_fs_dirty, s_fs_noprev, s_fs_cut, s_fs_off,
                s_fs_noredir, s_fs_over, s_fs_draws, s_fs_lerp, s_fs_rej, s_fs_unm, s_fs_skipd, s_fs_vec,
                s_fs_vecj, s_fs_up, s_fs_hist[8];
static uint64_t s_fs_rep_us, s_fs_snapw;
static uint32_t s_fg_logged;

/* display holds, GL thread -> display callback */
static volatile uint8_t s_hold_q[16];
static volatile uint32_t s_hold_w, s_hold_r;
static void hold_push(int n) { s_hold_q[s_hold_w & 15u] = (uint8_t)n; __atomic_store_n(&s_hold_w, s_hold_w + 1, __ATOMIC_RELEASE); }
int glq_fg_hold_pop(void)
{
    uint32_t r = s_hold_r;
    if (r == __atomic_load_n(&s_hold_w, __ATOMIC_ACQUIRE)) return 0;
    {
        int n = s_hold_q[r & 15u];
        s_hold_r = r + 1;
        return n;
    }
}

static inline uint32_t fnv(uint32_t h, uint32_t v) { return (h ^ v) * 16777619u; }
static uint32_t hash_words(uint32_t h, const uint32_t *w, uint32_t n) { uint32_t i; for (i = 0; i < n; i++) h = fnv(h, w[i]); return h; }

static void fg_mode_init(void)
{
    const char *e;
    if (s_fg_mode >= 0) return;
    e = getenv("RECOMP_FG");
#if defined(GLQ_DESKTOP)
    s_fg_mode = e ? atoi(e) : 0;
#else
    s_fg_mode = e ? atoi(e) : FG_INTERP;
#endif
    if (s_fg_mode < 0 || s_fg_mode > 3) s_fg_mode = 0;
    if ((e = getenv("RECOMP_FG_SKIP"))) s_fg_skip = atoi(e) != 0;
    if ((e = getenv("RECOMP_FG_T"))) s_fg_t = (float)atof(e);
    if (s_fg_mode == FG_EXTRAP && !getenv("RECOMP_FG_T")) s_fg_t = 1.5f;
    if (s_fg_mode == FG_DUP) s_fg_t = 1.0f;
    if ((e = getenv("RECOMP_FG_TOL"))) s_fg_tol = (float)atof(e);
    if ((e = getenv("RECOMP_FG_CMPN"))) s_fg_cmpn = (uint32_t)atoi(e);
    if ((e = getenv("RECOMP_FG_NBR"))) s_fg_nbr = atoi(e) != 0;
    if ((e = getenv("RECOMP_FG_AB"))) s_fg_ab = atoi(e);
    if ((e = getenv("RECOMP_FG_LOG"))) s_fg_logn = atoi(e);
    s_fg_dump = getenv("RECOMP_FG_DUMP");
    if ((e = getenv("RECOMP_FG_DUMP_EVERY"))) s_fg_dump_every = atoi(e) > 0 ? atoi(e) : 1;
    if ((e = getenv("RECOMP_FG_DUMP_FROM"))) s_fg_dump_from = atoi(e);
    s_fg_engaged = 1;
}

static void *fg_alloc(size_t bytes)
{
#if defined(GLQ_DESKTOP)
    return calloc(1, bytes);
#else
    SceUID b = sceKernelAllocMemBlock("glq_fg", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, (bytes + 0xFFFu) & ~0xFFFu, NULL);
    void *p = NULL;
    if (b < 0 || sceKernelGetMemBlockBase(b, &p) < 0) return NULL;
    return p;
#endif
}

#if FG_PK
static void fg_selftest(void);
#endif
static void fg_init(void)
{
    int i;
    fg_mode_init();
    if (s_fg_mode <= 0) {
        fprintf(stderr, "[FG] frame generation off (RECOMP_FG=0)\n");
        return;
    }
    for (i = 0; i < 2; i++) {
        s_fd[i] = (FgDraw *)fg_alloc(FG_MAXDRAWS * sizeof(FgDraw));
        s_fa[i] = (uint32_t *)fg_alloc(FG_ARENA * 4u);
    }
#if FG_PK
    for (i = 0; i < 2; i++) s_fp[i] = (FgPk *)fg_alloc(FG_MAXDRAWS * sizeof(FgPk));
    if (!s_fp[0] || !s_fp[1]) s_fd[0] = NULL;
#endif
    if (!s_fd[0] || !s_fd[1] || !s_fa[0] || !s_fa[1]) {
        fprintf(stderr, "[FG] no memory for frame generation: off\n");
        s_fg_mode = 0;
        return;
    }
#if FG_PK
    fg_selftest();
#endif
    /* build 107: tracked only while the player's setting has it on (no GL-thread cost otherwise);
     * turned on later, it waits two frames before the first second drawing (fg_frame_start) */
    s_fg_live = s_fg_user ? 1 : 0;
#if FG_PK
    vglDrawPacketHook = s_fg_live ? fg_pk_hook : NULL;
#endif
    fprintf(stderr, "[FG] frame generation: %s, t=%.2f, tolerance %.2f, small render targets %s%s\n",
            s_fg_mode == FG_INTERP ? "in-between frames (interpolated)" : s_fg_mode == FG_EXTRAP ? "frames ahead (extrapolated)" : "each frame twice (cost probe)",
            (double)s_fg_t, (double)s_fg_tol, s_fg_skip ? "reused" : "drawn again", s_fg_ab > 0 ? ", on/off A/B" : "");
}

/* ---- state tracking (every record, live and again) --------------------------- */
static int cap_slot(GLenum c)
{
    int i;
    for (i = 0; i < s_sh.ncap; i++) if (s_sh.cap[i] == c) return i;
    if (s_sh.ncap >= FG_NCAP) return -1;
    s_sh.cap[s_sh.ncap] = c;
    return s_sh.ncap++;
}
static uint32_t s_fg_replaying;
static GLuint bound_tex(GLenum target)
{
    const uint32_t u = s_sh.unit & 7u;
    return target == GL_TEXTURE_2D ? ((s_sh.t2d_seen >> u) & 1u ? s_sh.t2d[u] : 0)
                                   : ((s_sh.tcube_seen >> u) & 1u ? s_sh.tcube[u] : 0);
}
static FgTp *tp_slot(GLuint tex, GLenum pname)
{
    uint32_t h = fnv(fnv(2166136261u, tex), pname), i;
    for (i = 0; i < 64; i++) {
        FgTp *e = &s_tp[(h + i) & (FG_TPN - 1)];
        if ((e->tex == tex && e->pname == pname) || e->tex == 0) return e;
    }
    return NULL;
}
static void fg_texparam(GLenum target, GLenum pname, uint32_t v)
{
    const GLuint tex = bound_tex(target);
    FgTp *e;
    if (!tex) return;
    e = tp_slot(tex, pname);
    if (!e) return;
    if (!FG_PK && !s_fg_replaying && e->tex == tex && e->val != v) {
        uint32_t i;
        for (i = 0; i < s_ntpu; i++) if (s_tpu[i].tex == tex && s_tpu[i].pname == pname) break;
        if (i == s_ntpu) {
            if (s_ntpu < 512u) { s_tpu[s_ntpu].tex = tex; s_tpu[s_ntpu].target = target; s_tpu[s_ntpu].pname = pname; s_tpu[s_ntpu].old = e->val; s_ntpu++; }
            else s_tpu_over = 1;
        }
    }
    e->tex = tex; e->pname = pname; e->val = v;
}

static void fg_track(const uint32_t *q)
{
    GlShadow *s = &s_sh;
    switch (q[0] & 0xFFu) {
    case Q_ACTIVETEX: s->unit = q[1] - GL_TEXTURE0; s->seen |= SS_UNIT; break;
    case Q_BINDTEX: {
        const uint32_t u = s->unit & 7u;
        if (q[1] == GL_TEXTURE_2D) { s->t2d[u] = q[2]; s->t2d_seen |= 1u << u; }
        else if (q[1] == GL_TEXTURE_CUBE_MAP) { s->tcube[u] = q[2]; s->tcube_seen |= 1u << u; }
        break;
    }
    case Q_TEXPARAMI: fg_texparam(q[1], q[2], q[3]); break;
    case Q_ENABLE: case Q_DISABLE: {
        int k = cap_slot(q[1]);
        if (k >= 0) s->on[k] = (q[0] & 0xFFu) == Q_ENABLE;
        break;
    }
    case Q_BLENDFUNC: s->bsf = q[1]; s->bdf = q[2]; s->seen |= SS_BF; break;
    case Q_BLENDEQ: s->beq = q[1]; s->seen |= SS_BE; break;
    case Q_BLENDCOLOR: memcpy(s->bcol, &q[1], 16); s->seen |= SS_BC; break;
    case Q_DEPTHFUNC: s->dfunc = q[1]; s->seen |= SS_DF; break;
    case Q_DEPTHMASK: s->dmask = q[1]; s->seen |= SS_DM; break;
    case Q_COLORMASK: memcpy(s->cmask, &q[1], 16); s->seen |= SS_CM; break;
    case Q_STENCILFUNC: s->sfunc = q[1]; s->sref = q[2]; s->sfmask = q[3]; s->seen |= SS_SF; break;
    case Q_STENCILOP: s->sop[0] = q[1]; s->sop[1] = q[2]; s->sop[2] = q[3]; s->seen |= SS_SO; break;
    case Q_STENCILMASK: s->swmask = q[1]; s->seen |= SS_SM; break;
    case Q_CULL: s->cull = q[1]; s->seen |= SS_CU; break;
    case Q_FRONT: s->front = q[1]; s->seen |= SS_FR; break;
    case Q_VIEWPORT: memcpy(s->vp, &q[1], 16); s->seen |= SS_VP; break;
    case Q_SCISSOR: memcpy(s->sc, &q[1], 16); s->seen |= SS_SC; break;
    case Q_CLEARCOLOR: memcpy(s->ccol, &q[1], 16); s->seen |= SS_CC; break;
    case Q_CLEARDEPTH: s->cdepth = q[1]; s->seen |= SS_CD; break;
    case Q_CLEARSTENCIL: s->cstencil = q[1]; s->seen |= SS_CS; break;
    case Q_BINDFBO: s->fbo = q[2]; s->seen |= SS_FBO; break;
    case Q_BINDVAO: s->vao = q[1]; s->seen |= SS_VAO; break;
    case Q_BINDBUF:
        if (q[1] == GL_ARRAY_BUFFER) { s->abuf = q[2]; s->seen |= SS_ABUF; }
        else if (q[1] == GL_ELEMENT_ARRAY_BUFFER) { s->ebuf = q[2]; s->seen |= SS_EBUF; }
        break;
    case Q_BUFDATA: {
        const uint32_t dw = q[4] ? (q[2] + 3u) / 4u : 0;
        const uint32_t h = hash_words(fnv(2166136261u, q[2]), &q[5], dw < 16u ? dw : 16u);
        if (q[1] == GL_ARRAY_BUFFER) s_vsrc = h; else if (q[1] == GL_ELEMENT_ARRAY_BUFFER) s_isrc = h;
        break;
    }
    case Q_VBOPTR: s_vsrc = fnv(0x9E3779B9u, q[2]); break;
    case Q_VBOUP: {
        const uint32_t dw = (q[2] + 3u) / 4u;
        s_vsrc = hash_words(fnv(0x85EBCA6Bu, q[2]), &q[3], dw < 16u ? dw : 16u);
        break;
    }
    case Q_ATTRPTR:
        if (s->vao == 0 && q[1] < 16u) {
            FgAttr *a = &s->a0[q[1]];
            a->size = q[2]; a->type = q[3]; a->norm = q[4]; a->stride = q[5]; a->ptr = q[6]; a->buf = s->abuf; a->set = 1;
        }
        break;
    case Q_ENATTR: case Q_DISATTR:
        if (s->vao == 0 && q[1] < 16u) { s->a0[q[1]].en = (q[0] & 0xFFu) == Q_ENATTR; s->a0[q[1]].enset = 1; }
        break;
    case Q_ATTR4F: if (q[1] < 16u) { memcpy(s->cur[q[1]], &q[2], 16); s->cur_seen |= 1u << q[1]; } break;
    case Q_USEPROG: s->prog = q[1]; s->seen |= SS_PROG; break;
    default: break;
    }
}

/* Make GL's state the shadow's (what was seen of it). */
static __attribute__((unused)) void fg_apply(const GlShadow *s)
{
    int i;
    if (s->seen & SS_FBO) glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
    glBindVertexArray(0);
    for (i = 0; i < 16; i++) {
        const FgAttr *a = &s->a0[i];
        if (a->set) {
            glBindBuffer(GL_ARRAY_BUFFER, a->buf);
            glVertexAttribPointer((GLuint)i, (GLint)a->size, a->type, (GLboolean)a->norm, (GLsizei)a->stride, (const void *)a->ptr);
        }
        if (a->enset) { if (a->en) glEnableVertexAttribArray((GLuint)i); else glDisableVertexAttribArray((GLuint)i); }
    }
    if (s->seen & SS_VAO) glBindVertexArray(s->vao);
    if (s->seen & SS_EBUF) glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s->ebuf);
    glBindBuffer(GL_ARRAY_BUFFER, (s->seen & SS_ABUF) ? s->abuf : 0);
    for (i = 0; i < 16; i++) if ((s->cur_seen >> i) & 1u) glVertexAttrib4fv((GLuint)i, (const GLfloat *)s->cur[i]);
    for (i = 0; i < 8; i++) {
        if (!(((s->t2d_seen | s->tcube_seen) >> i) & 1u)) continue;
        glActiveTexture(GL_TEXTURE0 + (GLenum)i);
        if ((s->t2d_seen >> i) & 1u) glBindTexture(GL_TEXTURE_2D, s->t2d[i]);
        if ((s->tcube_seen >> i) & 1u) glBindTexture(GL_TEXTURE_CUBE_MAP, s->tcube[i]);
    }
    if (s->seen & SS_UNIT) glActiveTexture(GL_TEXTURE0 + s->unit);
    if (s->seen & SS_PROG) glUseProgram(s->prog);
    for (i = 0; i < s->ncap; i++) { if (s->on[i]) glEnable(s->cap[i]); else glDisable(s->cap[i]); }
    if (s->seen & SS_BF) glBlendFunc(s->bsf, s->bdf);
    if (s->seen & SS_BE) glBlendEquation(s->beq);
#if defined(GLQ_DESKTOP)
    if (s->seen & SS_BC) glBlendColor(bitsf(s->bcol[0]), bitsf(s->bcol[1]), bitsf(s->bcol[2]), bitsf(s->bcol[3]));
#endif
    if (s->seen & SS_DF) glDepthFunc(s->dfunc);
    if (s->seen & SS_DM) glDepthMask((GLboolean)s->dmask);
    if (s->seen & SS_CM) glColorMask((GLboolean)s->cmask[0], (GLboolean)s->cmask[1], (GLboolean)s->cmask[2], (GLboolean)s->cmask[3]);
    if (s->seen & SS_SF) glStencilFunc(s->sfunc, (GLint)s->sref, s->sfmask);
    if (s->seen & SS_SO) glStencilOp(s->sop[0], s->sop[1], s->sop[2]);
    if (s->seen & SS_SM) glStencilMask(s->swmask);
    if (s->seen & SS_CU) glCullFace(s->cull);
    if (s->seen & SS_FR) glFrontFace(s->front);
    if (s->seen & SS_VP) glViewport(s->vp[0], s->vp[1], s->vp[2], s->vp[3]);
    if (s->seen & SS_SC) glScissor(s->sc[0], s->sc[1], s->sc[2], s->sc[3]);
    if (s->seen & SS_CC) glClearColor(bitsf(s->ccol[0]), bitsf(s->ccol[1]), bitsf(s->ccol[2]), bitsf(s->ccol[3]));
    if (s->seen & SS_CD) glClearDepthf(bitsf(s->cdepth));
    if (s->seen & SS_CS) glClearStencil((GLint)s->cstencil);
}

#if FG_PK
/* build 107: the Vita's second drawing makes again only this state (fg_replay), so only this is put
 * to the frame's start and back to its end -- not programs, textures or vertex arrays, which it
 * never touches (and which a shadow started mid-game may not know right) */
static void fg_apply_replay(const GlShadow *s)
{
    int i;
    if (s->seen & SS_FBO) glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
    for (i = 0; i < s->ncap; i++) { if (s->on[i]) glEnable(s->cap[i]); else glDisable(s->cap[i]); }
    if (s->seen & SS_BF) glBlendFunc(s->bsf, s->bdf);
    if (s->seen & SS_BE) glBlendEquation(s->beq);
    if (s->seen & SS_DF) glDepthFunc(s->dfunc);
    if (s->seen & SS_DM) glDepthMask((GLboolean)s->dmask);
    if (s->seen & SS_CM) glColorMask((GLboolean)s->cmask[0], (GLboolean)s->cmask[1], (GLboolean)s->cmask[2], (GLboolean)s->cmask[3]);
    if (s->seen & SS_SF) glStencilFunc(s->sfunc, (GLint)s->sref, s->sfmask);
    if (s->seen & SS_SO) glStencilOp(s->sop[0], s->sop[1], s->sop[2]);
    if (s->seen & SS_SM) glStencilMask(s->swmask);
    if (s->seen & SS_CU) glCullFace(s->cull);
    if (s->seen & SS_FR) glFrontFace(s->front);
    if (s->seen & SS_VP) glViewport(s->vp[0], s->vp[1], s->vp[2], s->vp[3]);
    if (s->seen & SS_SC) glScissor(s->sc[0], s->sc[1], s->sc[2], s->sc[3]);
    if (s->seen & SS_CC) glClearColor(bitsf(s->ccol[0]), bitsf(s->ccol[1]), bitsf(s->ccol[2]), bitsf(s->ccol[3]));
    if (s->seen & SS_CD) glClearDepthf(bitsf(s->cdepth));
    if (s->seen & SS_CS) glClearStencil((GLint)s->cstencil);
}
#endif

/* ---- uniforms ------------------------------------------------------------------ */
static FgU *fg_uent(FgProg *p, GLint loc, uint16_t kind, uint32_t n)
{
    uint32_t i;
    if (p->lastu < p->nu && p->u[p->lastu].loc == loc && p->u[p->lastu].kind == kind && p->u[p->lastu].n >= n)
        return &p->u[p->lastu];
    for (i = p->nu; i-- > 0; )
        if (p->u[i].loc == loc && p->u[i].kind == kind) {
            if (p->u[i].n < n) break;          /* grew: a new entry after the others */
            p->lastu = i;
            return &p->u[i];
        }
    if (p->nu == p->cu) {
        uint32_t c = p->cu ? p->cu * 2u : 16u;
        FgU *nu = (FgU *)realloc(p->u, c * sizeof(FgU));
        if (!nu) return NULL;
        p->u = nu; p->cu = c;
    }
    if (p->nval + n > p->cval) {
        uint32_t c = p->cval ? p->cval : 256u;
        uint32_t *v, *g;
        while (c < p->nval + n) c *= 2u;
        v = (uint32_t *)realloc(p->val, c * 4u);
        if (!v) return NULL;
        p->val = v;
        g = (uint32_t *)realloc(p->gl, c * 4u);
        if (!g) return NULL;
        p->gl = g;
        p->cval = c;
    }
    p->u[p->nu].loc = loc; p->u[p->nu].kind = kind; p->u[p->nu].n = (uint16_t)n; p->u[p->nu].off = p->nval;
    memset(p->val + p->nval, 0, n * 4u);
    p->nval += n;
    p->lastu = p->nu;
    return &p->u[p->nu++];
}
static void fg_unif(const uint32_t *q)
{
#if FG_PK
    (void)q;                                 /* (the Vita's packets carry the uniforms) */
}
static __attribute__((unused)) void fg_unif_unused(const uint32_t *q)
{
#endif
    const uint32_t op = q[0] & 0xFFu, prog = s_sh.prog;
    FgProg *p;
    FgU *u;
    uint32_t n;
    const uint32_t *d;
    if (prog >= FG_MAXPROG) { s_fcur_ok = 0; return; }
    p = &s_fgp[prog];
    if (op == Q_UNIF4FV) { n = q[2] * 4u; d = &q[3]; }
    else { n = 1; d = &q[2]; }
    if (!n || n > 4096u) return;
    u = fg_uent(p, (GLint)q[1], op == Q_UNIF4FV ? 4 : op == Q_UNIF1I ? 1 : 2, n);
    if (!u) { s_fcur_ok = 0; return; }
    memcpy(p->val + u->off, d, n * 4u);
    p->snapgen = 0;                          /* the snapshot no longer says what it holds */
}
static void fg_unif_upload(const FgU *u, const uint32_t *v)
{
    switch (u->kind) {
    case 4: glUniform4fv(u->loc, (GLsizei)(u->n / 4u), (const GLfloat *)v); break;
    case 1: glUniform1i(u->loc, (GLint)v[0]); break;
    default: glUniform1f(u->loc, bitsf(v[0])); break;
    }
}

/* ---- draws, live ------------------------------------------------------------- */
static void fg_draw_live(const uint32_t *q)
{
    const uint32_t op = q[0] & 0xFFu, c = (uint32_t)s_fcur;
    uint32_t key = 2166136261u, prog = s_sh.prog, i;
    FgDraw *d;
    FgProg *p;
    if (s_fnd[c] >= FG_MAXDRAWS || prog >= FG_MAXPROG) { s_fcur_ok = 0; return; }
    key = fnv(key, prog); key = fnv(key, op); key = fnv(key, q[1]);
    if (op == Q_DRAWRANGE) {
        const uint32_t count = q[4], iw = q[6] == 0xFFFFFFFFu ? (count * type_bytes(q[5]) + 3u) / 4u : 0;
        key = fnv(key, count);
        key = iw ? hash_words(key, &q[8], iw < 16u ? iw : 16u) : fnv(fnv(key, q[6]), s_isrc);
        if (q[7]) { const uint32_t *cl = &q[8 + iw]; key = hash_words(fnv(key, q[7]), cl + CLI_HDR_WORDS, q[7] - CLI_HDR_WORDS < 16u ? q[7] - CLI_HDR_WORDS : 16u); }
        else key = fnv(key, s_vsrc);
    } else {
        key = fnv(fnv(key, q[2]), q[3]);
        if (q[4]) { const uint32_t *cl = &q[5]; key = hash_words(fnv(key, q[4]), cl + CLI_HDR_WORDS, q[4] - CLI_HDR_WORDS < 16u ? q[4] - CLI_HDR_WORDS : 16u); }
        else key = fnv(key, s_vsrc);
    }
    for (i = 0; i < 4; i++) key = fnv(key, ((s_sh.t2d_seen >> i) & 1u) ? s_sh.t2d[i] : 0u);
    key = fnv(key, (s_sh.tcube_seen & 1u) ? s_sh.tcube[0] : 0u);
#if FG_PK
    d = &s_fd[c][s_fnd[c]];
    d->key = key; d->prog = prog; d->soff = 0; d->sn = 0; d->m = -1; d->skip = 0; d->jumps = 0;
    s_fp[c][s_fnd[c]].ok = 0;
    s_fg_pkslot = (int32_t)s_fnd[c]++;
    (void)p;
    return;
#endif
    p = &s_fgp[prog];
    if (p->snapgen != s_fgen) {               /* (uniforms changed since its last draw: a new snapshot) */
        if (s_fna[c] + p->nval > FG_ARENA) { s_fcur_ok = 0; return; }
        if (p->nval) memcpy(s_fa[c] + s_fna[c], p->val, p->nval * 4u);
        p->snap = s_fna[c]; p->snapgen = s_fgen;
        s_fna[c] += p->nval;
    }
    d = &s_fd[c][s_fnd[c]++];
    d->key = key; d->prog = prog; d->soff = p->snap; d->sn = p->nval; d->m = -1; d->skip = 0; d->jumps = 0;
}

/* ---- the offscreen image the frame's present goes to ------------------------- */
static void nimg_make(int w, int h)
{
    if (s_nimg_tex && (s_nimg_w != w || s_nimg_h != h)) {
        glDeleteFramebuffers(1, &s_nimg_fbo); glDeleteTextures(1, &s_nimg_tex);
        s_nimg_fbo = s_nimg_tex = 0;
    }
    if (s_nimg_tex) return;
    glActiveTexture(GL_TEXTURE0);
    glGenTextures(1, &s_nimg_tex);
    glBindTexture(GL_TEXTURE_2D, s_nimg_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &s_nimg_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, s_nimg_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_nimg_tex, 0);
    s_nimg_w = w; s_nimg_h = h;
    fprintf(stderr, "[FG] frame image %dx%d (texture %u, framebuffer %u)\n", w, h, s_nimg_tex, s_nimg_fbo);
    /* back to what the records left bound */
    glBindTexture(GL_TEXTURE_2D, (s_sh.t2d_seen & 1u) ? s_sh.t2d[0] : 0);
    if (s_sh.seen & SS_UNIT) glActiveTexture(GL_TEXTURE0 + s_sh.unit);
    glBindFramebuffer(GL_FRAMEBUFFER, (s_sh.seen & SS_FBO) ? s_sh.fbo : 0);
}
static GLuint fg_fbo_live(GLuint f)
{
    if (f == 0 && s_fg_pres_pending) {
        s_fg_pres_pending = 0;
        if (s_fg_on_frame && s_fg_mode != FG_EXTRAP && s_nimg_fbo) { s_fg_redir = 1; return s_nimg_fbo; }
    }
    return f;
}
static void fg_misc(const uint32_t *q)
{
    if (s_fg_replaying || !s_fg_live) {
        if (!s_fg_live && (q[0] & 0xFFu) == Q_DEFDEL) goto del_now;
        return;
    }
    switch (q[0] & 0xFFu) {
    case Q_FGPRES:
        s_fg_pprog = q[1]; s_fg_ploc = (GLint)q[2]; s_fg_pw = (int)q[3]; s_fg_ph = (int)q[4];
        s_fg_pres_pending = 1;
        if (s_fg_on_frame && s_fg_mode != FG_EXTRAP) nimg_make(s_fg_pw, s_fg_ph);
        break;
    case Q_FGDIRTY: s_fg_dirty |= q[1]; break;
    case Q_DEFDEL: {
        uint32_t k = q[1] & 3u, i;
        if (q[1] == 4u) k = 3;   /* (renderbuffers share the framebuffers' list: see fg_deletes) */
        for (i = 0; i < q[2]; i++) {
            if (s_nfdel[k] < 256u) s_fdel[k][s_nfdel[k]++] = q[3 + i] | (q[1] == 4u ? 0x80000000u : 0u);
            else goto del_now;
        }
        break;
    }
    }
    return;
del_now:
    {
        GLsizei n = (GLsizei)q[2];
        const GLuint *ids = &q[3];
        switch (q[1]) {
        case 0: glDeleteTextures(n, ids); break;
        case 1: glDeleteBuffers(n, ids); break;
        case 2: glDeleteVertexArrays(n, ids); break;
        case 3: glDeleteFramebuffers(n, ids); break;
        default: glDeleteRenderbuffers(n, ids); break;
        }
    }
}
static void fg_deletes(void)
{
    uint32_t i;
    /* (framebuffers before what they have attached, as the renderer deleted them) */
    for (i = 0; i < s_nfdel[3]; i++) {
        GLuint id = s_fdel[3][i] & 0x7FFFFFFFu;
        if (s_fdel[3][i] & 0x80000000u) glDeleteRenderbuffers(1, &id); else glDeleteFramebuffers(1, &id);
    }
    if (s_nfdel[2]) glDeleteVertexArrays((GLsizei)s_nfdel[2], s_fdel[2]);
    if (s_nfdel[1]) glDeleteBuffers((GLsizei)s_nfdel[1], s_fdel[1]);
    if (s_nfdel[0]) glDeleteTextures((GLsizei)s_nfdel[0], s_fdel[0]);
    s_nfdel[0] = s_nfdel[1] = s_nfdel[2] = s_nfdel[3] = 0;
}

/* ---- matching this frame's draws with the frame before's --------------------- */
/* how far a draw's values moved: per vec4, |b - a| over |a| + |b| (floored) */
static __attribute__((unused)) void fg_compare(const FgProg *p, const uint32_t *a, uint32_t an, const uint32_t *b, uint32_t bn,
                       uint32_t *jumps, float *sum, float *worst, uint32_t *nvec)
{
    uint32_t i, k, n = an < bn ? an : bn, nv = 0, j = 0;
    float s = 0.0f, w = 0.0f;
    for (i = 0; i < p->nu; i++) {
        const FgU *u = &p->u[i];
        if (u->kind != 4 || u->off + u->n > n) continue;
        for (k = 0; k < u->n; k += 4) {
            const float *x = (const float *)(a + u->off + k), *y = (const float *)(b + u->off + k);
            const float d = fabsf(y[0] - x[0]) + fabsf(y[1] - x[1]) + fabsf(y[2] - x[2]) + fabsf(y[3] - x[3]);
            float m = fabsf(x[0]) + fabsf(x[1]) + fabsf(x[2]) + fabsf(x[3]) + fabsf(y[0]) + fabsf(y[1]) + fabsf(y[2]) + fabsf(y[3]);
            float r;
            if (d == 0.0f) { nv++; continue; }
            if (m < 1e-2f) m = 1e-2f;
            r = d / m;
            if (!(r <= s_fg_tol)) j++;         /* (NaN too) */
            if (r > w) w = r;
            s += r;
            nv++;
        }
    }
    *jumps = j; *sum = s; *worst = w; *nvec = nv;
}

/* build 115: the previous frame's draws grouped by key in O(n) -- generation-stamped slots (no 128 KB
 * clear a frame), counted, then filled in draw order (as the stable sort by key did) */
typedef struct { uint32_t key, gen; int32_t a, n, used, fill; } FgRun;
#define FG_RUNS 8192
static FgRun s_runs[FG_RUNS];
static uint32_t s_run_gen;
static int32_t s_order[FG_MAXDRAWS];
static FgRun *s_prun[FG_MAXDRAWS];
static uint8_t s_used[FG_MAXDRAWS];
static FgRun *run_slot(uint32_t key, int create)
{
    uint32_t h = (key ^ (key >> 13)) * 0x9E3779B1u, i;
    for (i = 0; i < 64; i++) {
        FgRun *r = &s_runs[(h + i) & (FG_RUNS - 1)];
        if (r->gen != s_run_gen) {
            if (!create) return NULL;
            r->gen = s_run_gen; r->key = key; r->a = -1; r->n = r->used = r->fill = 0;
            return r;
        }
        if (r->key == key) return r;
    }
    return NULL;
}
#if FG_PK
/* a draw's packet, as vitaGL hands it over right before drawing (on this thread, inside the GL call) */
static void fg_pk_hook(const vglDrawPacket *pk)
{
    const int c = s_fcur;
    FgPk *e;
    if (s_fg_pkslot < 0) return;
    e = &s_fp[c][s_fg_pkslot];
    s_fg_pkslot = -1;
    e->pk = *pk;
    e->ok = 1;
    e->voff = 0xFFFFFFFFu;
    if (pk->flags & VGL_PK_UNSUPPORTED) s_fg_unsup = 1;
    if (pk->vunif_size && pk->vunif_cpu) {
        if (pk->vunif == s_fg_lastv) e->voff = s_fg_lastvoff;      /* (no new upload since: the same values) */
        else {
            const uint32_t w = (pk->vunif_size + 3u) / 4u;
            if (s_fna[c] + w > FG_ARENA) { s_fcur_ok = 0; return; }
            memcpy(s_fa[c] + s_fna[c], pk->vunif_cpu, pk->vunif_size);
            e->voff = s_fna[c];
            s_fna[c] += w;
            s_fg_lastv = pk->vunif; s_fg_lastvoff = e->voff;
        }
    }
}

/* how far a draw's vertex uniforms moved, vec4 by vec4: |b - a| summed over |a| + |b| (floored);
 * more than the tolerance = a jump */
static __attribute__((unused)) void fg_cmp_ref(const float *a, const float *b, uint32_t nv, uint32_t *jumps, float *score, float *worst)
{
    uint32_t i, j = 0;
    float sd = 0.0f, sm = 0.0f, w = 0.0f;
    const float tol = s_fg_tol;
    for (i = 0; i < nv; i++) {
        const float32x4_t x = vld1q_f32(a + 4 * i), y = vld1q_f32(b + 4 * i);
        const float32x4_t d = vabdq_f32(x, y), m = vaddq_f32(vabsq_f32(x), vabsq_f32(y));
        const float32x2_t s2 = vpadd_f32(vpadd_f32(vget_low_f32(d), vget_high_f32(d)), vpadd_f32(vget_low_f32(m), vget_high_f32(m)));
        const float ds = vget_lane_f32(s2, 0);
        float ms = vget_lane_f32(s2, 1);
        if (ds == 0.0f) continue;
        if (ms < 1e-2f) ms = 1e-2f;
        if (!(ds <= tol * ms)) j++;
        sd += ds; sm += ms;
        if (worst && ds > w * ms) w = ds / ms;
    }
    *jumps = j;
    *score = sm > 0.0f ? sd / sm : 0.0f;
    if (worst) *worst = w;
}
/* the in-between values: per vec4, a + (b - a) t unless it jumped (then b) */
static __attribute__((unused)) void fg_lerp_ref(float *o, const float *a, const float *b, uint32_t nv, float t)
{
    uint32_t i;
    const float tol = s_fg_tol;
    const float32x4_t vt = vdupq_n_f32(t);
    for (i = 0; i < nv; i++) {
        const float32x4_t x = vld1q_f32(a + 4 * i), y = vld1q_f32(b + 4 * i);
        const float32x4_t d = vabdq_f32(x, y), m = vaddq_f32(vabsq_f32(x), vabsq_f32(y));
        const float32x2_t s2 = vpadd_f32(vpadd_f32(vget_low_f32(d), vget_high_f32(d)), vpadd_f32(vget_low_f32(m), vget_high_f32(m)));
        const float ds = vget_lane_f32(s2, 0);
        float ms = vget_lane_f32(s2, 1);
        if (ms < 1e-2f) ms = 1e-2f;
        vst1q_f32(o + 4 * i, (ds != 0.0f && ds <= tol * ms) ? vmlaq_f32(x, vsubq_f32(y, x), vt) : y);
    }
}
/* build 115: the same, four vec4s at a time -- the per-vec4 sums by a 4x4 transpose, no NEON-to-core
 * transfers in the loop (each vget_lane stalls the A9's pipeline) */
static inline float32x4_t hsum4(float32x4_t d0, float32x4_t d1, float32x4_t d2, float32x4_t d3)
{
    const float32x4x2_t t01 = vtrnq_f32(d0, d1), t23 = vtrnq_f32(d2, d3);
    const float32x4_t s01 = vaddq_f32(t01.val[0], t01.val[1]), s23 = vaddq_f32(t23.val[0], t23.val[1]);
    return vaddq_f32(vcombine_f32(vget_low_f32(s01), vget_low_f32(s23)), vcombine_f32(vget_high_f32(s01), vget_high_f32(s23)));
}
static void fg_cmp_raw(const float *a, const float *b, uint32_t nv, uint32_t *jumps, float *score, float *worst)
{
    const float32x4_t zero = vdupq_n_f32(0.0f), eps = vdupq_n_f32(1e-2f), tol = vdupq_n_f32(s_fg_tol);
    float32x4_t vsd = zero, vsm = zero, vw = zero;
    uint32x4_t vj = vdupq_n_u32(0);
    uint32_t i = 0, j, k;
    float sd, sm, w, tsc, tw;
    for (; i + 4u <= nv; i += 4u) {
        const float *pa = a + 4u * i, *pb = b + 4u * i;
        const float32x4_t x0 = vld1q_f32(pa), x1 = vld1q_f32(pa + 4), x2 = vld1q_f32(pa + 8), x3 = vld1q_f32(pa + 12);
        const float32x4_t y0 = vld1q_f32(pb), y1 = vld1q_f32(pb + 4), y2 = vld1q_f32(pb + 8), y3 = vld1q_f32(pb + 12);
        const float32x4_t ds = hsum4(vabdq_f32(x0, y0), vabdq_f32(x1, y1), vabdq_f32(x2, y2), vabdq_f32(x3, y3));
        const float32x4_t m = hsum4(vaddq_f32(vabsq_f32(x0), vabsq_f32(y0)), vaddq_f32(vabsq_f32(x1), vabsq_f32(y1)),
                                    vaddq_f32(vabsq_f32(x2), vabsq_f32(y2)), vaddq_f32(vabsq_f32(x3), vabsq_f32(y3)));
        const uint32x4_t nz = vmvnq_u32(vceqq_f32(ds, zero));
        const float32x4_t ms = vbslq_f32(vcltq_f32(m, eps), eps, m);       /* (NaN stays, as before) */
        const uint32x4_t jmp = vandq_u32(nz, vmvnq_u32(vcleq_f32(ds, vmulq_f32(tol, ms))));
        vj = vsubq_u32(vj, jmp);
        vsd = vaddq_f32(vsd, vbslq_f32(nz, ds, zero));
        vsm = vaddq_f32(vsm, vbslq_f32(nz, ms, zero));
        if (worst) {
            float32x4_t rc = vrecpeq_f32(ms);
            float32x4_t ratio;
            rc = vmulq_f32(vrecpsq_f32(ms, rc), rc);
            ratio = vmulq_f32(ds, rc);
            vw = vbslq_f32(vandq_u32(nz, vcgtq_f32(ratio, vw)), ratio, vw);
        }
    }
    {
        const uint32x2_t j2 = vpadd_u32(vget_low_u32(vj), vget_high_u32(vj));
        const float32x2_t s2 = vpadd_f32(vget_low_f32(vsd), vget_high_f32(vsd)), m2 = vpadd_f32(vget_low_f32(vsm), vget_high_f32(vsm));
        const float32x2_t w2 = vpmax_f32(vget_low_f32(vw), vget_high_f32(vw));
        j = vget_lane_u32(j2, 0) + vget_lane_u32(j2, 1);
        sd = vget_lane_f32(s2, 0) + vget_lane_f32(s2, 1);
        sm = vget_lane_f32(m2, 0) + vget_lane_f32(m2, 1);
        w = vget_lane_f32(w2, 0) > vget_lane_f32(w2, 1) ? vget_lane_f32(w2, 0) : vget_lane_f32(w2, 1);
    }
    for (; i < nv; i++) {                       /* the last 0-3 vec4s one at a time */
        const float *pa = a + 4u * i, *pb = b + 4u * i;
        float ds = 0.0f, ms = 0.0f;
        for (k = 0; k < 4u; k++) { ds += fabsf(pa[k] - pb[k]); ms += fabsf(pa[k]) + fabsf(pb[k]); }
        if (ds == 0.0f) continue;
        if (ms < 1e-2f) ms = 1e-2f;
        if (!(ds <= s_fg_tol * ms)) j++;
        sd += ds; sm += ms;
        if (ds > w * ms) w = ds / ms;
    }
    tsc = sm > 0.0f ? sd / sm : 0.0f;
    tw = w;
    *jumps = j;
    *score = tsc;
    if (worst) *worst = tw;
}
static void fg_lerp_raw(float *o, const float *a, const float *b, uint32_t nv, float t)
{
    const float32x4_t zero = vdupq_n_f32(0.0f), eps = vdupq_n_f32(1e-2f), tol = vdupq_n_f32(s_fg_tol), vt = vdupq_n_f32(t);
    uint32_t i = 0;
    for (; i + 4u <= nv; i += 4u) {
        const float *pa = a + 4u * i, *pb = b + 4u * i;
        float *po = o + 4u * i;
        const float32x4_t x0 = vld1q_f32(pa), x1 = vld1q_f32(pa + 4), x2 = vld1q_f32(pa + 8), x3 = vld1q_f32(pa + 12);
        const float32x4_t y0 = vld1q_f32(pb), y1 = vld1q_f32(pb + 4), y2 = vld1q_f32(pb + 8), y3 = vld1q_f32(pb + 12);
        const float32x4_t ds = hsum4(vabdq_f32(x0, y0), vabdq_f32(x1, y1), vabdq_f32(x2, y2), vabdq_f32(x3, y3));
        const float32x4_t m = hsum4(vaddq_f32(vabsq_f32(x0), vabsq_f32(y0)), vaddq_f32(vabsq_f32(x1), vabsq_f32(y1)),
                                    vaddq_f32(vabsq_f32(x2), vabsq_f32(y2)), vaddq_f32(vabsq_f32(x3), vabsq_f32(y3)));
        const float32x4_t ms = vbslq_f32(vcltq_f32(m, eps), eps, m);
        const uint32x4_t lm = vandq_u32(vmvnq_u32(vceqq_f32(ds, zero)), vcleq_f32(ds, vmulq_f32(tol, ms)));
        const uint32x2_t l01 = vget_low_u32(lm), l23 = vget_high_u32(lm);
        vst1q_f32(po,      vbslq_f32(vdupq_lane_u32(l01, 0), vmlaq_f32(x0, vsubq_f32(y0, x0), vt), y0));
        vst1q_f32(po + 4,  vbslq_f32(vdupq_lane_u32(l01, 1), vmlaq_f32(x1, vsubq_f32(y1, x1), vt), y1));
        vst1q_f32(po + 8,  vbslq_f32(vdupq_lane_u32(l23, 0), vmlaq_f32(x2, vsubq_f32(y2, x2), vt), y2));
        vst1q_f32(po + 12, vbslq_f32(vdupq_lane_u32(l23, 1), vmlaq_f32(x3, vsubq_f32(y3, x3), vt), y3));
    }
    if (i < nv) fg_lerp_ref(o + 4u * i, a + 4u * i, b + 4u * i, nv - i, t);
}
static void fg_selftest(void)
{   /* build 115: the four-at-a-time compare / in-between against the one-at-a-time ones, on made-up
         * uniform data (equal, moved a little, jumped, zero, tiny, NaN), every length 1..23 vec4s */
        static float a[23 * 4], b[23 * 4], o1[23 * 4], o2[23 * 4];
        uint32_t seed = 12345u, nv, k, cases = 0, bad_j = 0, bad_s = 0, bad_w = 0, bad_l = 0;
        for (k = 0; k < 40; k++)
            for (nv = 1; nv <= 23; nv++) {
                uint32_t i, j1, j2;
                float s1, s2, w1, w2;
                for (i = 0; i < nv * 4; i++) {
                    float x, y;
                    seed = seed * 1664525u + 1013904223u;
                    x = (float)((int32_t)(seed >> 8) - 0x800000) / 65536.0f;
                    switch ((seed >> 4) % 8u) {
                    case 0: y = x; break;
                    case 1: y = x * 1.01f; break;
                    case 2: y = x * 1.6f + 3.0f; break;
                    case 3: x = 0.0f; y = 0.0f; break;
                    case 4: x *= 1e-5f; y = x * 3.0f; break;
                    case 5: y = -x; break;
                    case 6: y = (k == 7 && i == 2) ? NAN : x + 0.25f; break;
                    default: y = x + 0.001f; break;
                    }
                    a[i] = x; b[i] = y;
                }
                fg_cmp_ref(a, b, nv, &j1, &s1, &w1);
                fg_cmp_raw(a, b, nv, &j2, &s2, &w2);
                cases++;
                if (j1 != j2) bad_j++;
                if (!(fabsf(s1 - s2) <= 1e-4f * (fabsf(s1) + 1e-6f)) && !(s1 != s1 && s2 != s2)) bad_s++;
                if (!(fabsf(w1 - w2) <= 2e-3f * (fabsf(w1) + 1e-6f)) && !(w1 != w1 && w2 != w2)) bad_w++;
                fg_lerp_ref(o1, a, b, nv, 0.5f);
                fg_lerp_raw(o2, a, b, nv, 0.5f);
                if (memcmp(o1, o2, nv * 16u)) bad_l++;
            }
        fprintf(stderr, "[FG] selftest (NEON compare / in-between): %u cases; differ: jumps %u, score %u, worst %u, in-between %u\n",
                cases, bad_j, bad_s, bad_w, bad_l);
}
static const float *pk_vals(int f, const FgPk *e) { return e->voff != 0xFFFFFFFFu ? (const float *)(s_fa[f] + e->voff) : NULL; }
#endif

/* Returns 1 when the frame is a cut (or nothing matched): not to be interpolated. */
static int fg_match(void)
{
    const int c = s_fcur, pv = 1 - s_fcur;
    const FgDraw *P = s_fd[pv];
    FgDraw *C = s_fd[c];
    const uint32_t np = s_fnd[pv], nc = s_fnd[c];
    uint32_t i, matched = 0, rej = 0;
    int32_t cursor = 0;
    static const int8_t koff[5] = { 0, -1, 1, -2, 2 };   /* (its own place first) */
    if (++s_run_gen == 0) { memset(s_runs, 0, sizeof s_runs); s_run_gen = 1; }
    for (i = 0; i < np; i++) {
        FgRun *r = run_slot(P[i].key, 1);
        s_prun[i] = r;
        if (r) r->n++;
    }
    for (i = 0; i < np; i++) {
        FgRun *r = s_prun[i];
        if (!r) continue;
        if (r->a < 0) { r->a = cursor; cursor += r->n; }
        s_order[r->a + r->fill++] = (int32_t)i;
    }
    memset(s_used, 0, np);
    for (i = 0; i < nc; i++) {
        FgDraw *d = &C[i];
        FgRun *r = run_slot(d->key, 0);
        int32_t occ, best = -1, k, t;
        float bests = 1e30f, bw = 0.0f;
        uint32_t bj = 0, bnv = 0;
        d->m = -1; d->jumps = 0;
        if (!r || r->n == 0) { s_fs_unm++; continue; }
        occ = r->used++;                       /* this draw's place among the frame's draws with its key */
        for (t = 0; t < 5; t++) {
            int32_t pi;
            uint32_t jumps, nvec = 0;
            float sum, worst = 0.0f, sc;
            k = occ + koff[t];
            if (k < 0 || k >= r->n) continue;
            pi = s_order[r->a + k];
            if (s_used[pi]) continue;
#if FG_PK
            {
                const FgPk *ea = &s_fp[pv][pi], *eb = &s_fp[c][i];
                const float *va = pk_vals(pv, ea), *vb = pk_vals(c, eb);
                if (!ea->ok || !eb->ok) continue;
                nvec = eb->pk.vunif_size / 16u;
                /* build 145: the choice needs only the start of the uniforms (the transforms; a skinned
                 * mesh's first bones) -- the in-between keeps this frame's value for any vec4 that jumped
                 * anyway (fg_lerp_raw). RECOMP_FG_CMPN=<vec4s> (default 48, 0 = all). */
                if (s_fg_cmpn && nvec > s_fg_cmpn) nvec = s_fg_cmpn;
                if (va && vb && ea->pk.vunif_size == eb->pk.vunif_size)
                    fg_cmp_raw(va, vb, nvec, &jumps, &sum, &worst);
                else if (!va && !vb) { jumps = 0; sum = 0.0f; }
                else continue;
            }
#else
            fg_compare(&s_fgp[d->prog], s_fa[pv] + P[pi].soff, P[pi].sn, s_fa[c] + d->soff, d->sn, &jumps, &sum, &worst, &nvec);
#endif
            sc = (float)jumps * 1000.0f + sum + (k == occ ? 0.0f : 0.01f);
            if (sc < bests) { bests = sc; best = pi; bj = jumps; bw = worst; bnv = nvec; }
            /* its own place with no jump: taken (build 145; before, only when it also moved less than the
             * 0.01 a neighbour pays -- with the camera moving that was almost never, so every draw was
             * compared with up to five candidates). RECOMP_FG_NBR=1: the old rule. */
            if (k == occ && jumps == 0 && (!s_fg_nbr || sum <= 0.01f)) break;
        }
        if (best < 0) { s_fs_unm++; continue; }
        {   /* the chosen one's worst move, for the histogram */
            uint32_t b;
            static const float edges[7] = { 0.0f, 0.02f, 0.05f, 0.1f, 0.2f, 0.35f, 0.6f };
            for (b = 0; b < 7 && bw > edges[b]; b++) ;
            s_fs_hist[b]++;
            s_fs_vec += bnv; s_fs_vecj += bj;
            /* a few values that jump (a wrapped timer, a flag) do not stop the rest from
             * moving; a draw where many do was matched with the wrong one, or moved too far */
            if (bj > 1u && bj * 8u > bnv) { rej++; s_fs_rej++; continue; }
        }
        s_used[best] = 1;
        d->m = best; d->jumps = (uint8_t)(bj > 255u ? 255u : bj);
        matched++; s_fs_lerp++;
    }
    s_fs_draws += nc;
    return (matched + rej) == 0 || (matched + rej >= 16u && rej * 2u > matched + rej) || matched * 4u < nc;
}

/* ---- the frame again ------------------------------------------------------------ */
static uint32_t s_fg_tmp[8192];
static __attribute__((unused)) void fg_draw_again(const FgDraw *d)
{
    FgProg *p = &s_fgp[d->prog];
    const uint32_t *nv = s_fa[s_fcur] + d->soff;
    const uint32_t *pv = d->m >= 0 ? s_fa[1 - s_fcur] + s_fd[1 - s_fcur][d->m].soff : NULL;
    const uint32_t pn = d->m >= 0 ? s_fd[1 - s_fcur][d->m].sn : 0;
    const float t = s_fg_t;
    uint32_t i, k;
    if (d->prog >= FG_MAXPROG || d->sn > 8192u) return;
    if (p->glgen != s_frep_gen) {             /* first draw of this program in this drawing: GL holds val */
        if (p->nval) memcpy(p->gl, p->val, p->nval * 4u);
        p->glgen = s_frep_gen;
    }
    for (i = 0; i < p->nu; i++) {
        const FgU *u = &p->u[i];
        uint32_t *o = s_fg_tmp + u->off;
        if (u->off + u->n > d->sn) continue;   /* (made after this draw) */
        if (u->kind == 4 && pv && u->off + u->n <= pn && s_fg_t != 1.0f) {
            for (k = 0; k < u->n; k += 4) {
                const float *x = (const float *)(pv + u->off + k), *y = (const float *)(nv + u->off + k);
                float *z = (float *)(o + k);
                const float dd = fabsf(y[0] - x[0]) + fabsf(y[1] - x[1]) + fabsf(y[2] - x[2]) + fabsf(y[3] - x[3]);
                float m = fabsf(x[0]) + fabsf(x[1]) + fabsf(x[2]) + fabsf(x[3]) + fabsf(y[0]) + fabsf(y[1]) + fabsf(y[2]) + fabsf(y[3]);
                if (m < 1e-2f) m = 1e-2f;
                if (dd != 0.0f && dd <= s_fg_tol * m) {
                    z[0] = x[0] + (y[0] - x[0]) * t; z[1] = x[1] + (y[1] - x[1]) * t;
                    z[2] = x[2] + (y[2] - x[2]) * t; z[3] = x[3] + (y[3] - x[3]) * t;
                } else
                    memcpy(z, y, 16);
            }
        } else
            memcpy(o, nv + u->off, u->n * 4u);
        if (memcmp(o, p->gl + u->off, u->n * 4u)) {
            fg_unif_upload(u, o);
            memcpy(p->gl + u->off, o, u->n * 4u);
            s_fs_up++;
        }
    }
}
/* uniforms back to the frame's last values (what the executor believes they are) */
static __attribute__((unused)) void fg_unif_restore(void)
{
    uint32_t pi, i;
    for (pi = 0; pi < FG_MAXPROG; pi++) {
        FgProg *p = &s_fgp[pi];
        int bound = 0;
        if (p->glgen != s_frep_gen || !p->nu) continue;
        for (i = 0; i < p->nu; i++) {
            const FgU *u = &p->u[i];
            if (memcmp(p->val + u->off, p->gl + u->off, u->n * 4u)) {
                /* (GL sets the current program's; vitaGL the location's own -- either way) */
                if (!bound) { glUseProgram(pi); bound = 1; }
                fg_unif_upload(u, p->val + u->off);
                memcpy(p->gl + u->off, p->val + u->off, u->n * 4u);
            }
        }
    }
}

static __attribute__((unused)) void fg_tp_undo(void)
{
    uint32_t i;
    if (!s_ntpu) return;
    glActiveTexture(GL_TEXTURE0);
    for (i = 0; i < s_ntpu; i++) {
        glBindTexture(s_tpu[i].target, s_tpu[i].tex);
        glTexParameteri(s_tpu[i].target, s_tpu[i].pname, (GLint)s_tpu[i].old);
    }
}

#if FG_PK
/* one draw again from its packet: vertex uniforms in between this frame's and its match's */
static void fg_draw_again_pk(const FgDraw *d, const FgPk *e)
{
    const float *vb = pk_vals(s_fcur, e);
    if (vb && d->m >= 0 && s_fg_t != 1.0f) {
        const FgPk *ea = &s_fp[1 - s_fcur][d->m];
        const float *va = pk_vals(1 - s_fcur, ea);
        const uint32_t n = e->pk.vunif_size;
        if (va && ea->pk.vunif_size == n && n <= sizeof s_fg_tmp) {
            /* build 115: interpolated straight into the new uniform buffer (no copy through s_fg_tmp) */
            float *o = (float *)vglDrawPacketReplayPrep(&e->pk, 0);
            if (o) {
                fg_lerp_raw(o, va, vb, n / 16u, s_fg_t);
                if (n & 15u) memcpy((uint8_t *)o + (n & ~15u), (const uint8_t *)vb + (n & ~15u), n & 15u);
            }
            vglDrawPacketReplayDraw(&e->pk);
            s_fs_up++;
            return;
        }
    }
    vglDrawPacketReplayPrep(&e->pk, 1);            /* (this frame's own uniform buffer) */
    vglDrawPacketReplayDraw(&e->pk);
}

/* The frame again from its packets: of its records only the state that is not in a packet --
 * framebuffers, viewport and scissor, depth/stencil/cull/blend state, clears -- is made again. */
static void fg_replay(const uint32_t *end)
{
    uint32_t r = s_fg_f0, di = 0;
    int skipping = 0;
    const uint64_t t0 = glq_now();
    static GlShadow end_state;
    end_state = s_sh;
    s_fg_replaying = 1;
    s_sh = s_sh0;
    fg_apply_replay(&s_sh0);
    vglDrawPacketReplayReset();
    for (;;) {
        const uint32_t *q = &s_q[r & Q_MASK];
        const uint32_t n = q[0] >> 8, op = q[0] & 0xFFu;
        if (q == end) break;
        switch (op) {
        case Q_BINDFBO:
            skipping = s_fg_skip && q[2] != 0 && q[2] < 4096u && s_fg_fclass[q[2]] == 2;
            fg_track(q);
            glBindFramebuffer(q[1], q[2]);
            vglDrawPacketReplayReset();
            break;
        case Q_CLEAR:          /* (vitaGL clears with its own programs and streams) */
            if (!skipping) { exec_record(q); vglDrawPacketReplayReset(); }
            break;
        case Q_DRAWRANGE: case Q_DRAWARR:
            if (di < s_fnd[s_fcur]) {
                const FgDraw *d = &s_fd[s_fcur][di];
                const FgPk *e = &s_fp[s_fcur][di];
                di++;
                if (skipping) { s_fs_skipd++; break; }
                if (e->ok) fg_draw_again_pk(d, e); else s_fs_nopk++;
            }
            break;
        case Q_ENABLE: case Q_DISABLE: case Q_BLENDFUNC: case Q_BLENDEQ: case Q_DEPTHFUNC: case Q_DEPTHMASK:
        case Q_COLORMASK: case Q_STENCILFUNC: case Q_STENCILOP: case Q_STENCILMASK: case Q_CULL: case Q_FRONT:
        case Q_VIEWPORT: case Q_SCISSOR: case Q_CLEARCOLOR: case Q_CLEARDEPTH: case Q_CLEARSTENCIL:
            exec_record(q);
            break;
        default:     /* programs, textures, buffers, vertex arrays, uniforms: in the packets */
            break;
        }
        r += n ? n : 1;
    }
    s_fg_replaying = 0;
    s_sh = end_state;                    /* (fg_swap makes GL's state this again) */
    s_fs_rep_us += glq_now() - t0;
}
#else
/* The frame's records again, [s_fg_f0, the swap record at `end`), into the screen. */
static void fg_replay(const uint32_t *end)
{
    uint32_t r = s_fg_f0, di = 0;
    int skipping = 0;
    const uint64_t t0 = glq_now();
    s_frep_gen++;
    s_fg_replaying = 1;
    fg_tp_undo();
    s_sh = s_sh0;
    fg_apply(&s_sh0);
    for (;;) {
        const uint32_t *q = &s_q[r & Q_MASK];
        const uint32_t n = q[0] >> 8, op = q[0] & 0xFFu;
        if (q == end) break;
        switch (op) {
        case Q_UNIF4FV: case Q_UNIF1I: case Q_UNIF1F:   /* (each draw sets them all) */
        case Q_FGPRES: case Q_FGDIRTY: case Q_DEFDEL: case Q_PAD: case Q_NOP:
            break;
        case Q_BINDFBO:
            skipping = s_fg_skip && q[2] != 0 && q[2] < 4096u && s_fg_fclass[q[2]] == 2;
            fg_track(q);
            glBindFramebuffer(q[1], q[2]);
            break;
        case Q_CLEAR:
            if (!skipping) exec_record(q);
            break;
        case Q_DRAWRANGE: case Q_DRAWARR:
            if (di < s_fnd[s_fcur]) {
                const FgDraw *d = &s_fd[s_fcur][di++];
                if (skipping) { s_fs_skipd++; break; }
                fg_draw_again(d);
            } else if (skipping) break;
            {   /* exec_record without the live hooks */
                const int live = s_fg_live;
                s_fg_live = 0;
                exec_record(q);
                s_fg_live = live;
            }
            break;
        default:
            exec_record(q);   /* (state: tracked again into s_sh, which ends as it did live) */
            break;
        }
        r += n ? n : 1;
    }
    s_fg_replaying = 0;
    fg_unif_restore();
    s_fs_rep_us += glq_now() - t0;
}
#endif

/* The frame image to the screen, with the present's own program. */
static void fg_blit(void)
{
    static const float quad[16] = { -1, -1, 0, 0,   1, -1, 1, 0,   -1, 1, 0, 1,   1, 1, 1, 1 };
    int a;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE); glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, s_nimg_w, s_nimg_h);
    glUseProgram(s_fg_pprog);
    {   /* build 123: the brightness lookup on unit 1 when the present goes through it */
        extern GLuint g_fg_present_lut;
        if (g_fg_present_lut) { glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, g_fg_present_lut); }
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s_nimg_tex);
    glUniform1i(s_fg_ploc, 0);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    for (a = 1; a < 8; a++) glDisableVertexAttribArray((GLuint)a);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, quad);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    {   /* the present program's u_tex back to what the executor set */
        FgProg *p = s_fg_pprog < FG_MAXPROG ? &s_fgp[s_fg_pprog] : NULL;
        uint32_t i;
        if (p) for (i = 0; i < p->nu; i++) if (p->u[i].loc == s_fg_ploc && p->u[i].kind == 1) fg_unif_upload(&p->u[i], p->val + p->u[i].off);
    }
}

#if defined(GLQ_DESKTOP)
static void fg_dump(uint32_t frame, const char *what)
{
    char path[512];
    FILE *f;
    int w = s_fg_pw > 0 ? s_fg_pw : 640, h = s_fg_ph > 0 ? s_fg_ph : 480, y;
    uint8_t *px = (uint8_t *)malloc((size_t)w * h * 4);
    if (!px) return;
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    snprintf(path, sizeof path, "%s/f%05u_%s.ppm", s_fg_dump, frame, what);
    if ((f = fopen(path, "wb"))) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (y = h - 1; y >= 0; y--) {
            int x;
            for (x = 0; x < w; x++) fwrite(px + ((size_t)y * w + x) * 4, 1, 3, f);
        }
        fclose(f);
    }
    free(px);
}
#define FG_DUMP(fr, w) do { if (s_fg_dump && (fr) >= (uint32_t)s_fg_dump_from && ((fr) % (uint32_t)s_fg_dump_every) < 2u) fg_dump((fr), (w)); } while (0)
#else
#define FG_DUMP(fr, w) ((void)0)
#endif

static uint32_t s_fg_fno;              /* frames swapped, ever (dump names) */
static void fg_swap(const uint32_t *q)
{
    int can = s_fg_on_frame, why = 0;
    s_fs_frames++;
    s_fg_fno++;
    if (!can) { s_fs_off++; why = 1; }
    else if (!s_fg_keep || s_fg_released) { can = 0; s_fs_notkept++; why = 2; }
    else if (s_fg_dirty || s_tpu_over) { can = 0; s_fs_dirty++; why = 3; }
    else if (!s_fprev_ok || !s_fcur_ok) { can = 0; if (!s_fcur_ok) s_fs_over++; else s_fs_noprev++; why = 4; }
    else if (s_fg_mode != FG_EXTRAP && !s_fg_redir) { can = 0; s_fs_noredir++; why = 5; }
#if FG_PK
    else if (s_fg_unsup) { can = 0; s_fs_unsupf++; why = 7; }
#endif
    if (can && s_fg_mode != FG_DUP) {
        const uint64_t tm = glq_now();
        const int cut = fg_match();
        s_fs_match_us += glq_now() - tm;
        if (cut) { can = 0; s_fs_cut++; why = 6; }
    }
    if (s_fg_logn > 0 && s_fg_logged < (uint32_t)s_fg_logn) {
        uint32_t i, nm = 0;
        for (i = 0; i < s_fnd[s_fcur]; i++) nm += s_fd[s_fcur][i].m >= 0;
        s_fg_logged++;
        fprintf(stderr, "[FG] frame %u: %u draws, %u matched, %s\n", s_fg_fno, s_fnd[s_fcur], nm,
                can ? "doubled" : why == 1 ? "off" : why == 2 ? "not kept" : why == 3 ? "dirty" : why == 4 ? "no snapshot" : why == 5 ? "no present" : why == 7 ? "unsupported draw" : "cut");
    }
    if (s_fg_mode == FG_EXTRAP) {
        hold_push(can ? 1 : 0);
        glq_gpu_check();
        FG_DUMP(s_fg_fno, "n");
        vglSwapBuffers((GLboolean)q[1]);
        if (can) {
            fg_replay(q);
            hold_push(1);
            FG_DUMP(s_fg_fno, "i");
            vglSwapBuffers((GLboolean)q[1]);
            s_fs_doubled++;
        }
        glq_gpu_mark();
    } else {
        uint64_t ts;
        if (can) {
            fg_replay(q);
            hold_push(1);
            glq_gpu_check();
            FG_DUMP(s_fg_fno, "i");
            ts = glq_now();
            vglSwapBuffers((GLboolean)q[1]);
            s_fs_swap_us += glq_now() - ts;
            s_fs_doubled++;
        }
        ts = glq_now();
        if (s_fg_redir) fg_blit();
        hold_push(can ? 1 : 0);
        if (!can) glq_gpu_check();
        FG_DUMP(s_fg_fno, "n");
        vglSwapBuffers((GLboolean)q[1]);
        if (can) s_fs_swap_us += glq_now() - ts;
        glq_gpu_mark();
    }
#if FG_PK
    /* the replayed state, and the program the frame image's present changed */
    fg_apply_replay(&s_sh);
    if (s_sh.seen & SS_PROG) glUseProgram(s_sh.prog);
#else
    fg_apply(&s_sh);
#endif
    fg_deletes();
}

/* After a swap record: the next frame starts at r. */
static int s_fg_warm;
static void fg_frame_start(uint32_t r)
{
    if (s_fg_mode <= 0) return;
    if (!s_fg_user) {                    /* (the player's setting: off) */
        if (s_fg_live) {
            s_fg_live = 0;
            s_fg_keep = 0;
#if FG_PK
            vglDrawPacketHook = NULL;
#endif
            fprintf(stderr, "[FG] frame generation off (setting)\n");
        }
        return;
    }
    if (!s_fg_live) {
        s_fg_live = 1;
        s_fg_warm = 2;
        s_fcur_ok = 0;
#if FG_PK
        vglDrawPacketHook = fg_pk_hook;
#endif
        fprintf(stderr, "[FG] frame generation on (setting)\n");
    }
    /* this frame's snapshots become the frame before's */
    s_fprev_ok = s_fcur_ok;
    s_fs_snapw += s_fna[s_fcur];
    s_fcur = 1 - s_fcur;
    s_fnd[s_fcur] = s_fna[s_fcur] = 0;
    s_fcur_ok = 1;
    s_fgen++;
    s_sh0 = s_sh;
    s_ntpu = 0; s_tpu_over = 0;
    s_fg_dirty = 0; s_fg_redir = 0; s_fg_pres_pending = 0; s_fg_released = 0;
#if FG_PK
    s_fg_lastv = NULL; s_fg_unsup = 0; s_fg_pkslot = -1;
#endif
    {
        int on = s_fg_engaged && s_fg_user;
        if (s_fg_ab > 0) {
            static uint64_t t0;
            static int last = -1;
            const uint64_t now = glq_now();
            int ab;
            if (!t0) t0 = now;
            ab = (((now - t0) / 1000000u / (uint64_t)s_fg_ab) & 1u) == 0;
            if (ab != last) { fprintf(stderr, "[FG] A/B: frame generation %s from now (t=%.1f s)\n", ab ? "on" : "off", now / 1e6); last = ab; }
            on = on && ab;
        }
        if (s_fg_warm > 0) { s_fg_warm--; on = 0; }
        s_fg_on_frame = on;
    }
    s_fg_f0 = r;
    s_fg_keep = s_fg_on_frame;
    st_rel(&s_rf, r);
}

/* The producer needs the room this frame is kept in. */
static void fg_release(void)
{
    if (!s_fg_keep) return;
    s_fg_keep = 0;
    s_fg_released = 1;
    st_rel(&s_rf, s_r);
}

#if FG_PK
#define FG_NOPK s_fs_nopk
#define FG_UNSUPF s_fs_unsupf
#else
#define FG_NOPK 0u
#define FG_UNSUPF 0u
#endif
static void fg_report(double secs, uint32_t frames)
{
    (void)frames;
    if (!s_fg_live || !s_fs_frames) return;
    fprintf(stderr, "[FG] %u of %u frames doubled (%.1f shown/s); once: off %u, not kept %u, dirty %u, no snapshot %u/%u, "
                    "no present %u, cut %u | per doubled frame: %.0f draws, %.0f matched, %.0f rejected, %.0f unmatched, %.0f skipped (small targets), "
                    "%.0f uniform uploads, %.2f ms again + %.2f matching + %.2f in the two swaps (with the frame image), %.0f KB of uniform snapshots a frame, %u draws without a packet, %u frames with unsupported draws | moves %u/%u/%u/%u/%u/%u/%u/%u, values that jump %.1f%%\n",
            s_fs_doubled, s_fs_frames, (double)(s_fs_frames + s_fs_doubled) / secs, s_fs_off, s_fs_notkept, s_fs_dirty,
            s_fs_noprev, s_fs_over, s_fs_noredir, s_fs_cut,
            s_fs_doubled ? (double)s_fs_draws / s_fs_doubled : 0.0, s_fs_doubled ? (double)s_fs_lerp / s_fs_doubled : 0.0,
            s_fs_doubled ? (double)s_fs_rej / s_fs_doubled : 0.0, s_fs_doubled ? (double)s_fs_unm / s_fs_doubled : 0.0,
            s_fs_doubled ? (double)s_fs_skipd / s_fs_doubled : 0.0, s_fs_doubled ? (double)s_fs_up / s_fs_doubled : 0.0,
            s_fs_doubled ? (double)s_fs_rep_us / 1000.0 / s_fs_doubled : 0.0,
            s_fs_doubled ? (double)s_fs_match_us / 1000.0 / s_fs_doubled : 0.0, s_fs_doubled ? (double)s_fs_swap_us / 1000.0 / s_fs_doubled : 0.0,
            (double)s_fs_snapw * 4.0 / 1024.0 / s_fs_frames, FG_NOPK, FG_UNSUPF,
            s_fs_hist[0], s_fs_hist[1], s_fs_hist[2], s_fs_hist[3], s_fs_hist[4], s_fs_hist[5], s_fs_hist[6], s_fs_hist[7],
            s_fs_vec ? 100.0 * s_fs_vecj / s_fs_vec : 0.0);
    s_fs_frames = s_fs_doubled = s_fs_off = s_fs_notkept = s_fs_dirty = s_fs_noprev = s_fs_over = s_fs_noredir = s_fs_cut = 0;
    s_fs_draws = s_fs_lerp = s_fs_rej = s_fs_unm = s_fs_skipd = s_fs_up = s_fs_vec = s_fs_vecj = 0;
    s_fs_rep_us = s_fs_snapw = s_fs_match_us = s_fs_swap_us = 0;
#if FG_PK
    s_fs_nopk = s_fs_unsupf = 0;
    {   /* build 115: GXM state calls the replay made and skipped (the draw before had set them already) */
        extern uint32_t vgl_dah2_replay_sets[2];
        if (vgl_dah2_replay_sets[0] + vgl_dah2_replay_sets[1])
            fprintf(stderr, "[FG]   replay state calls: %u made, %u skipped as already set\n", vgl_dah2_replay_sets[0], vgl_dah2_replay_sets[1]);
        vgl_dah2_replay_sets[0] = vgl_dah2_replay_sets[1] = 0;
    }
#endif
    memset(s_fs_hist, 0, sizeof s_fs_hist);
}
#endif /* !GLQ_TEST */
