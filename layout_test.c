// Host test for dsconfig + dslayout (make layouttest)
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "dsconfig.h"
#include "dslayout.h"
static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)
static void bbox(const DsQuad *q, float *x0, float *y0, float *x1, float *y1) {
    *x0 = *x1 = q->x[0]; *y0 = *y1 = q->y[0];
    for (int i = 1; i < 4; i++) { if (q->x[i] < *x0) *x0 = q->x[i]; if (q->x[i] > *x1) *x1 = q->x[i];
                                  if (q->y[i] < *y0) *y0 = q->y[i]; if (q->y[i] > *y1) *y1 = q->y[i]; }
}
int main(void) {
    DsConfig c; DsLayout L; float a, b, d, e;
    dscfg_defaults(&c);
    // 1) the default must reproduce v6.47: engine A stretched over the full 480x272, nothing else
    dslayout_compute(&c, &L);
    CHECK(L.n == 1 && L.q[0].tex == 0, "default: one quad of engine A");
    bbox(&L.q[0], &a, &b, &d, &e);
    CHECK(a == 0 && b == 0 && d == 480 && e == 272, "default rect %g %g %g %g", a, b, d, e);
    CHECK(L.q[0].u0 == 0 && L.q[0].u1 == 256 && L.q[0].v0 == 0 && L.q[0].v1 == 192, "default uv");
    CHECK(L.need[0] == 1 && L.need[1] == 0, "default need flags");
    // 2) keep aspect: 363x272 centred
    c.v[CFG_SCALE_MODE] = DS_SC_KEEP; dslayout_compute(&c, &L); bbox(&L.q[0], &a, &b, &d, &e);
    CHECK(fabsf((d - a) - 363) <= 1 && e - b == 272, "keep aspect %g x %g", d - a, e - b);
    CHECK(fabsf((a + d) / 2 - 240) <= 1, "keep aspect centred");
    // 3) original = 256x192 centred
    c.v[CFG_SCALE_MODE] = DS_SC_ORIGINAL; dslayout_compute(&c, &L); bbox(&L.q[0], &a, &b, &d, &e);
    CHECK(d - a == 256 && e - b == 192, "original");
    // 4) bottom screen only -> engine B; swap -> engine A
    c.v[CFG_SCREEN_MODE] = DS_SCR_BOTTOM; dslayout_compute(&c, &L);
    CHECK(L.n == 1 && L.q[0].tex == 1 && L.need[1] && !L.need[0], "bottom only");
    c.v[CFG_SWAP] = 1; dslayout_compute(&c, &L); CHECK(L.q[0].tex == 0, "swap");
    c.v[CFG_SWAP] = 0;
    // 5) both screens, each fits into its half and never overlap
    c.v[CFG_SCREEN_MODE] = DS_SCR_HORIZONTAL; c.v[CFG_SCALE_MODE] = DS_SC_KEEP; dslayout_compute(&c, &L);
    CHECK(L.n == 2 && L.need[0] && L.need[1], "horizontal both");
    { float a0,b0,d0,e0,a1,b1,d1,e1; bbox(&L.q[0],&a0,&b0,&d0,&e0); bbox(&L.q[1],&a1,&b1,&d1,&e1);
      CHECK(d0 <= a1, "no overlap %g %g", d0, a1); CHECK(a0 >= 0 && d1 <= 480, "inside the screen"); }
    c.v[CFG_SCREEN_MODE] = DS_SCR_VERTICAL; dslayout_compute(&c, &L);
    { float a0,b0,d0,e0,a1,b1,d1,e1; bbox(&L.q[0],&a0,&b0,&d0,&e0); bbox(&L.q[1],&a1,&b1,&d1,&e1);
      CHECK(e0 <= b1 && b0 >= 0 && e1 <= 272, "vertical stacked %g %g %g", e0, b1, e1); }
    // 6) mini screen: main full + small translucent one in the corner
    c.v[CFG_SCREEN_MODE] = DS_SCR_TOP_MINI; c.v[CFG_SEC_ALPHA] = 50; dslayout_compute(&c, &L);
    CHECK(L.n == 2 && L.q[0].tex == 0 && L.q[1].tex == 1 && L.q[1].alpha == 127, "mini alpha %d", L.q[1].alpha);
    { float a1,b1,d1,e1; bbox(&L.q[1],&a1,&b1,&d1,&e1); CHECK(d1 <= 480 && e1 <= 272 && (d1-a1) < 170, "mini size %g", d1 - a1);
      CHECK(fabsf((d1-a1)/(e1-b1) - 4.0f/3.0f) < 0.05f, "mini keeps 4:3"); }
    c.v[CFG_SCREEN_MODE] = DS_SCR_BOT_MINI; dslayout_compute(&c, &L); CHECK(L.q[0].tex == 1 && L.q[1].tex == 0, "bottom + mini top");
    // 7) hide
    c.v[CFG_SCREEN_MODE] = DS_SCR_HORIZONTAL; c.v[CFG_HIDE_TOP] = 1; dslayout_compute(&c, &L);
    CHECK(L.n == 1 && L.q[0].tex == 1 && !L.need[0], "hide top"); c.v[CFG_HIDE_TOP] = 0;
    // 8) rotation: 90 deg of the fullscreen quad still lands inside 480x272 for keep-aspect single screen
    dscfg_defaults(&c); c.v[CFG_SCALE_MODE] = DS_SC_KEEP;
    for (int r = 0; r < 4; r++) {
        c.v[CFG_ROTATION] = r; dslayout_compute(&c, &L); bbox(&L.q[0], &a, &b, &d, &e);
        CHECK(a >= 0 && b >= 0 && d <= 480 && e <= 272, "rot %d inside: %g %g %g %g", r, a, b, d, e);
        if (r & 1) CHECK((e - b) == 272 - 0 || (d - a) <= 272, "rot %d is tall: w=%g", r, d - a);
        CHECK(fabsf((a + d) / 2 - 240) <= 1 && fabsf((b + e) / 2 - 136) <= 1, "rot %d centred", r);
    }
    // 90 deg clockwise: top-left texel corner goes to the top-right of the screen
    c.v[CFG_ROTATION] = 1; dslayout_compute(&c, &L);
    CHECK(L.q[0].x[0] > 240 && L.q[0].y[0] < 136, "rot90: TL -> top-right (%g,%g)", L.q[0].x[0], L.q[0].y[0]);
    c.v[CFG_ROTATION] = 2; dslayout_compute(&c, &L);
    CHECK(L.q[0].x[0] > 240 && L.q[0].y[0] > 136, "rot180: TL -> bottom-right");
    // 9) crop changes UV and keeps a valid rect
    dscfg_defaults(&c); c.v[CFG_CROP_L] = 16; c.v[CFG_CROP_B] = 8; dslayout_compute(&c, &L);
    CHECK(L.q[0].u0 == 16 && L.q[0].v1 == 184, "crop uv");
    // 10) global scale + offset
    dscfg_defaults(&c); c.v[CFG_SCALE_ALL] = 50; c.v[CFG_OFF_X] = 10; dslayout_compute(&c, &L); bbox(&L.q[0], &a, &b, &d, &e);
    CHECK(d - a == 240 && e - b == 136 && a == 130, "scale/offset %g %g %g", a, d - a, e - b);
    // 11) config: clamp, bad file, round trip
    dscfg_defaults(&c); c.v[CFG_SCALE_ALL] = 9999; c.v[CFG_MAP_A] = 0x1234; c.v[CFG_CROP_L] = 96; c.v[CFG_CROP_R] = 96; c.v[CFG_CROP_T] = 96; c.v[CFG_CROP_B] = 96;
    dscfg_clamp(&c); CHECK(c.v[CFG_SCALE_ALL] == 200, "clamp"); CHECK(c.v[CFG_MAP_A] == 0x4000, "invalid map reset");
    CHECK(c.v[CFG_CROP_L] + c.v[CFG_CROP_R] <= 192 && c.v[CFG_CROP_T] + c.v[CFG_CROP_B] <= 144, "crop guard");
    FILE *f = fopen("/tmp/bad.ini", "w"); fputs("garbage line\nscale_all=abc\nscreen_mode=3\nrotation=77\nunknown=1\nmap_a=0x2000\nmap_b=0x2000\n", f); fclose(f);
    CHECK(dscfg_load(&c, "/tmp/bad.ini") == 2, "bad file flagged");
    CHECK(c.v[CFG_SCREEN_MODE] == 3, "good line applied"); CHECK(c.v[CFG_ROTATION] == 0, "out-of-range ignored");
    CHECK(c.v[CFG_MAP_A] == 0x4000 && c.v[CFG_MAP_B] == 0x2000, "duplicate map entries rejected -> defaults");
    CHECK(dscfg_load(&c, "/tmp/does_not_exist.ini") == 1 && c.v[CFG_SCREEN_MODE] == DS_SCR_TOP, "missing file -> defaults (top screen, v6.47 look)");
    dscfg_defaults(&c); c.v[CFG_BRIGHTNESS] = -12; c.v[CFG_MAP_A] = 0x2000; c.v[CFG_MAP_B] = 0x4000; c.v[CFG_HUD_POS] = 2;
    CHECK(dscfg_save(&c, "/tmp/rt.ini") == 0, "save");
    DsConfig d2; CHECK(dscfg_load(&d2, "/tmp/rt.ini") == 0, "reload clean"); CHECK(memcmp(&c, &d2, sizeof c) == 0, "round trip identical");
    FILE *g = fopen("/tmp/empty.ini", "w"); fclose(g); CHECK(dscfg_load(&c, "/tmp/empty.ini") == 0, "empty file ok");
    printf(fails ? "layout_test: %d FAILED\n" : "layout_test: PASS\n", fails);
    return fails != 0;
}
