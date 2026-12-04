# Destroy All Humans! 2 for the PS Vita

A native PS Vita port of **Destroy All Humans! 2** (Xbox, USA / Europe release, 2006). It is not an emulator: the
game's Xbox (x86) program is statically recompiled to ARM with [xboxrecomp](https://github.com/sp00nznet/xboxrecomp),
and the parts of the console it talks to are replaced with code written for the Vita: a renderer for the Vita's GPU
(vitaGL), sound, the movies, controls and touch. Some of the game's busiest routines were decompiled and rewritten
natively for speed, so the port is partly decompilation-based.

This repository contains **no game data**. The game's files are made on a PC from your own disc of the Xbox release,
see [Game files](#game-files).

This is an unofficial port, not affiliated with the game's rights holders or the xboxrecomp project; please report
problems with the Vita version here.

<p align="center">
  <img src="docs/screenshots/title.jpg" width="49%">
  <img src="docs/screenshots/saucer.jpg" width="49%">
  <img src="docs/screenshots/zap.jpg" width="49%">
  <img src="docs/screenshots/settings.jpg" width="49%">
</p>

## What works

- The game, from the intro into its missions, saving and loading included. The game's own code runs as
  recompiled code.
- Music, voices and sound effects; the game's movies, played with the Vita's hardware video decoder.
- The prompts show PlayStation buttons: the PS2 version's own pictures if you also own that disc (see
  [PlayStation button pictures](#playstation-button-pictures-optional)), otherwise pictures drawn by the port.
- The HUD is moved near the screen's edges, as in the PS2 version (the Xbox version keeps it inside a TV's safe
  frame); a setting puts it back.
- The rear touch pad and the front screen's corners give the Xbox buttons the Vita lacks (White, Black and the
  stick clicks); on a PS TV the DualShock's own L2, R2, L3 and R3 do.

The game runs at its own 30 fps, with drops in busy scenes (down to about 27-28 fps); without the CapUnlocker plugin,
at 22-26 fps (see [Installation](#installation)). Frame interpolation (60 fps
shown, every second frame made between the game's own) is in the settings as an experiment: the Vita doesn't have
the headroom for it in most scenes yet.

What changed in each version: [CHANGELOG.md](CHANGELOG.md).

## Installation

Requirements:

- A PS Vita or PS TV running HENkaku / Ensō
- `libshacccg.suprx` in `ur0:data/` (install it once with ShaRKBR33D, from VitaDB): the game's shaders are compiled
  on the Vita, the first time each is used, and kept in `ux0:data/shader_cache/`
- Recommended: the [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) kernel plugin, which lets the game use
  the Vita's fourth CPU core. Without it the game runs, but slower: 22-26 fps measured in the town, against 27-30
  with it.
- Free space on `ux0:` for the game files: about 150 MB, plus up to about 1.5 GB for the movies

Steps:

1. Install `DestroyAllHumans2-Vita.vpk` from the
   [releases page](https://github.com/arielxflores/DestroyAllHumans2-Vita/releases) with VitaShell.
2. Make the game folder from your disc image and copy it to `ux0:data/dah2/` as described below.
3. Start **Destroy All Humans! 2** from the LiveArea. The first start takes a little longer while the shaders are
   compiled (during the logos and the intro movie).

## Game files

You need a disc image (`.iso`) of your own copy of the Xbox release of Destroy All Humans! 2 (the USA / Europe disc).
Other versions (the PS2 version, the remake) are not supported. An Xbox disc image is not a normal ISO 9660 image, so the
port comes with a script that copies the files out of it: `dah2_extract.py`, attached to every
[release](https://github.com/arielxflores/DestroyAllHumans2-Vita/releases) (and in `tools/`). It needs
[Python 3](https://www.python.org/) on Windows, Linux or macOS.

```
python3 dah2_extract.py "Destroy All Humans 2.iso" dah2 --movies
```

- `--movies` converts the game's Bink movies to `.mp4` files the Vita's video decoder plays. It needs
  [ffmpeg](https://ffmpeg.org/) (Windows: `ffmpeg.exe` must be on the PATH; Ubuntu / WSL:
  `sudo apt install ffmpeg`) and takes a while: about half an hour of video. Without `--movies` the game skips its
  movies.
- Run it again if it was interrupted: it skips what is already done.
- On Windows, use `py` instead of `python3` if that is how Python was installed.

Then copy the `dah2` folder to the Vita (VitaShell, USB or FTP), so that the memory card has:

```
ux0:data/dah2/default.xbe
ux0:data/dah2/blocks/...
ux0:data/dah2/movies/...       (with --movies)
ux0:data/dah2/TDATA/
ux0:data/dah2/UDATA/           (your saves go here)
```

The game checks at start that `default.xbe` is the one of the USA / Europe disc and tells you if it is not.

### PlayStation button pictures (optional)

If you also own the PS2 version of Destroy All Humans! 2 (USA, SLUS-21439), the port can show that version's own
button pictures instead of its own. Open the PS2 disc image with [7-Zip](https://www.7-zip.org/) and extract it into
a folder (the one with `BLOCKS` and `SLUS_214.39`), then run `dah2_ps2glyphs.py` (attached to every release):

```
python3 dah2_ps2glyphs.py "path/to/the extracted PS2 disc" ps2glyphs.bin
```

and copy `ps2glyphs.bin` to `ux0:data/dah2/`. Nothing from either disc is stored in the script.

## Controls

| Vita | Xbox controller |
|---|---|
| Left stick | Left stick |
| Right stick | Right stick |
| D-pad | D-pad |
| Cross | A |
| Circle | B |
| Square | X |
| Triangle | Y |
| L | Left trigger |
| R | Right trigger |
| Rear touch pad, left half | White |
| Rear touch pad, right half | Black |
| Front screen, lower-left / lower-right corner | Left / right stick click |
| START | START |
| SELECT | BACK |

The face buttons are by position, as in the PS2 version. On a PS TV (no touch pads) the DualShock's L1 / R1 are the
triggers, L2 / R2 are White / Black and L3 / R3 the stick clicks.

### Settings

Hold **SELECT + START** for half a second, anywhere in the game, to open the port's settings over the picture (best
from the pause screen: holding START pauses it anyway). D-pad up / down chooses, Cross or left / right changes,
Circle closes. They are kept in `ux0:data/dah2/settings.txt`.

- **HUD**: near the screen's edges (the default, as in the PS2 version) or inside the Xbox version's TV-safe frame.
- **Brightness**: the picture as the game draws it (the default), or brighter in five steps.
- **Frame interpolation**: off by default; an experiment that shows 60 frames a second (see
  [What works](#what-works)). It turns itself off where it would cost the game frames.

## Troubleshooting

- **"ux0:data/dah2/default.xbe or the blocks folder was not found"**: the game folder is not in `ux0:data/dah2/`.
  Check that `default.xbe` is directly in it, not in a folder below (`ux0:data/dah2/dah2/default.xbe`).
- **"a different version of the game"**: `default.xbe` is not the one of the Xbox USA / Europe disc. Make the folder
  again from that disc with `dah2_extract.py`. (To try another release anyway, put the line `DAH2_ANY_XBE=1` in
  `ux0:data/dah2/env.txt`.)
- **"the shader compiler is missing"**: `libshacccg.suprx` is not in `ur0:data/`. Install it with ShaRKBR33D.
- **The movies are skipped**: the folder was made without `--movies`. Run `dah2_extract.py` again with it (it only
  adds the movies) and copy the `movies` folder over.
- **The picture breaks up or freezes with plugins installed** (overlays, cheat plugins and others that hook the
  display or the game): start the game once with them turned off in `ur0:tai/config.txt`, then turn them back on
  one at a time to find the one at fault. The game needs no overclocking plugin (see the notes below).
- **The game stops** (the picture freezes): the game writes `ux0:data/dah2/hang.txt` when its picture stops for a
  few seconds. Attaching it and `ux0:data/dah2/boot.log` to a bug report helps a lot.
- **The game closes by itself**: it crashed. Attach `ux0:data/dah2/boot.log` and the console's crash dump (the
  newest `ux0:data/psp2core-*-eboot.bin.psp2dmp`) to the bug report.

## Notes

- Saves are kept in `ux0:data/dah2/UDATA/` (the Xbox's save folder), the settings in `ux0:data/dah2/settings.txt`.
  `ux0:data/dah2/boot.log` describes the last run, which helps with bug reports.
- The port runs the Vita at its standard maximum clocks (CPU 444 MHz, bus 222 MHz, GPU 222 MHz); no overclocking
  plugin is used or needed (a faster clock set by a plugin is kept).
- The shaders are compiled on the Vita and kept in `ux0:data/shader_cache/`: the first start, and the first time a
  new kind of scene is shown, take a little longer. The release compiles the shaders it knows of during the logos
  and the intro movie.

## Building

The Vita build needs [VitaSDK](https://vitasdk.org/), vitaGL with this port's changes (`dah2/vitagl`: check out the
commit in `BASE`, apply `vitagl-dah2-134.patch`, build with `build.sh`) and CMake:

```
cmake -S dah2/projn/vita -B build-vita -DCMAKE_BUILD_TYPE=Release -DDAH2_RELEASE=ON
cmake --build build-vita
```

The recompiled game code (`dah2/projn/src/recomp/gen/recomp_*.c`, the dispatch table and the function list) is
**not** in this repository: it is generated from the game's own `default.xbe` by xboxrecomp's pipeline, and the
build expects it in that folder. The same goes for the list of the game's shaders that the release compiles ahead
at start: here `dah2_shc_list.c` is empty, so each shader is compiled the first time it is used.

The rest of the tree:

- `dah2/projn/src`: the port's own code (the Vita's start-up, input, sound, movies, the replacements of the game's
  Direct3D, math and input routines, the settings panel).
- `ext/xboxrecomp`: the xboxrecomp runtime with the changes this port needed (the Xbox kernel, the GPU's command
  stream translated to OpenGL / vitaGL, the shader translator).
- `tools/`: the players' scripts, and `mkglyphs.py`, which draws the port's own button pictures
  (`dah2/projn/src/dah2_glyphs.h`).

## Credits

- Pandemic Studios, the developer of Destroy All Humans! 2, and THQ, its publisher; the series now belongs to THQ
  Nordic
- [sp00nz](https://github.com/sp00nznet) and the contributors of [xboxrecomp](https://github.com/sp00nznet/xboxrecomp),
  the static recompilation toolkit and runtime this port is built on
- [Rinnegatamante](https://github.com/Rinnegatamante) for vitaGL and vitaShaRK
- [GrapheneCt](https://github.com/GrapheneCt) for CapUnlocker
- [bythos14](https://github.com/bythos14) for libperf
- The [VitaSDK](https://vitasdk.org/) team
- The port's own button pictures use the [DejaVu fonts](https://dejavu-fonts.github.io/)
- The third-party code and data used by the port are listed in [THIRD_PARTY.md](THIRD_PARTY.md).

The port was written with Claude (Claude Code); I directed the work and tested each build on a PS Vita.

## License

The port's own code (`dah2/` and the changes for the Vita in `ext/xboxrecomp`) is under the [MIT license](LICENSE).
xboxrecomp is under the MIT license too (`ext/xboxrecomp/LICENSE` and `NOTICE`). `dah2/vitagl/vitagl-dah2-134.patch`
modifies vitaGL and is under vitaGL's license (LGPL-3.0).

The game's program, whose recompiled and decompiled code the port is made of, and the LiveArea images, which use
the game's artwork, belong to the game's rights holders. This project is not affiliated with or endorsed by them,
and distributes none of the game's data. You need your own legally obtained copy of the game to use it.
