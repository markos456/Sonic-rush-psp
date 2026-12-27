// v6.34 regression test: extended palettes (BG text 8bpp, OBJ 256-colour) and VRAM bank mapping.
#include "dsmem.h"
#include "ds2d.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int fails;
static const uint16_t io_off[9] = {0x240,0x241,0x242,0x243,0x244,0x245,0x246,0x248,0x249};
static void vc(DsMem *m, int bank, uint8_t v) { dsmem_w8(m, 0x04000000u + io_off[bank], v); }
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } } while (0)

int main(void) {
    static DsMem m;
    memset(&m, 0, sizeof m);
    dsmem_init(&m);

    // ---- mapping checks (rebuild_map via vramcnt) ----
    // E -> BG ext palette A (MST 4): all four slots point into bank E storage
    vc(&m, 4, 0x84); 
    CHECK(m.ea.bg_ext_slot[0] && m.ea.bg_ext_slot[3], "bank E MST4 maps BG ext slots 0..3");
    CHECK((const uint8_t *)m.ea.bg_ext_slot[2] - (const uint8_t *)m.ea.bg_ext_slot[0] == 0x4000, "slot stride 8 KB");
    // G with OFS 1 -> slots 2,3
    vc(&m, 4, 0); vc(&m, 6, 0x8C); 
    CHECK(!m.ea.bg_ext_slot[0] && m.ea.bg_ext_slot[2] && m.ea.bg_ext_slot[3], "bank G OFS1 MST4 maps slots 2-3");
    // F MST 5 -> OBJ ext palette A
    vc(&m, 6, 0); vc(&m, 5, 0x85); 
    CHECK(m.ea.obj_ext_pal != 0, "bank F MST5 maps OBJ ext palette A");
    // H MST 2 -> BG ext B ; I MST 3 -> OBJ ext B
    vc(&m, 5, 0); vc(&m, 7, 0x82); vc(&m, 8, 0x83); 
    CHECK(m.eb.bg_ext_slot[0] && m.eb.obj_ext_pal, "banks H/I map engine B ext palettes");
    CHECK(!m.ea.bg_ext_slot[0] && !m.ea.obj_ext_pal, "engine A untouched by H/I");

    // ---- render check: 8bpp text BG, palette number 0 and 3 from the ext palette ----
    vc(&m, 4, 0x84); vc(&m, 7, 0); vc(&m, 8, 0);
        
    uint16_t *pal = (uint16_t *)m.ea.bg_ext_slot[0];       // slot 0 = BG0
    pal[0 * 256 + 1] = 0x001F;   // palette 0, colour 1 = red
    pal[3 * 256 + 1] = 0x03E0;   // palette 3, colour 1 = green
    static uint8_t bgv[512 * 1024], objv[256 * 1024];
    static uint16_t stdpal[256], objpal[256];
    // tile 1 = all colour 1 (8bpp), map entries: (0,0) tile1 pal0, (1,0) tile1 pal3
    memset(bgv + 0x4000 + 64, 1, 64);
    bgv[0x0000] = 1; bgv[0x0001] = 0x00;          // entry 0: tile 1, pal 0
    bgv[0x0002] = 1; bgv[0x0003] = 0x30;          // entry 1: tile 1, pal 3
    Ds2dEngine e; memset(&e, 0, sizeof e);
    e.dispcnt = DISP_MODE_NORMAL | DISP_BG0 | DISP_BG_EXTPAL;
    e.bgcnt[0] = (1u << 7) | (1u << 2);           // 8bpp, char base 1 (16 KB), screen base 0
    e.bg_pal = stdpal; e.obj_pal = objpal;
    e.bg_vram = bgv; e.bg_vram_mask = sizeof bgv - 1;
    e.obj_vram = objv; e.obj_vram_mask = sizeof objv - 1;
    memcpy(e.bg_ext_slot, m.ea.bg_ext_slot, sizeof e.bg_ext_slot);
    uint16_t line[DS_W];
    ds2d_render_scanline(&e, 0, line);
    CHECK((line[0] & 0x7FFF) == 0x001F, "BG text 8bpp ext palette 0 is used (was standard palette before)");
    CHECK((line[8] & 0x7FFF) == 0x03E0, "BG text 8bpp ext palette 3 is exact (was shifted by one before)");
    // ext palettes OFF -> standard palette
    e.dispcnt &= ~DISP_BG_EXTPAL; stdpal[1] = 0x7C00;
    ds2d_render_scanline(&e, 0, line);
    CHECK((line[0] & 0x7FFF) == 0x7C00, "DISPCNT bit 30 off -> standard palette");


    // ---- v6.35: extended / affine BG (mode 5, BG2) ----
    {
        static uint8_t v2[512 * 1024];
        static uint16_t pal2[256];
        pal2[1] = 0x001F; pal2[2] = 0x03E0;
        Ds2dEngine q; memset(&q, 0, sizeof q);
        q.bg_pal = pal2; q.obj_pal = objpal;
        q.bg_vram = v2; q.bg_vram_mask = sizeof v2 - 1;
        q.obj_vram = objv; q.obj_vram_mask = sizeof objv - 1;
        q.aff[0].pa = 256; q.aff[0].pd = 256;            // identity matrix
        q.dispcnt = DISP_MODE_NORMAL | DISP_BG2 | 5;      // BG mode 5: BG2 is extended
        // 16-bit tile map: screen base 0, char base 1 (16 KB), size 0 (128x128 = 16x16 tiles)
        q.bgcnt[2] = (1u << 2);
        memset(v2 + 0x4000 + 64, 1, 64);                  // tile 1 = solid colour 1 (8bpp)
        v2[0] = 1; v2[1] = 0;                             // map entry (0,0): tile 1
        uint16_t ln[DS_W];
        ds2d_render_scanline(&q, 7, ln);
        CHECK((ln[7] & 0x7FFF) == 0x001F, "ext BG: pixel (7,7) of tile (0,0) - no diagonal shear");
        CHECK((ln[8] & 0x7FFF) == 0, "ext BG: pixel (8,7) is outside the tile");
        ds2d_render_scanline(&q, 8, ln);
        CHECK((ln[0] & 0x7FFF) == 0, "ext BG: row 8 belongs to the next (empty) tile row");
        // hflip + vflip: entry with flips must still address the same 8x8 tile
        v2[0] = 1; v2[1] = 0x0C;
        ds2d_render_scanline(&q, 0, ln);
        CHECK((ln[0] & 0x7FFF) == 0x001F, "ext BG: flipped 16-bit entry draws");
        // 256-colour bitmap: bit7 = 1, size 1 (256x256), screen base 1 -> 16 KB
        memset(v2, 0, 0x8000);
        q.bgcnt[2] = (1u << 7) | (1u << 8) | (1u << 14);
        v2[0x4000 + 3 * 256 + 5] = 2;                     // pixel (5,3) = colour 2
        ds2d_render_scanline(&q, 3, ln);
        CHECK((ln[5] & 0x7FFF) == 0x03E0, "ext BG: 256-colour bitmap pixel");
        CHECK((ln[6] & 0x7FFF) == 0, "ext BG: bitmap neighbour is transparent");
        // direct-colour bitmap: bit7 = 1, bit2 = 1
        q.bgcnt[2] = (1u << 7) | (1u << 2) | (1u << 8) | (1u << 14);
        uint32_t o = 0x4000 + (3 * 256 + 9) * 2;
        v2[o] = 0x1F; v2[o + 1] = 0x80 | 0x7C;            // 0xFC1F: alpha bit + magenta
        ds2d_render_scanline(&q, 3, ln);
        CHECK(ln[9] == 0xFC1F, "ext BG: direct-colour bitmap pixel keeps colour");
        CHECK((ln[10] & 0x7FFF) == 0, "ext BG: direct-colour pixel without alpha bit is transparent (backdrop)");
        // mode 1: BG3 is affine (R), BG2 is a text layer; mode 4: BG2 = R, BG3 = E
        q.dispcnt = DISP_MODE_NORMAL | DISP_BG2 | 1;
        q.bgcnt[2] = 0; memset(v2, 0, 0x8000);
        ds2d_render_scanline(&q, 0, ln);                  // must not crash, text layer path
    }

    if (fails) { printf("%d extended-palette check(s) FAILED\n", fails); return 1; }
    printf("2D extended-palette regression tests passed.\n");
    return 0;
}
