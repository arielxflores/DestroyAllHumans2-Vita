/* dah2_eng.inc -- included at the end of dah2_math.c. Engine-level wrappers
 * and natives (rebuilt Nov 12 after the workspace wipe; the build 49-82 file
 * was lost, this holds what has been rebuilt so far). */

/* is [va, va+n) plain guest memory we may touch from C? */
static inline int eng_ok(uint32_t va, uint32_t n) { return math_ok(va, n); }

/* ---- 0x00115200: the frame's time step (thiscall, ret 4) ------------------
 * Session 25. ecx = the game object ([0x30FDE4]); [esp+4] = the measured
 * frame time in seconds (the main loop 0x00157730: the rdtsc millisecond
 * timer's delta * 0.001). [obj+4] = the refresh rate (50 / 60), [obj+0x3059]
 * = the 60 fps mode (present interval 1 instead of 2). The step [obj+0x10]
 * that every update gets is interval / rate (1/30 s) -- or, while the byte
 * [obj+0x303D] is set, the measured time clamped to 0.1 s ([0x29BBD0]). The
 * game sets that byte itself around some sequences (0x0012B5A0 / 0x0012B710)
 * and from its console; nothing else reads it.
 * DAH2_VARSTEP=1 (env.txt; the Vita's default): every frame takes the
 * measured step, so below 30 fps the game keeps its real speed instead of
 * running slower. The byte is set around the call and restored after it.
 * Desktop only: DAH2_SLOWFRAME_MS=<n> sleeps n ms a frame here (to test it
 * at a Vita-like frame rate). */
#ifndef DAH2_VARSTEP_DEFAULT
#if defined(__vita__)
#define DAH2_VARSTEP_DEFAULT 1
#else
#define DAH2_VARSTEP_DEFAULT 0
#endif
#endif

/* ---- the dynamic distance LOD (DAH2_LOD_DYNAMIC; b5x, rebuilt Nov 12; build 126) -----
 * The scene traversal (0x00177FB0, at 0x178762) fades out small scenery by
 * distance: fade start = min([o+0x22] * R[0x280], [o+0x24] * R[0x288]) *
 * R[0x290] / 16 + the offsets R[0x284] / R[0x28C] (R = the renderer
 * [0x2CA6A0]); R[0x290] scales both, so it is the draw distance of that
 * scenery. A factor on it: lower while frames come late, back up while they
 * are on time -- slowly both ways, so nothing pops. DAH2_LOD_DYNAMIC=0 turns
 * it off; DAH2_LOD_MIN (0.7) is the floor; DAH2_LOD_SCALE=k a fixed factor on
 * top (k < 1: shorter, faster). The game's own value is kept as the base (and
 * taken again if the game writes another).
 * Build 126: "late" is a frame shown more refreshes after the one before
 * than the game's present interval (2 = 30 fps), as the flips count them
 * against the display's refresh count (no timer jitter). Before
 * 126 the rule was "mean step over 34 ms: down; under 30 ms: up" -- but at a
 * steady 30 fps every step is 33.4 ms, so the factor could only go down: the
 * loading screens' long frames put it at the floor in the first seconds and
 * it stayed there (every [STEP] line of 120-1 and 122-1: 0.70). Now: down
 * 0.004 a frame while more than 6% of the recent frames were late, up 0.0005
 * a frame (the floor to 1 in ~20 s) while under 0.5% were and the last drop
 * is 10 s old; frames over 0.25 s (loading) are not counted. */
static int s_lod_dyn = -1;
static float s_lod_k = 1.0f, s_lod_min = 0.7f, s_lod_fixed = 1.0f;
static float s_lod_late;                 /* EMA of "this frame was late" */
static uint32_t s_lod_cool;              /* frames before the factor may rise again */
static uint32_t s_lod_ndn, s_lod_nup, s_lod_nlate;
static float s_lod_lo = 1.0f, s_lod_hi;
int dah2_present_interval(void);
/* per frame (0x00115200): the frame time -> the factor */
static void lod_dyn_step(float step)
{
    if (__builtin_expect(s_lod_dyn < 0, 0)) {
        const char *e = getenv("DAH2_LOD_DYNAMIC"), *m = getenv("DAH2_LOD_MIN"), *f = getenv("DAH2_LOD_SCALE");
#if defined(__vita__)
        s_lod_dyn = !(e && e[0] == '0');
#else
        s_lod_dyn = e && e[0] == '1';
#endif
        if (m) { s_lod_min = (float)atof(m); if (s_lod_min < 0.3f) s_lod_min = 0.3f; if (s_lod_min > 1.0f) s_lod_min = 1.0f; }
        if (f) { s_lod_fixed = (float)atof(f); if (s_lod_fixed < 0.3f) s_lod_fixed = 0.3f; if (s_lod_fixed > 2.0f) s_lod_fixed = 2.0f; }
        if (s_lod_dyn)
            fprintf(stderr, "[LOD] dynamic: factor %.2f..1, down while frames come late, up while they are on time\n", (double)s_lod_min);
        if (s_lod_fixed != 1.0f)
            fprintf(stderr, "[LOD] fixed factor %.2f\n", (double)s_lod_fixed);
    }
    if (s_lod_dyn && step > 0.0f && step < 0.25f) {
        /* late: a flip since the last frame came more refreshes after the one before than the present
         * interval (the executor counts them against the display's refresh count: nv2a_pb_exec.c
         * g_pace_late); without that count (no display pacing), a step longer than the interval by 3 ms */
        extern volatile uint32_t g_pace_flips, g_pace_late;
        static uint32_t flips0, late0;
        const uint32_t fl = g_pace_flips, lt = g_pace_late;
        int late;
        if (fl != flips0) late = lt != late0;
        else late = step > (float)dah2_present_interval() * (1.0f / 59.94f) + 0.003f;
        flips0 = fl; late0 = lt;
        s_lod_nlate += (uint32_t)late;
        s_lod_late += ((late ? 1.0f : 0.0f) - s_lod_late) * 0.05f;
        if (s_lod_cool) s_lod_cool--;
        if (s_lod_late > 0.06f) {
            s_lod_k -= 0.004f; s_lod_ndn++;
            s_lod_cool = 300;
        } else if (s_lod_late < 0.005f && !s_lod_cool && s_lod_k < 1.0f) {
            s_lod_k += 0.0005f; s_lod_nup++;
        }
        if (s_lod_k < s_lod_min) s_lod_k = s_lod_min;
        if (s_lod_k > 1.0f) s_lod_k = 1.0f;
        if (s_lod_k < s_lod_lo) s_lod_lo = s_lod_k;
        if (s_lod_k > s_lod_hi) s_lod_hi = s_lod_k;
    }
}

/* 0x00177FB0, the scene traversal (thiscall, ret): R[0x290] scaled for its
 * duration (the game sets it from its table at 0x0015EC4A every frame,
 * before this), put back after */
extern void sub_00177FB0_xbox(void);
void sub_00177FB0(void)
{
    const uint32_t R = MEM32(0x002CA6A0u);
    const float k = (s_lod_dyn > 0 ? s_lod_k : 1.0f) * s_lod_fixed;
    uint32_t was;
    float v;
    if (k == 1.0f || !R || !eng_ok(R, 0x294u)) { sub_00177FB0_xbox(); return; }
    was = MEM32(R + 0x290u);
    memcpy(&v, &was, 4);
    v *= k;
    memcpy(&MEM32(R + 0x290u), &v, 4);
    sub_00177FB0_xbox();
    MEM32(R + 0x290u) = was;
}

/* The present interval the game's renderer uses ([0x2CA6A0] + 0x27C, which
 * 0x00115200 keeps at 2, or 1 in the 60 fps mode, through the device's
 * interval setter). 1 if the renderer is not there yet. */
int dah2_present_interval(void)
{
    const uint32_t r = MEM32(0x002CA6A0u);
    uint32_t iv;
    if (!r || !eng_ok(r, 0x280u))
        return 1;
    iv = MEM32(r + 0x27Cu);
    return iv >= 1u && iv <= 4u ? (int)iv : 1;
}
/* the same for the runtime's flip pacing */
int xbox_host_present_interval(void) { return dah2_present_interval(); }

extern void sub_00115200_xbox(void);
static volatile int s_fps60 = -1;          /* DAH2_FPS60 / the settings menu */
void dah2_set_fps60(int on) { s_fps60 = on ? 1 : 0; }
int dah2_get_fps60(void) { return s_fps60 > 0; }
void sub_00115200(void)
{
    static int on = -1;
    const uint32_t obj = g_ecx;
    if (__builtin_expect(on < 0, 0)) {
        const char *e = getenv("DAH2_VARSTEP");
        on = e ? (e[0] == '1') : DAH2_VARSTEP_DEFAULT;
        fprintf(stderr, "[STEP] %s time step\n", on ? "measured (variable)" : "fixed (the game's)");
    }
#if !defined(DAH2_RELEASE) && !defined(__vita__)
    {
        static int slow = -1;
        static double acc, t0;
        static uint32_t n;
        if (slow < 0) { const char *e = getenv("DAH2_SLOWFRAME_MS"); slow = e ? atoi(e) : 0; }
        if (slow > 0) { struct timespec t = { slow / 1000, (long)(slow % 1000) * 1000000L }; nanosleep(&t, NULL); }
        if (on || slow > 0) {
            struct timespec now;
            double tn;
            float arg;
            uint32_t u = MEM32(g_esp + 4u);
            memcpy(&arg, &u, 4);
            clock_gettime(CLOCK_MONOTONIC, &now);
            tn = (double)now.tv_sec + now.tv_nsec * 1e-9;
            if (t0 == 0.0) t0 = tn;
            acc += arg; n++;
            if (tn - t0 >= 10.0) {
                fprintf(stderr, "[STEP] %u frames in %.2f s (%.1f fps), measured steps sum %.2f s (mean %.4f)\n",
                        n, tn - t0, n / (tn - t0), acc, n ? acc / n : 0.0);
                t0 = tn; acc = 0.0; n = 0;
            }
        }
    }
#endif
    {
        static float acc, acc2, lo = 1e9f, hi, prev, jit;
        static uint32_t n;
        float arg;
        uint32_t u = MEM32(g_esp + 4u);
        memcpy(&arg, &u, 4);
        lod_dyn_step(arg);
        acc += arg;
        /* how even the steps are (the game's millisecond timer): spread and
         * the mean change from one frame to the next */
        acc2 += arg * arg;
        if (arg < lo) lo = arg;
        if (arg > hi) hi = arg;
        jit += arg > prev ? arg - prev : prev - arg;
        prev = arg;
        if (++n == 600u) {                    /* ~20-30 s: the mean measured frame time */
            const float mean = acc / 600.0f, var = acc2 / 600.0f - mean * mean;
            char ev[96];
            snprintf(ev, sizeof ev, "; %.0f..%.0f ms, sd %.1f, frame to frame %.1f", (double)(lo * 1000.0f),
                     (double)(hi * 1000.0f), (double)(sqrtf(var > 0 ? var : 0) * 1000.0f), (double)(jit / 600.0f * 1000.0f));
            if (s_lod_dyn > 0) {
                fprintf(stderr, "[STEP] last 600 frames: mean %.1f ms (%s step), LOD factor %.2f (%.2f..%.2f; %u frames late, %u steps down, %u up)%s\n",
                        (double)(mean * 1000.0f), on ? "measured" : "fixed", (double)s_lod_k, (double)s_lod_lo, (double)s_lod_hi,
                        s_lod_nlate, s_lod_ndn, s_lod_nup, ev);
                s_lod_lo = s_lod_hi = s_lod_k; s_lod_ndn = s_lod_nup = s_lod_nlate = 0;
            }
            else
                fprintf(stderr, "[STEP] last 600 frames: mean %.1f ms (%s step)%s\n",
                        (double)(mean * 1000.0f), on ? "measured" : "fixed", ev);
            acc = acc2 = jit = hi = 0.0f; lo = 1e9f; n = 0;
        }
    }
    if (s_fps60 < 0) {
        const char *e = getenv("DAH2_FPS60");
        s_fps60 = e && e[0] == '1';
    }
    /* the game's own 60 fps mode ([obj+0x3059], a developer switch: this
     * function presents at interval 1 instead of 2 while it is set) -- the
     * settings menu's "Frame rate limit"; with the measured step the game
     * keeps its speed either way */
    if (eng_ok(obj & ~3u, 0x3060u) && MEM8(obj + 0x3059u) != (uint8_t)s_fps60)
        MEM8(obj + 0x3059u) = (uint8_t)s_fps60;
    if (on && eng_ok(obj & ~3u, 0x3060u)) {
        const uint8_t was = MEM8(obj + 0x303Du);
        MEM8(obj + 0x303Du) = 1;
        sub_00115200_xbox();
        MEM8(obj + 0x303Du) = was;
        return;
    }
    sub_00115200_xbox();
}
