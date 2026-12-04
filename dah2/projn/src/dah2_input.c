/*
 * Controller input HLE.
 *
 * The title's XAPI drives the MCPX USB host controllers directly and finds a
 * pad only if an OHCI controller answers -- there is none here. Rather than
 * emulate USB, the eight XAPI entry points the title calls are replaced (the
 * generated originals are renamed *_xbox by postgen.py) and answer from the
 * host's own controller:
 *
 *   PS Vita:  SceCtrl buttons + sticks, SceTouch for the buttons the Vita lacks
 *   Linux:    a scripted timeline (DAH2_INPUT="secs:BUTTON[+BUTTON][:ms],...")
 *
 * All entry points are stdcall; on entry g_esp points at the return address.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "recomp_types.h"
#include "dah2_input.h"

#define ARG(n)   MEM32(g_esp + 4 + 4 * (n))
#define RET(nargs, value) do { g_eax = (uint32_t)(value); g_esp += 4 + 4 * (nargs); } while (0)

#define DEVTYPE_GAMEPAD   0x00295408u   /* g_DeviceType_Gamepad (XPP_DEVICE_TYPE) */
#define PAD_HANDLE        0xDA200001u   /* opaque; the title never dereferences it */

#define ERROR_SUCCESS               0u
#define ERROR_IO_PENDING          997u
#define ERROR_DEVICE_NOT_CONNECTED 1167u

static int s_reported_insert;
static uint32_t s_packet;
static dah2_pad_t s_last;

/* ---- host backends ---------------------------------------------------- */

static double now_s(void)
{
    static struct timespec t0;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (!t0.tv_sec && !t0.tv_nsec) t0 = t;
    return (double)(t.tv_sec - t0.tv_sec) + (double)(t.tv_nsec - t0.tv_nsec) * 1e-9;
}

static void apply_button(dah2_pad_t *p, const char *name, size_t n)
{
#define IS(s) (n == strlen(s) && !strncmp(name, s, n))
    if (IS("START")) p->buttons |= XPAD_START;
    else if (IS("BACK")) p->buttons |= XPAD_BACK;
    else if (IS("UP")) p->buttons |= XPAD_DPAD_UP;
    else if (IS("DOWN")) p->buttons |= XPAD_DPAD_DOWN;
    else if (IS("LEFT")) p->buttons |= XPAD_DPAD_LEFT;
    else if (IS("RIGHT")) p->buttons |= XPAD_DPAD_RIGHT;
    else if (IS("A")) p->analog[XPAD_A] = 255;
    else if (IS("B")) p->analog[XPAD_B] = 255;
    else if (IS("X")) p->analog[XPAD_X] = 255;
    else if (IS("Y")) p->analog[XPAD_Y] = 255;
    else if (IS("LT")) p->analog[XPAD_LT] = 255;
    else if (IS("RT")) p->analog[XPAD_RT] = 255;
    else if (IS("FWD")) p->ly = 32767;
    else if (IS("BACKW")) p->ly = -32767;          /* left stick back / left / right */
    else if (IS("STRL")) p->lx = -32767;
    else if (IS("STRR")) p->lx = 32767;
    else if (IS("CAML")) p->rx = -24000;           /* right stick: camera */
    else if (IS("CAMR")) p->rx = 24000;
    else if (IS("CAMU")) p->ry = 20000;
    else if (IS("CAMD")) p->ry = -20000;
    else if (IS("BLACK")) p->analog[XPAD_BLACK] = 255;
    else if (IS("WHITE")) p->analog[XPAD_WHITE] = 255;
#undef IS
}


/* DAH2_AUTOPRESS=BUTTON:first_s:every_s[:until_s] -- press a button for 0.3 s
 * at a fixed interval, so an unattended test gets past "Press START" and the
 * menus. Times count from the first controller poll. Added to whatever the
 * real controller says. */
static void apply_autopress(dah2_pad_t *p)
{
    static int init;
    static char btn[16];
    static double first, every, until;
    double t, ph;
    if (!init) {
        const char *e = getenv("DAH2_AUTOPRESS");
        init = 1;
        if (e) {
            int n = 0;
            while (e[n] && e[n] != ':' && n < 15) { btn[n] = e[n]; n++; }
            btn[n] = 0;
            if (sscanf(e + n, ":%lf:%lf:%lf", &first, &every, &until) < 2) btn[0] = 0;
            if (until <= 0) until = 1e9;
        }
    }
    if (!btn[0] || every <= 0)
        return;
    t = now_s();
    if (t < first || t > until)
        return;
    ph = t - first;
    ph -= every * (double)(long)(ph / every);
    if (ph < 0.3)
        apply_button(p, btn, strlen(btn));
}


/* DAH2_INPUT="secs:BTN[+BTN][:ms],..." -- a timeline of presses (default hold
 * 250 ms), counted from the first controller poll. The desktop harness has no
 * other input; on the Vita it is added to the real controller, so a test run
 * can get into the game and stay there.
 *
 * DAH2_INPUT_LOOP="from:period:until,secs:BTN[:ms],..." -- the same kind of
 * list repeated every `period` seconds from `from` to `until`, its times
 * counted from the start of each round: walking, turning and firing for a
 * training run, so the profile covers gameplay and not only standing still. */
static double s_list_prev = -1.0;   /* the previous poll's time, for the desktop's press log */
static void apply_list(dah2_pad_t *p, const char *s, double t)
{
    while (s && *s) {
        char *e;
        double at = strtod(s, &e);
        const char *names, *q;
        double hold = 0.25;
        if (e == s || *e != ':') break;
        names = e + 1;
        q = names;
        while (*q && *q != ':' && *q != ',') q++;
        if (*q == ':') hold = strtod(q + 1, (char **)&e) / 1000.0;
        else e = (char *)q;
#if !defined(__vita__)
        if (at > s_list_prev && at <= t) {   /* desktop: when each scripted press starts */
            extern uint32_t nv2a_gpu_frame_count(void);
            fprintf(stderr, "[INPUT] t=%.2f press %.*s (frame %u)\n", t, (int)(q - names), names, nv2a_gpu_frame_count());
        }
#endif
        if (t >= at && t < at + hold) {
            const char *b = names;
            while (b < q) {
                const char *c = b;
                while (c < q && *c != '+') c++;
                apply_button(p, b, (size_t)(c - b));
                b = (c < q) ? c + 1 : c;
            }
        }
        while (*e && *e != ',') e++;
        s = (*e == ',') ? e + 1 : e;
    }
}

static void apply_script(dah2_pad_t *p)
{
    static const char *spec = (const char *)-1, *loop = (const char *)-1;
    static double l_from, l_period, l_until;
    static const char *l_list;
    double t = now_s();
    if (spec == (const char *)-1) {
        spec = getenv("DAH2_INPUT");
        loop = getenv("DAH2_INPUT_LOOP");
        if (loop) {
            const char *c = strchr(loop, ',');
            if (c && sscanf(loop, "%lf:%lf:%lf", &l_from, &l_period, &l_until) == 3 && l_period > 0)
                l_list = c + 1;
        }
    }
    apply_list(p, spec, t);
    s_list_prev = 1e30;                  /* (the loop's presses are not logged) */
    if (l_list && t >= l_from && t < l_until) {
        double ph = t - l_from;
        ph -= l_period * (double)(long)(ph / l_period);
        apply_list(p, l_list, ph);
    }
    s_list_prev = t;
}

#if defined(__vita__)
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/kernel/sysmem.h>

static int s_init;
static int s_ext2;                         /* build 148: PS TV controller read (see below) */

static int16_t stick(uint8_t v, int invert)
{
    int d = (int)v - 128;                  /* -128..127 */
    if (d > -16 && d < 16) d = 0;          /* dead zone */
    d = d * 256;
    if (d > 32767) d = 32767;
    if (d < -32768) d = -32768;
    return (int16_t)(invert ? (d == -32768 ? 32767 : -d) : d);
}

void dah2_host_poll_pad(dah2_pad_t *p)
{
    SceCtrlData c;
    SceTouchData tf, tb;
    int i;

    if (!s_init) {
        sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
        sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
        sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
        {
            const char *e = getenv("DAH2_PAD_EXT2");
            s_ext2 = e ? e[0] == '1' : sceKernelIsPSVitaTV() > 0;
            fprintf(stderr, "[PAD] %s\n", s_ext2
                    ? "PS TV controls: L1/R1 = triggers, L2/R2 = White/Black, L3/R3 = stick clicks"
                    : "handheld controls: L/R = triggers, rear touch = White/Black, front corners = stick clicks");
        }
        s_init = 1;
    }
    memset(p, 0, sizeof *p);
    p->connected = 1;
    memset(&c, 0, sizeof c);
    /* build 148: on a PS TV (no touch pads) the DualShock's own L2/R2/L3/R3 stand in for the touch
     * buttons below; only Ext2 reports them. The handheld keeps the plain read, whose L/R bits
     * (0x100/0x200) Ext2 would move to 0x400/0x800. DAH2_PAD_EXT2=1 forces the PS TV way. */
    if (s_ext2) sceCtrlPeekBufferPositiveExt2(0, &c, 1);
    else        sceCtrlPeekBufferPositive(0, &c, 1);

    if (c.buttons & SCE_CTRL_UP)     p->buttons |= XPAD_DPAD_UP;
    if (c.buttons & SCE_CTRL_DOWN)   p->buttons |= XPAD_DPAD_DOWN;
    if (c.buttons & SCE_CTRL_LEFT)   p->buttons |= XPAD_DPAD_LEFT;
    if (c.buttons & SCE_CTRL_RIGHT)  p->buttons |= XPAD_DPAD_RIGHT;
    if (c.buttons & SCE_CTRL_START)  p->buttons |= XPAD_START;
    if (c.buttons & SCE_CTRL_SELECT) p->buttons |= XPAD_BACK;
    /* Face buttons by position, as the PS2 release mapped them:
     * Cross = A, Circle = B, Square = X, Triangle = Y. */
    if (c.buttons & SCE_CTRL_CROSS)    p->analog[XPAD_A] = 255;
    if (c.buttons & SCE_CTRL_CIRCLE)   p->analog[XPAD_B] = 255;
    if (c.buttons & SCE_CTRL_SQUARE)   p->analog[XPAD_X] = 255;
    if (c.buttons & SCE_CTRL_TRIANGLE) p->analog[XPAD_Y] = 255;
    if (s_ext2) {
        /* Ext2: L1 / R1 are 0x400 / 0x800; 0x100 / 0x200 (SCE_CTRL_L2 / R2) the DualShock's L2 / R2:
         * White / Black, as on the PS2 version's L2 / R2. L3 / R3: the stick clicks. */
        if (c.buttons & SCE_CTRL_L1) p->analog[XPAD_LT] = 255;
        if (c.buttons & SCE_CTRL_R1) p->analog[XPAD_RT] = 255;
        if (c.buttons & SCE_CTRL_L2) p->analog[XPAD_WHITE] = 255;
        if (c.buttons & SCE_CTRL_R2) p->analog[XPAD_BLACK] = 255;
        if (c.buttons & SCE_CTRL_L3) p->buttons |= XPAD_LEFT_THUMB;
        if (c.buttons & SCE_CTRL_R3) p->buttons |= XPAD_RIGHT_THUMB;
    } else {
        if (c.buttons & SCE_CTRL_LTRIGGER) p->analog[XPAD_LT] = 255;
        if (c.buttons & SCE_CTRL_RTRIGGER) p->analog[XPAD_RT] = 255;
    }

    p->lx = stick(c.lx, 0);  p->ly = stick(c.ly, 1);
    p->rx = stick(c.rx, 0);  p->ry = stick(c.ry, 1);

    /* What the Vita has no button for: rear touch left/right half = White /
     * Black, front touch lower-left / lower-right corner = L3 / R3. Rear
     * panel is 1920x890 (reported in 0..1919 x 108..889), front 1920x1088. */
    memset(&tb, 0, sizeof tb);
    memset(&tf, 0, sizeof tf);
    sceTouchPeek(SCE_TOUCH_PORT_BACK, &tb, 1);
    sceTouchPeek(SCE_TOUCH_PORT_FRONT, &tf, 1);
    for (i = 0; i < tb.reportNum; i++) {
        if (tb.report[i].x < 960) p->analog[XPAD_WHITE] = 255;
        else                      p->analog[XPAD_BLACK] = 255;
    }
    for (i = 0; i < tf.reportNum; i++) {
        if (tf.report[i].y > 1088 * 2 / 3) {
            if (tf.report[i].x < 1920 / 4)      p->buttons |= XPAD_LEFT_THUMB;
            else if (tf.report[i].x > 1920 * 3 / 4) p->buttons |= XPAD_RIGHT_THUMB;
        }
    }
}

#else  /* scripted host input for the desktop harness */

void dah2_host_poll_pad(dah2_pad_t *p)
{
    memset(p, 0, sizeof *p);
    p->connected = 1;
}
#endif

/* ---- XAPI replacements ------------------------------------------------- */

/* VOID XInitDevices(DWORD, PXDEVICE_PREALLOC_TYPE) */
void sub_002957C6(void)
{
    fprintf(stderr, "  [INPUT] XInitDevices (host controller HLE)\n");
    RET(2, 0);
}

/* DWORD XGetDevices(PXPP_DEVICE_TYPE) */
void sub_00296353(void)
{
    RET(1, ARG(0) == DEVTYPE_GAMEPAD ? 1u : 0u);
}

/* BOOL XGetDeviceChanges(PXPP_DEVICE_TYPE, PDWORD pIns, PDWORD pRem) */
void sub_00296375(void)
{
    uint32_t type = ARG(0), pins = ARG(1), prem = ARG(2);
    uint32_t ins = 0;

    if (type == DEVTYPE_GAMEPAD && !s_reported_insert) {
        s_reported_insert = 1;
        ins = 1;
        fprintf(stderr, "  [INPUT] pad inserted in port 0\n");
    }
    if (pins) MEM32(pins) = ins;
    if (prem) MEM32(prem) = 0;
    RET(3, ins ? 1u : 0u);
}

/* DWORD XGetDeviceEnumerationStatus(void) */
void sub_00296690(void)
{
    RET(0, 0);   /* XDEVICE_ENUMERATION_IDLE */
}

/* HANDLE XInputOpen(PXPP_DEVICE_TYPE, DWORD port, DWORD slot, PXINPUT_POLLING_PARAMETERS) */
void sub_002961C2(void)
{
    uint32_t type = ARG(0), port = ARG(1);
    uint32_t h = (type == DEVTYPE_GAMEPAD && port == 0) ? PAD_HANDLE : 0;
    fprintf(stderr, "  [INPUT] XInputOpen(type %08X, port %u) -> %08X\n", type, port, h);
    RET(4, h);
}

/* VOID XInputClose(HANDLE) */
void sub_00296218(void)
{
    RET(1, 0);
}

/* DWORD XInputGetState(HANDLE, PXINPUT_STATE) */
void sub_00296224(void)
{
    uint32_t h = ARG(0), st = ARG(1);
    dah2_pad_t p;
    int i;

    if (h != PAD_HANDLE || !st) {
        RET(2, ERROR_DEVICE_NOT_CONNECTED);
        return;
    }
    dah2_host_poll_pad(&p);
#if defined(__vita__)
    {   /* once a frame on the game thread: its hardware counters (vita_prof.c) */
        extern void vita_pmu_self_tick(void);
        vita_pmu_self_tick();
    }
#endif
    apply_script(&p);
    apply_autopress(&p);
    {   /* build 105: the port's settings screen (dah2_settings.c) takes the input while open */
        extern int dah2_settings_pad(const dah2_pad_t *p);
        if (dah2_settings_pad(&p)) {
            memset(&p, 0, sizeof p);
            p.connected = 1;
        }
    }
    if (memcmp(&p, &s_last, sizeof p) != 0) {
        s_last = p;
        s_packet++;
    }
    MEM32(st + 0) = s_packet;
    MEM16(st + 4) = p.buttons;
    for (i = 0; i < 8; i++)
        MEM8(st + 6 + i) = p.analog[i];
    MEM16(st + 14) = (uint16_t)p.lx;
    MEM16(st + 16) = (uint16_t)p.ly;
    MEM16(st + 18) = (uint16_t)p.rx;
    MEM16(st + 20) = (uint16_t)p.ry;
    RET(2, ERROR_SUCCESS);
}

/* DWORD XInputSetState(HANDLE, PXINPUT_FEEDBACK) -- rumble; completes at once */
void sub_00296297(void)
{
    uint32_t fb = ARG(1);
    if (fb)
        MEM32(fb + 0) = ERROR_SUCCESS;   /* Header.dwStatus */
    RET(2, ERROR_IO_PENDING);
}
