#!/usr/bin/env python3
"""mkglyphs.py OUT.h [PREVIEW.png]: the port's own PlayStation-style button pictures, drawn here from
plain shapes and the DejaVu font (nothing from either disc), as patches for the Xbox button sheets.

The game draws its button prompts from three small sheets (keyed by an FNV-1a checksum of the Xbox
texture's bytes, as in nv2a_gpu_gl.inc's texture replacement). At upload, dah2_glyphs.c paints these
patches over the Xbox pictures: the face buttons become cross / circle / square / triangle, the White
and Black buttons (the rear touch pad's left and right halves on the Vita) become L2 / R2, BACK becomes
SELECT, and the tab hint's French, Italian and Spanish rows become L / R like the English one (the
Vita's shoulder buttons are named L and R in every language). Everything else stays as the Xbox drew it.

Output: a C header with one entry per patch: sheet key, rectangle, RGBA (straight alpha)."""
import sys
from PIL import Image, ImageDraw, ImageFont, ImageFilter

SS = 8                                   # supersampling
FONT = '/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf'
FONTC = '/usr/share/fonts/truetype/dejavu/DejaVuSansCondensed-Bold.ttf'
COL = {'cross': (110, 150, 230), 'circle': (235, 105, 100), 'square': (222, 140, 205), 'triangle': (80, 200, 160)}


def down(im, w, h):
    """Supersampled RGBA -> w x h, averaging in premultiplied alpha."""
    pre = im.convert('RGBa')
    sm = pre.resize((w, h), Image.LANCZOS)
    return sm.convert('RGBA')


def face(sym, size, rim=True):
    """A dark round button with a coloured symbol, size x size."""
    S = size * SS
    im = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    pad = S * 0.04
    # body: dark disc, a soft highlight at the top, a thin light rim
    d.ellipse([pad, pad, S - pad, S - pad], fill=(14, 15, 18, 255))
    for i in range(24):
        f = i / 24.0
        r = (S / 2 - pad) * (1.0 - 0.35 * f)
        cx, cy = S / 2, S / 2 - (S * 0.10) * f
        c = int(26 + 34 * f)
        d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=(c, c + 1, c + 4, 255))
    d.ellipse([pad + S * 0.08, pad + S * 0.04, S - pad - S * 0.08, S * 0.46], fill=(70, 72, 80, 70))
    if rim:
        d.ellipse([pad, pad, S - pad, S - pad], outline=(150, 152, 160, 255), width=max(1, int(S * 0.035)))
    # symbol
    col = COL[sym] + (255,)
    lw = int(S * 0.085)
    m = S * 0.30
    if sym == 'cross':
        d.line([m, m, S - m, S - m], fill=col, width=lw)
        d.line([S - m, m, m, S - m], fill=col, width=lw)
        for (x, y) in ((m, m), (S - m, S - m), (S - m, m), (m, S - m)):
            d.ellipse([x - lw / 2, y - lw / 2, x + lw / 2, y + lw / 2], fill=col)
    elif sym == 'circle':
        r = S * 0.215
        d.ellipse([S / 2 - r, S / 2 - r, S / 2 + r, S / 2 + r], outline=col, width=lw)
    elif sym == 'square':
        r = S * 0.19
        d.rectangle([S / 2 - r, S / 2 - r, S / 2 + r, S / 2 + r], outline=col, width=lw)
    elif sym == 'triangle':
        r = S * 0.24
        cx, cy = S / 2, S / 2 + S * 0.03
        pts = [(cx, cy - r), (cx + r * 0.94, cy + r * 0.66), (cx - r * 0.94, cy + r * 0.66)]
        d.line(pts + [pts[0], pts[1]], fill=col, width=lw, joint='curve')
    return down(im, size, size)


def label(text, w, h, font=FONT, box=True, fg=(225, 226, 230), outline=False):
    """A text label: on a dark rounded box (L2 / R2) or white with a dark outline (SELECT)."""
    W, H = w * SS, h * SS
    im = Image.new('RGBA', (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    if box:
        d.rounded_rectangle([SS * 0.5, SS * 0.5, W - SS * 0.5, H - SS * 0.5], radius=H * 0.22,
                            fill=(24, 25, 29, 255), outline=(130, 132, 140, 255), width=max(1, int(SS * 0.9)))
    # the largest size that fits
    size = H
    while size > 4:
        fnt = ImageFont.truetype(font, int(size))
        bb = d.textbbox((0, 0), text, font=fnt)
        tw, th = bb[2] - bb[0], bb[3] - bb[1]
        if tw <= W * (0.78 if box else 0.96) and th <= H * (0.62 if box else 0.80):
            break
        size -= SS * 0.25
    x = (W - tw) / 2 - bb[0]
    y = (H - th) / 2 - bb[1]
    if outline:
        o = Image.new('RGBA', (W, H), (0, 0, 0, 0))
        ImageDraw.Draw(o).text((x, y), text, font=fnt, fill=(0, 0, 0, 255))
        o = o.filter(ImageFilter.MaxFilter(int(SS * 1.5) | 1))
        im = Image.alpha_composite(im, o)
        d = ImageDraw.Draw(im)
    d.text((x, y), text, font=fnt, fill=fg + (255,))
    return down(im, w, h)


SHEET_MAIN, SHEET_TABS, SHEET_SMALL = 0x90A5CF34, 0x5E3F4A8B, 0x687AD3AB
patches = []   # (key, x, y, image)
# main sheet, 128x128: face buttons (32x32 each), White / Black (row 2), BACK's label (row 4)
for i, s in enumerate(('cross', 'circle', 'square', 'triangle')):
    patches.append((SHEET_MAIN, 32 * i, 0, face(s, 32)))
patches.append((SHEET_MAIN, 1, 36, label('L2', 30, 24)))
patches.append((SHEET_MAIN, 33, 36, label('R2', 30, 24)))
patches.append((SHEET_MAIN, 32, 100, label('SELECT', 32, 11, font=FONTC, box=False, outline=True)))
# small sheet, 128x80 (slots as the Xbox sheet has them)
for s, (x0, y0, x1, y1) in (('cross', (26, 1, 45, 20)), ('circle', (48, 1, 67, 20)),
                            ('square', (70, 1, 89, 20)), ('triangle', (92, 1, 111, 20))):
    patches.append((SHEET_SMALL, x0, y0, face(s, x1 - x0)))
patches.append((SHEET_SMALL, 2, 26, label('R2', 19, 15)))    # Black
patches.append((SHEET_SMALL, 68, 26, label('L2', 19, 15)))   # White
# blank areas a patch must clear first (the Xbox pictures' leftovers around a smaller patch)
clears = [(SHEET_MAIN, 0, 32, 64, 64), (SHEET_MAIN, 32, 100, 64, 110), (SHEET_SMALL, 2, 24, 21, 43),
          (SHEET_SMALL, 68, 24, 87, 42)]
# copies within a sheet: the tab hint's English row (y 0-31) over the other three
copies = [(SHEET_TABS, 0, 0, 128, 32, 0, 32), (SHEET_TABS, 0, 0, 128, 32, 0, 64), (SHEET_TABS, 0, 0, 128, 32, 0, 96)]

out = ['/* Generated by tools/mkglyphs.py -- the port\'s own button pictures (plain shapes and DejaVu Sans,',
       ' * Bitstream Vera licence); nothing in here comes from either disc. */',
       '#include <stdint.h>']
for n, (key, x, y, im) in enumerate(patches):
    data = im.tobytes()
    out.append('static const uint8_t g_glyph_px%d[%d] = {' % (n, len(data)))
    for i in range(0, len(data), 24):
        out.append('  ' + ','.join(str(b) for b in data[i:i + 24]) + ',')
    out.append('};')
out.append('typedef struct { uint32_t key; uint16_t x, y, w, h; const uint8_t *rgba; } DahGlyphPatch;')
out.append('static const DahGlyphPatch g_glyph_patches[] = {')
for n, (key, x, y, im) in enumerate(patches):
    out.append('  { 0x%08Xu, %d, %d, %d, %d, g_glyph_px%d },' % (key, x, y, im.width, im.height, n))
out.append('};')
out.append('typedef struct { uint32_t key; uint16_t x0, y0, x1, y1; } DahGlyphClear;')
out.append('static const DahGlyphClear g_glyph_clears[] = {')
for c in clears:
    out.append('  { 0x%08Xu, %d, %d, %d, %d },' % c)
out.append('};')
out.append('typedef struct { uint32_t key; uint16_t sx0, sy0, sx1, sy1, dx, dy; } DahGlyphCopy;')
out.append('static const DahGlyphCopy g_glyph_copies[] = {')
for c in copies:
    out.append('  { 0x%08Xu, %d, %d, %d, %d, %d, %d },' % c)
out.append('};')
open(sys.argv[1], 'w').write('\n'.join(out) + '\n')
print('%d patches, %d clears, %d copies -> %s' % (len(patches), len(clears), len(copies), sys.argv[1]))
if len(sys.argv) > 2:   # a preview: every patch on a grey background, 4x
    W = 4 * sum(im.width + 4 for _, _, _, im in patches)
    H = 4 * max(im.height for _, _, _, im in patches)
    pv = Image.new('RGBA', (W, H), (90, 92, 96, 255))
    x = 0
    for _, _, _, im in patches:
        big = im.resize((im.width * 4, im.height * 4), Image.NEAREST)
        pv.alpha_composite(big, (x, 0))
        x += big.width + 16
    pv.convert('RGB').save(sys.argv[2])
