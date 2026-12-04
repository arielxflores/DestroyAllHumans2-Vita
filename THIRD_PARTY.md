# Third-party code and data

## In the Vita program (linked into `eboot.bin`)

| Component | Use | License |
|---|---|---|
| [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) by sp00nz and contributors, with this port's changes (`ext/xboxrecomp`) | The recompiled program's runtime: the Xbox kernel, memory, threads, the GPU's command stream and shaders translated for OpenGL / vitaGL | MIT (`ext/xboxrecomp/LICENSE`, `NOTICE`) |
| [vitaGL](https://github.com/Rinnegatamante/vitaGL) by Rinnegatamante, with this port's changes (`dah2/vitagl/vitagl-dah2-134.patch`) | OpenGL-style rendering on the Vita's GPU | LGPL-3.0 (`dah2/vitagl/COPYING.LESSER`) |
| [vitaShaRK](https://github.com/Rinnegatamante/vitaShaRK) by Rinnegatamante | Shader compilation at run time (for vitaGL) | LGPL-3.0 |
| [math-neon](https://github.com/vitasdk/packages/tree/master/math-neon) by Lachlan Tychsen-Smith | NEON maths routines (for vitaGL) | MIT |
| [libperf](https://github.com/bythos14/libperf) by bythos14 (`dah2/projn/vita/libperf`, the user-side stub only) | Hardware performance counters in development builds; does nothing in the release | MIT |
| newlib (C library), pthread-embedded and the [VitaSDK](https://vitasdk.org/) system stubs | C library, threads, system calls | BSD-style / MIT |
| [DejaVu Sans](https://dejavu-fonts.github.io/) (`dah2/projn/src/vita_font.h`, rendered as a bitmap) | The lettering of the start-up messages and the settings panel | Bitstream Vera / DejaVu license |
| The port's button pictures (`dah2/projn/src/dah2_glyphs.h`), drawn by `tools/mkglyphs.py` with DejaVu Sans Bold and DejaVu Sans Condensed Bold | The PlayStation button prompts when no `ps2glyphs.bin` is present | MIT (the pictures), Bitstream Vera / DejaVu license (the lettering) |

`libshacccg.suprx`, the system's shader compiler, is not included: each user extracts it from their own Vita.

## Not in this repository

- The recompiled game code (`dah2/projn/src/recomp/gen/`) and the list of the game's shaders compiled at start: both
  are made from the game's own program (see the README's Building section).
- The game's data, movies and button pictures: each player copies them from their own discs with
  `tools/dah2_extract.py` and `tools/dah2_ps2glyphs.py`.
