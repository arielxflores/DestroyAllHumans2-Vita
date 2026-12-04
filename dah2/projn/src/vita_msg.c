/* vita_msg.c -- a plain text screen for problems found before the game can
 * start (missing game files, a different version of the game, the shader
 * compiler not installed): drawn straight into a display buffer, no GPU
 * set-up needed. Waits for a button (or 60 s) and returns. */
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <psp2/display.h>
#include <psp2/ctrl.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include "vita_font.h"

#define SCR_W 960
#define SCR_H 544
#define PITCH 960

static void put_text(uint32_t *fb, int x, int y, const char *s, uint32_t rgb)
{
    const int r = rgb & 255, g = (rgb >> 8) & 255, b = (rgb >> 16) & 255;
    for (; *s; s++) {
        int c = (unsigned char)*s, gx, gy;
        if (c < 32 || c > 126) c = '?';
        c -= 32;
        if (x + FONT_W > SCR_W) break;
        for (gy = 0; gy < FONT_H; gy++) {
            if (y + gy < 0 || y + gy >= SCR_H) continue;
            for (gx = 0; gx < FONT_W; gx++) {
                const int i = (c * FONT_W * FONT_H + gy * FONT_W + gx);
                const int a = ((k_font[i >> 1] >> ((i & 1) * 4)) & 15) * 17;
                if (a) {
                    uint32_t *p = &fb[(y + gy) * PITCH + x + gx];
                    const int pr = *p & 255, pg = (*p >> 8) & 255, pb = (*p >> 16) & 255;
                    *p = 0xFF000000u | ((uint32_t)(pb + (b - pb) * a / 255) << 16)
                       | ((uint32_t)(pg + (g - pg) * a / 255) << 8) | (uint32_t)(pr + (r - pr) * a / 255);
                }
            }
        }
        x += k_font_adv[c];
    }
}

/* title, then lines separated by '\n' */
void vita_message_screen(const char *title, const char *body)
{
    SceUID blk;
    void *base = NULL;
    uint32_t *fb;
    SceDisplayFrameBuf dfb;
    SceCtrlData pad;
    int y = 70, i;
    char line[96];
    const char *p = body;
    blk = sceKernelAllocMemBlock("dah2_msg", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 2 * 1024 * 1024, NULL);
    if (blk < 0)
        blk = sceKernelAllocMemBlock("dah2_msg", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 2 * 1024 * 1024, NULL);
    if (blk < 0 || sceKernelGetMemBlockBase(blk, &base) < 0)
        return;
    fb = (uint32_t *)base;
    for (i = 0; i < PITCH * SCR_H; i++) fb[i] = 0xFF2A1A12u;           /* dark blue-grey */
    for (i = 0; i < PITCH * 4; i++) fb[PITCH * 52 + i] = 0xFF39C27Au;   /* green rule */
    put_text(fb, 40, 16, title, 0x7AFFB0u);
    while (*p && y < SCR_H - 60) {
        int n = 0;
        while (*p && *p != '\n' && n < (int)sizeof line - 1) line[n++] = *p++;
        line[n] = 0;
        if (*p == '\n') p++;
        put_text(fb, 40, y, line, 0xFFFFFFu);
        y += FONT_H + 4;
    }
    put_text(fb, 40, SCR_H - 46, "Press any button to close.", 0xB0B0B0u);
    memset(&dfb, 0, sizeof dfb);
    dfb.size = sizeof dfb;
    dfb.base = base;
    dfb.pitch = PITCH;
    dfb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    dfb.width = SCR_W;
    dfb.height = SCR_H;
    sceDisplaySetFrameBuf(&dfb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_DIGITAL);
    sceKernelDelayThread(500 * 1000);            /* a held button does not close it at once */
    for (i = 0; i < 60 * 20; i++) {
        memset(&pad, 0, sizeof pad);
        sceCtrlPeekBufferPositive(0, &pad, 1);
        if (pad.buttons) break;
        sceKernelDelayThread(50 * 1000);
    }
}
