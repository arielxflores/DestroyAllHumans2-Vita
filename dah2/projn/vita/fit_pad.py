#!/usr/bin/env python3
"""After a Vita link: make sure vita-elf-create has room after segment 0.

    python3 fit_pad.py <elf> <vita_pad.h>

Prints OK when the gap before the data segment is big enough; otherwise
rewrites vita_pad.h so that the next link ends segment 0 just past a 4 KB
boundary, and exits 1 (re-run make)."""
import re, subprocess, sys
elf, hdr = sys.argv[1], sys.argv[2]
out = subprocess.run(['arm-vita-eabi-readelf', '-lW', elf], capture_output=True, text=True).stdout
loads = [l.split() for l in out.splitlines() if l.strip().startswith('LOAD')]
v0, sz0 = int(loads[0][2], 16), int(loads[0][4], 16)
v1 = int(loads[1][2], 16)
end = v0 + sz0
gap = v1 - end
pad = int(re.search(r'DAH2_PAD_BYTES (\d+)', open(hdr).read()).group(1))
if gap >= 3600:
    print('OK gap %d bytes (pad %d)' % (gap, pad)); sys.exit(0)
delta = (128 - (end % 4096)) % 4096
open(hdr, 'w').write('#define DAH2_PAD_BYTES %d\n' % (pad + delta))
print('gap %d too small: pad %d -> %d, re-run make' % (gap, pad, pad + delta)); sys.exit(1)
