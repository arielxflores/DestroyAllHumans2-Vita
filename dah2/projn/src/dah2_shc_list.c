/* dah2_shc_list.c -- the shaders compiled ahead at start-up (nv2a_shc.inc, prewarm).
 *
 * The release build fills this list with the game's own shaders, translated from a boot log
 * (tools/shc_journal.py in the development tree). They are translations of the game's own
 * programs, so like the recompiled code in recomp/gen/ they are not in this repository: with
 * the empty list below the port compiles each shader the first time the game uses it, and keeps
 * it in the shader cache after that. */
const int g_shc_prewarm_n = 0;
const char *const g_shc_prewarm[1] = { 0 };
