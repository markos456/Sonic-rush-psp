// v6.46 regression test: OBJ rotation/scale parameters.
//
// History of the bug this pins down:
//   * up to v6.44 the parameters were read as (int8_t)(val & 0xFF) at
//     OAM[rotidx*4+3..6] — wrong width AND wrong offset: scale 1.0 (0x0100)
//     collapsed to 0.0 and every affine sprite smeared across its bounding
//     box ("moving 2D sprites stretch").
//   * v6.45 widened the read to the full signed 16 bits but KEPT the wrong
//     offset, so PB/PC/PD became attr0/attr1/attr2 of the NEXT sprite
//     (x + size bits = values in the thousands): the screen->texture
//     transform threw every texel out of range and each affine sprite
//     collapsed to a single pixel ("dots instead of moving textures").
//   * fixed mapping reads PA..PD from ATTR3 of four consecutive OBJ entries:
//     OAM[k*16+3], +7, +11, +15 (GBATEK OAM rotation/scaling parameters).
//
// This test places the parameter group so that the buggy offsets would read
// realistic sprite attributes (attr1 with size bits = 0x4000+) and asserts
// the exact pixel output.
#include "ds2d.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int fails;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } } while (0)

static int count_red(const uint16_t *line) {
    int n = 0;
    for (int x = 0; x < DS_W; x++) if ((line[x] & 0x7FFF) == 0x001F) n++;
    return n;
}

int main(void) {
    static uint8_t objv[256 * 1024];
    static uint16_t objpal[256];
    static uint16_t bgpal[256];
    static uint16_t oam[512];
    static uint16_t line[DS_W];

    Ds2dEngine e; memset(&e, 0, sizeof e);
    e.dispcnt = DISP_MODE_NORMAL | DISP_OBJ | DISP_OBJ_1D | DISP_OBJ_BOUND(1);
    e.bg_pal = bgpal;                  // backdrop colour 0 = black
    e.obj_pal = objpal;
    e.obj_vram = objv; e.obj_vram_mask = sizeof objv - 1;
    e.oam = oam;

    objpal[1] = 0x001F;                 // colour 1 = red
    memset(objv + 64, 1, 64);           // 1D tile 1 (8bpp = 64 bytes) = solid red
    // tile 0 stays all-zero (transparent) — it backs the "attr" sprites below

    // --- sprite 10: 8x8, 8bpp, rotation/scaling ON, parameter group 5 ---
    oam[40] = (uint16_t)(10 | 0x100 | (1u << 13));   // attr0: y=10, rot on, 8bpp
    oam[41] = (uint16_t)(20 | (5u << 9));            // attr1: x=20, rot group 5
    oam[42] = 1;                                     // attr2: tile 1, pal 0

    // --- rotation group 5: ATTR3 of OBJ 20, 21, 22 and 23 ---
    oam[5 * 16 + 3]  = 0x0100;          // PA = +1.0
    oam[5 * 16 + 7]  = 0x0000;          // PB = 0
    oam[5 * 16 + 11] = 0x0000;          // PC = 0
    oam[5 * 16 + 15] = 0x0100;          // PD = +1.0 (identity matrix)

    // Plausible neighboring sprite attributes must not be used as matrix terms.
    oam[5 * 16 + 4] = 0x0005;
    oam[5 * 16 + 5] = 0x4040;
    oam[5 * 16 + 6] = 0x0002;

    int total = 0;
    for (int y = 0; y < DS_H; y++) { ds2d_render_scanline(&e, y, line); total += count_red(line); }
    CHECK(total == 64, "identity matrix: full 8x8 sprite drawn (64 px, nothing else on screen)");

    ds2d_render_scanline(&e, 10, line);
    CHECK(count_red(line) == 8, "row 10: 8 pixels");
    CHECK((line[20] & 0x7FFF) == 0x001F && (line[27] & 0x7FFF) == 0x001F, "row 10: columns 20..27");
    CHECK((line[19] & 0x7FFF) != 0x001F && (line[28] & 0x7FFF) != 0x001F, "row 10: nothing outside x 20..27");
    ds2d_render_scanline(&e, 17, line);
    CHECK(count_red(line) == 8, "row 17: still inside the sprite");
    ds2d_render_scanline(&e, 18, line);
    CHECK(count_red(line) == 0, "row 18: below the sprite");

    // --- shrink to half size: PA=PD=2.0 (0x0200; the matrix maps screen->texture,
    // so a factor of 2 shrinks the drawn sprite to 4x4 output pixels) ---
    oam[5 * 16 + 3] = 0x0200; oam[5 * 16 + 15] = 0x0200;
    total = 0;
    for (int y = 10; y <= 17; y++) { ds2d_render_scanline(&e, y, line); total += count_red(line); }
    CHECK(total == 16, "shrink (matrix 2.0): 4x4 pixels total");
    ds2d_render_scanline(&e, 12, line);
    CHECK(count_red(line) == 4, "shrink row 12: 4 pixels");
    CHECK((line[22] & 0x7FFF) == 0x001F && (line[25] & 0x7FFF) == 0x001F, "shrink row 12: columns 22..25");
    ds2d_render_scanline(&e, 11, line);
    CHECK(count_red(line) == 0, "shrink: row 11 empty");

    // --- 90-degree rotation: PA=0, PB=1.0, PC=-1.0, PD=0 ---
    oam[5 * 16 + 3] = 0x0000; oam[5 * 16 + 7] = 0x0100; oam[5 * 16 + 11] = (uint16_t)-0x0100; oam[5 * 16 + 15] = 0x0000;
    total = 0;
    int rmin = -1, rmax = -1;
    for (int y = 0; y < DS_H; y++) {
        ds2d_render_scanline(&e, y, line);
        int n = count_red(line);
        if (n) { if (rmin < 0) rmin = y; rmax = y; }
        total += n;
    }
    // screen column px maps to texel row 8-px: px=0 falls on texel row 8,
    // outside [0,8) — the same one-texel boundary clip the hardware formula
    // produces, hence 7 columns x 8 rows = 56, not 64.
    printf("debug: rotation total=%d rows %d..%d\n", total, rmin, rmax);
    CHECK(total == 56 && rmin == 10 && rmax == 17, "rotation 90 degrees: full sprite region (56 px, rows 10..17)");

    if (fails) { printf("ds2d_affine_test: FAILED (%d)\n", fails); return 1; }
    printf("ds2d_affine_test: all checks passed\n");
    return 0;
}
