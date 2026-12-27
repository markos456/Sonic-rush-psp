// DS Runner v6.48 — Quick Menu ("Control Center") and HUD. Draws into CPU canvases (ABGR-4444);
// main_psp.c uploads the canvas as a texture and blends it over the game. No PSP dependencies here:
// the menu logic and the drawing are verified on the host (ui_test renders the pages to images).
#ifndef DSUI_H
#define DSUI_H
#include <stdint.h>
#include "dsconfig.h"

typedef struct { uint16_t *px; int w, h, pitch; } UiCanvas;

// PSP pad bits (same values as PSP_CTRL_*, duplicated so this file stays host-buildable)
#define UI_PAD_SELECT   0x000001
#define UI_PAD_START    0x000008
#define UI_PAD_UP       0x000010
#define UI_PAD_RIGHT    0x000020
#define UI_PAD_DOWN     0x000040
#define UI_PAD_LEFT     0x000080
#define UI_PAD_LTRIGGER 0x000100
#define UI_PAD_RTRIGGER 0x000200
#define UI_PAD_TRIANGLE 0x001000
#define UI_PAD_CIRCLE   0x002000
#define UI_PAD_CROSS    0x004000
#define UI_PAD_SQUARE   0x008000
#define UI_PAD_REMAPPABLE 0xF3F9 /* every button that can be assigned in the remap table */

// ---- canvas primitives ----
uint16_t ui_rgba(int r, int g, int b, int a);
void ui_clear(UiCanvas *c, uint16_t col);
void ui_rect(UiCanvas *c, int x, int y, int w, int h, uint16_t col);
void ui_vgrad(UiCanvas *c, int x, int y, int w, int h, int r0, int g0, int b0, int r1, int g1, int b1, int a);
void ui_frame(UiCanvas *c, int x, int y, int w, int h, uint16_t col);
void ui_text(UiCanvas *c, int x, int y, const char *s, uint16_t col, int scale);
int  ui_text_w(const char *s, int scale);
const char *ui_pad_name(int mask);

// ---- live data pushed by main every frame while the menu is open ----
typedef struct {
    int jit_available, jit9_active, jit7_active;
    int au_fill_pct, au_dropped, au_underruns;
    int fps;
    // v6.48 extensions (filled by main_psp.c while the menu is open)
    char slot_txt[9][30]; int slot_used[9];      // [0] = quick slot, [1..8] = numbered slots
    int  n_mod;  char mod_txt[8][30];
    int  n_plug; char plug_txt[8][30];
    char batt_txt[16], play_txt[16];
} UiLive;

enum { UI_ACT_NONE = 0, UI_ACT_RESUME, UI_ACT_SAVE_CFG, UI_ACT_LOAD_CFG, UI_ACT_RESET_CFG, UI_ACT_RESTART, UI_ACT_EXIT,
       UI_ACT_QSAVE, UI_ACT_QLOAD, UI_ACT_SHOT, UI_ACT_CHECK_CFG, UI_ACT_HUD_RESET, UI_ACT_MODS_RELOAD, UI_ACT_PLUGS_RELOAD,
       UI_ACT_PROFILE_SAVE = 100,   /* +slot 1..3 */
       UI_ACT_PROFILE_LOAD = 200,   /* +slot 1..3 */
       UI_ACT_PRESET = 320,         /* +0..2: Sonic Rush Default / Performance / Graphics */
       UI_ACT_PROFILE_DEL = 340,    /* +slot 1..3 */
       UI_ACT_SLOT_SAVE = 360,      /* +slot 1..8 */
       UI_ACT_SLOT_LOAD = 380,      /* +slot 1..8 */
       UI_ACT_SLOT_DEL = 400,       /* +slot 1..8 */
       UI_ACT_MOD_TOGGLE = 420,     /* +index 1..8 */
       UI_ACT_PLUG_TOGGLE = 440 };  /* +index 1..8 */

#define UI_NPAGES 15
void ui_set_theme(int ar, int ag, int ab, int pr, int pg, int pb);   // accent + panel colour (from a mod); ar<0 = back to the default

typedef struct {
    int open;
    int focus;                 // 0 = section list, 1 = item list
    int page;                  // selected section
    int sel[16], scroll[16];
    float cur_y;               // smoothed cursor y
    int confirm_act, confirm_age;
    int capture, capture_age;  // remap capture: item index or -1
    char msg[72]; int msg_ttl;
    int rep_dir, rep_cnt;      // hold-to-repeat
    int cfg_changed;           // set when any setting changed (main saves/applies)
    int anim;                  // frame counter
} UiMenu;

void ui_menu_init(UiMenu *m);
void ui_menu_open(UiMenu *m);
void ui_menu_close(UiMenu *m);
void ui_menu_message(UiMenu *m, const char *text);
// Feed one frame of input (pressed = newly pressed this frame, held = currently held PSP bits).
// Returns a UI_ACT_* code for things main must do (file I/O, restart, exit...).
int  ui_menu_input(UiMenu *m, DsConfig *cfg, unsigned pressed, unsigned held, const UiLive *live);
void ui_menu_draw(UiMenu *m, const DsConfig *cfg, const UiLive *live, UiCanvas *c);

// ---- HUD ----
typedef struct {
    int fps, fps_avg, fps_min;
    int a9_pct, a7_pct, p2d_pct, p3d_pct;     // share of the emulated-frame wall time
    unsigned verts, polys, cmds;              // per frame (3D engine)
    unsigned mem_free_kb, mem_max_kb;
    int au_fill_pct; unsigned au_dropped, au_underruns;
    unsigned frames_skipped, frame;
    int frameskip;
    unsigned ms10_cpu, ms10_3d, ms10_sync, ms10_2d, ms10_gu, ms10_wait;   // ms*10 per frame
    unsigned max_ms_emu, max_ms_2d, max_ms_log, max_ms_sram;
    int jit9, jit7;
    unsigned freezes_warn, freezes_serious, freezes_crit;
    int batt_pct; char clock_txt[8];          // shown when hud_clock is on
} UiHud;
// Draws the HUD into a 256x128 canvas; returns the used height in pixels (so main can crop the quad).
int ui_hud_draw(const UiHud *h, const DsConfig *cfg, UiCanvas *c);
#endif
