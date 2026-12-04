/*
 * nv2a_glq.c - the GL thread (see nv2a_glq.h).
 *
 * One producer (the pushbuffer executor's thread) appends records to a ring
 * of 32-bit words; one consumer (this file's thread, on core 0) makes the GL
 * calls they describe, in order. A record is a header word (op | words << 8)
 * and its arguments; data a pointer argument referred to is copied in after
 * them. Records never wrap: one that does not fit before the end of the ring
 * is preceded by a pad to the end. Positions are free-running 32-bit counts
 * of words, published with release stores and read with acquire loads.
 *
 * Bounds: the producer waits when the ring is full, and at a buffer swap
 * when the GL thread has not finished the previous one -- so the two threads
 * are at most a frame apart, and the vertex cache's "drawn in the last four
 * frames, still in use" rule keeps covering what the GPU may still read.
 *
 * GLQ_TEST builds it on the desktop against a recording stub of GL, for the
 * self-test in tools (the order of calls out must be the order in).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define GLQ_IMPL 1
#if defined(GLQ_TEST)
#include "glq_test_gl.h"
#elif defined(GLQ_DESKTOP)
/* build 104: the desktop harness's queue -- no thread; the records are made on the executor's
 * thread as they are published (it holds the GL context), so frame generation can be checked
 * against real frames on the PC */
#include <epoxy/gl.h>
#include <time.h>
#else
#include <vitaGL.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#endif
#include "nv2a_glq.h"

#if defined(GLQ_DESKTOP)
#define Q_WORDS (1u << 24)               /* 64 MB: the desktop sends every vertex through it */
#else
#define Q_WORDS (1u << 20)               /* 4 MB */
#endif
#define Q_MASK  (Q_WORDS - 1)

enum {
    Q_PAD, Q_ACTIVETEX, Q_BINDTEX, Q_TEXPARAMI, Q_ENABLE, Q_DISABLE, Q_BLENDFUNC, Q_BLENDEQ,
    Q_DEPTHFUNC, Q_DEPTHMASK, Q_COLORMASK, Q_STENCILFUNC, Q_STENCILOP, Q_STENCILMASK, Q_CULL,
    Q_FRONT, Q_VIEWPORT, Q_SCISSOR, Q_BINDFBO, Q_BINDVAO, Q_BINDBUF, Q_BUFDATA, Q_ATTRPTR,
    Q_ENATTR, Q_DISATTR, Q_ATTR4F, Q_UNIF4FV, Q_UNIF1I, Q_UNIF1F, Q_USEPROG, Q_DRAWRANGE,
    Q_DRAWARR, Q_CLEAR, Q_CLEARCOLOR, Q_CLEARDEPTH, Q_CLEARSTENCIL, Q_SWAP, Q_VBOPTR, Q_VBOUP,
    Q_NOP,
    /* build 104, frame generation */
    Q_FGPRES,       /* the present follows: its program, u_tex location, screen size */
    Q_FGDIRTY,      /* this frame changed an object its earlier records used (reason) */
    Q_DEFDEL,       /* delete (kind, n, ids...) once the frame has been drawn again */
    Q_BLENDCOLOR,   /* (desktop) */
    Q_POLYOFFSET,   /* (build 110) */
    Q_VISBEGIN,     /* build 126: a visibility test's occlusion query starts (report offset) */
    Q_VISEND        /* ... and ends (render-target pixels per title pixel) */
};

static uint32_t s_q[Q_WORDS] __attribute__((aligned(64)));
static volatile uint32_t s_w __attribute__((aligned(64)));   /* producer position */
static volatile uint32_t s_r __attribute__((aligned(64)));   /* consumer position: made */
/* build 104: the producer's room ends at s_rf, not s_r -- with frame generation the GL thread
 * keeps the frame it is making (from its first record) until that frame's swap has drawn it
 * a second time; otherwise s_rf follows s_r */
static volatile uint32_t s_rf __attribute__((aligned(64)));
static volatile uint32_t s_swaps_q, s_swaps_done;
static volatile int s_cons_sleeping, s_prod_waiting, s_prod_room;
static int s_running, s_enabled = -1, s_inline;
/* stats: what the executor waited for, and how busy the GL thread was */
static uint64_t s_t_sync, s_t_full, s_t_swap, s_t_busy, s_t_swap_total;
static uint32_t s_n_sync, s_n_rec, s_n_bytes, s_n_pub, s_n_wake;

/* Build 40: records are published in batches. Each record used to be made
 * visible on its own -- a release store of s_w, a full fence to look at
 * s_cons_sleeping, and an acquire load of s_r for the room check: three
 * memory barriers a record, ~18 records a draw, and on the Cortex-A9 a
 * barrier waits for the stores before it (the record just written, often
 * to a line not yet in the cache). Now the producer writes at s_wl, checks
 * room against the consumer position it last saw (s_r_seen: s_r only grows,
 * so a stale value only under-states the room), and publishes s_w = s_wl at
 * each draw call, clear and swap, before it waits for anything, and when a
 * long run of records (vertex uploads) has built up. */
static uint32_t s_wl;            /* producer: end of what is written */
static uint32_t s_r_seen;        /* producer: s_r when last read */
static uint32_t s_unpub;         /* producer: words written since the last publish */
#define Q_PUBLISH_WORDS 4096u

#if defined(GLQ_DESKTOP)
static uint64_t glq_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000u + t.tv_nsec / 1000; }
static void wake_consumer(void) { }
static void wake_producer(void) { }
static void wait_consumer(void) { }
static void wait_producer(void) { }
#elif defined(GLQ_TEST)
#include <pthread.h>
#include <sched.h>
#include <time.h>
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cv_c = PTHREAD_COND_INITIALIZER, s_cv_p = PTHREAD_COND_INITIALIZER;
static uint64_t glq_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000u + t.tv_nsec / 1000; }
static void wake_consumer(void) { pthread_mutex_lock(&s_mx); pthread_cond_signal(&s_cv_c); pthread_mutex_unlock(&s_mx); }
static void wake_producer(void) { pthread_mutex_lock(&s_mx); pthread_cond_signal(&s_cv_p); pthread_mutex_unlock(&s_mx); }
static void wait_consumer(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); t.tv_nsec += 2000000; if (t.tv_nsec >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; } pthread_mutex_lock(&s_mx); pthread_cond_timedwait(&s_cv_c, &s_mx, &t); pthread_mutex_unlock(&s_mx); }
static void wait_producer(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); t.tv_nsec += 1000000; if (t.tv_nsec >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; } pthread_mutex_lock(&s_mx); pthread_cond_timedwait(&s_cv_p, &s_mx, &t); pthread_mutex_unlock(&s_mx); }
#else
static SceUID s_sem_c = -1, s_sem_p = -1;
static uint64_t glq_now(void) { return sceKernelGetProcessTimeWide(); }
static void wake_consumer(void) { sceKernelSignalSema(s_sem_c, 1); }
static void wake_producer(void) { sceKernelSignalSema(s_sem_p, 1); }
static void wait_consumer(void) { SceUInt to = 2000; sceKernelWaitSema(s_sem_c, 1, &to); }
static void wait_producer(void) { SceUInt to = 1000; sceKernelWaitSema(s_sem_p, 1, &to); }
#endif

static inline uint32_t ld_acq(const volatile uint32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void st_rel(volatile uint32_t *p, uint32_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }

int glq_running(void) { return s_running; }

/* ---- producer side --------------------------------------------------------- */

/* Wait (spinning briefly, then sleeping on the GL thread's progress) until
 * cond() holds. */
static void q_publish(void);
static void cons_drain(void);
static void fg_release(void);
static int cond_room(void);
static void prod_wait(int (*cond)(void), uint64_t *acc)
{
    uint64_t t0;
    int spin;
    if (cond()) return;
    q_publish();                   /* what is waited for may need it */
    if (s_inline) {                /* (the desktop: q_publish made everything) */
        if (!cond() && cond == cond_room) fg_release();
        return;
    }
    t0 = glq_now();
    if (cond == cond_room) s_prod_room = 1;
    for (spin = 0; spin < 2000 && !cond(); spin++)
        ;
    while (!cond()) {
        s_prod_waiting = 1;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (cond()) break;
        if (s_cons_sleeping) wake_consumer();
        wait_producer();
    }
    s_prod_waiting = 0;
    s_prod_room = 0;
    *acc += glq_now() - t0;
}

static uint32_t s_need;
static int cond_room(void) { s_r_seen = ld_acq(&s_rf); return Q_WORDS - (s_wl - s_r_seen) >= s_need; }
static int cond_drained(void) { return ld_acq(&s_r) == s_wl; }

static void q_publish(void)
{
    if (s_w == s_wl) return;
    st_rel(&s_w, s_wl);
    s_unpub = 0;
    s_n_pub++;
    if (s_inline) { cons_drain(); return; }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);     /* s_w out before s_cons_sleeping is read */
    if (s_cons_sleeping) { s_n_wake++; wake_consumer(); }
}
static int cond_swap(void) { return s_swaps_q - ld_acq(&s_swaps_done) <= 1; }

/* The renderer's "point this buffer object at that memory" poke is two plain
 * stores (glq_vbo_storage in nv2a_glq.h), so the drawing function keeps the
 * shape its PGO profile was recorded with; it becomes a queue record (or,
 * with the queue off, the poke itself) before the next GL call of any kind. */
GLuint glq_pend_vbo;
const void *glq_pend_ptr;
static void pend_flush(void);

/* Room for a record of n words (header included), contiguous. */
static uint32_t *q_begin(uint32_t n)
{
    uint32_t idx;
    if (__builtin_expect(glq_pend_vbo != 0, 0)) pend_flush();
    idx = s_wl & Q_MASK;
    if (idx + n > Q_WORDS) {                   /* pad to the end, start over at 0 */
        uint32_t pad = Q_WORDS - idx;
        s_need = pad + n;
        if (Q_WORDS - (s_wl - s_r_seen) < s_need)
            prod_wait(cond_room, &s_t_full);
        s_q[idx] = Q_PAD | (pad << 8);
        s_wl += pad;
        idx = 0;
    }
    s_need = n;
    if (Q_WORDS - (s_wl - s_r_seen) < n)
        prod_wait(cond_room, &s_t_full);
    return &s_q[idx];
}

static void q_end(uint32_t n)
{
    s_wl += n;
    s_n_rec++;
    s_unpub += n;
    if (s_unpub >= Q_PUBLISH_WORDS) q_publish();
}

#define REC0(op) do { if (!s_running) break; uint32_t *q_ = q_begin(1); q_[0] = (op) | (1u << 8); q_end(1); } while (0)
#define REC1(op, a) do { uint32_t *q_ = q_begin(2); q_[0] = (op) | (2u << 8); q_[1] = (uint32_t)(a); q_end(2); } while (0)
#define REC2(op, a, b) do { uint32_t *q_ = q_begin(3); q_[0] = (op) | (3u << 8); q_[1] = (uint32_t)(a); q_[2] = (uint32_t)(b); q_end(3); } while (0)
#define REC3(op, a, b, c) do { uint32_t *q_ = q_begin(4); q_[0] = (op) | (4u << 8); q_[1] = (uint32_t)(a); q_[2] = (uint32_t)(b); q_[3] = (uint32_t)(c); q_end(4); } while (0)
#define REC4(op, a, b, c, d) do { uint32_t *q_ = q_begin(5); q_[0] = (op) | (5u << 8); q_[1] = (uint32_t)(a); q_[2] = (uint32_t)(b); q_[3] = (uint32_t)(c); q_[4] = (uint32_t)(d); q_end(5); } while (0)
static inline uint32_t fbits(GLfloat f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline GLfloat bitsf(uint32_t u) { GLfloat f; memcpy(&f, &u, 4); return f; }

static void pend_flush(void)
{
    GLuint vbo = glq_pend_vbo;
    glq_pend_vbo = 0;                       /* first: REC2 below comes back through q_begin */
    if (!s_running) { *(void **)(uintptr_t)vbo = (void *)glq_pend_ptr; return; }
    REC2(Q_VBOPTR, vbo, (uint32_t)(uintptr_t)glq_pend_ptr);
}

void glq_buf_storage(GLuint buf, const void *ptr)
{
    if (glq_pend_vbo) pend_flush();
    if (!s_running) { *(void **)(uintptr_t)buf = (void *)ptr; return; }
    REC2(Q_VBOPTR, buf, (uint32_t)(uintptr_t)ptr);
}

void glq_sync(void)
{
    if (glq_pend_vbo) pend_flush();
    if (!s_running) return;
    s_n_sync++;
    q_publish();
    prod_wait(cond_drained, &s_t_sync);
}

/* What the producer must know about the default vertex array to copy
 * client-memory vertices into the queue at the draw. (Pointers below 1 MB
 * are offsets into a bound buffer; client memory on the Vita is far above.) */
#define CLIENT_PTR(p) ((uintptr_t)(p) >= 0x100000u)
typedef struct { const uint8_t *ptr; GLint size; GLenum type; GLboolean norm; GLsizei stride; } CliAttr;
static CliAttr s_cli[16];
static uint32_t s_cli_mask, s_en0_mask;   /* (default VAO) client pointers; enabled arrays */
static GLuint s_p_vao, s_p_abuf;

#define DIRECT_IF_OFF(call) if (!s_running) { if (glq_pend_vbo) pend_flush(); call; return; }

void glq_ActiveTexture(GLenum t) { DIRECT_IF_OFF(glActiveTexture(t)) REC1(Q_ACTIVETEX, t); }
void glq_BindTexture(GLenum t, GLuint id) { DIRECT_IF_OFF(glBindTexture(t, id)) REC2(Q_BINDTEX, t, id); }
void glq_TexParameteri(GLenum t, GLenum p, GLint v) { DIRECT_IF_OFF(glTexParameteri(t, p, v)) REC3(Q_TEXPARAMI, t, p, v); }
void glq_Enable(GLenum c) { DIRECT_IF_OFF(glEnable(c)) REC1(Q_ENABLE, c); }
void glq_Disable(GLenum c) { DIRECT_IF_OFF(glDisable(c)) REC1(Q_DISABLE, c); }
void glq_BlendFunc(GLenum s, GLenum d) { DIRECT_IF_OFF(glBlendFunc(s, d)) REC2(Q_BLENDFUNC, s, d); }
void glq_BlendEquation(GLenum e) { DIRECT_IF_OFF(glBlendEquation(e)) REC1(Q_BLENDEQ, e); }
void glq_DepthFunc(GLenum f) { DIRECT_IF_OFF(glDepthFunc(f)) REC1(Q_DEPTHFUNC, f); }
void glq_PolygonOffset(GLfloat factor, GLfloat units) { DIRECT_IF_OFF(glPolygonOffset(factor, units)) REC2(Q_POLYOFFSET, fbits(factor), fbits(units)); }
/* build 126: the title's visibility tests as occlusion queries (nv2a_vis.inc, included below) */
static void vis_exec_begin(uint32_t key);
static void vis_exec_end(float scale);
static void vis_exec_poll(void);
void glq_vis_begin(uint32_t key) { DIRECT_IF_OFF(vis_exec_begin(key)) REC1(Q_VISBEGIN, key); }
void glq_vis_end(float scale) { DIRECT_IF_OFF(vis_exec_end(scale)) REC1(Q_VISEND, fbits(scale)); }
void glq_DepthMask(GLboolean m) { DIRECT_IF_OFF(glDepthMask(m)) REC1(Q_DEPTHMASK, m); }
void glq_ColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) { DIRECT_IF_OFF(glColorMask(r, g, b, a)) REC4(Q_COLORMASK, r, g, b, a); }
void glq_StencilFunc(GLenum f, GLint ref, GLuint mask) { DIRECT_IF_OFF(glStencilFunc(f, ref, mask)) REC3(Q_STENCILFUNC, f, ref, mask); }
void glq_StencilOp(GLenum a, GLenum b, GLenum c) { DIRECT_IF_OFF(glStencilOp(a, b, c)) REC3(Q_STENCILOP, a, b, c); }
void glq_StencilMask(GLuint m) { DIRECT_IF_OFF(glStencilMask(m)) REC1(Q_STENCILMASK, m); }
void glq_CullFace(GLenum m) { DIRECT_IF_OFF(glCullFace(m)) REC1(Q_CULL, m); }
void glq_FrontFace(GLenum m) { DIRECT_IF_OFF(glFrontFace(m)) REC1(Q_FRONT, m); }
void glq_Viewport(GLint x, GLint y, GLsizei w, GLsizei h) { DIRECT_IF_OFF(glViewport(x, y, w, h)) REC4(Q_VIEWPORT, x, y, w, h); }
void glq_Scissor(GLint x, GLint y, GLsizei w, GLsizei h) { DIRECT_IF_OFF(glScissor(x, y, w, h)) REC4(Q_SCISSOR, x, y, w, h); }
static GLuint s_p_fbo;                  /* (producer) the framebuffer bound */
void glq_BindFramebuffer(GLenum t, GLuint f) { s_p_fbo = f; DIRECT_IF_OFF(glBindFramebuffer(t, f)) REC2(Q_BINDFBO, t, f); }
void glq_BindVertexArray(GLuint a)
{
    s_p_vao = a;
    DIRECT_IF_OFF(glBindVertexArray(a))
    REC1(Q_BINDVAO, a);
}
void glq_BindBuffer(GLenum t, GLuint b)
{
    if (t == GL_ARRAY_BUFFER) s_p_abuf = b;
    DIRECT_IF_OFF(glBindBuffer(t, b))
    REC2(Q_BINDBUF, t, b);
}
void glq_BufferData(GLenum t, GLsizeiptr size, const void *data, GLenum usage)
{
    uint32_t dw, *q;
    DIRECT_IF_OFF(glBufferData(t, size, data, usage))
    dw = data ? ((uint32_t)size + 3u) / 4u : 0;
    q = q_begin(5 + dw);
    q[0] = Q_BUFDATA | ((5u + dw) << 8);
    q[1] = t; q[2] = (uint32_t)size; q[3] = usage; q[4] = data != NULL;
    if (data) memcpy(&q[5], data, (size_t)size);
    s_n_bytes += dw * 4;
    q_end(5 + dw);
}
void glq_VertexAttribPointer(GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr)
{
    if (s_p_vao == 0 && i < 16) {
        if (s_p_abuf == 0 && CLIENT_PTR(ptr)) {
            s_cli[i].ptr = (const uint8_t *)ptr; s_cli[i].size = size; s_cli[i].type = type;
            s_cli[i].norm = norm; s_cli[i].stride = stride;
            s_cli_mask |= 1u << i;
        } else
            s_cli_mask &= ~(1u << i);
    }
    DIRECT_IF_OFF(glVertexAttribPointer(i, size, type, norm, stride, ptr))
    {
        uint32_t *q = q_begin(7);
        q[0] = Q_ATTRPTR | (7u << 8);
        q[1] = i; q[2] = (uint32_t)size; q[3] = type; q[4] = norm; q[5] = (uint32_t)stride;
        q[6] = (uint32_t)(uintptr_t)ptr;
        q_end(7);
    }
}
void glq_EnableVertexAttribArray(GLuint i)
{
    if (s_p_vao == 0 && i < 16) s_en0_mask |= 1u << i;
    DIRECT_IF_OFF(glEnableVertexAttribArray(i))
    REC1(Q_ENATTR, i);
}
void glq_DisableVertexAttribArray(GLuint i)
{
    if (s_p_vao == 0 && i < 16) s_en0_mask &= ~(1u << i);
    DIRECT_IF_OFF(glDisableVertexAttribArray(i))
    REC1(Q_DISATTR, i);
}
void glq_VertexAttrib4fv(GLuint i, const GLfloat *v)
{
    DIRECT_IF_OFF(glVertexAttrib4fv(i, v))
    {
        uint32_t *q = q_begin(6);
        q[0] = Q_ATTR4F | (6u << 8);
        q[1] = i; memcpy(&q[2], v, 16);
        q_end(6);
    }
}
void glq_VertexAttrib4f(GLuint i, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    GLfloat v[4] = { x, y, z, w };
    DIRECT_IF_OFF(glVertexAttrib4f(i, x, y, z, w))
    glq_VertexAttrib4fv(i, v);
}
void glq_Uniform4fv(GLint loc, GLsizei n, const GLfloat *v)
{
    uint32_t dw = (uint32_t)n * 4u, *q;
    DIRECT_IF_OFF(glUniform4fv(loc, n, v))
    q = q_begin(3 + dw);
    q[0] = Q_UNIF4FV | ((3u + dw) << 8);
    q[1] = (uint32_t)loc; q[2] = (uint32_t)n;
    memcpy(&q[3], v, dw * 4u);
    s_n_bytes += dw * 4;
    q_end(3 + dw);
}
void glq_Uniform1i(GLint loc, GLint v) { DIRECT_IF_OFF(glUniform1i(loc, v)) REC2(Q_UNIF1I, loc, v); }
void glq_Uniform1f(GLint loc, GLfloat v) { DIRECT_IF_OFF(glUniform1f(loc, v)) REC2(Q_UNIF1F, loc, fbits(v)); }
void glq_UseProgram(GLuint p) { DIRECT_IF_OFF(glUseProgram(p)) REC1(Q_USEPROG, p); }

static uint32_t type_bytes(GLenum t)
{
    switch (t) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: return 1;
    case GL_SHORT: case GL_UNSIGNED_SHORT: return 2;
    default: return 4;
    }
}

/* The client-memory vertices a draw reads (vertices 0..last of every
 * enabled client array, as vitaGL copies them), appended to the draw's
 * record: [mask], per array [offset of its first byte in the copy], per
 * array its format (size, type, normalised, stride -- the producer's s_cli
 * may describe a later draw by the time this one runs), then the bytes.
 * The GL thread points the arrays at the copy just before the draw. */
#define CLI_HDR_WORDS (1u + 16u + 16u * 4u)
static uint32_t cli_words(uint32_t last, const uint8_t **lo_out, uint32_t *bytes_out)
{
    uint32_t m = s_cli_mask & s_en0_mask, i;
    const uint8_t *lo = NULL, *hi = NULL;
    if (s_p_vao != 0 || !m) return 0;
    for (i = 0; i < 16; i++)
        if (m & (1u << i)) {
            const CliAttr *a = &s_cli[i];
            uint32_t esz = (uint32_t)a->size * type_bytes(a->type);
            const uint8_t *s = a->ptr, *e = a->ptr + (size_t)last * (uint32_t)a->stride + esz;
            if (!lo || s < lo) lo = s;
            if (!hi || e > hi) hi = e;
        }
    *lo_out = lo;
    *bytes_out = (uint32_t)(hi - lo);
    return CLI_HDR_WORDS + (*bytes_out + 3u) / 4u;
}
static void cli_fill(uint32_t *q, const uint8_t *lo, uint32_t bytes)
{
    uint32_t m = s_cli_mask & s_en0_mask, i;
    q[0] = m;
    for (i = 0; i < 16; i++) {
        uint32_t *f = &q[17 + 4 * i];
        q[1 + i] = (m & (1u << i)) ? (uint32_t)(s_cli[i].ptr - lo) : 0;
        f[0] = (uint32_t)s_cli[i].size; f[1] = s_cli[i].type; f[2] = s_cli[i].norm; f[3] = (uint32_t)s_cli[i].stride;
    }
    memcpy(&q[CLI_HDR_WORDS], lo, bytes);
    s_n_bytes += bytes;
}

void glq_DrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void *idx)
{
    uint32_t iw = 0, cw, cbytes = 0, n, *q;
    const uint8_t *clo = NULL;
    DIRECT_IF_OFF(glDrawRangeElements(mode, start, end, count, type, idx))
    if (CLIENT_PTR(idx))
        iw = ((uint32_t)count * type_bytes(type) + 3u) / 4u;
    cw = cli_words(end, &clo, &cbytes);
    n = 8 + iw + cw;
    q = q_begin(n);
    q[0] = Q_DRAWRANGE | (n << 8);
    q[1] = mode; q[2] = start; q[3] = end; q[4] = (uint32_t)count; q[5] = type;
    q[6] = iw ? 0xFFFFFFFFu : (uint32_t)(uintptr_t)idx;   /* copied indices follow */
    q[7] = cw;
    if (iw) { memcpy(&q[8], idx, (size_t)count * type_bytes(type)); s_n_bytes += iw * 4; }
    if (cw) cli_fill(&q[8 + iw], clo, cbytes);
    q_end(n);
    q_publish();
}
void glq_DrawArrays(GLenum mode, GLint first, GLsizei count)
{
    uint32_t cw, cbytes = 0, n, *q;
    const uint8_t *clo = NULL;
    DIRECT_IF_OFF(glDrawArrays(mode, first, count))
    cw = count > 0 ? cli_words((uint32_t)(first + count - 1), &clo, &cbytes) : 0;
    n = 5 + cw;
    q = q_begin(n);
    q[0] = Q_DRAWARR | (n << 8);
    q[1] = mode; q[2] = (uint32_t)first; q[3] = (uint32_t)count; q[4] = cw;
    if (cw) cli_fill(&q[5], clo, cbytes);
    q_end(n);
    q_publish();
}
void glq_Clear(GLbitfield m) { DIRECT_IF_OFF(glClear(m)) REC1(Q_CLEAR, m); q_publish(); }
void glq_ClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { DIRECT_IF_OFF(glClearColor(r, g, b, a)) REC4(Q_CLEARCOLOR, fbits(r), fbits(g), fbits(b), fbits(a)); }
void glq_ClearDepthf(GLfloat d) { DIRECT_IF_OFF(glClearDepthf(d)) REC1(Q_CLEARDEPTH, fbits(d)); }
void glq_ClearStencil(GLint s) { DIRECT_IF_OFF(glClearStencil(s)) REC1(Q_CLEARSTENCIL, s); }
#if defined(GLQ_DESKTOP)
void glq_BlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { DIRECT_IF_OFF(glBlendColor(r, g, b, a)) REC4(Q_BLENDCOLOR, fbits(r), fbits(g), fbits(b), fbits(a)); }
#endif

/* ---- frame generation, producer side (nv2a_glq_fg.inc has the rest) ---- */
static int s_fg_mode = -1;             /* RECOMP_FG */
static volatile int s_fg_engaged;      /* (written by the executor's governor, read at frame starts) */
static volatile int s_fg_user = 1;     /* the player's setting: frame interpolation on/off */
static uint8_t s_fg_fclass[4096];      /* FBO id -> 1 screen-sized, 2 small, 0 not known */
static GLuint s_p_newfbo[16];          /* framebuffers made since the last swap (their attachments are new) */
static uint32_t s_p_nnewfbo;
enum { FGD_ATTACH = 1, FGD_MAP = 2, FGD_FULL = 4 };
static void fg_mode_init(void);
int glq_fg_mode(void) { if (s_fg_mode < 0) fg_mode_init(); return s_fg_mode; }
int glq_fg_engaged(void) { return s_fg_mode > 0 && s_fg_engaged && s_fg_user; }
void glq_fg_engage(int on) { s_fg_engaged = on; }
void glq_fg_user(int on) { s_fg_user = on; }
void glq_fg_fbo_class(GLuint fbo, int screen) { if (fbo < 4096u) s_fg_fclass[fbo] = screen ? 1 : 2; }
void glq_fg_present(GLuint prog, GLint loc, int w, int h)
{
    if (!s_running || glq_fg_mode() <= 0) return;
    REC4(Q_FGPRES, prog, (uint32_t)loc, (uint32_t)w, (uint32_t)h);
}
static void fg_dirty(uint32_t why)
{
    if (s_running && s_fg_mode > 0) REC1(Q_FGDIRTY, why);
}
/* Dynamic resolution's signal (nv2a_gpu_gl.inc rs_tick): at a buffer swap,
 * is the GPU still working on what the frame before handed it? vitaGL ends
 * every scene with its query fence as the fragment notification -- the GPU
 * writes the scene's number there when its pixels are done -- so the number
 * the fence had after the last swap, not yet reached, means it is behind. */
#if !defined(GLQ_TEST) && !defined(GLQ_DESKTOP)
#include <psp2/gxm.h>
extern SceGxmNotification query_fence;          /* vitaGL, buffers.c */
static volatile uint32_t s_gb_prev, s_gb_n, s_gb_behind_n;
static volatile int s_gb_behind;
static void glq_gpu_check(void)
{
    if (query_fence.address && s_gb_prev) {
        const uint32_t done = *(volatile uint32_t *)query_fence.address;
        s_gb_behind = (int32_t)(done - s_gb_prev) < 0;
        s_gb_n++;
        s_gb_behind_n += (uint32_t)s_gb_behind;
    }
}
static void glq_gpu_mark(void) { s_gb_prev = query_fence.value; }
int nv2a_gpu_behind(void) { return s_gb_behind; }
#else
static void glq_gpu_check(void) { }
static void glq_gpu_mark(void) { }
static int s_gb_behind;
static uint32_t s_gb_n, s_gb_behind_n;
#if defined(GLQ_DESKTOP)
int nv2a_gpu_behind(void) { return 0; }
#endif
#endif
#if defined(GLQ_DESKTOP)
static void (*s_swap_hook)(void);
void glq_set_swap_hook(void (*fn)(void)) { s_swap_hook = fn; }
static void vglSwapBuffers(GLboolean f) { (void)f; if (s_swap_hook) s_swap_hook(); }
#else
void glq_set_swap_hook(void (*fn)(void)) { (void)fn; }
#endif

void glq_SwapBuffers(GLboolean f)
{
    if (!s_running) {
        if (glq_pend_vbo) pend_flush();
        glq_gpu_check();
        vglSwapBuffers(f);
        glq_gpu_mark();
        return;
    }
    REC1(Q_SWAP, f);
    s_swaps_q++;
    s_p_nnewfbo = 0;
    q_publish();
    {
        const uint64_t before = s_t_swap;
        prod_wait(cond_swap, &s_t_swap);
        s_t_swap_total += s_t_swap - before;
    }
}
uint64_t glq_swap_wait_total_us(void) { return s_t_swap_total; }
/* A fresh buffer holding a draw's vertices, in three calls so the drawing
 * function keeps its old shape (BufferData; map; copy; unmap): begin reserves
 * a queue record with room for the vertices, dst says where to copy them --
 * straight into the record -- and commit publishes it. With the queue off
 * they are the old BufferData, map and unmap. */
static uint32_t *s_vup_q, s_vup_n;
static void *s_vup_dst;
void glq_vbo_begin(GLenum target, GLsizeiptr bytes)
{
    uint32_t dw = ((uint32_t)bytes + 3u) / 4u;
    if (!s_running) {
        glBufferData(target, bytes, NULL, GL_STREAM_DRAW);
        s_vup_dst = glMapBuffer(target, GL_WRITE_ONLY);
        return;
    }
    s_vup_n = 3 + dw;
    s_vup_q = q_begin(s_vup_n);
    s_vup_q[0] = Q_VBOUP | (s_vup_n << 8);
    s_vup_q[1] = target; s_vup_q[2] = (uint32_t)bytes;
    s_vup_dst = &s_vup_q[3];
}
void *glq_vbo_dst(void) { return s_vup_dst; }
void glq_vbo_commit(GLenum target)
{
    if (!s_running) { glUnmapBuffer(target); return; }
    s_n_bytes += (s_vup_n - 3) * 4;
    q_end(s_vup_n);
}

#if !defined(GLQ_TEST)
/* host_game_thread_cpu_us(), with the GL thread's [FPS] line printed first */
extern uint64_t host_game_thread_cpu_us(void);
uint64_t glq_game_cpu_us(double secs, uint32_t frames)
{
    glq_report(secs, frames);
    return host_game_thread_cpu_us();
}

/* The present's uniform location, looked up once (one call where the
 * present used to call glGetUniformLocation every frame). */
GLint glq_present_loc(GLuint prog)
{
    static GLint loc = -2;
    static GLuint for_prog;
    if (loc == -2 || for_prog != prog) { loc = glqs_GetUniformLocation(prog, "u_tex"); for_prog = prog; }
    return loc;
}
#endif

/* ---- consumer side --------------------------------------------------------- */

typedef struct { uint32_t size, type, norm, stride; } CliFmt;

/* Point the client arrays of a queued draw at its own copy of the vertices. */
static void exec_cli(const uint32_t *c)
{
    const CliFmt *fmt = (const CliFmt *)(c + 17);
    const uint8_t *base = (const uint8_t *)(c + CLI_HDR_WORDS);
    uint32_t m = c[0], i;
    for (i = 0; i < 16; i++)
        if (m & (1u << i))
            glVertexAttribPointer(i, (GLint)fmt[i].size, fmt[i].type, (GLboolean)fmt[i].norm,
                                  (GLsizei)fmt[i].stride, base + c[1 + i]);
}

static int s_fg_live;          /* (consumer) frame generation is on: track state, keep frames */
static void fg_track(const uint32_t *q);
static void fg_unif(const uint32_t *q);
static void fg_draw_live(const uint32_t *q);
static GLuint fg_fbo_live(GLuint f);
static void fg_swap(const uint32_t *q);
static void fg_misc(const uint32_t *q);
static void exec_record(const uint32_t *q)
{
    if (s_fg_live) fg_track(q);
    switch (q[0] & 0xFFu) {
    case Q_PAD: case Q_NOP: break;
    case Q_ACTIVETEX: glActiveTexture(q[1]); break;
    case Q_BINDTEX: glBindTexture(q[1], q[2]); break;
    case Q_TEXPARAMI: glTexParameteri(q[1], q[2], (GLint)q[3]); break;
    case Q_ENABLE: glEnable(q[1]); break;
    case Q_DISABLE: glDisable(q[1]); break;
    case Q_BLENDFUNC: glBlendFunc(q[1], q[2]); break;
    case Q_BLENDEQ: glBlendEquation(q[1]); break;
    case Q_DEPTHFUNC: glDepthFunc(q[1]); break;
    case Q_DEPTHMASK: glDepthMask((GLboolean)q[1]); break;
    case Q_COLORMASK: glColorMask((GLboolean)q[1], (GLboolean)q[2], (GLboolean)q[3], (GLboolean)q[4]); break;
    case Q_STENCILFUNC: glStencilFunc(q[1], (GLint)q[2], q[3]); break;
    case Q_STENCILOP: glStencilOp(q[1], q[2], q[3]); break;
    case Q_STENCILMASK: glStencilMask(q[1]); break;
    case Q_CULL: glCullFace(q[1]); break;
    case Q_FRONT: glFrontFace(q[1]); break;
    case Q_VIEWPORT: glViewport((GLint)q[1], (GLint)q[2], (GLsizei)q[3], (GLsizei)q[4]); break;
    case Q_SCISSOR: glScissor((GLint)q[1], (GLint)q[2], (GLsizei)q[3], (GLsizei)q[4]); break;
    case Q_BINDFBO: glBindFramebuffer(q[1], s_fg_live ? fg_fbo_live(q[2]) : q[2]); break;
    case Q_BINDVAO: glBindVertexArray(q[1]); break;
    case Q_BINDBUF: glBindBuffer(q[1], q[2]); break;
    case Q_BUFDATA: glBufferData(q[1], (GLsizeiptr)q[2], q[4] ? (const void *)&q[5] : NULL, q[3]); break;
    case Q_ATTRPTR: glVertexAttribPointer(q[1], (GLint)q[2], q[3], (GLboolean)q[4], (GLsizei)q[5], (const void *)(uintptr_t)q[6]); break;
    case Q_ENATTR: glEnableVertexAttribArray(q[1]); break;
    case Q_DISATTR: glDisableVertexAttribArray(q[1]); break;
    case Q_ATTR4F: glVertexAttrib4fv(q[1], (const GLfloat *)&q[2]); break;
    case Q_UNIF4FV: if (s_fg_live) fg_unif(q); glUniform4fv((GLint)q[1], (GLsizei)q[2], (const GLfloat *)&q[3]); break;
    case Q_UNIF1I: if (s_fg_live) fg_unif(q); glUniform1i((GLint)q[1], (GLint)q[2]); break;
    case Q_UNIF1F: if (s_fg_live) fg_unif(q); glUniform1f((GLint)q[1], bitsf(q[2])); break;
    case Q_USEPROG: glUseProgram(q[1]); break;
    case Q_DRAWRANGE: {
        uint32_t count = q[4], iw = q[6] == 0xFFFFFFFFu ? (count * type_bytes(q[5]) + 3u) / 4u : 0;
        const void *idx = iw ? (const void *)&q[8] : (const void *)(uintptr_t)q[6];
        if (s_fg_live) fg_draw_live(q);
        if (q[7]) exec_cli(&q[8 + iw]);
        glDrawRangeElements(q[1], q[2], q[3], (GLsizei)count, q[5], idx);
        break;
    }
    case Q_DRAWARR:
        if (s_fg_live) fg_draw_live(q);
        if (q[4]) exec_cli(&q[5]);
        glDrawArrays(q[1], (GLint)q[2], (GLsizei)q[3]);
        break;
    case Q_CLEAR: glClear(q[1]); break;
    case Q_CLEARCOLOR: glClearColor(bitsf(q[1]), bitsf(q[2]), bitsf(q[3]), bitsf(q[4])); break;
    case Q_CLEARDEPTH: glClearDepthf(bitsf(q[1])); break;
    case Q_CLEARSTENCIL: glClearStencil((GLint)q[1]); break;
    case Q_SWAP:
        vis_exec_poll();                 /* (build 126) the results the GPU has finished */
        if (s_fg_live) fg_swap(q);
        else {
            glq_gpu_check();
            vglSwapBuffers((GLboolean)q[1]);
            glq_gpu_mark();
        }
        st_rel(&s_swaps_done, s_swaps_done + 1);
        break;
    case Q_VBOPTR: *(void **)(uintptr_t)q[1] = (void *)(uintptr_t)q[2]; break;
    case Q_VBOUP: {
        void *dst;
        glBufferData(q[1], (GLsizeiptr)q[2], NULL, GL_STREAM_DRAW);
        dst = glMapBuffer(q[1], GL_WRITE_ONLY);
        if (dst) { memcpy(dst, &q[3], q[2]); glUnmapBuffer(q[1]); }
        break;
    }
    case Q_FGPRES: case Q_FGDIRTY: case Q_DEFDEL: fg_misc(q); break;
    /* (build 111: outside the desktop-only block -- 110 had it inside, so on the Vita every shadow
     * volume's offset was a "bad record" and never reached vitaGL; found running 110 in Vita3K) */
    case Q_POLYOFFSET: glPolygonOffset(bitsf(q[1]), bitsf(q[2])); break;
    case Q_VISBEGIN: vis_exec_begin(q[1]); break;
    case Q_VISEND: vis_exec_end(bitsf(q[1])); break;
#if defined(GLQ_DESKTOP)
    case Q_BLENDCOLOR: glBlendColor(bitsf(q[1]), bitsf(q[2]), bitsf(q[3]), bitsf(q[4])); break;
#endif
    default:
        fprintf(stderr, "[GLQ] bad record %08X at %u\n", q[0], (unsigned)(s_r & Q_MASK));
        break;
    }
}

#if defined(GLQ_TEST)
static void vis_exec_begin(uint32_t key) { (void)key; }
static void vis_exec_end(float scale) { (void)scale; }
static void vis_exec_poll(void) {}
int glq_vis_result(uint32_t key, uint32_t *px) { (void)key; (void)px; return 0; }
void glq_vis_stats(uint32_t out[3]) { out[0] = out[1] = out[2] = 0; }
#else
#include "nv2a_vis.inc"
#endif
#include "nv2a_glq_fg.inc"

/* the GL thread's position out: made (s_r) and, unless frame generation keeps the frame being
 * made, free for the producer (s_rf) */
static inline void cons_pub(uint32_t r)
{
    st_rel(&s_r, r);
    if (!s_fg_keep) st_rel(&s_rf, r);
}

#if defined(GLQ_DESKTOP)
/* the desktop: whatever is published, made now (on the executor's thread) */
static void cons_drain(void)
{
    static int busy;
    uint32_t r = s_r, w = s_w;
    if (busy) return;
    busy = 1;
    while (r != w) {
        const uint32_t *q = &s_q[r & Q_MASK];
        uint32_t n = q[0] >> 8;
        exec_record(q);
        r += n ? n : 1;
        if ((q[0] & 0xFFu) == Q_SWAP) fg_frame_start(r);
    }
    cons_pub(r);
    busy = 0;
}
#else
static void cons_drain(void) { }
#endif

#if !defined(GLQ_TEST) && !defined(GLQ_DESKTOP)
/* build 116: RECOMP_GPU_SCENEPROF=<s> -- every s seconds one frame is drawn with a glFinish after each
 * scene (at each framebuffer change and at the swap): how long the GPU took for each render target
 * (its draws, its size), and the frame's total. The finishes stall that frame (a hitch) -- a test-run
 * tool, off by default. Records only on this thread, so the frame's own order is kept. */
static int s_sp_period = -1, s_sp_on, s_sp_n;
static uint32_t s_p_fbo_cons;
static uint64_t s_sp_next;
static uint32_t s_sp_draws, s_sp_fbo;
static struct { uint32_t fbo, draws; uint32_t us; } s_sp[48];
extern int nv2a_gpu_fbo_info(unsigned fbo, int *w, int *h, unsigned *va) __attribute__((weak));
static void sp_scene_end(void)
{
    const uint64_t t0 = glq_now();
    glFinish();
    if (s_sp_n < 48) { s_sp[s_sp_n].fbo = s_sp_fbo; s_sp[s_sp_n].draws = s_sp_draws; s_sp[s_sp_n].us = (uint32_t)(glq_now() - t0); s_sp_n++; }
    s_sp_draws = 0;
}
static void sp_record(const uint32_t *q)
{
    const uint32_t op = q[0] & 0xFFu;
    if (s_sp_period < 0) {
        const char *e = getenv("RECOMP_GPU_SCENEPROF");
        s_sp_period = e ? atoi(e) : 0;
        if (s_sp_period > 0) fprintf(stderr, "[GPUPROF] a frame every %d s with the GPU's time per scene\n", s_sp_period);
    }
    if (s_sp_period <= 0) return;
    if (s_sp_on) {
        if (op == Q_DRAWRANGE || op == Q_DRAWARR) s_sp_draws++;
        else if (op == Q_BINDFBO && q[2] != s_sp_fbo) { if (s_sp_draws) sp_scene_end(); s_sp_fbo = q[2]; }
        else if (op == Q_SWAP) {
            uint32_t i, tot = 0;
            char line[1600];
            size_t n = 0;
            sp_scene_end();
            for (i = 0; i < (uint32_t)s_sp_n; i++) {
                int w = 0, h = 0;
                unsigned va = 0;
                tot += s_sp[i].us;
                if (s_sp[i].fbo && nv2a_gpu_fbo_info) nv2a_gpu_fbo_info(s_sp[i].fbo, &w, &h, &va);
                if (n + 64 < sizeof line)
                    n += (size_t)snprintf(line + n, sizeof line - n, " | %s%ux%u %u draws %.2f ms", s_sp[i].fbo ? "" : "screen ",
                                          (unsigned)w, (unsigned)h, s_sp[i].draws, s_sp[i].us / 1000.0);
            }
            fprintf(stderr, "[GPUPROF] GPU %.2f ms in %d scenes%s\n", tot / 1000.0, s_sp_n, line);
            s_sp_on = 0;
        }
        return;
    }
    if (op == Q_SWAP) {
        const uint64_t now = glq_now();
        if (!s_sp_next) s_sp_next = now + (uint64_t)s_sp_period * 1000000u;
        else if (now >= s_sp_next) {
            s_sp_next = now + (uint64_t)s_sp_period * 1000000u;
            s_sp_on = 1; s_sp_n = 0; s_sp_draws = 0; s_sp_fbo = s_p_fbo_cons;
        }
    } else if (op == Q_BINDFBO)
        s_p_fbo_cons = q[2];
}
#endif

#if !defined(GLQ_DESKTOP)
#if defined(GLQ_TEST)
static void *consumer(void *arg)
#else
static int consumer(SceSize args, void *argp)
#endif
{
    for (;;) {
        uint32_t r = s_r, w = ld_acq(&s_w);
        if (r == w) {
            int spin;
            if (s_prod_room && s_fg_keep) fg_release();   /* a frame bigger than the room: not kept */
            if (s_prod_waiting) wake_producer();
            for (spin = 0; spin < 4000 && ld_acq(&s_w) == r; spin++)
                ;
            if (ld_acq(&s_w) != r) continue;
            s_cons_sleeping = 1;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (ld_acq(&s_w) == r) wait_consumer();
            s_cons_sleeping = 0;
            continue;
        }
        {
            uint64_t t0 = glq_now();
            uint32_t k = 0;
            while (r != w) {
                const uint32_t *q = &s_q[r & Q_MASK];
                uint32_t n = q[0] >> 8;
#if !defined(GLQ_TEST) && !defined(GLQ_DESKTOP)
                if (s_sp_period) sp_record(q);
#endif
                exec_record(q);
                r += n ? n : 1;
                if ((q[0] & 0xFFu) == Q_SWAP) {
                    fg_frame_start(r);
                    cons_pub(r);
                    if (s_prod_waiting) wake_producer();
                }
                /* build 43: the position goes out every 32 records (and at
                 * the end of the batch), not with a barrier after each one;
                 * the producer only needs it when the ring is nearly full */
                else if ((++k & 31u) == 0) cons_pub(r);
            }
            cons_pub(r);
            s_t_busy += glq_now() - t0;
        }
        if (s_prod_waiting) wake_producer();
    }
#if defined(GLQ_TEST)
    return NULL;
#else
    return 0;
#endif
}
#endif

void glq_start(void)
{
    if (s_running) return;
    if (s_enabled < 0) {
        const char *e = getenv("RECOMP_GLQ");
        s_enabled = !(e && e[0] == '0');
    }
    if (!s_enabled) {
        fprintf(stderr, "[GLQ] off (RECOMP_GLQ=0): GL calls stay on the executor's thread\n");
        return;
    }
    fg_init();
#if defined(GLQ_DESKTOP)
    s_inline = 1;
    s_running = 1;
    fprintf(stderr, "[GLQ] desktop: GL calls through a %u MB queue, made as they are published\n", (unsigned)(Q_WORDS * 4 / 1048576));
    return;
#elif defined(GLQ_TEST)
    {
        pthread_t th;
        pthread_create(&th, NULL, consumer, NULL);
        pthread_detach(th);
    }
#else
    {
        SceUID th;
        s_sem_c = sceKernelCreateSema("glq_c", 0, 0, 0x7FFFFFFF, NULL);
        s_sem_p = sceKernelCreateSema("glq_p", 0, 0, 0x7FFFFFFF, NULL);
        th = sceKernelCreateThread("glq", consumer, sceKernelGetThreadCurrentPriority(), 256 * 1024, 0,
                                   SCE_KERNEL_CPU_MASK_USER_0, NULL);
        if (th < 0 || s_sem_c < 0 || s_sem_p < 0) {
            fprintf(stderr, "[GLQ] could not start the GL thread (0x%08X); GL calls stay where they are\n", (unsigned)th);
            return;
        }
        sceKernelStartThread(th, 0, NULL);
    }
#endif
    s_running = 1;
    fprintf(stderr, "[GLQ] GL calls go to their own thread (core 0) through a %u KB queue\n", (unsigned)(Q_WORDS * 4 / 1024));
}

void glq_report(double secs, uint32_t frames)
{
    if (!s_running || !frames) return;
    fprintf(stderr, "[FPS]   GL thread: busy %.0f%%, %u records in %u batches (%u wake-ups) and %u KB copied a frame; executor waited %.2f ms/frame "
                    "(for room %.2f, at swaps %.2f, for %u syncs %.2f)\n",
            100.0 * (double)s_t_busy / (secs * 1e6), s_n_rec / frames, s_n_pub / frames, s_n_wake / frames, s_n_bytes / 1024 / frames,
            (double)(s_t_full + s_t_swap + s_t_sync) / 1000.0 / frames,
            (double)s_t_full / 1000.0 / frames, (double)s_t_swap / 1000.0 / frames,
            s_n_sync / frames, (double)s_t_sync / 1000.0 / frames);
    s_t_busy = s_t_full = s_t_swap = s_t_sync = 0;
    s_n_rec = s_n_bytes = s_n_sync = s_n_pub = s_n_wake = 0;
#if !defined(GLQ_TEST)
    if (s_gb_n)
        fprintf(stderr, "[FPS]   GPU still on the frame before at %u of %u swaps (%.0f%%)\n",
                s_gb_behind_n, s_gb_n, 100.0 * s_gb_behind_n / s_gb_n);
    s_gb_n = s_gb_behind_n = 0;
#endif
#if !defined(GLQ_TEST) && !defined(GLQ_DESKTOP)
    {   /* build 115: vitaGL's swap, part by part (our vitaGL patch: gxm.c vgl_dah2_swap_us) */
        extern uint32_t vgl_dah2_swap_us[4];
        const uint32_t n = vgl_dah2_swap_us[3] ? vgl_dah2_swap_us[3] : 1u;
        fprintf(stderr, "[FPS]   swaps: %u a frame; each %.2f ms ending the scene, %.2f ms queueing it for the display, "
                        "%.2f ms handing off to the garbage collector\n",
                vgl_dah2_swap_us[3] / frames, vgl_dah2_swap_us[0] / 1000.0 / n, vgl_dah2_swap_us[1] / 1000.0 / n,
                vgl_dah2_swap_us[2] / 1000.0 / n);
        memset(vgl_dah2_swap_us, 0, sizeof vgl_dah2_swap_us);
    }
    {   /* build 117: depth/stencil load/store per scene (gxm.c dah2_ds_modes) */
        extern uint32_t vgl_dah2_ds_stats[3];
        if (vgl_dah2_ds_stats[2])
            fprintf(stderr, "[FPS]   depth/stencil: %u scenes a frame, %u not loaded, %u not stored\n",
                    vgl_dah2_ds_stats[2] / frames, vgl_dah2_ds_stats[0] / frames, vgl_dah2_ds_stats[1] / frames);
        memset(vgl_dah2_ds_stats, 0, sizeof vgl_dah2_ds_stats);
    }
#endif
    fg_report(secs, frames);
}

#if !defined(GLQ_TEST)
/* ---- synchronous calls (see nv2a_glq.h) ---- */
/* build 104: with frame generation on, deletes are queued -- the GL thread makes them after the
 * frame has been drawn the second time, which may still bind what was deleted (and vitaGL never
 * hands out an id again before it is deleted). */
static int fg_defer(uint32_t kind, GLsizei n, const GLuint *ids)
{
    uint32_t *q, i;
    if (!s_running || glq_fg_mode() <= 0 || n <= 0 || n > 64) return 0;
    q = q_begin(3 + (uint32_t)n);
    q[0] = Q_DEFDEL | ((3u + (uint32_t)n) << 8);
    q[1] = kind; q[2] = (uint32_t)n;
    for (i = 0; i < (uint32_t)n; i++) q[3 + i] = ids[i];
    q_end(3 + (uint32_t)n);
    return 1;
}
void glqs_GenTextures(GLsizei n, GLuint *textures) { glq_sync(); glGenTextures(n, textures); }
void glqs_DeleteTextures(GLsizei n, const GLuint *textures) { if (fg_defer(0, n, textures)) return; glq_sync(); glDeleteTextures(n, textures); }
void glqs_TexImage2D(GLenum target, GLint level, GLint internalFormat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const GLvoid *data) { glq_sync(); glTexImage2D(target, level, internalFormat, width, height, border, format, type, data); }
void glqs_CompressedTexImage2D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height, GLint border, GLsizei imageSize, const void *data) { glq_sync(); glCompressedTexImage2D(target, level, internalformat, width, height, border, imageSize, data); }
void glqs_GenBuffers(GLsizei n, GLuint *buffers) { glq_sync(); glGenBuffers(n, buffers); }
void glqs_DeleteBuffers(GLsizei n, const GLuint *gl_buffers) { if (fg_defer(1, n, gl_buffers)) return; glq_sync(); glDeleteBuffers(n, gl_buffers); }
void * glqs_MapBuffer(GLenum target, GLbitfield access) { fg_dirty(FGD_MAP); glq_sync(); return glMapBuffer(target, access); }
GLboolean glqs_UnmapBuffer(GLenum target) { glq_sync(); return glUnmapBuffer(target); }
void glqs_GenVertexArrays(GLsizei n, GLuint *res) { glq_sync(); glGenVertexArrays(n, res); }
void glqs_DeleteVertexArrays(GLsizei n, const GLuint *gl_arrays) { if (fg_defer(2, n, gl_arrays)) return; glq_sync(); glDeleteVertexArrays(n, gl_arrays); }
void glqs_GenFramebuffers(GLsizei n, GLuint *framebuffers)
{
    GLsizei i;
    glq_sync(); glGenFramebuffers(n, framebuffers);
    for (i = 0; i < n; i++) if (s_p_nnewfbo < 16u) s_p_newfbo[s_p_nnewfbo++] = framebuffers[i];
}
void glqs_DeleteFramebuffers(GLsizei n, const GLuint *framebuffers) { if (fg_defer(3, n, framebuffers)) return; glq_sync(); glDeleteFramebuffers(n, framebuffers); }
/* an attachment changed on a framebuffer made before this frame: its earlier draws went elsewhere */
static void fg_attach_check(void)
{
    uint32_t i;
    for (i = 0; i < s_p_nnewfbo; i++) if (s_p_newfbo[i] == s_p_fbo) return;
    fg_dirty(FGD_ATTACH);
}
void glqs_FramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level) { fg_attach_check(); glq_sync(); glFramebufferTexture2D(target, attachment, textarget, texture, level); }
void glqs_FramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer) { fg_attach_check(); glq_sync(); glFramebufferRenderbuffer(target, attachment, renderbuffertarget, renderbuffer); }
void glqs_GenRenderbuffers(GLsizei n, GLuint *renderbuffers) { glq_sync(); glGenRenderbuffers(n, renderbuffers); }
void glqs_BindRenderbuffer(GLenum target, GLuint renderbuffer) { glq_sync(); glBindRenderbuffer(target, renderbuffer); }
void glqs_RenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height) { glq_sync(); glRenderbufferStorage(target, internalformat, width, height); }
void glqs_DeleteRenderbuffers(GLsizei n, const GLuint *renderbuffers) { if (fg_defer(4, n, renderbuffers)) return; glq_sync(); glDeleteRenderbuffers(n, renderbuffers); }
GLuint glqs_CreateShader(GLenum shaderType) { glq_sync(); return glCreateShader(shaderType); }
void glqs_ShaderSource(GLuint handle, GLsizei count, const GLchar *const *string, const GLint *length) { glq_sync(); glShaderSource(handle, count, string, length); }
void glqs_CompileShader(GLuint shader) { glq_sync(); glCompileShader(shader); }
void glqs_ShaderBinary(GLsizei count, const GLuint *handles, GLenum binaryFormat, const void *binary, GLsizei length) { glq_sync(); glShaderBinary(count, handles, binaryFormat, binary, length); }
void glqs_GetShaderiv(GLuint handle, GLenum pname, GLint *params) { glq_sync(); glGetShaderiv(handle, pname, params); }
void glqs_GetShaderInfoLog(GLuint handle, GLsizei maxLength, GLsizei *length, GLchar *infoLog) { glq_sync(); glGetShaderInfoLog(handle, maxLength, length, infoLog); }
void glqs_DeleteShader(GLuint shad) { glq_sync(); glDeleteShader(shad); }
GLuint glqs_CreateProgram(void) { glq_sync(); return glCreateProgram(); }
void glqs_AttachShader(GLuint prog, GLuint shad) { glq_sync(); glAttachShader(prog, shad); }
void glqs_BindAttribLocation(GLuint program, GLuint index, const GLchar *name) { glq_sync(); glBindAttribLocation(program, index, name); }
void glqs_LinkProgram(GLuint progr) { glq_sync(); glLinkProgram(progr); }
void glqs_GetProgramiv(GLuint program, GLenum pname, GLint *params) { glq_sync(); glGetProgramiv(program, pname, params); }
void glqs_GetProgramInfoLog(GLuint program, GLsizei maxLength, GLsizei *length, GLchar *infoLog) { glq_sync(); glGetProgramInfoLog(program, maxLength, length, infoLog); }
GLint glqs_GetUniformLocation(GLuint prog, const GLchar *name) { glq_sync(); return glGetUniformLocation(prog, name); }
const GLubyte * glqs_GetString(GLenum name) { glq_sync(); return glGetString(name); }
void glqs_ReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLvoid *data) { glq_sync(); glReadPixels(x, y, width, height, format, type, data); }
void glqs_Finish(void) { glq_sync(); glFinish(); }
#if !defined(GLQ_DESKTOP)
void * glqs_vglAlloc(uint32_t size, vglMemType type) { glq_sync(); return vglAlloc(size, type); }
#endif
#endif
