#include "dsui.h"
#include "dsfont.h"
#include <stdio.h>
#include <string.h>

// ================= canvas primitives =================
uint16_t ui_rgba(int r, int g, int b, int a) {
    return (uint16_t)(((a >> 4) << 12) | ((b >> 4) << 8) | ((g >> 4) << 4) | (r >> 4));
}
void ui_clear(UiCanvas *c, uint16_t col) {
    for (int y = 0; y < c->h; y++) { uint16_t *p = c->px + y * c->pitch; for (int x = 0; x < c->w; x++) p[x] = col; }
}
void ui_rect(UiCanvas *c, int x, int y, int w, int h, uint16_t col) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > c->w) w = c->w - x;
    if (y + h > c->h) h = c->h - y;
    if (w <= 0 || h <= 0) return;
    for (int j = 0; j < h; j++) { uint16_t *p = c->px + (y + j) * c->pitch + x; for (int i = 0; i < w; i++) p[i] = col; }
}
void ui_vgrad(UiCanvas *c, int x, int y, int w, int h, int r0, int g0, int b0, int r1, int g1, int b1, int a) {
    for (int j = 0; j < h; j++) {
        int t = h > 1 ? j * 256 / (h - 1) : 0;
        ui_rect(c, x, y + j, w, 1, ui_rgba(r0 + (r1 - r0) * t / 256, g0 + (g1 - g0) * t / 256, b0 + (b1 - b0) * t / 256, a));
    }
}
void ui_frame(UiCanvas *c, int x, int y, int w, int h, uint16_t col) {
    ui_rect(c, x, y, w, 1, col); ui_rect(c, x, y + h - 1, w, 1, col);
    ui_rect(c, x, y, 1, h, col); ui_rect(c, x + w - 1, y, 1, h, col);
}
static void glyph(UiCanvas *c, int x, int y, unsigned char ch, uint16_t col, int s) {
    const unsigned char *g = &ds_font8x8[(unsigned)ch * 8];
    for (int r = 0; r < 8; r++) {
        unsigned bits = g[r];
        for (int b = 0; b < 8; b++) if (bits & (0x80u >> b)) ui_rect(c, x + b * s, y + r * s, s, s, col);
    }
}
int ui_text_w(const char *s, int scale) { return (int)strlen(s) * 8 * scale; }
void ui_text(UiCanvas *c, int x, int y, const char *s, uint16_t col, int scale) {
    for (; *s; s++, x += 8 * scale) {
        unsigned char ch = (unsigned char)*s;
        if (ch > 126) ch = '?';
        if (ch != ' ') glyph(c, x, y, ch, col, scale);
    }
}
const char *ui_pad_name(int m) {
    switch (m) {
    case UI_PAD_CROSS: return "CROSS";   case UI_PAD_CIRCLE: return "CIRCLE";
    case UI_PAD_TRIANGLE: return "TRIANGLE"; case UI_PAD_SQUARE: return "SQUARE";
    case UI_PAD_LTRIGGER: return "L";    case UI_PAD_RTRIGGER: return "R";
    case UI_PAD_START: return "START";   case UI_PAD_SELECT: return "SELECT";
    case UI_PAD_UP: return "UP";         case UI_PAD_DOWN: return "DOWN";
    case UI_PAD_LEFT: return "LEFT";     case UI_PAD_RIGHT: return "RIGHT";
    }
    return "?";
}

// ================= menu model =================
typedef enum { IT_ENUM, IT_INT, IT_BOOL, IT_ACTION, IT_INFO, IT_REMAP, IT_DYN, IT_LIVE } ItemType;
enum { DYN_JIT_AVAIL, DYN_JIT_ACTIVE, DYN_AU_BUF, DYN_AU_DROP, DYN_AU_UNDER, DYN_LASTPROF, DYN_FPS, DYN_PLAY, DYN_BATT };
enum { A_NONE, A_CENTER, A_REMAP_DEFAULT, A_INTERP, A_RESUME, A_SAVE, A_LOAD, A_RESET, A_RESTART, A_EXIT,
       A_PSAVE1, A_PSAVE2, A_PSAVE3, A_PLOAD1, A_PLOAD2, A_PLOAD3,
       A_QSAVE, A_QLOAD, A_SHOT, A_CHECK, A_HUDRESET, A_MODRELOAD, A_PLUGRELOAD,
       A_PRESET0 = 30, A_PDEL1 = 40,                            /* +0..2 */
       A_SSAVE = 50, A_SLOAD = 60, A_SDEL = 70,                  /* +0..7 (slots 1..8) */
       A_MODTOG = 80, A_PLUGTOG = 90 };                          /* +0..7 */
enum { LT_SLOT = 0 /* 0..8 */, LT_MOD = 9 /* 9..16 */, LT_PLUG = 17 /* 17..24 */ };
typedef struct {
    const char *label; ItemType type; int cfg;
    const char *const *names; int step; const char *unit;
    const char *na;          // non-NULL = unavailable: the text is the reason shown in the footer
    int arg;                 // action id or dyn id
} Item;
typedef struct { const char *title; const Item *items; int n; } Page;

static const char *const N_SCREEN[] = { "Top screen", "Bottom screen", "Both (auto)", "Top + mini bottom", "Bottom + mini top", "Vertical", "Horizontal", "Custom", "Auto (menu 2 / level 1)" };
static const char *const N_SCALE[]  = { "Original", "Full Screen", "Keep Aspect", "Fit Screen", "Custom Scale" };
static const char *const N_ROT[]    = { "0 deg", "90 deg", "180 deg", "270 deg" };
static const char *const N_RES[]    = { "480x272 (current)", "400x240", "320x180", "240x136" };
static const char *const N_FPSL[]   = { "Off (60)", "30", "20", "15" };
static const char *const N_PROF[]   = { "Performance", "Balanced", "Quality" };
static const char *const N_QUAL[]   = { "Low", "Medium", "High", "Maximum" };
static const char *const N_RATE[]   = { "1 Hz", "2 Hz", "4 Hz" };
static const char *const N_FSKIP[]  = { "Auto", "Fixed 0", "Fixed 1", "Fixed 2", "Fixed 3" };
static const char *const N_FILT[]   = { "Nearest (sharp)", "Linear (smooth)" };
static const char *const N_ANALOG[] = { "Touch pointer", "As D-Pad", "Off" };
static const char *const N_HOT[]    = { "Off", "SELECT+DOWN", "SELECT+UP", "SELECT+LEFT", "SELECT+RIGHT" };
static const char *const N_HPOS[]   = { "Top left", "Top right", "Bottom left", "Bottom right" };
static const char *const N_HMODE[]  = { "Compact", "Extended" };
static const char *const N_HSIZE[]  = { "Small (8px)", "Large (16px)" };
static const char *const N_CLK[]    = { "333 MHz (default)", "222 MHz", "266 MHz", "366 MHz *", "400 MHz *", "444 MHz *" };
static const char *const N_FFS[]    = { "2x", "3x", "4x" };
static const char *const N_PREB[]   = { "Off", "2 blocks", "4 blocks" };
static const char *const N_LOGM[]   = { "Full", "Short", "Off" };

#define E(l, c, n)        { l, IT_ENUM, CFG_##c, n, 1, "", NULL, 0 }
#define I(l, c, st, u)    { l, IT_INT, CFG_##c, NULL, st, u, NULL, 0 }
#define B(l, c)           { l, IT_BOOL, CFG_##c, NULL, 1, "", NULL, 0 }
#define ACT(l, a)         { l, IT_ACTION, 0, NULL, 0, "", NULL, a }
#define NA(l, why)        { l, IT_INFO, 0, NULL, 0, "", why, 0 }
#define DYN(l, d)         { l, IT_DYN, 0, NULL, 0, "", NULL, d }
#define REMAP(l, c)       { l, IT_REMAP, CFG_##c, NULL, 0, "", NULL, 0 }
#define TXT(l)            { l, IT_INFO, 0, NULL, 0, "", NULL, 0 }
#define LIVE(l, t, a)     { l, IT_LIVE, t, NULL, 0, "", NULL, a }

static const Item P_SCREENS[] = {
    E("Screen mode", SCREEN_MODE, N_SCREEN), B("Swap top/bottom", SWAP),
    I("Top screen size", SIZE_TOP, 5, "%"), I("Bottom screen size", SIZE_BOT, 5, "%"), I("Gap between screens", GAP, 2, "px"),
    I("Top screen X", POS_TOP_X, 2, "px"), I("Top screen Y", POS_TOP_Y, 2, "px"),
    I("Bottom screen X", POS_BOT_X, 2, "px"), I("Bottom screen Y", POS_BOT_Y, 2, "px"),
    I("Mini screen opacity", SEC_ALPHA, 5, "%"), B("Hide top screen", HIDE_TOP), B("Hide bottom screen", HIDE_BOT),
};
static const Item P_IMAGE[] = {
    E("Scale mode", SCALE_MODE, N_SCALE), I("Scale width (Custom)", SCALE_W, 5, "%"), I("Scale height (Custom)", SCALE_H, 5, "%"),
    I("Overall scale", SCALE_ALL, 5, "%"), I("Offset X", OFF_X, 2, "px"), I("Offset Y", OFF_Y, 2, "px"),
    ACT("Center image", A_CENTER), E("Rotation", ROTATION, N_ROT),
    I("Crop left", CROP_L, 2, "px"), I("Crop right", CROP_R, 2, "px"), I("Crop top", CROP_T, 2, "px"), I("Crop bottom", CROP_B, 2, "px"),
};
static const Item P_RES[] = {
    E("Internal resolution", INT_RES, N_RES),
    TXT("DS engines render at 256x192."), TXT("Smaller buffers are not supported by"), TXT("the 2D/3D renderers: the choice is"), TXT("refused and 480x272 is kept."),
    TXT("PSP output is always 480x272."),
};
static const Item P_PERF[] = {
    E("Profile", PERF_PROFILE, N_PROF), E("FPS limit", FPS_LIMIT, N_FPSL), E("Quality", QUALITY, N_QUAL),
    E("Frame skip", FRAMESKIP, N_FSKIP), B("Extra effects", EXTRAS), E("Diagnostics refresh", DIAG_RATE, N_RATE),
    DYN("Current FPS", DYN_FPS), TXT("CPU clock is never changed here."), TXT("No FPS gain is promised: measure on PSP."),
};
static const Item P_GFX[] = {
    E("Texture filter", FILTER, N_FILT), I("Brightness", BRIGHTNESS, 2, "%"),
    NA("Contrast", "Not possible: the PSP GPU has no per-pixel colour math."), NA("Saturation", "Not possible: the PSP GPU has no per-pixel colour math."),
    NA("Anti-aliasing", "Not supported by the PSP hardware."), NA("Texture quality", "DS texture formats are fixed (kept for Sonic Rush)."),
    B("Extra effects", EXTRAS), I("Mini screen opacity", SEC_ALPHA, 5, "%"),
};
static const Item P_CTRL[] = {
    REMAP("DS A", MAP_A), REMAP("DS B", MAP_B), REMAP("DS X (also touch)", MAP_X), REMAP("DS Y", MAP_Y),
    REMAP("DS L", MAP_L), REMAP("DS R", MAP_R), REMAP("DS START", MAP_START), REMAP("DS SELECT", MAP_SELECT),
    REMAP("D-Pad up", MAP_UP), REMAP("D-Pad down", MAP_DOWN), REMAP("D-Pad left", MAP_LEFT), REMAP("D-Pad right", MAP_RIGHT),
    E("Analog stick", ANALOG_MODE, N_ANALOG), I("Analog sensitivity", ANALOG_SENS, 5, "%"), I("Analog dead zone", ANALOG_DEAD, 1, "%"),
    E("HUD hotkey", HUD_HOTKEY, N_HOT), ACT("Restore default controls", A_REMAP_DEFAULT),
};
static const Item P_AUDIO[] = {
    I("Master volume", VOL_MASTER, 5, "%"), B("Mute", MUTE), B("Mono mix", MONO), E("Audio prebuffer", AU_PREBUF, N_PREB),
    NA("Music volume", "Not separable: the DS sound unit mixes music and effects."), NA("Effects volume", "Not separable: the DS sound unit mixes music and effects."),
    NA("Output rate", "Fixed 44100 Hz (PSP hardware channel)."),
    DYN("Audio buffer", DYN_AU_BUF), DYN("Dropped samples", DYN_AU_DROP), DYN("Buffer underruns", DYN_AU_UNDER),
};
static const Item P_HUD[] = {
    B("HUD", HUD_ON), E("Mode", HUD_MODE, N_HMODE), I("Opacity", HUD_ALPHA, 5, "%"), E("Text size", HUD_SIZE, N_HSIZE), E("Position", HUD_POS, N_HPOS),
    E("Hotkey", HUD_HOTKEY, N_HOT), B("Battery + clock line", HUD_CLOCK), ACT("Reset HUD statistics", A_HUDRESET),
};
static const Item P_JIT[] = {
    DYN("JIT available", DYN_JIT_AVAIL), DYN("Active mode", DYN_JIT_ACTIVE),
    B("JIT (master)", JIT_ALL), B("ARM9 JIT", JIT9), B("ARM7 JIT", JIT7), ACT("Interpreter mode (all JIT off)", A_INTERP),
    TXT("EXPERIMENTAL - may be incompatible."), TXT("Changes apply after Restart Emulator."), TXT("JIT error -> back to the interpreter."),
};
static const Item P_PROF[] = {
    ACT("Save profile 1", A_PSAVE1), ACT("Save profile 2", A_PSAVE2), ACT("Save profile 3", A_PSAVE3),
    ACT("Load profile 1", A_PLOAD1), ACT("Load profile 2", A_PLOAD2), ACT("Load profile 3", A_PLOAD3),
    DYN("Last used profile", DYN_LASTPROF),
    ACT("Preset: Sonic Rush Default", A_PRESET0), ACT("Preset: Performance", A_PRESET0 + 1), ACT("Preset: Graphics", A_PRESET0 + 2),
    ACT("Delete profile 1", A_PDEL1), ACT("Delete profile 2", A_PDEL1 + 1), ACT("Delete profile 3", A_PDEL1 + 2),
};
#define SLOTROW(n) LIVE("Save to slot " #n, LT_SLOT + n, A_SSAVE + n - 1)
#define LOADROW(n) LIVE("Load slot " #n, LT_SLOT + n, A_SLOAD + n - 1)
#define DELROW(n)  LIVE("Delete slot " #n, LT_SLOT + n, A_SDEL + n - 1)
static const Item P_SLOTS[] = {
    LIVE("Quick save", LT_SLOT, A_QSAVE), LIVE("Quick load", LT_SLOT, A_QLOAD),
    SLOTROW(1), SLOTROW(2), SLOTROW(3), SLOTROW(4), SLOTROW(5), SLOTROW(6), SLOTROW(7), SLOTROW(8),
    LOADROW(1), LOADROW(2), LOADROW(3), LOADROW(4), LOADROW(5), LOADROW(6), LOADROW(7), LOADROW(8),
    DELROW(1), DELROW(2), DELROW(3), DELROW(4), DELROW(5), DELROW(6), DELROW(7), DELROW(8),
    TXT("Overwriting keeps the old slot as .bak."),
};
#define MODROW(n) LIVE("Mod " #n, LT_MOD + n - 1, A_MODTOG + n - 1)
#define PLUGROW(n) LIVE("Plugin " #n, LT_PLUG + n - 1, A_PLUGTOG + n - 1)
static const Item P_MODS[] = {
    MODROW(1), MODROW(2), MODROW(3), MODROW(4), MODROW(5), MODROW(6), MODROW(7), MODROW(8), ACT("Rescan mods folder", A_MODRELOAD),
    TXT("X toggles a mod. ROM file is never changed:"), TXT("files are swapped while the game reads them."),
    TXT("Folder: PSP/GAME/DSRun/mods/<name>/mod.ini"), TXT("Best applied with Restart Emulator."),
};
static const Item P_PLUGS[] = {
    PLUGROW(1), PLUGROW(2), PLUGROW(3), PLUGROW(4), PLUGROW(5), PLUGROW(6), PLUGROW(7), PLUGROW(8), ACT("Rescan plugins folder", A_PLUGRELOAD),
    TXT("Plugins only poke main RAM through a checked"), TXT("interface (plugin.ini, poke=addr,size,value)."),
    TXT("Folder: PSP/GAME/DSRun/plugins/<name>/"),
};
static const Item P_EXTRAS[] = {
    E("CPU clock (* needs custom FW)", CPU_CLOCK, N_CLK), E("Fast-forward speed", FF_SPEED, N_FFS),
    B("Turbo A (autofire)", TURBO_A), B("Turbo B (autofire)", TURBO_B),
    B("Select+Square/Triangle states", HK_STATES), B("Select+Circle screenshot", HK_SHOT),
    B("Auto-resume last session", AUTO_RESUME), B("Low-battery auto-save", LOWBAT_SAVE), E("Log file", LOG_MODE, N_LOGM),
    ACT("Take screenshot now", A_SHOT), ACT("Check config files", A_CHECK),
    DYN("Play time", DYN_PLAY), DYN("Battery", DYN_BATT),
};
static const Item P_SYS[] = {
    ACT("Resume Game", A_RESUME), ACT("Save Settings", A_SAVE), ACT("Load Settings", A_LOAD), ACT("Reset Settings", A_RESET),
    ACT("Restart Emulator", A_RESTART), NA("Return to DS Runner Menu", "This build has no separate DS Runner menu."), ACT("Exit", A_EXIT),
};
#define PG(t, a) { t, a, (int)(sizeof a / sizeof a[0]) }
static const Page PAGES[UI_NPAGES] = {
    PG("DS Screens", P_SCREENS), PG("Image", P_IMAGE), PG("Resolution", P_RES), PG("Performance", P_PERF), PG("Graphics", P_GFX),
    PG("Controls", P_CTRL), PG("Sound", P_AUDIO), PG("HUD", P_HUD), PG("CPU / JIT", P_JIT), PG("Profiles", P_PROF),
    PG("Save Slots", P_SLOTS), PG("Mods", P_MODS), PG("Plugins", P_PLUGS), PG("Extras", P_EXTRAS), PG("System", P_SYS),
};

// ================= menu logic =================
void ui_menu_init(UiMenu *m) { memset(m, 0, sizeof *m); m->capture = -1; }
void ui_menu_open(UiMenu *m) {
    int pg = m->page;
    m->confirm_act = 0; m->confirm_age = 0;
    m->open = 1; m->capture = -1; m->msg[0] = 0; m->msg_ttl = 0; m->rep_dir = 0; m->rep_cnt = 0; m->anim = 0; m->page = pg;
    m->cur_y = -1;
}
void ui_menu_close(UiMenu *m) { m->open = 0; m->capture = -1; m->confirm_act = 0; }
void ui_menu_message(UiMenu *m, const char *t) { snprintf(m->msg, sizeof m->msg, "%s", t); m->msg_ttl = 150; }

static int selectable(const Item *it) { return it->type != IT_INFO && it->type != IT_DYN; }
static int move_sel(const Page *pg, int cur, int dir) {
    int n = pg->n;
    for (int k = 1; k <= n; k++) {
        int i = ((cur + dir * k) % n + n) % n;
        if (selectable(&pg->items[i])) return i;
    }
    return cur;
}
static void apply_profile(DsConfig *c) {
    switch (c->v[CFG_PERF_PROFILE]) {
    case 0: c->v[CFG_QUALITY] = 0; c->v[CFG_FILTER] = 0; c->v[CFG_EXTRAS] = 0; c->v[CFG_DIAG_RATE] = 0; c->v[CFG_FRAMESKIP] = 0; break;
    case 1: c->v[CFG_QUALITY] = 1; c->v[CFG_FILTER] = 0; c->v[CFG_EXTRAS] = 1; c->v[CFG_DIAG_RATE] = 1; c->v[CFG_FRAMESKIP] = 0; break;
    default: c->v[CFG_QUALITY] = 3; c->v[CFG_FILTER] = 1; c->v[CFG_EXTRAS] = 1; c->v[CFG_DIAG_RATE] = 2; c->v[CFG_FRAMESKIP] = 0; break;
    }
}
static void after_change(UiMenu *m, DsConfig *c, int cfg) {
    m->cfg_changed = 1;
    switch (cfg) {
    case CFG_PERF_PROFILE: apply_profile(c); ui_menu_message(m, "Profile applied (quality, filter, effects, frame skip)."); break;
    case CFG_INT_RES:
        if (c->v[CFG_INT_RES] != 0) { c->v[CFG_INT_RES] = 0; ui_menu_message(m, "Refused: 2D/3D renderers are native 256x192. Kept 480x272."); }
        break;
    case CFG_SCREEN_MODE:
        if (c->v[CFG_SCREEN_MODE] >= DS_SCR_BOTH && c->v[CFG_SCREEN_MODE] != DS_SCR_AUTO && c->v[CFG_SCALE_MODE] == DS_SC_FULL) {
            c->v[CFG_SCALE_MODE] = DS_SC_KEEP; ui_menu_message(m, "Scale mode set to Keep Aspect for two-screen layouts.");
        }
        break;
    case CFG_JIT_ALL: case CFG_JIT9: case CFG_JIT7: ui_menu_message(m, "JIT: applies after Restart Emulator (experimental)."); break;
    default: break;
    }
}
static void change_value(UiMenu *m, DsConfig *c, const Item *it, int dir, int accel) {
    int id = it->cfg;
    int mn = dscfg_min[id], mx = dscfg_max[id], v = c->v[id], old = v;
    switch (it->type) {
    case IT_BOOL: v = !v; break;
    case IT_ENUM: v += dir; if (v > mx) v = mn; if (v < mn) v = mx; break;      // enums wrap
    case IT_INT:  v += dir * it->step * accel; if (v > mx) v = mx; if (v < mn) v = mn; break;
    default: return;
    }
    if (v != old) { c->v[id] = v; after_change(m, c, id); }
}
// Which actions ask "are you sure?": anything that can lose progress or overwrite data.
static int is_confirm_act(int a, const UiLive *L) {
    if (a == A_RESET || a == A_RESTART || a == A_EXIT || a == A_QLOAD) return 1;
    if (a >= A_PDEL1 && a < A_PDEL1 + 3) return 1;
    if (a >= A_SLOAD && a < A_SLOAD + 8) return 1;
    if (a >= A_SDEL && a < A_SDEL + 8) return 1;
    if (a >= A_SSAVE && a < A_SSAVE + 8) return L && L->slot_used[a - A_SSAVE + 1];     // empty slot: no question
    return 0;
}

static int run_action(UiMenu *m, DsConfig *c, int a) {
    switch (a) {
    case A_CENTER: c->v[CFG_OFF_X] = c->v[CFG_OFF_Y] = 0; c->v[CFG_POS_TOP_X] = c->v[CFG_POS_TOP_Y] = c->v[CFG_POS_BOT_X] = c->v[CFG_POS_BOT_Y] = 0;
                   m->cfg_changed = 1; ui_menu_message(m, "Image centered."); return UI_ACT_NONE;
    case A_REMAP_DEFAULT: dscfg_default_map(c); m->cfg_changed = 1; ui_menu_message(m, "Default controls restored."); return UI_ACT_NONE;
    case A_INTERP: c->v[CFG_JIT_ALL] = c->v[CFG_JIT9] = c->v[CFG_JIT7] = 0; m->cfg_changed = 1; ui_menu_message(m, "Interpreter mode (applies after restart)."); return UI_ACT_NONE;
    case A_RESUME: return UI_ACT_RESUME;
    case A_SAVE: return UI_ACT_SAVE_CFG;
    case A_LOAD: return UI_ACT_LOAD_CFG;
    case A_RESET: return UI_ACT_RESET_CFG;
    case A_RESTART: return UI_ACT_RESTART;
    case A_EXIT: return UI_ACT_EXIT;
    case A_QSAVE: return UI_ACT_QSAVE;
    case A_QLOAD: return UI_ACT_QLOAD;
    case A_SHOT: return UI_ACT_SHOT;
    case A_CHECK: return UI_ACT_CHECK_CFG;
    case A_HUDRESET: return UI_ACT_HUD_RESET;
    case A_MODRELOAD: return UI_ACT_MODS_RELOAD;
    case A_PLUGRELOAD: return UI_ACT_PLUGS_RELOAD;
    case A_PSAVE1: case A_PSAVE2: case A_PSAVE3: return UI_ACT_PROFILE_SAVE + (a - A_PSAVE1 + 1);
    case A_PLOAD1: case A_PLOAD2: case A_PLOAD3: return UI_ACT_PROFILE_LOAD + (a - A_PLOAD1 + 1);
    }
    if (a >= A_PRESET0 && a < A_PRESET0 + 3) return UI_ACT_PRESET + (a - A_PRESET0);
    if (a >= A_PDEL1 && a < A_PDEL1 + 3) return UI_ACT_PROFILE_DEL + (a - A_PDEL1 + 1);
    if (a >= A_SSAVE && a < A_SSAVE + 8) return UI_ACT_SLOT_SAVE + (a - A_SSAVE + 1);
    if (a >= A_SLOAD && a < A_SLOAD + 8) return UI_ACT_SLOT_LOAD + (a - A_SLOAD + 1);
    if (a >= A_SDEL && a < A_SDEL + 8) return UI_ACT_SLOT_DEL + (a - A_SDEL + 1);
    if (a >= A_MODTOG && a < A_MODTOG + 8) return UI_ACT_MOD_TOGGLE + (a - A_MODTOG + 1);
    if (a >= A_PLUGTOG && a < A_PLUGTOG + 8) return UI_ACT_PLUG_TOGGLE + (a - A_PLUGTOG + 1);
    return UI_ACT_NONE;
}

int ui_menu_input(UiMenu *m, DsConfig *c, unsigned pressed, unsigned held, const UiLive *live) {
    m->anim++;
    if (m->msg_ttl > 0) m->msg_ttl--;
    const Page *pg = &PAGES[m->page];

    // ---- remap capture: the next remappable PSP button becomes the assignment ----
    if (m->capture >= 0) {
        if (++m->capture_age > 360) { m->capture = -1; ui_menu_message(m, "Remap cancelled (timeout)."); return UI_ACT_NONE; }
        unsigned p = pressed & UI_PAD_REMAPPABLE;
        if (p && m->capture_age > 6) {
            unsigned bit = p & (~p + 1);                 // lowest set bit = one button
            int id = pg->items[m->capture].cfg;
            int old = c->v[id];
            for (int i = CFG_MAP_A; i <= CFG_MAP_LEFT; i++)
                if (i != id && c->v[i] == (int)bit) c->v[i] = old;      // swap: no two DS buttons on one PSP button
            c->v[id] = (int)bit;
            m->cfg_changed = 1; m->capture = -1;
            char t[72]; snprintf(t, sizeof t, "%s = PSP %s", pg->items[m->sel[m->page]].label, ui_pad_name((int)bit));
            ui_menu_message(m, t);
        }
        return UI_ACT_NONE;
    }

    // ---- confirm dialog ----
    if (m->confirm_act) {
        m->confirm_age++;
        if ((pressed & UI_PAD_CIRCLE) || (pressed & UI_PAD_START)) { m->confirm_act = 0; return UI_ACT_NONE; }
        if ((pressed & UI_PAD_CROSS) && m->confirm_age > 15) { int a = m->confirm_act; m->confirm_act = 0; return run_action(m, c, a); }
        return UI_ACT_NONE;
    }

    if (pressed & UI_PAD_START) return UI_ACT_RESUME;

    // ---- direction with hold-to-repeat ----
    int dir = 0;
    unsigned dmask = held & (UI_PAD_UP | UI_PAD_DOWN | UI_PAD_LEFT | UI_PAD_RIGHT);
    if (dmask == 0) { m->rep_dir = 0; m->rep_cnt = 0; }
    else {
        int d = (dmask & UI_PAD_UP) ? 1 : (dmask & UI_PAD_DOWN) ? 2 : (dmask & UI_PAD_LEFT) ? 3 : 4;
        if (d != m->rep_dir) { m->rep_dir = d; m->rep_cnt = 0; dir = d; }
        else { m->rep_cnt++; if (m->rep_cnt >= 20 && (m->rep_cnt - 20) % 4 == 0) dir = d; }
    }
    int accel = m->rep_cnt > 90 ? 5 : 1;

    if (m->focus == 0) {                                      // section list
        if (dir == 1) m->page = (m->page + UI_NPAGES - 1) % UI_NPAGES;
        else if (dir == 2) m->page = (m->page + 1) % UI_NPAGES;
        else if ((dir == 4 && m->rep_cnt == 0) || (pressed & UI_PAD_CROSS)) {
            m->focus = 1;
            if (!selectable(&PAGES[m->page].items[m->sel[m->page]])) m->sel[m->page] = move_sel(&PAGES[m->page], m->sel[m->page], 1);
        }
        else if (pressed & UI_PAD_CIRCLE) return UI_ACT_RESUME;
        return UI_ACT_NONE;
    }
    // item list
    int *sel = &m->sel[m->page];
    const Item *it = &pg->items[*sel];
    if (dir == 1) *sel = move_sel(pg, *sel, -1);
    else if (dir == 2) *sel = move_sel(pg, *sel, 1);
    else if (dir == 3 && (it->type == IT_ENUM || it->type == IT_INT || it->type == IT_BOOL)) change_value(m, c, it, -1, accel);
    else if (dir == 4 && (it->type == IT_ENUM || it->type == IT_INT || it->type == IT_BOOL)) change_value(m, c, it, +1, accel);
    else if (dir == 3 && m->rep_cnt == 0) m->focus = 0;
    else if (pressed & UI_PAD_CIRCLE) m->focus = 0;
    else if (pressed & UI_PAD_CROSS) {
        switch (it->type) {
        case IT_BOOL: case IT_ENUM: change_value(m, c, it, +1, 1); break;
        case IT_REMAP: m->capture = *sel; m->capture_age = 0; break;
        case IT_LIVE:
        case IT_ACTION:
            if (is_confirm_act(it->arg, live)) { m->confirm_act = it->arg; m->confirm_age = 0; }
            else return run_action(m, c, it->arg);
            break;
        default: break;
        }
    }
    return UI_ACT_NONE;
}

// ================= menu drawing =================
static void dyn_text(int id, const UiLive *L, const DsConfig *cfg, char *out, size_t n) {
    switch (id) {
    case DYN_JIT_AVAIL: snprintf(out, n, "%s", L->jit_available ? "yes" : "no"); break;
    case DYN_JIT_ACTIVE:
        if (L->jit9_active || L->jit7_active) {
            snprintf(out, n, "JIT %s%s%s", L->jit9_active ? "ARM9" : "", (L->jit9_active && L->jit7_active) ? "+" : "", L->jit7_active ? "ARM7" : "");
        } else {
            snprintf(out, n, "Interpreter");
        }
        break;
    case DYN_AU_BUF: snprintf(out, n, "%d%% full", L->au_fill_pct); break;
    case DYN_AU_DROP: snprintf(out, n, "%d", L->au_dropped); break;
    case DYN_AU_UNDER: snprintf(out, n, "%d", L->au_underruns); break;
    case DYN_LASTPROF: if (cfg->v[CFG_LAST_PROFILE]) snprintf(out, n, "slot %d", cfg->v[CFG_LAST_PROFILE]); else snprintf(out, n, "none"); break;
    case DYN_FPS: snprintf(out, n, "%d", L->fps); break;
    case DYN_PLAY: snprintf(out, n, "%s", L->play_txt); break;
    case DYN_BATT: snprintf(out, n, "%s", L->batt_txt); break;
    default: out[0] = 0;
    }
}
static void item_value(const Item *it, const DsConfig *cfg, const UiLive *L, char *out, size_t n) {
    int v = cfg->v[it->cfg];
    switch (it->type) {
    case IT_ENUM: snprintf(out, n, "%s", it->names[v - dscfg_min[it->cfg]]); break;
    case IT_INT: snprintf(out, n, "%d%s", v, it->unit); break;
    case IT_BOOL: snprintf(out, n, "%s", v ? "ON" : "OFF"); break;
    case IT_REMAP: snprintf(out, n, "PSP %s", ui_pad_name(v)); break;
    case IT_DYN: dyn_text(it->arg, L, cfg, out, n); break;
    case IT_LIVE: {
        int t = it->cfg;
        const char *src = t <= 8 ? L->slot_txt[t] : t <= 16 ? L->mod_txt[t - 9] : L->plug_txt[t - 17];
        snprintf(out, n, "%s", src[0] ? src : "-");
    } break;
    case IT_INFO: snprintf(out, n, "%s", it->na ? "n/a" : ""); break;
    default: out[0] = 0;
    }
}
static int g_theme[6], g_theme_on, g_pal_dirty = 1;
void ui_set_theme(int ar, int ag, int ab, int pr, int pg_, int pb) {
    if (ar < 0) { g_theme_on = 0; }
    else { g_theme[0] = ar; g_theme[1] = ag; g_theme[2] = ab; g_theme[3] = pr; g_theme[4] = pg_; g_theme[5] = pb; g_theme_on = 1; }
    g_pal_dirty = 1;
}
static const uint16_t *pal(void) {
    static uint16_t p[10];
    if (g_pal_dirty) {
        int ar = 60, ag = 180, ab = 255, pr = 6, pg = 16, pb = 44;
        if (g_theme_on) { ar = g_theme[0]; ag = g_theme[1]; ab = g_theme[2]; pr = g_theme[3]; pg = g_theme[4]; pb = g_theme[5]; }
        p[0] = ui_rgba(pr, pg, pb, 238);                       // panel
        p[1] = ui_rgba(ar, ag, ab, 255);                       // accent
        p[2] = ui_rgba(255, 255, 255, 255);                    // text
        p[3] = ui_rgba(120, 150, 200, 255);                    // dim text
        p[4] = ui_rgba(255, 220, 60, 255);                     // warning yellow
        p[5] = ui_rgba(pr + (ar - pr) * 30 / 100, pg + (ag - pg) * 30 / 100, pb + (ab - pb) * 30 / 100, 255);   // selected row
        p[6] = ui_rgba(0, 0, 0, 150);                          // shadow / dim
        p[7] = ui_rgba(pr * 3 / 2 + 2, pg * 3 / 2 + 2, pb * 3 / 2 + 4, 245);   // sub panel
        p[8] = ui_rgba(255, 90, 90, 255);
        p[9] = ui_rgba(90, 100, 130, 255);                     // unavailable
        g_pal_dirty = 0;
    }
    return p;
}
#define ROW_H 14
#define LIST_Y 34
#define VIS_ROWS 14

void ui_menu_draw(UiMenu *m, const DsConfig *cfg, const UiLive *L, UiCanvas *c) {
    const uint16_t *P = pal();
    ui_clear(c, P[6]);                                           // dim the game behind the menu
    // header
    ui_vgrad(c, 0, 0, 480, 24, 18, 70, 170, 6, 22, 70, 245);
    ui_rect(c, 0, 24, 480, 2, P[1]);
    ui_text(c, 9, 9, "SONIC RUSH  CONTROL CENTER", ui_rgba(0, 0, 0, 255), 1);
    ui_text(c, 8, 8, "SONIC RUSH  CONTROL CENTER", P[2], 1);
    { const char *v = "DS Runner v6.48"; ui_text(c, 472 - ui_text_w(v, 1), 8, v, ui_rgba(170, 220, 255, 255), 1); }
    // panels
    ui_rect(c, 6, 30, 126, 206, P[7]); ui_frame(c, 6, 30, 126, 206, P[1]);
    ui_rect(c, 138, 30, 336, 206, P[0]); ui_frame(c, 138, 30, 336, 206, m->focus ? P[1] : P[9]);
    // section list
    for (int i = 0; i < UI_NPAGES; i++) {
        int y = 35 + i * 13;
        if (i == m->page) {
            ui_rect(c, 9, y - 2, 120, 12, m->focus ? P[5] : ui_rgba(40, 120, 220, 255));
            ui_rect(c, 9, y - 2, 3, 12, P[1]);
        }
        char t[32]; snprintf(t, sizeof t, "%2d %s", i + 1, PAGES[i].title);
        ui_text(c, 16, y, t, i == m->page ? P[2] : P[3], 1);
    }
    // item list
    const Page *pg = &PAGES[m->page];
    int *sel = &m->sel[m->page], *scr = &m->scroll[m->page];
    if (*sel < *scr) *scr = *sel;
    if (*sel >= *scr + VIS_ROWS) *scr = *sel - VIS_ROWS + 1;
    int target = LIST_Y + (*sel - *scr) * ROW_H;
    if (m->cur_y < 0 || !m->focus) m->cur_y = (float)target; else m->cur_y += ((float)target - m->cur_y) * 0.4f;   // smooth cursor
    if (m->focus) {
        ui_rect(c, 141, (int)m->cur_y - 3, 330, ROW_H, P[5]);
        ui_rect(c, 141, (int)m->cur_y - 3, 3, ROW_H, P[1]);
    }
    for (int i = 0; i < VIS_ROWS && *scr + i < pg->n; i++) {
        const Item *it = &pg->items[*scr + i];
        int y = LIST_Y + i * ROW_H;
        int cur = m->focus && (*scr + i == *sel);
        uint16_t lc = it->na ? P[9] : (it->type == IT_INFO && !it->na) ? P[4] : (cur ? P[2] : ui_rgba(200, 225, 255, 255));
        ui_text(c, 150, y, it->label, lc, 1);
        char v[48]; item_value(it, cfg, L, v, sizeof v);
        uint16_t vc = it->na ? P[9] : (cur ? P[1] : P[2]);
        if (m->capture >= 0 && *scr + i == m->capture) { snprintf(v, sizeof v, "PRESS A BUTTON"); vc = P[4]; }
        if (it->type == IT_ENUM || it->type == IT_INT || it->type == IT_BOOL) {
            if (cur) { ui_text(c, 456 - ui_text_w(v, 1) - 10, y, "<", P[1], 1); ui_text(c, 462, y, ">", P[1], 1); }
        }
        ui_text(c, 456 - ui_text_w(v, 1), y, v, vc, 1);
    }
    if (pg->n > VIS_ROWS) {                                             // scroll indicator
        int bh = 200 * VIS_ROWS / pg->n, by = 33 + (200 - bh) * *scr / (pg->n - VIS_ROWS);
        ui_rect(c, 471, by, 2, bh, P[1]);
    }
    // footer: note for unavailable items, else a message, else key hints
    ui_rect(c, 6, 240, 468, 26, P[7]); ui_frame(c, 6, 240, 468, 26, P[9]);
    const Item *cu = m->focus ? &pg->items[*sel] : NULL;
    if (m->msg_ttl > 0) ui_text(c, 12, 249, m->msg, P[4], 1);
    else if (cu && cu->na) ui_text(c, 12, 249, cu->na, P[3], 1);
    else {
        ui_text(c, 12, 244, "D-Pad: move/change   X: OK   O: back", P[3], 1);
        ui_text(c, 12, 255, "START: close   L+R+START: open/close", P[3], 1);
    }
    // confirm dialog
    if (m->confirm_act) {
        ui_rect(c, 50, 90, 380, 90, ui_rgba(6, 16, 44, 255)); ui_frame(c, 50, 90, 380, 90, P[4]); ui_frame(c, 52, 92, 376, 86, P[1]);
        int ca = m->confirm_act; char qb[64]; const char *q = NULL, *w1 = NULL, *w2 = NULL;
        if (ca == A_RESET) q = "Reset ALL settings to defaults?";
        else if (ca == A_RESTART) { q = "Restart the emulator?"; w1 = "Game progress not saved by the game is lost."; w2 = "(cartridge save is flushed first)"; }
        else if (ca == A_EXIT) { q = "Exit DS Runner?"; w1 = "Game progress not saved by the game is lost."; w2 = "(cartridge save is flushed first)"; }
        else if (ca == A_QLOAD) { q = "Load the quick save?"; w1 = "The current game state is replaced."; }
        else if (ca >= A_SLOAD && ca < A_SLOAD + 8) { snprintf(qb, sizeof qb, "Load slot %d?", ca - A_SLOAD + 1); q = qb; w1 = "The current game state is replaced."; }
        else if (ca >= A_SSAVE && ca < A_SSAVE + 8) { snprintf(qb, sizeof qb, "Overwrite slot %d?", ca - A_SSAVE + 1); q = qb; w1 = "The old slot is kept as a .bak file."; }
        else if (ca >= A_SDEL && ca < A_SDEL + 8) { snprintf(qb, sizeof qb, "Delete slot %d?", ca - A_SDEL + 1); q = qb; w1 = "This cannot be undone."; }
        else if (ca >= A_PDEL1 && ca < A_PDEL1 + 3) { snprintf(qb, sizeof qb, "Delete profile %d?", ca - A_PDEL1 + 1); q = qb; w1 = "This cannot be undone."; }
        else q = "Are you sure?";
        ui_text(c, 240 - ui_text_w(q, 1) / 2, 102, q, P[2], 1);
        if (w1) {
            ui_text(c, 240 - ui_text_w(w1, 1) / 2, 120, w1, P[4], 1);
            if (w2) ui_text(c, 240 - ui_text_w(w2, 1) / 2, 131, w2, P[3], 1);
        }
        ui_text(c, 240 - ui_text_w("X: Yes     O: No", 1) / 2, 158, "X: Yes     O: No", P[1], 1);
    }
    if (m->capture >= 0) {
        ui_rect(c, 100, 100, 280, 56, ui_rgba(6, 16, 44, 255)); ui_frame(c, 100, 100, 280, 56, P[4]);
        const char *a = "Press the PSP button to assign"; ui_text(c, 240 - ui_text_w(a, 1) / 2, 116, a, P[2], 1);
        const char *b = "(waits 6 seconds, then cancels)"; ui_text(c, 240 - ui_text_w(b, 1) / 2, 132, b, P[3], 1);
    }
}

// ================= HUD =================
int ui_hud_draw(const UiHud *h, const DsConfig *cfg, UiCanvas *c) {
    uint16_t bg = ui_rgba(0, 8, 24, 200), tx = ui_rgba(255, 255, 255, 255), hi = ui_rgba(90, 210, 255, 255), wn = ui_rgba(255, 220, 60, 255);
    char l[64];
    int ext = cfg->v[CFG_HUD_MODE];
    int lines = (ext ? 13 : 3) + (cfg->v[CFG_HUD_CLOCK] ? 1 : 0);
    int hgt = lines * 9 + 4;
    ui_clear(c, ui_rgba(0, 0, 0, 0));
    ui_rect(c, 0, 0, 256, hgt, bg);
    int y = 3;
#define LINE(col, ...) do { snprintf(l, sizeof l, __VA_ARGS__); ui_text(c, 3, y, l, col, 1); y += 9; } while (0)
    LINE(h->fps < 20 ? wn : hi, "FPS %d avg %d min %d", h->fps, h->fps_avg, h->fps_min);
    LINE(tx, "A9 %d%% A7 %d%% 2D %d%% 3D %d%%", h->a9_pct, h->a7_pct, h->p2d_pct, h->p3d_pct);
    LINE(h->au_dropped ? wn : tx, "AUD %d%% drop %u skip %u", h->au_fill_pct, h->au_dropped, h->frames_skipped);
    if (ext) {
        LINE(tx, "VTX %u POLY %u CMD %u", h->verts, h->polys, h->cmds);
        LINE(tx, "MEM free %uK max %uK", h->mem_free_kb, h->mem_max_kb);
        LINE(tx, "ms cpu %u.%u 3d %u.%u 2d %u.%u", h->ms10_cpu / 10, h->ms10_cpu % 10, h->ms10_3d / 10, h->ms10_3d % 10, h->ms10_2d / 10, h->ms10_2d % 10);
        LINE(tx, "ms syn %u.%u gpu %u.%u wt %u.%u", h->ms10_sync / 10, h->ms10_sync % 10, h->ms10_gu / 10, h->ms10_gu % 10, h->ms10_wait / 10, h->ms10_wait % 10);
        LINE((h->max_ms_emu >= 100 || h->max_ms_log >= 100 || h->max_ms_sram >= 100) ? wn : tx,
             "MAX ms emu %u 2d %u", h->max_ms_emu, h->max_ms_2d);
        LINE(h->max_ms_log >= 100 || h->max_ms_sram >= 100 ? wn : tx, "MAX ms log %u sram %u", h->max_ms_log, h->max_ms_sram);
        LINE(h->freezes_crit ? ui_rgba(255, 90, 90, 255) : tx, "FREEZE w%u s%u c%u", h->freezes_warn, h->freezes_serious, h->freezes_crit);
        LINE(tx, "JIT9 %s JIT7 %s", h->jit9 ? "on" : "off", h->jit7 ? "on" : "off");
        LINE(tx, "frame %u fskip %d", h->frame, h->frameskip);
        LINE(h->au_underruns ? wn : tx, "audio underruns %u", h->au_underruns);
    }
    if (cfg->v[CFG_HUD_CLOCK]) LINE(h->batt_pct >= 0 && h->batt_pct <= 15 ? wn : tx, "BAT %d%%  %s", h->batt_pct, h->clock_txt);
#undef LINE
    return hgt;
}
