/* nv2a_shc.inc -- shaders compiled off the GPU thread (builds 130-131). Included by nv2a_gpu_gl.inc.
 *
 * vitaGL compiles a Cg shader on the thread that asks for it -- here the GPU thread, after the GL
 * queue has drained -- the first time a run meets it, and keeps the result in ux0:data/shader_cache.
 * On the Vita a compile is 50-350 ms (the vertex programs are the long ones), and while it runs no
 * frame is made: 127-1, the first run of build 127's shaders, froze for 338 and 237 ms in play
 * (one new shader each) and 1.8 and 3.0 s at two level starts (16 and 35 shaders). Once cached they
 * cost a file read, so it is a player's first visit to each place and effect that stutters.
 *
 * Now a shader the cache does not have yet goes to a compiler thread of its own, at the lowest
 * priority. It calls the Vita's compiler as vitaGL does (vitaShaRK, the same options), writes the
 * result into vitaGL's cache -- so later runs read it the usual way -- and hands it to the GPU thread,
 * which gives it to vitaGL (glShaderBinary, a copy: no compile). Meanwhile a draw that needs it is
 * left out: an effect that appears for the first time comes in a little late instead of stopping
 * the game.
 *
 * When many compiles are waiting at once (RECOMP_SHC_BURST, default 3: a level's first frame wants
 * dozens), leaving their draws out would show a half-built scene for seconds, so the draw waits for
 * its shader instead -- and the GPU thread, which has nothing else to do then, compiles it itself
 * (a job is claimed by whichever thread takes it first). A job the compiler thread is in the middle
 * of is waited for with that thread raised just above the GL thread (the frame is stopped anyway).
 *
 * Build 131: 130-1 (RECOMP_SHC_FORCE=1) had the compiler thread on core 0 only, where the GL thread
 * spins between batches: 0.5-6 s a shader, and waits for it of 10.5 and 18.4 s at level starts (the
 * old way: 1.8 and 3.0 s). Now cores 0 and 3 (with CapUnlocker; the draw thread leaves ~45% of core 3),
 * the GPU thread compiles what it waits for, the raise above, and a draw is left out for 1 s at most
 * (RECOMP_SHC_MAXSKIP ms), then waits.
 *
 * The compiler is not used by two threads at once: every compile takes one lock (vitaGL's own on the
 * GPU thread too: at start, and as the fallback). RECOMP_SHC=0: every compile on the GPU thread, as
 * before. RECOMP_SHC_FORCE=1: every shader compiled again, as on a player's first run (the cache files
 * are written again, the same). Desktop: RECOMP_SHC_SIM=<ms> fakes a compiler thread that takes that
 * long (the GPU thread then compiles the shader), to check the left-out draws off the device. */

#define SHC_JOBS 256
#define SHC_FIFO 1024

typedef struct {
    volatile int state;            /* 0 free, 1 queued, 4 being compiled, 2 compiled, 3 failed */
    int vs;
    char *glsl;                    /* the source as gpu_compile takes it (for the fallback) */
    char *cg, *cg_full;            /* the Cg vitaGL would get; a fragment shader's full-precision form */
    void *bin;                     /* vitaGL's serialised shader: matrix count, their indices, the GXP */
    uint32_t binsz, us;            /* size; the compile's time (us) */
    uint64_t t_asked;
} ShcJob;

static ShcJob s_shc[SHC_JOBS];
static uint16_t s_shc_fifo[SHC_FIFO];
static volatile uint32_t s_shc_head, s_shc_tail;  /* FIFO: pushed (GPU thread) / popped (compiler thread) */
static volatile int s_shc_npend;                  /* jobs queued or being compiled */
static volatile int s_shc_up;                     /* 1: the compiler thread runs */
static int s_shc_burst = 3;
static uint32_t s_shc_n_async, s_shc_n_took, s_shc_n_cached, s_shc_n_skip, s_shc_n_wait, s_shc_n_failed, s_shc_n_self;
static uint64_t s_shc_wait_us, s_shc_cpu_us, s_shc_lat_us;

static GLuint gpu_compile(GLenum type, const char *src);
static GLuint gpu_compile_nolock(GLenum type, const char *src);

static uint32_t shc_pending(void) { return (uint32_t)__atomic_load_n(&s_shc_npend, __ATOMIC_ACQUIRE); }
/* build 131: a draw is not left out for longer than this (RECOMP_SHC_MAXSKIP ms, default 1000): then it
 * waits -- what is missing comes in late, not seconds late */
static uint64_t s_shc_maxskip_us = 1000000u;
static int shc_overdue(int job) { return gpu_now_us() - s_shc[job - 1].t_asked > s_shc_maxskip_us; }
static int shc_claim(ShcJob *j)    /* queued -> being compiled, by whichever thread gets there first */
{
    int one = 1;
    return __atomic_compare_exchange_n(&j->state, &one, 4, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static void shc_finish(ShcJob *j, int ok, uint64_t t0)
{
    j->us = (uint32_t)(gpu_now_us() - t0);
    __atomic_store_n(&j->state, ok ? 2 : 3, __ATOMIC_RELEASE);
    __atomic_fetch_sub(&s_shc_npend, 1, __ATOMIC_ACQ_REL);
}

#if defined(__vita__)
#include <vitashark.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
extern char vgl_shader_cache_path[256];
extern unsigned long long VITAGL_XXH3_64bits(const void *data, size_t len);
extern SceShaccCgParameter sceShaccCgGetFirstParameter(const SceShaccCgCompileOutput *prog);
extern SceShaccCgParameter sceShaccCgGetNextParameter(SceShaccCgParameter param);
extern const char *sceShaccCgGetParameterName(SceShaccCgParameter param);
extern int sceShaccCgGetParameterClass(SceShaccCgParameter param);
#define SHC_CLASS_MATRIX 3
#define SHC_PRIO 191                   /* the lowest user priority: what the cores leave over */
#define SHC_PRIO_BOOST 158             /* waited for: above the GL thread / draw thread (159-161), below the mixer (157) */

static SceUID s_shc_sem = -1, s_shc_lock = -1, s_shc_tid = -1;

static void shc_lock(void) { if (s_shc_up) sceKernelWaitSema(s_shc_lock, 1, NULL); }
static void shc_unlock(void) { if (s_shc_up) sceKernelSignalSema(s_shc_lock, 1); }

/* vitaGL's cache file for a Cg source */
static void shc_path(char *out, size_t n, const char *cg, int vs)
{
    const unsigned long long h = VITAGL_XXH3_64bits(cg, strlen(cg));
    snprintf(out, n, "%s/%s/%02X/%llX.gxp", vgl_shader_cache_path, vs ? "v" : "f", (unsigned)(h >> 56), h);
}

/* One compile, as vitaGL's compile_shader does it; the result in vitaGL's serialised form. */
static int shc_compile_one(const char *cg, int vs, void **bin, uint32_t *binsz)
{
    uint32_t size = (uint32_t)strlen(cg), nmat = 0, idx[16];
    SceGxmProgram *p;
    void *copy = NULL;
    sceKernelWaitSema(s_shc_lock, 1, NULL);
    p = shark_compile_shader_extended(cg, &size, vs ? SHARK_VERTEX_SHADER : SHARK_FRAGMENT_SHADER,
                                      SHARK_OPT_FAST, s_cg_fm > 0, 0, s_cg_fi);   /* vitaGL's compiler_opts etc. (RECOMP_SHC_FAST) */
    if (p && size && (copy = malloc(size)) != NULL) {
        SceShaccCgParameter q;
        memcpy(copy, p, size);
        for (q = sceShaccCgGetFirstParameter(shark_get_internal_compile_output()); q; q = sceShaccCgGetNextParameter(q))
            if (sceShaccCgGetParameterClass(q) == SHC_CLASS_MATRIX && nmat < 16) {
                const SceGxmProgramParameter *pp = sceGxmProgramFindParameterByName((const SceGxmProgram *)copy,
                                                                                    sceShaccCgGetParameterName(q));
                if (pp) idx[nmat++] = sceGxmProgramParameterGetIndex((const SceGxmProgram *)copy, pp);
            }
    }
    shark_clear_output();
    sceKernelSignalSema(s_shc_lock, 1);
    if (!copy) return 0;
    *binsz = 4u + 4u * nmat + size;
    *bin = malloc(*binsz);
    if (!*bin) { free(copy); return 0; }
    memcpy(*bin, &nmat, 4);
    memcpy((char *)*bin + 4, idx, 4u * nmat);
    memcpy((char *)*bin + 4 + 4u * nmat, copy, size);
    free(copy);
    return 1;
}

/* into vitaGL's cache, for the runs after this one: written beside it and renamed, so the GPU thread
 * (shc_cached) never reads half a file */
static void shc_cache_write(const char *cg, int vs, const void *bin, uint32_t binsz)
{
    char path[320], tmp[330];
    SceUID f;
    shc_path(path, sizeof path, cg, vs);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = sceIoOpen(tmp, SCE_O_CREAT | SCE_O_WRONLY | SCE_O_TRUNC, 0777);
    if (f < 0) {    /* build 134: vitaGL makes the hash folders on first use now (its vglInit made all 512) */
        char *slash = strrchr(path, '/');
        if (slash) {
            *slash = 0;
            sceIoMkdir(path, 0777);
            *slash = '/';
            f = sceIoOpen(tmp, SCE_O_CREAT | SCE_O_WRONLY | SCE_O_TRUNC, 0777);
        }
    }
    if (f >= 0) {
        const int w = sceIoWrite(f, bin, binsz);
        sceIoClose(f);
        if (w != (int)binsz || sceIoRename(tmp, path) < 0) sceIoRemove(tmp);
    }
}

/* build 132: RECOMP_SHC_JOURNAL=1 -- every shader compiled, as its Cg source, into the log
 * ([SHCSRC] v|f <hash> <bytes>, the source with each line after "|", [SHCEND]): tools/shc_journal.py
 * makes the prewarm list (dah2_shc_list.c) from it. One write, so two threads' blocks do not mix. */
static int s_shc_journal = -1;
static void shc_journal(const char *cg, int vs)
{
    size_t n = strlen(cg), i, k = 0, lines = 1;
    char *b;
    if (s_shc_journal < 0) { const char *e = getenv("RECOMP_SHC_JOURNAL"); s_shc_journal = e && e[0] == '1'; }
    if (!s_shc_journal) return;
    for (i = 0; i < n; i++) lines += cg[i] == '\n';
    b = (char *)malloc(n + lines + 96);
    if (!b) return;
    k = (size_t)snprintf(b, 96, "[SHCSRC] %c %llX %u\n|", vs ? 'v' : 'f', VITAGL_XXH3_64bits(cg, n), (unsigned)n);
    for (i = 0; i < n; i++) {
        b[k++] = cg[i];
        if (cg[i] == '\n' && i + 1 < n) b[k++] = '|';
    }
    if (n && cg[n - 1] != '\n') b[k++] = '\n';
    memcpy(b + k, "[SHCEND]\n", 9); k += 9;
    fwrite(b, 1, k, stderr);
    free(b);
}

/* A claimed job, on whichever thread claimed it: compile, put in the cache, mark done. */
static void shc_compile_job(ShcJob *j)
{
    const uint64_t t0 = gpu_now_us();
    const char *done_src = j->cg;
    int ok = shc_compile_one(j->cg, j->vs, &j->bin, &j->binsz);
    if (!ok && j->cg_full) {             /* the half-precision form did not compile (gpu_compile_body) */
        done_src = j->cg_full;
        ok = shc_compile_one(j->cg_full, j->vs, &j->bin, &j->binsz);
    }
    if (ok) {
        shc_cache_write(done_src, j->vs, j->bin, j->binsz);
        shc_journal(j->cg, j->vs);       /* (the form the GPU thread looks up) */
    }
    shc_finish(j, ok, t0);
}

/* build 132: the prewarm list -- the shaders a run meets from the menus to the first level (as Cg,
 * dah2_shc_list.c, made by tools/shc_journal.py from a RECOMP_SHC_JOURNAL run of the build before).
 * The compiler thread works through the ones the cache lacks in its spare time, from the start (the
 * logos and the opening film give it ~25 s), always after any compile a draw is waiting for. A player's
 * first run then finds them in the cache. Each entry: 'v' or 'f', then the source. RECOMP_SHC_PREWARM=0:
 * off. Entries from an older generator only cost a compile nobody uses. */
extern const char *const g_shc_prewarm[] __attribute__((weak));
extern const int g_shc_prewarm_n __attribute__((weak));
static int s_shc_pw_i, s_shc_pw_n, s_shc_pw_done, s_shc_pw_had;
static uint64_t s_shc_pw_us;
static int shc_prewarm_step(void)        /* 1: did one (or skipped a cached one), 0: nothing left */
{
    while (s_shc_pw_i < s_shc_pw_n) {
        const char *e = g_shc_prewarm[s_shc_pw_i++];
        const int vs = e[0] == 'v';
        char path[320];
        SceIoStat st;
        void *bin = NULL;
        uint32_t binsz = 0;
        uint64_t t0;
        shc_path(path, sizeof path, e + 1, vs);
        if (sceIoGetstat(path, &st) >= 0 && st.st_size > 0) { s_shc_pw_had++; continue; }
        t0 = gpu_now_us();
        if (shc_compile_one(e + 1, vs, &bin, &binsz)) {
            shc_cache_write(e + 1, vs, bin, binsz);
            s_shc_pw_done++;
        }
        free(bin);
        s_shc_pw_us += gpu_now_us() - t0;
        if (s_shc_pw_i == s_shc_pw_n)
            fprintf(stderr, "[SHC] prewarm done: %d compiled (%.1f s on the compiler thread), %d were cached\n",
                    s_shc_pw_done, s_shc_pw_us / 1e6, s_shc_pw_had);
        return 1;
    }
    return 0;
}

static int shc_main(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        const uint32_t t = s_shc_tail;
        ShcJob *j;
        if (t == __atomic_load_n(&s_shc_head, __ATOMIC_ACQUIRE)) {
            if (shc_prewarm_step()) continue;      /* nothing asked for: the prewarm list */
            sceKernelWaitSema(s_shc_sem, 1, NULL);
            continue;
        }
        j = &s_shc[s_shc_fifo[t % SHC_FIFO]];
        __atomic_store_n(&s_shc_tail, t + 1u, __ATOMIC_RELEASE);
        if (shc_claim(j))                /* (else the GPU thread took it, or a stale entry) */
            shc_compile_job(j);
    }
    return 0;
}

static void shc_boost(int on)
{
    if (s_shc_tid >= 0) sceKernelChangeThreadPriority(s_shc_tid, on ? SHC_PRIO_BOOST : SHC_PRIO);
}

/* at GPU start, after the first programs (vitaGL has started the compiler by then) */
static void shc_start(void)
{
    const char *e = getenv("RECOMP_SHC"), *b = getenv("RECOMP_SHC_BURST"), *m = getenv("RECOMP_SHC_MAXSKIP");
    SceUID th;
    if (b) s_shc_burst = atoi(b);
    if (m) s_shc_maxskip_us = (uint64_t)atoi(m) * 1000u;
    if (e && e[0] == '0') { fprintf(stderr, "[SHC] shaders compiled on the GPU thread (RECOMP_SHC=0)\n"); return; }
    s_shc_sem = sceKernelCreateSema("shc", 0, 0, 0x7FFFFFFF, NULL);
    s_shc_lock = sceKernelCreateSema("shc_lock", 0, 1, 1, NULL);
    /* cores 0 and 3 (the wrapper falls back to core 0 alone without CapUnlocker) */
    th = sceKernelCreateThread("shc", shc_main, SHC_PRIO, 1024 * 1024, 0,
                               SCE_KERNEL_CPU_MASK_USER_0 | SCE_KERNEL_CPU_MASK_SYSTEM, NULL);
    if (th < 0 || s_shc_sem < 0 || s_shc_lock < 0) {
        fprintf(stderr, "[SHC] no compiler thread (0x%08X): shaders compiled on the GPU thread\n", (unsigned)th);
        return;
    }
    s_shc_tid = th;
    {
        const char *pw = getenv("RECOMP_SHC_PREWARM");
        s_shc_pw_n = (g_shc_prewarm && &g_shc_prewarm_n && !(pw && pw[0] == '0')) ? g_shc_prewarm_n : 0;
        if (s_shc_pw_n) fprintf(stderr, "[SHC] prewarm list: %d shaders (compiled in spare time if the cache lacks them)\n", s_shc_pw_n);
    }
    s_shc_up = 1;
    __sync_synchronize();
    sceKernelStartThread(th, 0, NULL);
    fprintf(stderr, "[SHC] shaders the cache does not have are compiled on a thread of their own (cores 0+3, "
                    "affinity 0x%X); draws waiting for one are left out until %d are waiting\n",
            (unsigned)sceKernelGetThreadCpuAffinityMask(th), s_shc_burst);
}

static int shc_cached(const char *cg, int vs)
{
    static int force = -1;       /* RECOMP_SHC_FORCE=1: as if the cache had nothing (a player's first run) */
    char path[320];
    SceIoStat st;
    if (force < 0) { const char *e = getenv("RECOMP_SHC_FORCE"); force = e && e[0] == '1'; }
    if (force) return 0;
    shc_path(path, sizeof path, cg, vs);
    return sceIoGetstat(path, &st) >= 0 && st.st_size > 0;
}
static int shc_half(GLenum type, const char *src)
{
    if (s_gpu_half < 0) {
        const char *e = getenv("RECOMP_GPU_HALF");
        s_gpu_half = !e || e[0] != '0';
    }
    return s_gpu_half && type == GL_FRAGMENT_SHADER && strstr(src, "fvec4") != NULL;
}
static void shc_kick(void) { sceKernelSignalSema(s_shc_sem, 1); }
static void shc_sleep_us(unsigned us) { sceKernelDelayThread(us); }

#else   /* desktop: RECOMP_SHC_SIM=<ms> */

#include <pthread.h>
#include <time.h>
static int s_shc_sim_ms;
static pthread_mutex_t s_shc_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_shc_cv = PTHREAD_COND_INITIALIZER;
static void shc_lock(void) { }
static void shc_unlock(void) { }
static void shc_sleep_us(unsigned us)
{
    struct timespec ts;
    ts.tv_sec = us / 1000000u; ts.tv_nsec = (long)(us % 1000000u) * 1000L;
    nanosleep(&ts, NULL);
}
/* "compiling": a sleep; "failed", so the GPU thread compiles it when it takes it */
static void shc_compile_job(ShcJob *j)
{
    const uint64_t t0 = gpu_now_us();
    shc_sleep_us((unsigned)s_shc_sim_ms * 1000u);
    shc_finish(j, 0, t0);
}
static void *shc_main(void *arg)
{
    (void)arg;
    for (;;) {
        const uint32_t t = s_shc_tail;
        ShcJob *j;
        pthread_mutex_lock(&s_shc_mx);
        while (t == __atomic_load_n(&s_shc_head, __ATOMIC_ACQUIRE)) pthread_cond_wait(&s_shc_cv, &s_shc_mx);
        pthread_mutex_unlock(&s_shc_mx);
        j = &s_shc[s_shc_fifo[t % SHC_FIFO]];
        __atomic_store_n(&s_shc_tail, t + 1u, __ATOMIC_RELEASE);
        if (shc_claim(j)) shc_compile_job(j);
    }
    return NULL;
}
static void shc_boost(int on) { (void)on; }
static void shc_start(void)
{
    const char *e = getenv("RECOMP_SHC_SIM"), *b = getenv("RECOMP_SHC_BURST"), *m = getenv("RECOMP_SHC_MAXSKIP");
    pthread_t th;
    if (b) s_shc_burst = atoi(b);
    if (m) s_shc_maxskip_us = (uint64_t)atoi(m) * 1000u;
    if (!e || atoi(e) <= 0) return;
    s_shc_sim_ms = atoi(e);
    if (pthread_create(&th, NULL, shc_main, NULL) != 0) return;
    pthread_detach(th);
    s_shc_up = 1;
    fprintf(stderr, "[SHC] desktop: a compiler thread that takes %d ms a shader (RECOMP_SHC_SIM); draws waiting "
                    "for one are left out until %d are waiting\n", s_shc_sim_ms, s_shc_burst);
}
static int s_shc_sim_seen[4096];
static int shc_cached(const char *src, int vs)   /* each source "compiled" once a run */
{
    uint32_t h = 2166136261u;
    const char *c;
    for (c = src; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
    h = (h ^ (uint32_t)vs) & 4095u;
    if (s_shc_sim_seen[h]) return 1;
    s_shc_sim_seen[h] = 1;
    return 0;
}
static __attribute__((unused)) int shc_half(GLenum type, const char *src) { (void)type; (void)src; return 0; }
static void shc_kick(void) { pthread_mutex_lock(&s_shc_mx); pthread_cond_signal(&s_shc_cv); pthread_mutex_unlock(&s_shc_mx); }
#endif

/* A shader for the caller to keep: compiled now (the cache has it, or no compiler thread), or 0 with
 * *job set -- a compile queued on the compiler thread; shc_take gives the shader when it is done. */
static GLuint gpu_compile_or_queue(GLenum type, const char *src, int *job)
{
    const int vs = type == GL_VERTEX_SHADER;
    uint32_t i;
    char *cg;
    if (!job || !s_shc_up)
        return gpu_compile(type, src);
    *job = 0;
#if defined(__vita__)
    cg = gpu_glsl_to_cg_p(src, vs, shc_half(type, src));
#else
    cg = strdup(src);
#endif
    if (!cg)
        return gpu_compile(type, src);
    if (shc_cached(cg, vs)) {            /* a file read: no compile, so no wait for the compiler thread's lock */
        free(cg);
        s_shc_n_cached++;
        return gpu_compile_nolock(type, src);
    }
    for (i = 0; i < SHC_JOBS; i++)
        if (s_shc[i].state == 0) break;
    if (i == SHC_JOBS || s_shc_head - __atomic_load_n(&s_shc_tail, __ATOMIC_ACQUIRE) >= SHC_FIFO) {
        free(cg);                        /* every job taken / the FIFO full: compile here */
        return gpu_compile(type, src);
    }
    {
        ShcJob *j = &s_shc[i];
        memset(j, 0, sizeof *j);
        j->vs = vs;
        j->glsl = strdup(src);
        j->cg = cg;
#if defined(__vita__)
        j->cg_full = shc_half(type, src) ? gpu_glsl_to_cg_p(src, 0, 0) : NULL;
#endif
        j->t_asked = gpu_now_us();
        __atomic_fetch_add(&s_shc_npend, 1, __ATOMIC_ACQ_REL);
        __atomic_store_n(&j->state, 1, __ATOMIC_RELEASE);
        s_shc_fifo[s_shc_head % SHC_FIFO] = (uint16_t)i;
        __atomic_store_n(&s_shc_head, s_shc_head + 1u, __ATOMIC_RELEASE);
        shc_kick();
        s_shc_n_async++;
        *job = (int)i + 1;
    }
    return 0;
}

/* The shader of a queued compile once it is done, else 0. wait: get it now -- compiled here if the
 * compiler thread has not started it, else waited for with that thread raised. */
static GLuint shc_take(GLenum type, int *job, int wait)
{
    ShcJob *j = &s_shc[*job - 1];
    int st = __atomic_load_n(&j->state, __ATOMIC_ACQUIRE);
    GLuint s;
    if (st == 1 || st == 4) {
        uint64_t t0;
        if (!wait) return 0;
        t0 = gpu_now_us();
        shc_boost(1);                    /* the compiler thread's current shader (and the lock) done soon */
        if (shc_claim(j)) {              /* not started: the GPU thread is stopped anyway, compile here */
            shc_compile_job(j);
            s_shc_n_self++;
        } else {
            while (__atomic_load_n(&j->state, __ATOMIC_ACQUIRE) == 4) shc_sleep_us(250);
        }
        shc_boost(0);
        st = __atomic_load_n(&j->state, __ATOMIC_ACQUIRE);
        s_shc_n_wait++;
        s_shc_wait_us += gpu_now_us() - t0;
        s_hf_sh_us += (uint32_t)(gpu_now_us() - t0);    /* the hitch report's "shaders" time */
    }
    if (st == 2) {
        const uint64_t t0 = gpu_now_us();
#if defined(__vita__)
        s = glCreateShader(j->vs ? GL_CG_VERTEX_SHADER_EXT : GL_CG_FRAGMENT_SHADER_EXT);
        glShaderBinary(1, &s, 0, j->bin, (GLsizei)j->binsz);
#else
        s = 0;
#endif
        s_hf_sh_n++;
        s_hf_sh_us += (uint32_t)(gpu_now_us() - t0);
    } else {
#if defined(__vita__)
        s_shc_n_failed++;
#endif
        s = gpu_compile(type, j->glsl);     /* (desktop simulation: always here) */
    }
    s_shc_cpu_us += j->us;
    s_shc_lat_us += gpu_now_us() - j->t_asked;
    s_shc_n_took++;
    free(j->glsl); free(j->cg); free(j->cg_full); free(j->bin);
    j->glsl = j->cg = j->cg_full = NULL; j->bin = NULL;
    __atomic_store_n(&j->state, 0, __ATOMIC_RELEASE);
    *job = 0;
    return s;
}

/* For the [FPS] report: since the last call */
static void shc_report(void)
{
    static uint32_t a0, t0, c0, s0, w0, f0, m0;
    static uint64_t wu0, cu0, lu0;
    const uint32_t took = s_shc_n_took - t0;
    if (!s_shc_up) return;
    if (s_shc_n_async != a0 || took || s_shc_n_skip != s0 || s_shc_n_wait != w0)
        fprintf(stderr, "[FPS]   shaders off the GPU thread: %u queued, %u in (%.0f ms each compiling, "
                        "%.0f ms from asked to in), %u failed there, %u read from the cache; %u draws left out, "
                        "%u waits (%.0f ms; %u compiled by the GPU thread itself); %u still compiling\n",
                s_shc_n_async - a0, took, took ? (double)(s_shc_cpu_us - cu0) / 1000.0 / took : 0.0,
                took ? (double)(s_shc_lat_us - lu0) / 1000.0 / took : 0.0, s_shc_n_failed - f0,
                s_shc_n_cached - c0, s_shc_n_skip - s0, s_shc_n_wait - w0, (double)(s_shc_wait_us - wu0) / 1000.0,
                s_shc_n_self - m0, shc_pending());
    a0 = s_shc_n_async; t0 = s_shc_n_took; c0 = s_shc_n_cached; s0 = s_shc_n_skip; w0 = s_shc_n_wait;
    f0 = s_shc_n_failed; m0 = s_shc_n_self; wu0 = s_shc_wait_us; cu0 = s_shc_cpu_us; lu0 = s_shc_lat_us;
}
