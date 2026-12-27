// DS Runner v6.48 — settings model, config.ini load/save, profiles.
// Pure C (stdio only) so it can be unit-tested on the host.
#ifndef DSCONFIG_H
#define DSCONFIG_H
#include <stdint.h>

// X(ID, "ini key", min, max, default)
#define DSCFG_LIST(X) \
    X(SCREEN_MODE,   "screen_mode",    0,   8,   0)   /* see DS_SCR_*; 0 = top screen full (v6.47 look); 8 = Auto (menu 2 / level 1) */ \
    X(SWAP,          "swap_screens",   0,   1,   0) \
    X(SIZE_TOP,      "size_top",       50,  200, 100) \
    X(SIZE_BOT,      "size_bottom",    50,  200, 100) \
    X(GAP,           "gap",            0,   64,  8) \
    X(POS_TOP_X,     "top_x",          -240,240, 0) \
    X(POS_TOP_Y,     "top_y",          -272,272, 0) \
    X(POS_BOT_X,     "bottom_x",       -240,240, 0) \
    X(POS_BOT_Y,     "bottom_y",       -272,272, 0) \
    X(SEC_ALPHA,     "second_alpha",   10,  100, 100) \
    X(HIDE_TOP,      "hide_top",       0,   1,   0) \
    X(HIDE_BOT,      "hide_bottom",    0,   1,   0) \
    X(SCALE_MODE,    "scale_mode",     0,   4,   1)   /* 1 = Full Screen (v6.47 look) */ \
    X(SCALE_W,       "scale_w",        50,  200, 100) \
    X(SCALE_H,       "scale_h",        50,  200, 100) \
    X(SCALE_ALL,     "scale_all",      50,  200, 100) \
    X(OFF_X,         "offset_x",       -240,240, 0) \
    X(OFF_Y,         "offset_y",       -272,272, 0) \
    X(ROTATION,      "rotation",       0,   3,   0) \
    X(CROP_L,        "crop_left",      0,   96,  0) \
    X(CROP_R,        "crop_right",     0,   96,  0) \
    X(CROP_T,        "crop_top",       0,   96,  0) \
    X(CROP_B,        "crop_bottom",    0,   96,  0) \
    X(INT_RES,       "internal_res",   0,   3,   0) \
    X(FPS_LIMIT,     "fps_limit",      0,   3,   0)   /* off,30,20,15 */ \
    X(PERF_PROFILE,  "perf_profile",   0,   2,   1) \
    X(QUALITY,       "quality",        0,   3,   1) \
    X(EXTRAS,        "extra_effects",  0,   1,   1) \
    X(DIAG_RATE,     "diag_rate",      0,   2,   1)   /* 1,2,4 Hz */ \
    X(FRAMESKIP,     "frameskip",      0,   4,   0)   /* 0=auto, 1..4 = fixed 0..3 */ \
    X(FILTER,        "texture_filter", 0,   1,   0) \
    X(BRIGHTNESS,    "brightness",     -50, 50,  0) \
    X(MAP_A,         "map_a",          0, 0xFFFF, 0x4000) /* PSP_CTRL_CROSS    */ \
    X(MAP_B,         "map_b",          0, 0xFFFF, 0x2000) /* PSP_CTRL_CIRCLE   */ \
    X(MAP_X,         "map_x",          0, 0xFFFF, 0x1000) /* PSP_CTRL_TRIANGLE */ \
    X(MAP_Y,         "map_y",          0, 0xFFFF, 0x8000) /* PSP_CTRL_SQUARE   */ \
    X(MAP_L,         "map_l",          0, 0xFFFF, 0x0100) /* PSP_CTRL_LTRIGGER */ \
    X(MAP_R,         "map_r",          0, 0xFFFF, 0x0200) /* PSP_CTRL_RTRIGGER */ \
    X(MAP_START,     "map_start",      0, 0xFFFF, 0x0008) \
    X(MAP_SELECT,    "map_select",     0, 0xFFFF, 0x0001) \
    X(MAP_UP,        "map_up",         0, 0xFFFF, 0x0010) \
    X(MAP_RIGHT,     "map_right",      0, 0xFFFF, 0x0020) \
    X(MAP_DOWN,      "map_down",       0, 0xFFFF, 0x0040) \
    X(MAP_LEFT,      "map_left",       0, 0xFFFF, 0x0080) \
    X(ANALOG_MODE,   "analog_mode",    0,   2,   0)   /* 0 touch pointer, 1 D-pad, 2 off */ \
    X(ANALOG_SENS,   "analog_sens",    25,  200, 100) \
    X(ANALOG_DEAD,   "analog_deadzone",5,   60,  25) \
    X(HUD_HOTKEY,    "hud_hotkey",     0,   4,   1)   /* off, Sel+Down/Up/Left/Right */ \
    X(VOL_MASTER,    "volume_master",  0,   100, 100) \
    X(MUTE,          "mute",           0,   1,   0) \
    X(HUD_ON,        "hud_on",         0,   1,   0) \
    X(HUD_ALPHA,     "hud_opacity",    20,  100, 80) \
    X(HUD_SIZE,      "hud_size",       0,   1,   0) \
    X(HUD_POS,       "hud_position",   0,   3,   0) \
    X(HUD_MODE,      "hud_mode",       0,   1,   0) \
    X(JIT_ALL,       "jit",            0,   1,   0) \
    X(JIT9,          "jit_arm9",       0,   1,   0) \
    X(JIT7,          "jit_arm7",       0,   1,   0) \
    X(CPU_CLOCK,     "cpu_clock",      0,   5,   0)   /* 333,222,266,366,400,444 MHz - opt-in, 333 = unchanged */ \
    X(AU_PREBUF,     "audio_prebuffer",0,   2,   0)   /* extra blocks buffered before playback resumes after an underrun: 0,2,4 */ \
    X(MONO,          "mono",           0,   1,   0) \
    X(TURBO_A,       "turbo_a",        0,   1,   0) \
    X(TURBO_B,       "turbo_b",        0,   1,   0) \
    X(FF_SPEED,      "ff_speed",       0,   2,   1)   /* fast-forward 2x,3x,4x */ \
    X(HK_STATES,     "state_hotkeys",  0,   1,   1)   /* Select+Square/Triangle quick save/load */ \
    X(HK_SHOT,       "shot_hotkey",    0,   1,   1)   /* Select+Circle = screenshot */ \
    X(AUTO_RESUME,   "auto_resume",    0,   1,   0)   /* quick-save on exit, continue on start */ \
    X(LOWBAT_SAVE,   "lowbat_save",    0,   1,   1) \
    X(LOG_MODE,      "log_mode",       0,   2,   0)   /* full, short, off */ \
    X(HUD_CLOCK,     "hud_clock",      0,   1,   0) \
    X(LAST_PROFILE,  "last_profile",   0,   3,   0)

enum {
#define X(id, key, mn, mx, df) CFG_##id,
    DSCFG_LIST(X)
#undef X
    CFG_COUNT
};

enum { DS_SCR_TOP, DS_SCR_BOTTOM, DS_SCR_BOTH, DS_SCR_TOP_MINI, DS_SCR_BOT_MINI,
       DS_SCR_VERTICAL, DS_SCR_HORIZONTAL, DS_SCR_CUSTOM, DS_SCR_AUTO };
enum { DS_SC_ORIGINAL, DS_SC_FULL, DS_SC_KEEP, DS_SC_FIT, DS_SC_CUSTOM };

typedef struct { int v[CFG_COUNT]; } DsConfig;

#define DSCFG_PATH     "ms0:/PSP/GAME/DSRun/config.ini"
#define DSCFG_PROFILE_FMT "ms0:/PSP/GAME/DSRun/profile%d.ini"

extern const char *const dscfg_key[CFG_COUNT];
extern const int dscfg_min[CFG_COUNT], dscfg_max[CFG_COUNT], dscfg_def[CFG_COUNT];

void dscfg_defaults(DsConfig *c);
void dscfg_clamp(DsConfig *c);                 // forces every value into range, fixes the button map
void dscfg_default_map(DsConfig *c);
// Presets touch only picture/performance keys (never controls, sound, JIT or paths): 0 Sonic Rush Default, 1 Performance, 2 Graphics.
void dscfg_apply_preset(DsConfig *c, int preset);           // restores only the button mapping
// Returns 0 = loaded cleanly, 1 = file missing (defaults), 2 = file had bad/unknown lines (the good
// lines were applied, the rest ignored). The config is ALWAYS left valid.
int  dscfg_load(DsConfig *c, const char *path);
int  dscfg_save(const DsConfig *c, const char *path);   // writes to path.tmp then renames; 0 = ok
// Number of valid, distinct single-button PSP masks accepted for the remap table.
int  dscfg_is_pad_button(int mask);
#endif
