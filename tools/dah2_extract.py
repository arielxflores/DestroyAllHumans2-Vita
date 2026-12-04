#!/usr/bin/env python3
"""Extract the Xbox Destroy All Humans! 2 disc image into a folder for the Vita.

    python3 dah2_extract.py <disc.iso> <out_dir> [--movies]

Without --movies the Bink movies (.bik, ~870 MB) are written as empty files:
the game skips a movie it cannot open.

With --movies each movie is also converted to an .mp4 next to it (H.264 +
AAC), which the Vita plays with its hardware video decoder; the .bik itself
is still written empty (the Vita build never reads it). This needs ffmpeg
(Ubuntu/WSL: sudo apt install ffmpeg) and takes a while: ~30 minutes of video.

Everything else is copied as is. Re-running skips files that are already
complete, so an interrupted run can simply be started again.
"""
import os, shutil, struct, subprocess, sys

SECTOR = 2048

FFMPEG_ARGS = ["-map", "0:v:0", "-map", "0:a:0?",
               "-c:v", "libx264", "-profile:v", "main", "-level", "3.1",
               "-preset", "medium", "-crf", "20", "-maxrate", "6M", "-bufsize", "12M",
               "-pix_fmt", "yuv420p", "-c:a", "aac", "-b:a", "160k", "-ar", "48000", "-ac", "2",
               "-movflags", "+faststart"]

def convert(f, start, length, mp4):
    """Copy one .bik out of the image into a temporary file and convert it."""
    tmp = mp4[:-4] + ".tmp.bik"
    part = mp4 + ".part.mp4"
    with open(tmp, "wb") as w:
        f.seek(start)
        left = length
        while left:
            chunk = f.read(min(left, 4 << 20))
            if not chunk: raise IOError("disc image is truncated at " + mp4)
            w.write(chunk); left -= len(chunk)
    try:
        subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", tmp]
                       + FFMPEG_ARGS + [part], check=True)
        os.replace(part, mp4)
    finally:
        for p in (tmp, part):
            if os.path.exists(p): os.remove(p)

def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    movies = "--movies" in sys.argv
    if len(args) != 2:
        print(__doc__); sys.exit(2)
    if movies and not shutil.which("ffmpeg"):
        sys.exit("--movies needs ffmpeg: install it first (Ubuntu/WSL: sudo apt install ffmpeg)")
    iso, out = args
    f = open(iso, "rb")
    base = None
    for off in (0, 0x18300000, 0x2080000, 0xFD90000):
        f.seek(off + 32 * SECTOR)
        if f.read(20) == b"MICROSOFT*XBOX*MEDIA":
            base = off; break
    if base is None:
        sys.exit("not an Xbox disc image (no XDVDFS volume found)")
    root_sector, root_size = struct.unpack("<II", f.read(8))
    total = [0, 0, 0]

    def read_at(sector, size):
        f.seek(base + sector * SECTOR); return f.read(size)

    def walk(sector, size, rel):
        if size == 0: return
        table = read_at(sector, size)
        stack = [0]
        seen = set()
        while stack:
            o = stack.pop()
            if o in seen or o + 14 > len(table): continue
            seen.add(o)
            left, right, start, length, attr, nlen = struct.unpack_from("<HHIIBB", table, o)
            if left == 0xFFFF and right == 0xFFFF: continue
            name = table[o + 14:o + 14 + nlen].decode("latin-1")
            if left: stack.append(left * 4)
            if right: stack.append(right * 4)
            path = os.path.join(rel, name)
            if attr & 0x10:
                os.makedirs(os.path.join(out, path), exist_ok=True)
                walk(start, length, path)
                continue
            dst = os.path.join(out, path)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            is_bik = name.lower().endswith(".bik")
            if is_bik and movies:
                mp4 = dst[:-4] + ".mp4"
                if not os.path.exists(mp4):
                    print(f"  {path}  -> {os.path.basename(mp4)}  (converting {length/1048576:.0f} MB ...)", flush=True)
                    convert(f, base + start * SECTOR, length, mp4)
                    total[2] += 1
            want = 0 if is_bik else length
            if os.path.exists(dst) and os.path.getsize(dst) == want:
                continue
            with open(dst, "wb") as w:
                if want:
                    f.seek(base + start * SECTOR)
                    left_b = want
                    while left_b:
                        chunk = f.read(min(left_b, 4 << 20))
                        if not chunk: raise IOError("disc image is truncated at " + path)
                        w.write(chunk); left_b -= len(chunk)
            total[0] += 1; total[1] += want
            print(f"  {path}  ({want/1048576:.1f} MB)", flush=True)

    os.makedirs(out, exist_ok=True)
    walk(root_sector, root_size, "")
    for d in ("TDATA", "UDATA"):
        os.makedirs(os.path.join(out, d), exist_ok=True)
    print(f"done: {total[0]} files, {total[1]/1048576:.0f} MB written to {out}"
          + (f"; {total[2]} movies converted" if movies else ""))

main()
