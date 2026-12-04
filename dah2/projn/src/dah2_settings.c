/*
 * dah2_settings.c - the port's own settings screen (build 105).
 *
 * Hold SELECT + START together for half a second, anywhere in the game: a small panel over the
 * picture lists the port's settings. While it is open the game gets no input (it keeps running,
 * so it is best opened from the pause menu -- holding START for the combination pauses most
 * screens anyway). D-pad up/down chooses, Cross or left/right changes, Circle (or START) closes;
 * the game gets input back once every button is up. Settings are kept in
 * ux0:data/dah2/settings.txt (desktop: settings.txt in the working directory), one KEY=VALUE a line.
 *
 *   frame_generation=0|1     the game's own 30 frames a second (off, the default since build 107),
 *                            or 60 shown with every second one generated between the game's own
 *                            (nv2a_glq_fg.inc). 105-106 on the Vita: the second drawing does not fit
 *                            beside the game's own work (GL thread, GPU and display all near their
 *                            limit at 30), so it is an experiment; the governor still turns it off
 *                            when it costs the game frames. (105-106 wrote frame_interpolation=,
 *                            which is ignored: they defaulted to on.)
 *   brightness=0..5          build 123: a lift of the picture at the present (nv2a_gpu_gl.inc
 *                            gpu_gamma_poll): 1.0 1.2 1.4 1.6 1.8 2.0. Build 124: default 1.0 (0),
 *                            the picture as the game draws it -- the dark player of 89-123 was the
 *                            draw queue's copy overwriting his sun direction (dah2_drawq.inc
 *                            RQ_SIZE), not the brightness. Higher values: like a TV turned up.
 *   hud_edges=0|1            build 139: the HUD's distance from the screen edges. The title keeps its
 *                            radar, health bar and the rest inside a TV's "title-safe" frame, 48 x 36
 *                            pixels of its 640 x 480 picture in from each edge (two floats in its data,
 *                            002C8ABC and 002C8AC0). The Vita's screen shows the whole picture, so the
 *                            default (1) is 17 x 20 -- the HUD near the edges, as in the PS2 version;
 *                            0 is the title's own frame. Read every pad poll (dah2_hud_tick).
 *
 * The renderer draws the panel (nv2a_gpu_gl.inc gpu_overlay_draw) from xbox_host_overlay below.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "dah2_input.h"

#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
#define SETTINGS_PATH "ux0:data/dah2/settings.txt"
static uint64_t now_us(void) { return sceKernelGetProcessTimeWide(); }
#else
#define SETTINGS_PATH "settings.txt"
static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000u + t.tv_nsec / 1000; }
#endif

/* the renderer's side (nv2a_gpu_gl.inc) */
extern void nv2a_gpu_set_fg_user(int on);
extern int nv2a_gpu_fg_available(void);
extern void nv2a_gpu_set_brightness(float g);

typedef struct { char text[48]; uint8_t color; } HostOverlayLine;   /* (nv2a_gpu_gl.inc) */
enum { OV_WHITE, OV_YELLOW, OV_GREY };

static int s_fi = 0;                   /* frame_generation */
static const float k_bright[6] = { 1.0f, 1.2f, 1.4f, 1.6f, 1.8f, 2.0f };
#define BRIGHT_DEFAULT 0
static int s_bright = BRIGHT_DEFAULT;  /* brightness: an index into k_bright */
static int s_hud = 1;                  /* hud_edges */
#define NSETTINGS 3
static volatile int s_open;
static int s_sel, s_wait_release;
static uint64_t s_combo_t0;
static uint16_t s_prev_buttons;
static uint8_t s_prev_a, s_prev_b;

static void apply(void) { nv2a_gpu_set_fg_user(s_fi); nv2a_gpu_set_brightness(k_bright[s_bright]); }

void dah2_settings_load(void)
{
    FILE *f = fopen(SETTINGS_PATH, "r");
    char line[128];
    if (f) {
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, "frame_generation=", 17)) s_fi = atoi(line + 17) != 0;
            if (!strncmp(line, "brightness=", 11)) {
                const int v = atoi(line + 11);
                if (v >= 0 && v < 6) s_bright = v;
            }
            if (!strncmp(line, "hud_edges=", 10)) s_hud = atoi(line + 10) != 0;
        }
        fclose(f);
    }
    {   /* build 115: DAH2_FG=0|1 (env.txt) sets it for this run only -- the saved setting is left as it is */
        const char *e = getenv("DAH2_FG");
        if (e && (e[0] == '0' || e[0] == '1')) {
            s_fi = e[0] == '1';
            fprintf(stderr, "[SETTINGS] DAH2_FG=%c for this run\n", e[0]);
        }
    }
    {   /* DAH2_BRIGHT=0..5 (env.txt): this run only */
        const char *e = getenv("DAH2_BRIGHT");
        if (e && e[0] >= '0' && e[0] <= '5' && !e[1]) {
            s_bright = e[0] - '0';
            fprintf(stderr, "[SETTINGS] DAH2_BRIGHT=%c for this run\n", e[0]);
        }
    }
    {   /* DAH2_HUD=0|1 (env.txt): this run only */
        const char *e = getenv("DAH2_HUD");
        if (e && (e[0] == '0' || e[0] == '1') && !e[1]) {
            s_hud = e[0] == '1';
            fprintf(stderr, "[SETTINGS] DAH2_HUD=%c for this run\n", e[0]);
        }
    }
    fprintf(stderr, "[SETTINGS] %s: frame interpolation %s, brightness %.1f, HUD %s (SELECT + START: settings)\n",
            f ? SETTINGS_PATH : "defaults", s_fi ? "on" : "off", (double)k_bright[s_bright],
            s_hud ? "near the screen edges" : "in the title's own frame");
    apply();
}

static void save(void)
{
    FILE *f = fopen(SETTINGS_PATH, "w");
    if (!f) { fprintf(stderr, "[SETTINGS] could not write %s\n", SETTINGS_PATH); return; }
    fprintf(f, "frame_generation=%d\n", s_fi);
    fprintf(f, "brightness=%d\n", s_bright);
    fprintf(f, "hud_edges=%d\n", s_hud);
    fclose(f);
    fprintf(stderr, "[SETTINGS] saved: frame interpolation %s, brightness %.1f\n", s_fi ? "on" : "off", (double)k_bright[s_bright]);
}

/* Build 125: the same settings for the game's own Options > Display (dah2_menu.inc: its rows call these
 * on the game thread). Keys: 1 brightness (0..5, the index into k_bright), 2 frame interpolation (0/1),
 * 3 whether frame interpolation can run on this build (read only). A change applies and saves at once. */
int dah2_settings_get(int key)
{
    switch (key) {
    case 1: return s_bright;
    case 2: return s_fi && nv2a_gpu_fg_available();
    case 3: return nv2a_gpu_fg_available();
    default: return 0;
    }
}
void dah2_settings_set(int key, int value)
{
    if (key == 1 && value >= 0 && value < 6 && value != s_bright) {
        s_bright = value;
        apply(); save();
        fprintf(stderr, "[SETTINGS] brightness %.1f (Options > Display)\n", (double)k_bright[s_bright]);
    } else if (key == 2 && nv2a_gpu_fg_available() && (value != 0) != s_fi) {
        s_fi = value != 0;
        apply(); save();
        fprintf(stderr, "[SETTINGS] frame interpolation %s (Options > Display)\n", s_fi ? "on" : "off");
    }
}

/* Build 139: the HUD's safe frame (hud_edges above), kept at the chosen size: the title's two floats are
 * rewritten whenever they hold the other choice's values (it only ever stores its own 48 and 36). On the
 * game thread, from every pad read. */
#include "recomp_types.h"
static void dah2_hud_tick(void)
{
    static const float k_m[2][2] = { { 48.0f, 36.0f }, { 17.0f, 20.0f } };
    float *mx = (float *)XBOX_HOSTPTR(0x002C8ABCu), *my = (float *)XBOX_HOSTPTR(0x002C8AC0u);
    const float *want = k_m[s_hud ? 1 : 0], *other = k_m[s_hud ? 0 : 1];
    if (*mx == other[0] && *my == other[1]) { *mx = want[0]; *my = want[1]; }
}

/* Every pad read on the game thread (XInputGetState), after scripted input. Returns 1 when the
 * game must not see this input (the panel is open, or its buttons are still held after it closed). */
int dah2_settings_pad(const dah2_pad_t *p)
{
    const uint16_t b = p->buttons;
    const int a = p->analog[XPAD_A] > 128, c = p->analog[XPAD_B] > 128;
    const uint16_t down = (uint16_t)(b & ~s_prev_buttons);
    const int a_down = a && !s_prev_a, c_down = c && !s_prev_b;
    int any = b != 0 || a || c, i;
    dah2_hud_tick();
    for (i = 0; i < 8; i++) if (p->analog[i] > 128) any = 1;
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("DAH2_SETTINGS_DEBUG") != NULL;
    if (dbg && (s_open || b))
        fprintf(stderr, "[SETTINGS] poll t=%.3f open %d buttons %04X a %d b %d\n", now_us() / 1e6, s_open, b, a, c);
    s_prev_buttons = b; s_prev_a = (uint8_t)a; s_prev_b = (uint8_t)c;
    if (s_wait_release) {
        if (any) return 1;
        s_wait_release = 0;
        return 0;
    }
    if (!s_open) {
        if ((b & (XPAD_START | XPAD_BACK)) == (XPAD_START | XPAD_BACK)) {
            const uint64_t t = now_us();
            if (!s_combo_t0) s_combo_t0 = t;
            else if (t - s_combo_t0 >= 500000u) {
                s_open = 1; s_sel = 0; s_combo_t0 = 0;
                s_prev_buttons = b;             /* (the held START is not a "close") */
                fprintf(stderr, "[SETTINGS] open\n");
                return 1;
            }
        } else
            s_combo_t0 = 0;
        return 0;
    }
    /* open: D-pad up/down chooses the line */
    if (down & XPAD_DPAD_UP) s_sel = (s_sel + NSETTINGS - 1) % NSETTINGS;
    if (down & XPAD_DPAD_DOWN) s_sel = (s_sel + 1) % NSETTINGS;
    if (a_down || (down & (XPAD_DPAD_LEFT | XPAD_DPAD_RIGHT))) {
        if (s_sel == 0 && nv2a_gpu_fg_available()) {
            s_fi = !s_fi; apply();
            fprintf(stderr, "[SETTINGS] frame interpolation %s\n", s_fi ? "on" : "off");
        } else if (s_sel == 1) {
            /* left down a step, right (or Cross) up a step; Cross wraps from the top to the bottom */
            if (down & XPAD_DPAD_LEFT) { if (s_bright > 0) s_bright--; }
            else if (down & XPAD_DPAD_RIGHT) { if (s_bright < 5) s_bright++; }
            else s_bright = (s_bright + 1) % 6;
            apply();
            fprintf(stderr, "[SETTINGS] brightness %.1f\n", (double)k_bright[s_bright]);
        } else if (s_sel == 2) {
            s_hud = !s_hud;
            fprintf(stderr, "[SETTINGS] HUD %s\n", s_hud ? "near the screen edges" : "in the title's own frame");
        }
    }
    if (c_down || (down & XPAD_START)) {
        s_open = 0;
        s_wait_release = 1;
        save();
        fprintf(stderr, "[SETTINGS] closed\n");
    }
    return 1;
}

static void put(HostOverlayLine *l, uint8_t color, const char *s)
{
    snprintf(l->text, sizeof l->text, "%s", s);
    l->color = color;
}
/* The panel's lines (0 = no panel). Read by the renderer at each frame's present. */
int xbox_host_overlay(HostOverlayLine *out, int max)
{
    int n = 0;
    const int avail = nv2a_gpu_fg_available();
    char buf[64];
    if (!s_open || max < 11) return 0;
    put(&out[n++], OV_WHITE, "VITA SETTINGS");
    put(&out[n++], OV_WHITE, "");
    snprintf(buf, sizeof buf, "%c FRAME INTERPOLATION:  %s", s_sel == 0 ? '>' : ' ', !avail ? "NOT AVAILABLE" : s_fi ? "ON" : "OFF");
    put(&out[n++], s_sel == 0 ? OV_YELLOW : OV_WHITE, buf);
    put(&out[n++], OV_GREY, s_fi && avail ? "  60 FPS: A FRAME MADE BETWEEN EACH TWO" : "  30 FPS: THE GAME'S OWN FRAMES ONLY");
    snprintf(buf, sizeof buf, "%c BRIGHTNESS:  %.1f%s", s_sel == 1 ? '>' : ' ', (double)k_bright[s_bright],
             s_bright == BRIGHT_DEFAULT ? " (DEFAULT)" : "");
    put(&out[n++], s_sel == 1 ? OV_YELLOW : OV_WHITE, buf);
    put(&out[n++], OV_GREY, "  1.0: AS THE GAME DRAWS IT  HIGHER: BRIGHTER");
    snprintf(buf, sizeof buf, "%c HUD POSITION:  %s", s_sel == 2 ? '>' : ' ', s_hud ? "SCREEN EDGES (DEFAULT)" : "ORIGINAL");
    put(&out[n++], s_sel == 2 ? OV_YELLOW : OV_WHITE, buf);
    put(&out[n++], OV_GREY, s_hud ? "  RADAR AND BARS CLOSE TO THE EDGES" : "  RADAR AND BARS INSIDE A TV'S SAFE FRAME");
    put(&out[n++], OV_WHITE, "");
    put(&out[n++], OV_GREY, "UP/DOWN: CHOOSE  LEFT/RIGHT, CROSS: CHANGE");
    put(&out[n++], OV_GREY, "CIRCLE: CLOSE");
    return n;
}
