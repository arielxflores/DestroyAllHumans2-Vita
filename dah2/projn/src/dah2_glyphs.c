/* The port's PlayStation-style button pictures (build 147).
 *
 * The game draws its button prompts from three small sheets. A player's own PS2 disc can supply the
 * PS2 version's pictures (dah2_ps2glyphs.py -> ux0:data/dah2/ps2glyphs.bin, used first when present);
 * without it these patches, drawn by tools/mkglyphs.py from plain shapes and the DejaVu font, are painted
 * over the Xbox pictures at upload: cross / circle / square / triangle for A / B / X / Y, L2 / R2 for
 * White / Black (the rear touch pad's halves), SELECT for BACK, and the tab hint's other languages' rows
 * made L / R like the English one. DAH2_GLYPHS=0 shows the Xbox pictures. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "dah2_glyphs.h"

int recomp_tex_patch(uint32_t key, uint32_t w, uint32_t h, uint8_t *rgba)
{
    static int on = -1;
    size_t i;
    int done = 0;
    if (on < 0) { const char *e = getenv("DAH2_GLYPHS"); on = !(e && e[0] == '0'); }
    if (!on)
        return 0;
    for (i = 0; i < sizeof g_glyph_clears / sizeof g_glyph_clears[0]; i++) {
        const DahGlyphClear *c = &g_glyph_clears[i];
        uint32_t y;
        if (c->key != key || c->x1 > w || c->y1 > h) continue;
        for (y = c->y0; y < c->y1; y++)
            memset(rgba + ((size_t)y * w + c->x0) * 4u, 0, (size_t)(c->x1 - c->x0) * 4u);
        done = 1;
    }
    for (i = 0; i < sizeof g_glyph_patches / sizeof g_glyph_patches[0]; i++) {
        const DahGlyphPatch *p = &g_glyph_patches[i];
        uint32_t y;
        if (p->key != key || (uint32_t)p->x + p->w > w || (uint32_t)p->y + p->h > h) continue;
        for (y = 0; y < p->h; y++)
            memcpy(rgba + ((size_t)(p->y + y) * w + p->x) * 4u, p->rgba + (size_t)y * p->w * 4u, (size_t)p->w * 4u);
        done = 1;
    }
    for (i = 0; i < sizeof g_glyph_copies / sizeof g_glyph_copies[0]; i++) {
        const DahGlyphCopy *c = &g_glyph_copies[i];
        uint32_t y, cw = (uint32_t)(c->sx1 - c->sx0);
        if (c->key != key || c->sx1 > w || c->sy1 > h || c->dx + cw > w || c->dy + (uint32_t)(c->sy1 - c->sy0) > h) continue;
        for (y = 0; y < (uint32_t)(c->sy1 - c->sy0); y++)
            memmove(rgba + ((size_t)(c->dy + y) * w + c->dx) * 4u, rgba + ((size_t)(c->sy0 + y) * w + c->sx0) * 4u, (size_t)cw * 4u);
        done = 1;
    }
    return done;
}
