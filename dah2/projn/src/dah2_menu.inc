/* dah2_menu.inc -- included at the end of dah2_d3d.c (both platforms). Build 125.
 *
 * The port's own settings in the game's Options > Display, next to Subtitles and Widescreen.
 *
 * The game's menus are Lua 4.0 scripts (compiled, in its packages); the display options menu is a table
 * of rows, each { text = label, call = function returning the value's text, func = function run when
 * Cross is pressed on it }, built when the game runs the script file
 * gui_site_input_startmenu_options_display through its load-and-run routine 0x00211B00 (ecx = the Lua
 * state, edx = the file name). The menu shows at most five rows.
 *
 * Nothing of the game's is changed on disk. Right after that file has run, the wrapper below:
 *   1. registers a small library "vitaport" in the same Lua state through the game's own registration
 *      routine 0x001AF190 (ecx = L; lib, name, function, 0, 0; ret 0x14). Its two functions are native:
 *      the game's Lua calls C functions with L in ecx and the arguments on the Lua stack; they are given
 *      code addresses in int3 padding of the game's code (0x00211A79/7A) through the flat dispatch table;
 *        vitaport.Get(key)        -> number   (dah2_settings_get: 1 brightness 0..5, 2 frame interpolation,
 *                                              3 whether frame interpolation is available)
 *        vitaport.Set(key, value)             (dah2_settings_set: applies and saves settings.txt at once)
 *   2. runs a few lines of the port's own Lua (k_vp_lua, through the game's lua_dobuffer 0x00211A80;
 *      the game keeps Lua's parser) that rebuild the rows: Progressive Scan and Adjust Screen go (they
 *      set the Xbox's video output, which the Vita does not have), Brightness and Frame Interpolation
 *      come after the rest. Cross steps the brightness 1.0 .. 2.0 and round again, and turns frame
 *      interpolation on and off (N/A where this build cannot do it). The game runs that file more than
 *      once; rows of the port's already there are dropped first, so they appear once. (This copy of the
 *      game shows Subtitles only there: the Xbox-only rows depend on driver.GetPlatform().)
 * The game's Lua helpers used: 0x001AF3D0 the argument as an integer (ecx = L, [esp+4] = index; ret 4),
 * 0x001AEED0 push an integer as a number (ecx = L, [esp+4] = value; ret 4).
 * The SELECT + START panel (dah2_settings.c) still works too; both change the same settings. */

extern int dah2_settings_get(int key);
extern void dah2_settings_set(int key, int value);
extern void sub_00211B00_xbox(void), sub_00211A80(void), sub_001AF190(void), sub_001AF3D0(void), sub_001AEED0(void);
extern recomp_func_t g_flat_static[];
extern const uint32_t g_flat_base;

#define VP_FN_GET 0x00211A79u            /* int3 padding after 0x00211A30's ret 8 */
#define VP_FN_SET 0x00211A7Au

/* The rows. Lua 4.0: no local functions, closures see globals only. */
static const char k_vp_lua[] =
    "VitaPortBrightLabels = { \"1.0\", \"1.2\", \"1.4\", \"1.6\", \"1.8\", \"2.0\" }\n"
    "function VitaPortBrightText()\n"
    "  local b = vitaport.Get(1)\n"
    "  if b == nil or b < 0 or b > 5 then b = 0 end\n"
    "  return VitaPortBrightLabels[b + 1]\n"
    "end\n"
    "function VitaPortBrightNext()\n"
    "  local b = vitaport.Get(1) + 1\n"
    "  if b > 5 then b = 0 end\n"
    "  vitaport.Set(1, b)\n"
    "end\n"
    "function VitaPortFIText()\n"
    "  if vitaport.Get(3) == 0 then return \"N/A\" end\n"
    "  if vitaport.Get(2) == 1 then return \"#gui.common.on\" end\n"
    "  return \"#gui.common.off\"\n"
    "end\n"
    "function VitaPortFIToggle()\n"
    "  if vitaport.Get(3) ~= 0 then vitaport.Set(2, 1 - vitaport.Get(2)) end\n"
    "end\n"
    "do\n"
    "  local old = gui.i.SMOptionsDisplay.table.slots\n"
    "  local new = {}\n"
    "  local n = 0\n"
    "  local i = 1\n"
    "  while old[i] do\n"
    "    local t = old[i].text\n"
    "    if t ~= \"#gui.options.display.progressivescan\" and t ~= \"#gui.options.display.adjustscreen\"\n"
    "       and t ~= \"Brightness\" and t ~= \"Frame Interpolation\" then\n"
    "      n = n + 1\n"
    "      new[n] = old[i]\n"
    "    end\n"
    "    i = i + 1\n"
    "  end\n"
    "  new[n + 1] = { text = \"Brightness\", call = VitaPortBrightText, func = VitaPortBrightNext }\n"
    "  new[n + 2] = { text = \"Frame Interpolation\", call = VitaPortFIText, func = VitaPortFIToggle }\n"
    "  gui.i.SMOptionsDisplay.table.slots = new\n"
    "end\n";

/* a call into the game's code from here: the arguments are already pushed */
static inline void vp_call(void (*fn)(void))
{
    g_esp -= 4u;
    MEM32(g_esp) = VP_FN_GET;            /* (a return address nothing reads) */
    fn();
}

/* the first argument (Lua stack index i) as an integer */
static int vp_arg_int(uint32_t L, int i)
{
    g_esp -= 4u; MEM32(g_esp) = (uint32_t)i;
    g_ecx = L;
    vp_call(sub_001AF3D0);
    return (int)g_eax;
}

/* vitaport.Get(key): one result */
static void vp_get(void)
{
    const uint32_t L = g_ecx, esp0 = g_esp;
    const int v = dah2_settings_get(vp_arg_int(L, 1));
    g_esp -= 4u; MEM32(g_esp) = (uint32_t)v;
    g_ecx = L;
    vp_call(sub_001AEED0);
    g_eax = 1;
    g_esp = esp0 + 4u;                   /* ret */
}

/* vitaport.Set(key, value): no results */
static void vp_set(void)
{
    const uint32_t L = g_ecx, esp0 = g_esp;
    const int key = vp_arg_int(L, 1), value = vp_arg_int(L, 2);
    dah2_settings_set(key, value);
    g_eax = 0;
    g_esp = esp0 + 4u;
}

/* guest memory: the strings the registration takes, and the Lua text */
static uint32_t s_vp_mem;
#define VP_LIB   (s_vp_mem + 0x00u)
#define VP_GET   (s_vp_mem + 0x10u)
#define VP_SET   (s_vp_mem + 0x18u)
#define VP_NAME  (s_vp_mem + 0x20u)
#define VP_LUA   (s_vp_mem + 0x40u)

static int vp_init(void)
{
    static int ok = -1;
    if (ok >= 0) return ok;
    ok = 0;
    if (g_flat_static[VP_FN_GET - g_flat_base] || g_flat_static[VP_FN_SET - g_flat_base]) {
        fprintf(stderr, "[MENU] the code addresses for the port's functions are taken: no Brightness / Frame Interpolation rows\n");
        return 0;
    }
    s_vp_mem = xbox_HeapAlloc(0x40u + (uint32_t)sizeof k_vp_lua + 16u, 16);
    if (!s_vp_mem) { fprintf(stderr, "[MENU] no guest memory for the port's rows\n"); return 0; }
    strcpy((char *)XBOX_HOSTPTR(VP_LIB), "vitaport");
    strcpy((char *)XBOX_HOSTPTR(VP_GET), "Get");
    strcpy((char *)XBOX_HOSTPTR(VP_SET), "Set");
    strcpy((char *)XBOX_HOSTPTR(VP_NAME), "=vitaport_display_rows");
    memcpy(XBOX_HOSTPTR(VP_LUA), k_vp_lua, sizeof k_vp_lua);
    g_flat_static[VP_FN_GET - g_flat_base] = vp_get;
    g_flat_static[VP_FN_SET - g_flat_base] = vp_set;
    ok = 1;
    return 1;
}

/* register the library in L and run the rows' text; every guest register as it was afterwards */
static void vp_patch(uint32_t L)
{
    uint32_t sv[8] = { g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp };
    const uint32_t seh = g_seh_ebp;
    const int fpt = g_fp_top;
    double fps[8];
    uint32_t st;
    int k;
    if (!vp_init()) return;
    memcpy(fps, (const void *)g_fp_stack, sizeof fps);
    for (k = 0; k < 2; k++) {            /* vitaport.Get, vitaport.Set */
        g_esp -= 20u;
        MEM32(g_esp) = VP_LIB;
        MEM32(g_esp + 4u) = k ? VP_SET : VP_GET;
        MEM32(g_esp + 8u) = k ? VP_FN_SET : VP_FN_GET;
        MEM32(g_esp + 12u) = 0;
        MEM32(g_esp + 16u) = 0;
        g_ecx = L;
        vp_call(sub_001AF190);
    }
    g_esp -= 8u;                         /* lua_dobuffer(L, text, size, name) */
    MEM32(g_esp) = (uint32_t)(sizeof k_vp_lua - 1u);
    MEM32(g_esp + 4u) = VP_NAME;
    g_ecx = L; g_edx = VP_LUA;
    vp_call(sub_00211A80);
    st = g_eax;
    fprintf(stderr, "[MENU] Options > Display: the port's rows %s (Lua state %08X)\n", st == 0 ? "added" : "NOT added (a Lua error)", L);
    g_eax = sv[0]; g_ecx = sv[1]; g_edx = sv[2]; g_esp = sv[3]; g_ebx = sv[4]; g_esi = sv[5]; g_edi = sv[6]; g_ebp = sv[7];
    g_seh_ebp = seh; g_fp_top = fpt;
    memcpy((void *)g_fp_stack, fps, sizeof fps);
}

/* 0x00211B00: run a script file (ecx = L, edx = its name); eax = 0 when it ran */
void sub_00211B00(void)
{
    const uint32_t L = g_ecx, name = g_edx;
    int ours = 0;
    if (name) {
        const char *s = (const char *)XBOX_HOSTPTR(name);
        ours = strstr(s, "gui_site_input_startmenu_options_display") != NULL;
    }
    sub_00211B00_xbox();
    if (ours && g_eax == 0)
        vp_patch(L);
}
