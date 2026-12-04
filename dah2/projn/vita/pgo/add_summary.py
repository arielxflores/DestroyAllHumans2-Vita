#!/usr/bin/env python3
"""add_summary.py IN_DIR OUT_DIR

The freestanding libgcov (__gcov_info_to_gcda) writes .gcda files without the
object summary record (it is only written when the full libgcov is linked).
Without it GCC reads the counts but then ignores them ("Profile info is
missing; giving up"), so -fprofile-use does nothing. This adds the record --
runs = 1 -- right after each file's header.

sum_max is what GCC divides by --param hot-bb-count-fraction (10000) to get
the count a block needs to be treated as hot (below it, -fprofile-use
optimizes the block for size). libgcov would store the largest arc counter;
here one spin loop waiting for the GPU (1.9 billion turns) would make that
threshold 190000 and leave most of the game's per-frame code "cold". So, as
GCC's own LTO profile pass does, take the count above which the counters
hold 99.9% of all counted execution, and scale it so that it is the
threshold.
"""
import os, struct, sys

TAG_FUNCTION = 0x01000000
TAG_ARCS = 0x01a10000
TAG_SUMMARY = 0xa1000000

def records(data):
    pos = 16
    while pos + 8 <= len(data):
        tag, length = struct.unpack_from('<Ii', data, pos)
        pos += 8
        if length < 0:            # all-zero counters: no payload
            yield tag, -length, None
            continue
        yield tag, length, data[pos:pos + length]
        pos += length

def main():
    src, dst = sys.argv[1], sys.argv[2]
    os.makedirs(dst, exist_ok=True)
    files = sorted(f for f in os.listdir(src) if f.endswith('.gcda'))
    blobs = {}
    gmax = 0
    for f in files:
        d = open(os.path.join(src, f), 'rb').read()
        assert d[:4] == b'adcg', f
        for tag, length, payload in records(d):
            assert tag != TAG_SUMMARY, f + ' already has a summary'
            if tag == TAG_ARCS and payload is not None:
                for (v,) in struct.iter_unpack('<q', payload):
                    if v > gmax: gmax = v
        blobs[f] = d
    allc = []
    for d in blobs.values():
        for tag, length, payload in records(d):
            if tag == TAG_ARCS and payload is not None:
                allc.extend(v for (v,) in struct.iter_unpack('<q', payload) if v > 0)
    allc.sort(reverse=True)
    tot, acc, ws = sum(allc), 0, 1
    for v in allc:
        acc += v
        if acc >= tot * 0.999:
            ws = v
            break
    smax = min(ws * 10000, gmax, 0xFFFFFFFF)
    rec = struct.pack('<IIII', TAG_SUMMARY, 8, 1, smax)
    for f, d in blobs.items():
        open(os.path.join(dst, f), 'wb').write(d[:16] + rec + d[16:])
    print('%d files; largest arc count %d; 99.9%% of counted execution in counts >= %d; '
          'summary sum_max %d (hot threshold %d)' % (len(files), gmax, ws, smax, smax // 10000))

main()
