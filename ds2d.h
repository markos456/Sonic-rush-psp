// DS 2D engine (portable C). Renders one DS 2D engine (A or B) scanline by
// scanline into 256-pixel lines of DS-native 15-bit colour (|0x8000 = opaque),
// which is also PSP GU_PSM_5551. No game data, no platform dependencies.
//
// v5 adds: affine/extended BGs (BG2/BG3 in modes 1/2 + extended mode),
//   rotation/scaling sprites, master brightness, windows, alpha blending,
//   mosaic, extended palettes (slot 0..3 for BG, 0..15 for OBJ on engine A),
//   bitmap BG modes, and a dirty-rectangle friendly single-frame API.
#pragma once
#include <stdint.h>

#define DS_W 256
#define DS_H 192

#define DISP_BGMODE_MASK  0x7u
#define DISP_BG0_3D       (1u << 3)
#define DISP_OBJ_1D       (1u << 4)   // tile OBJ mapping: 1 = 1D, 0 = 2D
#define DISP_OBJ_BMP_1D   (1u << 5)   // bitmap OBJ mapping (engine A only)
#define DISP_OBJ_BMP_2D_128 (0u << 6) // bitmap OBJ 2D tile size (unused bit pattern slot)
#define DISP_BG0          (1u << 8)
#define DISP_BG1          (1u << 9)
#define DISP_BG2          (1u << 10)
#define DISP_BG3          (1u << 11)
#define DISP_OBJ          (1u << 12)
#define DISP_MODE_SHIFT   16          // 0 = off(white), 1 = normal, 2 = VRAM
#define DISP_MODE_NORMAL  (1u << DISP_MODE_SHIFT)
#define DISP_OBJ_BOUND(n) ((uint32_t)(n) << 20)  // 1D boundary: 32<<n bytes
#define DISP_BG_EXTPAL    (1u << 30)  // v6.34: BG extended palettes enabled
#define DISP_OBJ_EXTPAL   (1u << 31)  // v6.34: OBJ extended palettes enabled

// BGxCNT bits
#define BGCNT_PRIORITY_MASK 0x3
#define BGCNT_CHARBASE_SHIFT 2
#define BGCNT_CHARBASE_MASK 0xF
#define BGCNT_MOSAIC        (1u << 6)
#define BGCNT_8BPP          (1u << 7)
#define BGCNT_SCRBASE_SHIFT 8
#define BGCNT_SCRBASE_MASK  0x1F
#define BGCNT_OVERFLOW      (1u << 13)
#define BGCNT_SIZE_SHIFT    14
#define BGCNT_SIZE_MASK     0x3

typedef struct Ds2dAffine {
    int16_t  pa, pb, pc, pd;        // dx, dy, ddx, ddy (signed 8.8 fixed)
    int32_t  dx, dy;                // reference point, 20.8 signed (BG2/3 refpoint)
    int      enabled;
} Ds2dAffine;

typedef struct Ds2dWin {
    uint8_t  left[2], right[2];     // window 0/1 horizontal range (per scanline: left<=x<right)
    uint8_t  top[2], bottom[2];     // top/bottom in scanlines
    uint8_t  inwin[4];              // for win0/win1/obj/win-out: bit n = layer n inside the window
    uint8_t  win0_on, win1_on, objwin_on, winout_on;
} Ds2dWin;

typedef struct Ds2dBld {
    uint8_t  top[6];                // BG0..BG3,OBJ,3D that contribute as "top"
    uint8_t  bot[6];                // ... as "bottom"
    uint8_t  mode;                  // 0=off,1=alpha,2=fade-up(white),3=fade-down(black)
    uint8_t  eva, evb, evy;         // 0..16, 0..16, 0..16
} Ds2dBld;

typedef struct Ds2dMosaic {
    uint8_t  bg_h, bg_v;            // BG mosaic size-1 in X/Y
    uint8_t  obj_h, obj_v;          // OBJ mosaic size-1
} Ds2dMosaic;

typedef struct Ds2dEngine {
    uint32_t dispcnt;
    uint16_t bgcnt[4];
    uint16_t hofs[4], vofs[4];
    const uint16_t *bg_pal;         // 256 entries, 15-bit colours (little-endian host)
    const uint16_t *obj_pal;
    const uint8_t *bg_vram;         // flat view, size must be power of two
    uint32_t bg_vram_mask;
    const uint8_t *obj_vram;
    uint32_t obj_vram_mask;
    // 1 KB = 512 halfwords. Sprite i: attr0 = oam[i*4], attr1 = oam[i*4+1],
    // attr2 = oam[i*4+2], attr3 = oam[i*4+3] (unused filler).
    // The first 256 bytes OVERLAP sprites 0..31: rotation/scale group k's
    // PA..PD live at oam[k*4+0..3] (= attr0..attr3 of sprite k, GBATEK
    // "OAM: Rotation/Scaling Parameters"). See render_sprites() in ds2d.c.
    const uint16_t *oam;
    // v6.34: extended palettes point LIVE into VRAM bank storage (little-endian host).
    //   bg_ext_slot[s]: 16 palettes * 256 colours (8 KB) for BG slot s, or NULL if not mapped.
    //   obj_ext_pal:    16 palettes * 256 colours (8 KB), or NULL if not mapped.
    // They are used only while DISPCNT bit 30 (BG) / bit 31 (OBJ) is set.
    // Engine A: BG from VRAM E/F/G (MST 4), OBJ from F/G (MST 5).
    // Engine B: BG from VRAM H (MST 2),     OBJ from I   (MST 3).
    const uint16_t *bg_ext_slot[4];
    const uint16_t *obj_ext_pal;
    Ds2dAffine aff[2];              // BG2 -> aff[0], BG3 -> aff[1]
    Ds2dWin   win;
    Ds2dBld   bld;
    Ds2dMosaic mos;
    uint16_t  master_bright;        // 0x0400006C (engine A) / 0x0400106C (engine B)
    uint16_t  bldcnt, bldalpha, bldy;   // raw register copies (for ref)
    uint16_t  winin, winout;            // raw register copies
    uint16_t  mosaic;                   // raw register copy
    uint16_t  bgxparam[4];              // raw captured MOSAIC/BGVOFS region
    // v5: dirty flag — 1 if the engine's video RAM or registers changed this frame
    int dirty;
    // v5: master-bright factor (cached)
    uint8_t  bright_mode;    // 0=off, 1=up, 2=down
    uint8_t  bright_factor;  // 0..16
    // v5: pointer to the 3D framebuffer (engine A only). When non-NULL and
    // DISP_BG0_3D is set in dispcnt, BG0 is sampled from this 256x192
    // ARGB-1555 buffer instead of from bg_vram.
    const uint16_t *fb_3d;
} Ds2dEngine;

void ds2d_render_scanline(const Ds2dEngine *e, int y, uint16_t *out /*256*/);
void ds2d_render_frame(const Ds2dEngine *e, uint16_t *fb, int stride_pixels);
// v5: render directly into the destination buffer skipping the per-scanline stack buffer.
//     Call once per frame. Returns the number of scanlines actually drawn (DS_H or 0 if display off).
int  ds2d_render_frame_fast(const Ds2dEngine *e, uint16_t *fb, int stride_pixels,
                            uint16_t *scratch_line /* 256 + 8 */, uint16_t *scratch_bg /* 4 * 256 */);
