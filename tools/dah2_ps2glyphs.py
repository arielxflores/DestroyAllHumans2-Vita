#!/usr/bin/env python3
"""Build ps2glyphs.bin: the PS2 version's PlayStation button pictures, in the
shape the Vita build swaps in for the Xbox ones.

    python3 dah2_ps2glyphs.py <PS2 game folder> <output file>

<PS2 game folder> is the extracted PS2 disc (the folder with BLOCKS, MODULES,
SLUS_214.39). Nothing from either disc is stored in this script: it reads the
user's own PS2 files, and the Xbox side is identified only by a checksum.

The game draws every button prompt from three small pictures. Two of them have
the same layout on both consoles, so the PS2 picture replaces the Xbox one
outright; the third (128x80 on Xbox, 128x64 on PS2) has its icons arranged
differently, so each PS2 icon is placed into the slot the Xbox UI reads for the
matching button.

File format (little endian):
    "DGL1", u32 count, then per entry:
    u32 key (FNV-1a of the Xbox texture's bytes), u16 w, u16 h,
    u16 nkeep, u16 pad, nkeep * (u16 x0, y0, x1, y1)  -- rectangles kept from
    the Xbox picture, w*h*4 bytes RGBA (the replacement).
"""
import os
import struct
import sys


# ---- package format (shared by the Xbox and PS2 versions) ---------------

def decompress_chunk(src, pos, usize):
    out = bytearray()
    while len(out) < usize:
        c = struct.unpack_from('>I', src, pos)[0]
        pos += 4
        mode = c & 3
        shift = 14 - mode
        mask = 0x3FFF >> mode
        for _ in range(30):
            if c & 0x80000000:
                w = (src[pos] << 8) | src[pos + 1]
                pos += 2
                n = (w >> shift) + 3
                d = (w & mask) + 1
                s = len(out) - d
                if d >= n:
                    out += out[s:s + n]
                else:
                    for k in range(n):
                        out.append(out[s + k])
            else:
                out.append(src[pos])
                pos += 1
            if len(out) >= usize:
                break
            c = (c << 1) & 0xFFFFFFFF
    return bytes(out[:usize])


def chunks_of(pkg):
    """Every compressed chunk in a .pkg (they start on 2 KB boundaries)."""
    found = []
    for o in range(0, len(pkg) - 8, 0x800):
        u, c = struct.unpack_from('<II', pkg, o)
        if 0 < c <= len(pkg) - o and c < u < 0x2000000 and u < c * 20:
            try:
                found.append(decompress_chunk(pkg, o + 8, u))
            except (IndexError, struct.error):
                pass
    return found


def dir_entries(d):
    t = struct.unpack_from('<I', d, 0x20)[0]
    n = struct.unpack_from('<I', d, t)[0]
    return [struct.unpack_from('<6I', d, t + 4 + i * 24) for i in range(n)]


# ---- PS2 texture decoding -------------------------------------------------

def clut_index(i):              # CSM1: entries 8-15 and 16-23 of each 32 swap
    return (i & ~0x18) | ((i & 0x8) << 1) | ((i & 0x10) >> 1)


def unswizzle8(buf, w, h):
    out = bytearray(w * h)
    for y in range(h):
        for x in range(w):
            bl = (y & ~0xF) * w + (x & ~0xF) * 2
            ss = (((y + 2) >> 2) & 1) * 4
            py = (((y & ~3) >> 1) + (y & 1)) & 7
            cl = py * w * 2 + ((x + ss) & 7) * 4
            bn = ((y >> 1) & 1) + ((x >> 2) & 2)
            out[y * w + x] = buf[bl + cl + bn]
    return out


def decode_psmt8(data, w, h):
    pix = unswizzle8(data[:w * h], w, h)
    clut = data[w * h:w * h + 1024]
    pal = []
    for i in range(256):
        j = clut_index(i) * 4
        pal.append(bytes((clut[j], clut[j + 1], clut[j + 2], min(255, clut[j + 3] * 2))))
    return b''.join(pal[p] for p in pix)


def ps2_texture(block_dir, dir_name, data_hash):
    """RGBA, w, h of a PS2 texture, by the hash of its data resource."""
    d = open(os.path.join(block_dir, dir_name), 'rb').read()
    ent = [e for e in dir_entries(d) if e[1] == data_hash]
    if not ent:
        raise SystemExit('texture %08X not in %s' % (data_hash, dir_name))
    off, size = ent[0][3], ent[0][4]
    pkg = open(os.path.join(block_dir, 'RESIDENT.PKG'), 'rb').read()
    key = struct.pack('<I', data_hash)
    for ch in chunks_of(pkg):
        j = ch.find(key)
        while j >= 0:
            psm = ch[j - 0x10]
            w, h = struct.unpack_from('<HH', ch, j - 0xC)
            if psm == 0x13 and size >= w * h + 1024 and off + size <= len(ch):
                return decode_psmt8(ch[off:off + size], w, h), w, h
            j = ch.find(key, j + 1)
    raise SystemExit('could not decode texture %08X' % data_hash)


# ---- small image helpers (no Pillow on a stock WSL) ------------------------

def crop(rgba, w, x0, y0, x1, y1):
    return [rgba[(y * w + x) * 4:(y * w + x) * 4 + 4] for y in range(y0, y1) for x in range(x0, x1)], x1 - x0, y1 - y0


def paste_fit(dst, dw, rect, src, sw, sh):
    """Scale src (nearest) to fit rect, keep its shape, centre it."""
    x0, y0, x1, y1 = rect
    rw, rh = x1 - x0, y1 - y0
    s = min(rw / sw, rh / sh)
    tw, th = max(1, round(sw * s)), max(1, round(sh * s))
    ox, oy = x0 + (rw - tw) // 2, y0 + (rh - th) // 2
    for y in range(th):
        for x in range(tw):
            px = src[min(sh - 1, int(y / s)) * sw + min(sw - 1, int(x / s))]
            o = ((oy + y) * dw + ox + x) * 4
            dst[o:o + 4] = px


def entry(key, w, h, rgba, keep=()):
    out = struct.pack('<IHHHH', key, w, h, len(keep), 0)
    for r in keep:
        out += struct.pack('<4H', *r)
    return out + bytes(rgba)


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    blocks = os.path.join(sys.argv[1], 'BLOCKS')
    shell = os.path.join(blocks, 'SYSTEM', 'SHELL')
    bc = os.path.join(blocks, 'BC')
    entries = []

    # 1. The main button sheet: same layout on both consoles.
    a1, w1, h1 = ps2_texture(shell, 'SHELL.DIR', 0xC2AAC9CF)
    entries.append(entry(0x90A5CF34, w1, h1, a1))

    # 2. The tab hint "< L | R >", one row per language on Xbox (L/R, G/D,
    #    SX/DX, I/D); the PS2 has a single "< L1 | R1 >" row.
    a3, w3, h3 = ps2_texture(bc, 'BC.DIR', 0x3ADDF3DB)
    entries.append(entry(0x5E3F4A8B, 128, 128, a3 * (128 // h3)))

    # 3. The small icon sheet: different layouts, so icon by icon.
    a2, w2, h2 = ps2_texture(shell, 'SHELL.DIR', 0x26CA6346)
    ps = {   # PS2 icon rectangles (x0, y0, x1, y1)
        'check': (1, 1, 23, 23), 'cross': (74, 1, 93, 20), 'circle': (96, 1, 115, 20),
        'square': (2, 24, 21, 43), 'triangle': (24, 24, 43, 43), 'l1': (46, 24, 71, 41),
        'r1': (74, 24, 99, 41), 'l2': (2, 44, 27, 61), 'r2': (30, 44, 55, 61),
    }
    xbox_slots = [   # Xbox slot -> PS2 icon
        ((2, 1, 23, 23), 'check'), ((26, 1, 45, 20), 'cross'), ((48, 1, 67, 20), 'circle'),
        ((70, 1, 89, 20), 'square'), ((92, 1, 111, 20), 'triangle'),
        ((2, 24, 21, 43), 'r2'),        # Black button
        ((68, 24, 87, 42), 'l2'),       # White button
        ((90, 24, 115, 41), 'l1'),      # L
        ((2, 44, 27, 61), 'r1'),        # R
        ((30, 44, 55, 61), 'l1'), ((58, 44, 83, 61), 'r1'), ((86, 44, 111, 61), 'l1'),
        ((2, 62, 27, 79), 'r1'), ((30, 62, 55, 79), 'l1'), ((58, 62, 83, 79), 'l1'),
    ]
    out2 = bytearray(128 * 80 * 4)
    for rect, name in xbox_slots:
        src, sw, sh = crop(a2, w2, *ps[name])
        paste_fit(out2, 128, rect, src, sw, sh)
    # The d-pad arrows have no PS2 twin: keep the Xbox ones.
    entries.append(entry(0x687AD3AB, 128, 80, out2, keep=[(24, 24, 43, 43), (46, 24, 65, 43)]))

    with open(sys.argv[2], 'wb') as f:
        f.write(b'DGL1' + struct.pack('<I', len(entries)) + b''.join(entries))
    print('wrote %s (%d button sheets)' % (sys.argv[2], len(entries)))


if __name__ == '__main__':
    main()
