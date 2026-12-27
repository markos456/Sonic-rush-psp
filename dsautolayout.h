// v6.40: automatic screen-layout state machine. Shared between the PSP build
// (main_psp.c) and the host test runner (host_runner.c) so the exact same
// logic is validated on the host against the real ROM before shipping.
//
// The user request ("когда начинается уровень — одним экраном, а в меню — 2"):
//
//   MENU  (title, level select, pause, cutscenes without 3D)
//           -> TWO DS screens side by side;
//   LEVEL (the moment the first 3D frame is rendered)
//           -> ONE screen, stretched to the full PSP resolution;
//   while the level runs, WHICH screen is shown follows the gameplay focus
//   (the existing auto-focus votes), i.e. when the game "descends" to the
//   other DS screen the full-res view swaps there.
//
// Signals:
//   * new3d > 0 — at least one freshly rendered 3D frame since the previous
//     step (Sonic Rush renders its gameplay screen with the 3D engine);
//   * otherwise menu_time_us accumulates REAL wall-clock time. Real time is
//     deliberate: loading screens and menus last seconds of wall-clock time
//     no matter how slow the emulator runs, and short 3D gaps inside a level
//     (doors, pauses) must not flip the layout;
//   * vote_b — activity of the second engine (decayed). The machine only
//     enters MENU when that screen is actually drawing something, so a
//     completely frozen gameplay frame (goal screen, crash-like stalls) keeps
//     the single-screen view.
#pragma once
#include <stdint.h>

#define DS_AUTOLAYOUT_MENU_US   4000000ull  // 4 s of real time without 3D -> menu
#define DS_AUTOLAYOUT_MIN_VOTE_B 3.0        // other engine must be actively drawing

typedef struct {
    int in_level;          // 0 = MENU (two screens), 1 = LEVEL (one screen)
    uint64_t menu_time_us; // real microseconds since the last rendered 3D frame
} DsAutoLayoutState;

// Returns 1 = entered LEVEL (single screen), 2 = entered MENU (two screens),
// 0 = no change. *layout / *focus are updated in place when a switch happens.
static inline int ds_auto_layout_step(DsAutoLayoutState *st, int enabled,
                                      int new3d, uint64_t frame_time_us,
                                      double vote_b, int *layout, int *focus) {
    if (!enabled) return 0;
    if (new3d > 0) {
        st->menu_time_us = 0;
        if (st->in_level) return 0;
        st->in_level = 1;
        if (layout) *layout = 0;   // one screen, stretched to full PSP resolution
        if (focus)  *focus = 0;    // the 3D output is engine A BG0
        return 1;
    }
    st->menu_time_us += frame_time_us;
    if (st->in_level && st->menu_time_us >= DS_AUTOLAYOUT_MENU_US &&
        vote_b > DS_AUTOLAYOUT_MIN_VOTE_B) {
        st->in_level = 0;
        if (layout) *layout = 2;   // two screens side by side (menu view)
        return 2;
    }
    return 0;
}
