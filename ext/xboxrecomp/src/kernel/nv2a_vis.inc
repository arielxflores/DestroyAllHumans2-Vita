/* nv2a_vis.inc -- the GL side of the title's visibility tests (build 126).
 *
 * Included once: by nv2a_glq.c where the GL queue exists (the calls below then run on the GL thread, in
 * order with the frame's other records), else by nv2a_gpu_gl.inc (the desktop's direct GL).
 *
 * A visibility test on the Xbox: the title clears the GPU's pixel counter, draws something with counting
 * on (DAH2: one point sprite at a light -- the sun, a lamp, a headlight), and asks for a report: the number
 * of pixels that passed the depth test. D3D's GetVisibilityTestResult hands that to the title, which fades
 * the light's flare or glare sprite by it (count / size^2). The port never counted points, so every flare
 * stayed hidden.
 *
 * Here each test is an occlusion query (GL_SAMPLES_PASSED; vitaGL makes it a GXM visibility test) around
 * the test's own draw. Results are read without waiting, when the GPU has finished the scene that drew
 * them -- a frame or two later -- converted from the render target's pixels to the title's, and kept by
 * the test's report offset; the executor answers each GET_REPORT with the latest result for that offset.
 * A flare therefore follows what hides it a frame or two late, which nobody sees; waiting for the GPU
 * (the Xbox's way) would stall the Vita's frame.
 *
 * A query object is reused only after its result has been read: vitaGL clears a query's counters on the
 * CPU when it starts, and the GPU may still be adding up an earlier scene's. */

#define VIS_POOL 96                 /* vitaGL has 128 query objects; DAH2 makes 4-17 tests a frame */
#define VIS_TAB  1024               /* results, by report offset (direct-mapped) */

typedef struct { GLuint q; uint32_t key; float scale; int state; uint32_t frame; } VisQ;   /* state: 0 free, 1 counting, 2 waiting */
static VisQ s_visq[VIS_POOL];
static int s_vis_ready, s_vis_cur = -1;
static uint32_t s_vis_polls;
static uint64_t s_vis_tab[VIS_TAB];  /* key << 32 | pixels + 1 (0: nothing yet) -- written by the GL side only */
static uint32_t s_vis_issued, s_vis_read, s_vis_nofree;
static int s_vis_glog = -1;          /* RECOMP_VIS_LOG: the first results as the GPU gave them (build 128) */

static void vis_exec_poll(void)
{
    int i;
    if (!s_vis_ready) return;
    s_vis_polls++;
    for (i = 0; i < VIS_POOL; i++) {
        VisQ *v = &s_visq[i];
        GLuint avail = 0, n = 0;
        uint32_t px;
        if (v->state != 2) continue;
        glGetQueryObjectuiv(v->q, GL_QUERY_RESULT_AVAILABLE, &avail);
        if (!avail) continue;
        glGetQueryObjectuiv(v->q, GL_QUERY_RESULT, &n);       /* (available: no wait) */
        px = v->scale > 0.0f ? (uint32_t)((float)n / v->scale + 0.5f) : n;
        if (s_vis_glog > 0) {
            s_vis_glog--;
            fprintf(stderr, "[VIS] GL result %06X: %u samples (x%.2f -> %u px), query %d, %u polls after it ended\n",
                    v->key, n, (double)v->scale, px, i, s_vis_polls - v->frame);
        }
        __atomic_store_n(&s_vis_tab[(v->key >> 4) & (VIS_TAB - 1)], (uint64_t)v->key << 32 | (uint64_t)(px + 1u), __ATOMIC_RELEASE);
        v->state = 0;
        s_vis_read++;
    }
}

static void vis_exec_begin(uint32_t key)
{
    int i;
    if (!s_vis_ready) {
        GLuint ids[VIS_POOL];
        memset(ids, 0, sizeof ids);
        glGenQueries(VIS_POOL, ids);
        for (i = 0; i < VIS_POOL; i++) { s_visq[i].q = ids[i]; s_visq[i].state = ids[i] ? 0 : -1; }
        s_vis_ready = 1;
    }
    vis_exec_poll();
    s_vis_cur = -1;
    for (i = 0; i < VIS_POOL; i++)
        if (s_visq[i].state == 0) break;
    if (i == VIS_POOL) { s_vis_nofree++; return; }    /* every query still waiting: this test keeps its last answer */
    s_visq[i].key = key;
    s_visq[i].state = 1;
    if (s_vis_glog < 0) { const char *e = getenv("RECOMP_VIS_LOG"); s_vis_glog = e ? atoi(e) : 0; }
    glBeginQuery(GL_SAMPLES_PASSED, s_visq[i].q);
    s_vis_cur = i;
}

/* scale: the render target's pixels per title pixel (dynamic resolution, render scale) */
static void vis_exec_end(float scale)
{
    if (s_vis_cur < 0) return;
    glEndQuery(GL_SAMPLES_PASSED);
    s_visq[s_vis_cur].scale = scale;
    s_visq[s_vis_cur].state = 2;
    s_visq[s_vis_cur].frame = s_vis_polls;
    {   /* build 128 diagnostic RECOMP_VIS_SYNC=1: the result read at once (vitaGL ends the scene and waits
         * for the GPU) -- is a later scene overwriting the counts before the asynchronous read? */
        static int sync = -1;
        if (sync < 0) { const char *e = getenv("RECOMP_VIS_SYNC"); sync = e && e[0] == '1'; if (sync) fprintf(stderr, "[VIS] diagnostic: results read at once\n"); }
        if (sync) {
            VisQ *v = &s_visq[s_vis_cur];
            GLuint n = 0;
            uint32_t px;
            glGetQueryObjectuiv(v->q, GL_QUERY_RESULT, &n);
            px = scale > 0.0f ? (uint32_t)((float)n / scale + 0.5f) : n;
            if (s_vis_glog > 0) { s_vis_glog--; fprintf(stderr, "[VIS] GL result %06X at once: %u samples (x%.2f -> %u px)\n", v->key, n, (double)scale, px); }
            __atomic_store_n(&s_vis_tab[(v->key >> 4) & (VIS_TAB - 1)], (uint64_t)v->key << 32 | (uint64_t)(px + 1u), __ATOMIC_RELEASE);
            v->state = 0;
            s_vis_read++;
        }
    }
    s_vis_cur = -1;
    s_vis_issued++;
}

/* The executor's side (any thread): the latest result for a report offset. 1 if there is one. */
int glq_vis_result(uint32_t key, uint32_t *px)
{
    const uint64_t e = __atomic_load_n(&s_vis_tab[(key >> 4) & (VIS_TAB - 1)], __ATOMIC_ACQUIRE);
    if (!e || (uint32_t)(e >> 32) != key) return 0;
    *px = (uint32_t)e - 1u;
    return 1;
}

/* for the [FPS] line: tests made and read since the last call, and how often none was free */
void glq_vis_stats(uint32_t out[3])
{
    static uint32_t i0, r0, f0;
    out[0] = s_vis_issued - i0; out[1] = s_vis_read - r0; out[2] = s_vis_nofree - f0;
    i0 = s_vis_issued; r0 = s_vis_read; f0 = s_vis_nofree;
}
