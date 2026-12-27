// Host test for dsui: drives the menu with synthetic input and renders pages to PPM images.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "dsui.h"
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)
static uint16_t cv_px[512 * 512];
static uint16_t hud_px[256 * 128];
static DsConfig cfg; static UiMenu M; static UiLive live = { 1, 0, 0, 62, 128, 3, 57 };
static unsigned held_prev;
static int press(unsigned b) {                  // one-frame press then release
    int a = ui_menu_input(&M, &cfg, b, b, &live); held_prev = b;
    int a2 = ui_menu_input(&M, &cfg, 0, 0, &live);
    return a ? a : a2;
}
static void save_ppm(const char *name, UiCanvas *c, int w, int h, int game) {
    FILE *f = fopen(name, "wb"); fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        uint16_t p = c->px[y * c->pitch + x];
        int r = (p & 15) * 17, g = ((p >> 4) & 15) * 17, b = ((p >> 8) & 15) * 17, a = ((p >> 12) & 15) * 17;
        int br = game ? (60 + (x * 150 / w) ^ (y & 8 ? 20 : 0)) : 90, bg = game ? 120 + y * 80 / h : 110, bb = game ? 80 : 130;   // fake game picture
        unsigned char o[3] = { (unsigned char)((r * a + br * (255 - a)) / 255), (unsigned char)((g * a + bg * (255 - a)) / 255), (unsigned char)((b * a + bb * (255 - a)) / 255) };
        fwrite(o, 1, 3, f);
    }
    fclose(f);
}
int main(void) {
    UiCanvas cv = { cv_px, 480, 272, 512 };
    dscfg_defaults(&cfg); cfg.v[CFG_SCREEN_MODE] = 0; ui_menu_init(&M); ui_menu_open(&M);
    // --- navigation: section list -> screens page -> change screen mode (enum wraps) ---
    press(UI_PAD_CROSS); CHECK(M.focus == 1, "enter section");
    press(UI_PAD_RIGHT); CHECK(cfg.v[CFG_SCREEN_MODE] == 1, "mode +1 (got %d)", cfg.v[CFG_SCREEN_MODE]);
    press(UI_PAD_LEFT); press(UI_PAD_LEFT); CHECK(cfg.v[CFG_SCREEN_MODE] == 8, "enum wraps to Auto (got %d)", cfg.v[CFG_SCREEN_MODE]);
    cfg.v[CFG_SCREEN_MODE] = 0; cfg.v[CFG_SCALE_MODE] = DS_SC_FULL;
    press(UI_PAD_RIGHT); press(UI_PAD_RIGHT); press(UI_PAD_RIGHT);             // -> Top + mini bottom (3)
    CHECK(cfg.v[CFG_SCREEN_MODE] == 3 && cfg.v[CFG_SCALE_MODE] == DS_SC_KEEP, "two-screen layout switches Full->Keep Aspect");
    press(UI_PAD_DOWN); press(UI_PAD_RIGHT); CHECK(cfg.v[CFG_SWAP] == 1, "bool toggles");
    // --- INT items step + clamp ---
    press(UI_PAD_DOWN); for (int i = 0; i < 20; i++) press(UI_PAD_RIGHT); CHECK(cfg.v[CFG_SIZE_TOP] == 200, "int clamps at max (%d)", cfg.v[CFG_SIZE_TOP]);
    // --- hold-to-repeat accelerates ---
    int before = cfg.v[CFG_SIZE_TOP];
    for (int i = 0; i < 130; i++) ui_menu_input(&M, &cfg, i == 0 ? UI_PAD_LEFT : 0, UI_PAD_LEFT, &live);
    ui_menu_input(&M, &cfg, 0, 0, &live);
    CHECK(cfg.v[CFG_SIZE_TOP] < before - 20, "held left repeats (%d -> %d)", before, cfg.v[CFG_SIZE_TOP]);
    // --- Resolution page refuses a smaller internal buffer ---
    press(UI_PAD_CIRCLE); press(UI_PAD_DOWN); press(UI_PAD_DOWN); press(UI_PAD_CROSS);
    CHECK(M.page == 2 && M.focus == 1, "resolution page");
    press(UI_PAD_RIGHT); CHECK(cfg.v[CFG_INT_RES] == 0 && strstr(M.msg, "Refused"), "internal res refused: %s", M.msg);
    // --- Performance profile applies a bundle ---
    press(UI_PAD_CIRCLE); press(UI_PAD_DOWN); press(UI_PAD_CROSS); press(UI_PAD_RIGHT);
    CHECK(M.page == 3 && cfg.v[CFG_PERF_PROFILE] == 2 && cfg.v[CFG_FILTER] == 1 && cfg.v[CFG_QUALITY] == 3, "quality profile bundle");
    // --- remap capture with swap ---
    press(UI_PAD_CIRCLE); press(UI_PAD_DOWN); press(UI_PAD_DOWN); press(UI_PAD_CROSS);      // page 5 = Controls
    CHECK(M.page == 5 && M.focus == 1 && M.sel[5] == 0, "controls page (page=%d sel=%d)", M.page, M.sel[5]);
    press(UI_PAD_CROSS); CHECK(M.capture == 0, "capture armed");
    for (int i = 0; i < 8; i++) ui_menu_input(&M, &cfg, 0, 0, &live);                      // wait out the debounce
    ui_menu_input(&M, &cfg, UI_PAD_CIRCLE, UI_PAD_CIRCLE, &live);
    CHECK(cfg.v[CFG_MAP_A] == UI_PAD_CIRCLE && cfg.v[CFG_MAP_B] == UI_PAD_CROSS, "A<->B swapped: A=%X B=%X", cfg.v[CFG_MAP_A], cfg.v[CFG_MAP_B]);
    dscfg_clamp(&cfg); CHECK(cfg.v[CFG_MAP_A] == UI_PAD_CIRCLE, "swapped map survives clamp");
    press(UI_PAD_CROSS); for (int i = 0; i < 400; i++) ui_menu_input(&M, &cfg, 0, 0, &live); CHECK(M.capture == -1, "capture times out");
    // --- system page: confirm flow ---
    press(UI_PAD_CIRCLE); for (int i = 0; i < 9; i++) press(UI_PAD_DOWN); press(UI_PAD_CROSS);   // page 14 (System) after v6.48 added Slots/Mods/Plugins/Extras
    CHECK(M.page == 14, "system page"); 
    CHECK(press(UI_PAD_CROSS) == UI_ACT_RESUME, "Resume Game");
    press(UI_PAD_DOWN); press(UI_PAD_DOWN); press(UI_PAD_DOWN);   // Reset Settings
    CHECK(press(UI_PAD_CROSS) == UI_ACT_NONE && M.confirm_act, "reset asks for confirmation");
    for (int i = 0; i < 20; i++) ui_menu_input(&M, &cfg, 0, 0, &live);
    CHECK(ui_menu_input(&M, &cfg, UI_PAD_CIRCLE, UI_PAD_CIRCLE, &live) == UI_ACT_NONE && !M.confirm_act, "O cancels");
    press(UI_PAD_CROSS); int a = ui_menu_input(&M, &cfg, UI_PAD_CROSS, UI_PAD_CROSS, &live); CHECK(a == UI_ACT_NONE, "an immediate second X is ignored (debounce)");
    for (int i = 0; i < 20; i++) ui_menu_input(&M, &cfg, 0, 0, &live);
    CHECK(ui_menu_input(&M, &cfg, UI_PAD_CROSS, UI_PAD_CROSS, &live) == UI_ACT_RESET_CFG, "X confirms reset");
    ui_menu_input(&M, &cfg, 0, 0, &live);
    // "Return to DS Runner Menu" is not selectable
    for (int i = 0; i < 2; i++) press(UI_PAD_DOWN); CHECK(M.sel[14] == 6, "unavailable item skipped, Exit selected (%d)", M.sel[14]);
    CHECK(ui_menu_input(&M, &cfg, UI_PAD_START, UI_PAD_START, &live) == UI_ACT_RESUME, "START closes");

    // --- render every page ---
    dscfg_defaults(&cfg); cfg.v[CFG_HUD_ON] = 1;
    char name[64];
    for (int p = 0; p < 11; p++) {
        ui_menu_init(&M); ui_menu_open(&M); M.page = p; M.focus = 1; M.sel[p] = 0;
        if (p == 8) M.sel[p] = 2;
        for (int k = 0; k < 12; k++) ui_menu_draw(&M, &cfg, &live, &cv);
        snprintf(name, sizeof name, "/tmp/menu_%02d.ppm", p); save_ppm(name, &cv, 480, 272, 1);
    }
    // confirm dialog + capture overlay + an N/A footer
    ui_menu_init(&M); ui_menu_open(&M); M.page = 10; M.focus = 1; M.sel[14] = 4; ui_menu_input(&M, &cfg, UI_PAD_CROSS, UI_PAD_CROSS, &live);
    ui_menu_draw(&M, &cfg, &live, &cv); save_ppm("/tmp/menu_confirm.ppm", &cv, 480, 272, 1);
    ui_menu_init(&M); ui_menu_open(&M); M.page = 4; M.focus = 1; M.sel[4] = 2; ui_menu_draw(&M, &cfg, &live, &cv); save_ppm("/tmp/menu_na.ppm", &cv, 480, 272, 1);
    // HUD
    UiCanvas hc = { hud_px, 256, 128, 256 };
    UiHud h = { 58, 56, 41, 62, 12, 8, 11, 1234, 210, 4500, 18200, 17900, 70, 128, 3, 12, 12345, 1, 124, 12, 8, 21, 33, 5, 18, 0, 0, 2, 1, 0 };
    cfg.v[CFG_HUD_MODE] = 0; int hh = ui_hud_draw(&h, &cfg, &hc); CHECK(hh == 31, "compact HUD height %d", hh); save_ppm("/tmp/hud_compact.ppm", &hc, 256, hh, 0);
    cfg.v[CFG_HUD_MODE] = 1; hh = ui_hud_draw(&h, &cfg, &hc); CHECK(hh <= 128, "extended HUD fits the canvas (%d)", hh); save_ppm("/tmp/hud_ext.ppm", &hc, 256, hh, 0);
    printf(fails ? "ui_test: %d FAILED\n" : "ui_test: PASS\n", fails);
    return fails != 0;
}
