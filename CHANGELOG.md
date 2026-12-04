# Changes (PS Vita port)

## 1.0

First release.

- The Xbox version of Destroy All Humans! 2 (USA / Europe), statically recompiled for the Vita, with a renderer
  on vitaGL, sound, the movies (H.264, played with the Vita's hardware decoder), controls and touch written for
  the handheld; the busiest routines decompiled and rewritten natively.
- PlayStation button prompts: the PS2 version's own pictures from `ps2glyphs.bin` (made from the player's PS2 disc
  with `dah2_ps2glyphs.py`), or the port's own pictures.
- The HUD near the screen's edges, as in the PS2 version (a setting restores the Xbox version's TV-safe frame).
- White / Black on the rear touch pad, the stick clicks on the front screen's lower corners; on a PS TV the
  DualShock's L2 / R2 / L3 / R3.
- Settings panel (SELECT + START): HUD position, brightness, experimental frame interpolation.
- The game's shaders known to the port are compiled during the logos and the intro movie on the first start.
- Without CapUnlocker (no fourth CPU core) the port draws in order on the game's own thread instead of a drawing
  thread that would share a core with the graphics thread: 22-26 fps there instead of 11-20.
- Messages on screen for a missing game folder, another release's `default.xbe` and a missing `libshacccg.suprx`.
