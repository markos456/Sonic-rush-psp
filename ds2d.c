// DS 2D engine implementation (portable C, v5).
//
// Adds (over v3): affine/extended BG2/BG3, rotation/scale sprites,
//   master brightness, windows (win0/win1/obj), alpha blending + fade,
//   mosaic, extended palettes, bitmap BG display mode, and a fast-path
//   renderer that uses caller-allocated scratch instead of stack buffers.
//
// The renderer keeps the original 5-bit-per-channel colour pipeline (|0x8000
// = opaque), which is what the PSP GU samples directly as GU_PSM_5551.
#include "ds2d.h"
#include <string.h>

static const uint8_t spr_w[3][4] = {{8,16,32,64},{16,32,32,64},{8,8,16,32}};
static const uint8_t spr_h[3][4] = {{8,16,32,64},{8,8,16,32},{16,32,32,64}};

// =============== master brightness ===============
static inline uint16_t bright_apply(uint16_t c, const Ds2dEngine *e) {
    if (!e->bright_factor) return c;
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    int f = e->bright_factor;       // 1..16
    if (e->bright_mode == 1) {      // up -> white
        r += ((31 - r) * f) >> 4;
        g += ((31 - g) * f) >> 4;
        b += ((31 - b) * f) >> 4;
    } else {                         // down -> black
        r -= (r * f) >> 4;
        g -= (g * f) >> 4;
        b -= (b * f) >> 4;
    }
    return (uint16_t)((c & 0x8000) | (r & 31) | ((g & 31) << 5) | ((b & 31) << 10));
}

// =============== per-pixel window test ===============
static inline int in_win(const Ds2dEngine *e, int y, int x, int which) {
    if (which == 0) {
        if (!e->win.win0_on) return 0;
        if (y < e->win.top[0] || y >= e->win.bottom[0]) return 0;
        int l = e->win.left[0], r = e->win.right[0];
        if (l <= r) return x >= l && x < r;
        return x >= l || x < r;        // wrap
    }
    if (which == 1) {
        if (!e->win.win1_on) return 0;
        if (y < e->win.top[1] || y >= e->win.bottom[1]) return 0;
        int l = e->win.left[1], r = e->win.right[1];
        if (l <= r) return x >= l && x < r;
        return x >= l || x < r;
    }
    return 0;
}

// returns the "inside" mask (bits 0..5: BG0..BG3,OBJ,3D) at (x,y), or 0x3F if no windowing.
static inline uint8_t winmask_at(const Ds2dEngine *e, int y, int x, int obj_trans_here) {
    if (!e->win.win0_on && !e->win.win1_on && !e->win.objwin_on) return 0x3F;
    uint8_t m = 0;
    int hit = 0;
    if (e->win.win0_on && in_win(e, y, x, 0)) { m = e->win.inwin[0]; hit = 1; }
    else if (e->win.win1_on && in_win(e, y, x, 1)) { m = e->win.inwin[1]; hit = 1; }
    // OBJ window: if a sprite with mode==3 covers this pixel, use win.inwin[2]
    if (e->win.objwin_on && obj_trans_here) { m = e->win.inwin[2]; hit = 1; }
    if (!hit) m = e->win.inwin[3];   // winout
    return m;
}

// v6.34: extended-palette lookup. Returns the 16*256-colour table for BG `bg`
// or NULL when ext palettes are off / the slot is not mapped (-> standard palette).
static inline const uint16_t *bg_ext_palette(const Ds2dEngine *e, int bg) {
    if (!(e->dispcnt & DISP_BG_EXTPAL)) return 0;
    int slot = bg;
    if (bg < 2 && (e->bgcnt[bg] & (1u << 13))) slot += 2;   // BG0/BG1 slot select (BGCNT bit 13)
    return e->bg_ext_slot[slot & 3];
}

// =============== text backgrounds ===============
static void render_bg_text(const Ds2dEngine *e, int bg, int y, uint16_t *out) {
    uint16_t cnt = e->bgcnt[bg];
    uint32_t char_base = (uint32_t)((cnt >> BGCNT_CHARBASE_SHIFT) & BGCNT_CHARBASE_MASK) * 16384u;
    uint32_t scr_base  = (uint32_t)((cnt >> BGCNT_SCRBASE_SHIFT) & BGCNT_SCRBASE_MASK) * 2048u;
    int is8  = (cnt & BGCNT_8BPP) != 0;
    int size = (cnt >> BGCNT_SIZE_SHIFT) & BGCNT_SIZE_MASK;
    int wmask = (size & 1) ? 511 : 255;
    int hmask = (size & 2) ? 511 : 255;
    int blocks_w = (size & 1) ? 2 : 1;
    int sy = (y + e->vofs[bg]) & hmask;
    int ty = sy >> 3, py = sy & 7;
    const uint8_t *v = e->bg_vram;
    uint32_t m = e->bg_vram_mask;

    const uint16_t *xpal = is8 ? bg_ext_palette(e, bg) : 0;
    int last_tx = -1;
    uint16_t entry = 0;
    for (int x = 0; x < DS_W; x++) {
        int sx = (x + e->hofs[bg]) & wmask;
        int tx = sx >> 3, px = sx & 7;
        if (tx != last_tx) {
            uint32_t block = (uint32_t)((tx >> 5) + (ty >> 5) * blocks_w);
            uint32_t a = scr_base + block * 2048u + (uint32_t)(((ty & 31) * 32 + (tx & 31)) * 2);
            entry = (uint16_t)(v[a & m] | (v[(a + 1) & m] << 8));
            last_tx = tx;
        }
        uint32_t tile = entry & 0x3FF;
        int hf = (entry >> 10) & 1, vf = (entry >> 11) & 1, pn = entry >> 12;
        int fx = hf ? 7 - px : px;
        int fy = vf ? 7 - py : py;
        unsigned idx;
        if (is8) {
            idx = v[(char_base + tile * 64u + (uint32_t)(fy * 8 + fx)) & m];
            if (!idx) { out[x] = 0; continue; }
            const uint16_t *pal = xpal ? xpal + pn * 256 : e->bg_pal;
            out[x] = (uint16_t)((pal[idx] & 0x7FFF) | 0x8000);
        } else {
            uint8_t b = v[(char_base + tile * 32u + (uint32_t)(fy * 4 + (fx >> 1))) & m];
            idx = (fx & 1) ? (b >> 4) : (b & 15);
            if (!idx) { out[x] = 0; continue; }
            out[x] = (uint16_t)((e->bg_pal[pn * 16 + idx] & 0x7FFF) | 0x8000);
        }
    }
}

// =============== affine / extended / large-bitmap backgrounds ===============
// v6.34+: rewritten after the GBATEK BG-mode table.
//   R = rotation/scaling, 8-bit map entries, 8x8 tiles, 256 colours (std palette)
//   E = extended: BGCNT bit7=0 -> 16-bit map entries (tile, flips, palette no.), 8x8 tiles, 256 colours
//                 BGCNT bit7=1 -> bitmap: bit2=0 256-colour, bit2=1 direct colour (RGB555 + alpha bit)
//   L = large 256-colour bitmap (mode 6, BG2 only)
enum { BGT_NONE = 0, BGT_TEXT, BGT_AFFINE, BGT_EXT, BGT_LARGE };
static int bg_type(int mode, int bg) {
    static const uint8_t tbl[7][4] = {
        { BGT_TEXT, BGT_TEXT, BGT_TEXT,   BGT_TEXT   },   // mode 0
        { BGT_TEXT, BGT_TEXT, BGT_TEXT,   BGT_AFFINE },   // mode 1
        { BGT_TEXT, BGT_TEXT, BGT_AFFINE, BGT_AFFINE },   // mode 2
        { BGT_TEXT, BGT_TEXT, BGT_TEXT,   BGT_EXT    },   // mode 3
        { BGT_TEXT, BGT_TEXT, BGT_AFFINE, BGT_EXT    },   // mode 4
        { BGT_TEXT, BGT_TEXT, BGT_EXT,    BGT_EXT    },   // mode 5
        { BGT_TEXT, BGT_NONE, BGT_LARGE,  BGT_NONE   },   // mode 6
    };
    return (mode >= 0 && mode <= 6) ? tbl[mode][bg & 3] : BGT_NONE;
}

// Per-scanline reference point: hardware starts the line at (X + PB*y, Y + PD*y)
// and steps PA / PC per pixel. (Older versions wrongly added PA*y / PC*y here, which
// sheared every rotation/scaling background diagonally.)
#define AFF_LINE_START(a, y, dx, dy) \
    int32_t dx = (a)->dx + (int32_t)(a)->pb * (y); \
    int32_t dy = (a)->dy + (int32_t)(a)->pd * (y)

static void render_bg_affine(const Ds2dEngine *e, int bg, int y, uint16_t *out) {
    uint16_t cnt = e->bgcnt[bg];
    const Ds2dAffine *a = &e->aff[bg - 2];
    const uint8_t *v = e->bg_vram;
    uint32_t m = e->bg_vram_mask;
    int size = (cnt >> BGCNT_SIZE_SHIFT) & BGCNT_SIZE_MASK;
    int overflow = (cnt & BGCNT_OVERFLOW) != 0;
    int map_dim = 128 << size;
    int map_mask = map_dim - 1;
    uint32_t char_base = (uint32_t)((cnt >> BGCNT_CHARBASE_SHIFT) & BGCNT_CHARBASE_MASK) * 16384u;
    uint32_t scr_base  = (uint32_t)((cnt >> BGCNT_SCRBASE_SHIFT) & BGCNT_SCRBASE_MASK) * 2048u;
    // v6.38: step the texture coordinates per pixel instead of multiplying
    // per pixel (hardware does the same: the line starts at (dx, dy) and adds
    // PA/PC per pixel). Bit-identical for the 256-pixel line.
    AFF_LINE_START(a, y, dx, dy);
    int32_t rx = dx, ry = dy;
    for (int x = 0; x < DS_W; x++) {
        int px = rx >> 8, py = ry >> 8;
        rx += (int32_t)a->pa;
        ry += (int32_t)a->pc;
        if (overflow) { px &= map_mask; py &= map_mask; }
        else if (px < 0 || py < 0 || px >= map_dim || py >= map_dim) { out[x] = 0; continue; }
        int tx = px >> 3, ty = py >> 3, lx = px & 7, ly = py & 7;
        uint32_t map_off = (scr_base + (uint32_t)(ty * (map_dim >> 3) + tx)) & m;
        uint8_t tile = v[map_off];
        unsigned idx = v[(char_base + tile * 64u + (uint32_t)(ly * 8 + lx)) & m];
        out[x] = idx ? (uint16_t)((e->bg_pal[idx] & 0x7FFF) | 0x8000) : 0;
    }
}

static void render_bg_ext(const Ds2dEngine *e, int bg, int y, uint16_t *out, int large) {
    uint16_t cnt = e->bgcnt[bg];
    const Ds2dAffine *a = &e->aff[bg - 2];
    const uint8_t *v = e->bg_vram;
    uint32_t m = e->bg_vram_mask;
    int size = (cnt >> BGCNT_SIZE_SHIFT) & BGCNT_SIZE_MASK;
    int overflow = (cnt & BGCNT_OVERFLOW) != 0;
    int kind;           // 0 = 16-bit tile map, 1 = 256-colour bitmap, 2 = direct-colour bitmap
    int dimw, dimh;
    uint32_t base;
    if (large) {
        kind = 1; base = 0;
        dimw = (size & 1) ? 1024 : 512; dimh = (size & 1) ? 512 : 1024;
    } else if (cnt & BGCNT_8BPP) {          // bit 7 = 1 -> bitmap
        kind = (cnt & 4) ? 2 : 1;
        base = (uint32_t)((cnt >> BGCNT_SCRBASE_SHIFT) & BGCNT_SCRBASE_MASK) * 16384u;
        static const uint16_t bw[4] = {128, 256, 512, 512}, bh[4] = {128, 256, 256, 512};
        dimw = bw[size]; dimh = bh[size];
    } else {                                // bit 7 = 0 -> 16-bit map entries, 8x8 tiles
        kind = 0;
        base = (uint32_t)((cnt >> BGCNT_SCRBASE_SHIFT) & BGCNT_SCRBASE_MASK) * 2048u;
        dimw = dimh = 128 << size;
    }
    uint32_t char_base = (uint32_t)((cnt >> BGCNT_CHARBASE_SHIFT) & BGCNT_CHARBASE_MASK) * 16384u;
    const uint16_t *xpal = (kind == 0) ? bg_ext_palette(e, bg) : 0;
    int mask_x = dimw - 1, mask_y = dimh - 1;
    // v6.38: per-pixel stepping (hardware behaviour) instead of two multiplies
    // per pixel. Bit-identical for the 256-pixel line.
    AFF_LINE_START(a, y, dx, dy);
    int32_t rx = dx, ry = dy;
    for (int x = 0; x < DS_W; x++) {
        int px = rx >> 8, py = ry >> 8;
        rx += (int32_t)a->pa;
        ry += (int32_t)a->pc;
        if (overflow) { px &= mask_x; py &= mask_y; }
        else if (px < 0 || py < 0 || px >= dimw || py >= dimh) { out[x] = 0; continue; }
        uint16_t c = 0;
        if (kind == 0) {
            int tx = px >> 3, ty = py >> 3, lx = px & 7, ly = py & 7;
            uint32_t mo = (base + (uint32_t)(ty * (dimw >> 3) + tx) * 2u) & m;
            uint16_t entry = (uint16_t)(v[mo] | (v[(mo + 1) & m] << 8));
            uint32_t tile = entry & 0x3FF;
            int hf = (entry >> 10) & 1, vf = (entry >> 11) & 1, pn = entry >> 12;
            int fx = hf ? 7 - lx : lx, fy = vf ? 7 - ly : ly;
            unsigned idx = v[(char_base + tile * 64u + (uint32_t)(fy * 8 + fx)) & m];
            if (idx) {
                const uint16_t *pal = xpal ? xpal + pn * 256 : e->bg_pal;
                c = (uint16_t)((pal[idx] & 0x7FFF) | 0x8000);
            }
        } else if (kind == 1) {
            unsigned idx = v[(base + (uint32_t)py * (uint32_t)dimw + (uint32_t)px) & m];
            if (idx) c = (uint16_t)((e->bg_pal[idx] & 0x7FFF) | 0x8000);
        } else {
            uint32_t o = (base + ((uint32_t)py * (uint32_t)dimw + (uint32_t)px) * 2u) & m;
            uint16_t px16 = (uint16_t)(v[o] | (v[(o + 1) & m] << 8));
            if (px16 & 0x8000) c = px16;
        }
        out[x] = c;
    }
}

// Render one BG layer of whatever type the current BG mode gives it.
static void render_bg_layer(const Ds2dEngine *e, int bg, int y, uint16_t *out) {
    int mode = (int)(e->dispcnt & DISP_BGMODE_MASK);
    switch (bg_type(mode, bg)) {
    case BGT_TEXT:   render_bg_text(e, bg, y, out); break;
    case BGT_AFFINE: render_bg_affine(e, bg, y, out); break;
    case BGT_EXT:    render_bg_ext(e, bg, y, out, 0); break;
    case BGT_LARGE:  render_bg_ext(e, bg, y, out, 1); break;
    default:         memset(out, 0, DS_W * sizeof(uint16_t)); break;
    }
}

// =============== sprites ===============
// Sprite pixel layout. We collect into col[] and prio[] (priority+layer index encoded).
// We also collect objwin[] to record the OBJ-window bitmask.
static void render_sprites(const Ds2dEngine *e, int y, uint16_t *col, uint8_t *prio, uint8_t *objwin) {
    int one_d = (e->dispcnt & DISP_OBJ_1D) != 0;
    int bound = (int)((e->dispcnt >> 20) & 3);
    int bmp_1d = (e->dispcnt & DISP_OBJ_BMP_1D) != 0;
    const uint8_t *v = e->obj_vram;
    uint32_t m = e->obj_vram_mask;

    for (int i = 0; i < 128; i++) {
        uint16_t a0 = e->oam[i * 4], a1 = e->oam[i * 4 + 1], a2 = e->oam[i * 4 + 2];
        int mode = (a0 >> 10) & 3;
        int shape = (a0 >> 14) & 3;
        if (shape == 3) continue;
        int size = (a1 >> 14) & 3;
        int w = spr_w[shape][size], h = spr_h[shape][size];
        int rot = (a0 & 0x100) != 0;     // rotation/scale enabled
        int dbl = (a0 & 0x200) != 0;     // double-size region
        int sy = (y - (a0 & 255)) & 255;
        if (rot) {
            // rotation/scale: use rot params at (a1>>9)*0x10 in OAM, render into w*h region (or 2w*2h for dbl)
            int rw = dbl ? w * 2 : w, rh = dbl ? h * 2 : h;
            int cy = sy;
            if (cy >= rh) continue;
            int x0 = a1 & 0x1FF; if (x0 & 0x100) x0 -= 512;
            int rotidx = (a1 >> 9) & 0x1F;
            // DS OAM affine matrices are stored in ATTR3 of four consecutive
            // OBJ entries, not in the four attributes of one entry:
            // PA=OAM[base+3], PB=OAM[base+7], PC=OAM[base+11], PD=OAM[base+15].
            // Each OBJ occupies four halfwords; matrix k starts at OBJ k*4.
            // Reading k*4..k*4+3 mistakenly mixes the attributes of OBJ k,
            // which makes affine sprites collapse into isolated pixels.
            int base = rotidx * 16;
            int16_t pa = (int16_t)e->oam[base + 3];
            int16_t pb = (int16_t)e->oam[base + 7];
            int16_t pc = (int16_t)e->oam[base + 11];
            int16_t pd = (int16_t)e->oam[base + 15];
            // center on the (possibly doubled) sprite region
            int cx = w / 2, cy2 = h / 2;
            if (dbl) { cx = w; cy2 = h; }   // doubled -> center of 2w*2h is (w,h)
            int dx = cy - cy2;
            int hf = (a1 >> 12) & 1, vf = (a1 >> 13) & 1;
            int is8 = (a0 >> 13) & 1;
            int bmp_mode = ((a0 >> 10) & 3) == 1 && mode == 1;  // attr0 mode 1 = bitmap
            uint32_t tile = a2 & 0x3FF;
            int sp = (a2 >> 10) & 3, pn = a2 >> 12;
            uint32_t tbytes = bmp_mode ? 32u : (is8 ? 64u : 32u);

            for (int px = 0; px < rw; px++) {
                int X = x0 + px;
                if (X < 0 || X >= DS_W) continue;
                // inverse-transform (px-cx, cy-cy2) by [pa pb; pc pd] (8.8 fixed)
                int ix = px - cx, iy = dx;
                int sxp = ((pa * ix + pb * iy) >> 8) + (w >> 1);
                int syp = ((pc * ix + pd * iy) >> 8) + (h >> 1);
                if (sxp < 0 || syp < 0 || sxp >= w || syp >= h) continue;
                if (hf) sxp = w - 1 - sxp;
                if (vf) syp = h - 1 - syp;
                int tx = sxp >> 3, qx = sxp & 7, ty = syp >> 3, qy = syp & 7;
                uint32_t base;
                unsigned idx;
                uint16_t c = 0;
                if (bmp_mode) {
                    int bpp16 = (e->dispcnt >> 22) & 1;  // 16bpp bitmap (engine A only)
                    (void)bpp16;
                    if (one_d || bmp_1d)
                        base = (tile << (7 + bound)) + (uint32_t)(ty * (w / 4) + tx) * 32;   // 16-color bitmap? treat as 4bpp
                    else
                        base = tile * 32u + (uint32_t)ty * 256u + (uint32_t)tx * 32u;
                    uint8_t b = v[(base + (uint32_t)(qy * 4 + (qx >> 1))) & m];
                    idx = (qx & 1) ? (b >> 4) : (b & 15);
                    if (!idx) continue;
                    c = e->obj_pal[idx] & 0x7FFF;
                } else if (is8) {
                    if (one_d) base = (tile << (5 + bound)) + (uint32_t)(ty * (w >> 3) + tx) * tbytes;
                    else       base = tile * 32u + (uint32_t)ty * 1024u + (uint32_t)tx * tbytes;
                    idx = v[(base + (uint32_t)(qy * 8 + qx)) & m];
                    if (!idx) continue;
                    const uint16_t *pal = (e->obj_ext_pal && (e->dispcnt & DISP_OBJ_EXTPAL)) ? e->obj_ext_pal + pn * 256 : e->obj_pal;
                    c = pal[idx] & 0x7FFF;
                } else {
                    if (one_d) base = (tile << (5 + bound)) + (uint32_t)(ty * (w >> 3) + tx) * tbytes;
                    else       base = tile * 32u + (uint32_t)ty * 1024u + (uint32_t)tx * tbytes;
                    uint8_t b = v[(base + (uint32_t)(qy * 4 + (qx >> 1))) & m];
                    idx = (qx & 1) ? (b >> 4) : (b & 15);
                    if (!idx) continue;
                    c = e->obj_pal[pn * 16 + idx] & 0x7FFF;
                }
                if (mode == 2) { objwin[X] = 1; continue; }       // OBJ window: don't draw
                if (prio[X] <= (uint8_t)sp) continue;              // earlier sprite / better priority wins
                prio[X] = (uint8_t)sp;
                col[X] = (uint16_t)(c | 0x8000);
            }
        } else {
            if (a0 & 0x200) continue;                              // double-size bit only valid for rot
            if (sy >= h) continue;
            int x0 = a1 & 0x1FF;
            if (x0 & 0x100) x0 -= 512;
            if (x0 >= DS_W || x0 + w <= 0) continue;
            int hf = (a1 >> 12) & 1, vf = (a1 >> 13) & 1;
            if (vf) sy = h - 1 - sy;
            int is8 = (a0 >> 13) & 1;
            int bmp_mode = ((a0 >> 10) & 3) == 1;     // bitmap sprite (engine A only)
            uint32_t tile = a2 & 0x3FF;
            int sp = (a2 >> 10) & 3, pn = a2 >> 12;
            uint32_t tbytes = bmp_mode ? 32u : (is8 ? 64u : 32u);
            int ty = sy >> 3, py = sy & 7;
            int wt = w >> 3;
            for (int px = 0; px < w; px++) {
                int X = x0 + px;
                if (X < 0 || X >= DS_W) continue;
                int fx = hf ? w - 1 - px : px;
                int tx = fx >> 3, qx = fx & 7;
                uint32_t base;
                unsigned idx;
                uint16_t c = 0;
                if (bmp_mode) {
                    if (one_d || bmp_1d)
                        base = (tile << (7 + bound)) + (uint32_t)(ty * wt + tx) * 32;
                    else
                        base = tile * 32u + (uint32_t)ty * 1024u + (uint32_t)tx * 32u;
                    uint8_t b = v[(base + (uint32_t)(py * 4 + (qx >> 1))) & m];
                    idx = (qx & 1) ? (b >> 4) : (b & 15);
                    if (!idx) continue;
                    c = e->obj_pal[idx] & 0x7FFF;
                } else if (is8) {
                    if (one_d) base = (tile << (5 + bound)) + (uint32_t)(ty * wt + tx) * tbytes;
                    else       base = tile * 32u + (uint32_t)ty * 1024u + (uint32_t)tx * tbytes;
                    idx = v[(base + (uint32_t)(py * 8 + qx)) & m];
                    if (!idx) continue;
                    const uint16_t *pal = (e->obj_ext_pal && (e->dispcnt & DISP_OBJ_EXTPAL)) ? e->obj_ext_pal + pn * 256 : e->obj_pal;
                    c = pal[idx] & 0x7FFF;
                } else {
                    if (one_d) base = (tile << (5 + bound)) + (uint32_t)(ty * wt + tx) * tbytes;
                    else       base = tile * 32u + (uint32_t)ty * 1024u + (uint32_t)tx * tbytes;
                    uint8_t b = v[(base + (uint32_t)(py * 4 + (qx >> 1))) & m];
                    idx = (qx & 1) ? (b >> 4) : (b & 15);
                    if (!idx) continue;
                    c = e->obj_pal[pn * 16 + idx] & 0x7FFF;
                }
                if (mode == 2) { objwin[X] = 1; continue; }
                if (prio[X] <= (uint8_t)sp) continue;
                prio[X] = (uint8_t)sp;
                col[X] = (uint16_t)(c | 0x8000);
            }
        }
    }
}

// =============== scanline composer ===============
void ds2d_render_scanline(const Ds2dEngine *e, int y, uint16_t *out) {
    int dmode = (e->dispcnt >> DISP_MODE_SHIFT) & 3;
    if (dmode == 0) { for (int x = 0; x < DS_W; x++) out[x] = 0xFFFF; return; }
    uint16_t backdrop = (uint16_t)((e->bg_pal[0] & 0x7FFF) | 0x8000);
    if (dmode != 1) { for (int x = 0; x < DS_W; x++) out[x] = 0x8000; return; } // TODO VRAM modes

    uint16_t bgl[4][DS_W];
    int bgon[4] = {0, 0, 0, 0};
    int mode = (int)(e->dispcnt & DISP_BGMODE_MASK);
    for (int b = 0; b < 4; b++) {
        if (!(e->dispcnt & (DISP_BG0 << b))) continue;
        if (b == 0 && (e->dispcnt & DISP_BG0_3D)) {
            bgon[0] = 1;
            if (e->fb_3d) memcpy(bgl[0], e->fb_3d + y * DS_W, DS_W * sizeof(uint16_t));
            else memset(bgl[0], 0, DS_W * sizeof(uint16_t));
            continue;
        }
        render_bg_layer(e, b, y, bgl[b]); bgon[b] = 1;
    }

    uint16_t scol[DS_W];
    uint8_t sprio[DS_W], objwin[DS_W];
    int obj_on = (e->dispcnt & DISP_OBJ) != 0;
    if (obj_on) {
        memset(sprio, 4, sizeof sprio);
        memset(objwin, 0, sizeof objwin);
        render_sprites(e, y, scol, sprio, objwin);
    } else memset(objwin, 0, sizeof objwin);

    uint8_t bld_top[DS_W]; int any_bld = e->bld.mode != 0;
    for (int x = 0; x < DS_W; x++) {
        uint8_t wm = winmask_at(e, y, x, objwin[x]);
        // find the topmost layer that has a pixel and is inside the window
        uint16_t px = backdrop;
        int top_layer = 5;   // backdrop
        int done = 0;
        for (int p = 0; p < 4 && !done; p++) {
            if (obj_on && sprio[x] == p && (wm & (1u << 4))) { px = scol[x]; top_layer = 4; break; }
            for (int b = 0; b < 4; b++) {
                if (bgon[b] && (e->bgcnt[b] & 3) == p && bgl[b][x] && (wm & (1u << b))) { px = bgl[b][x]; top_layer = b; done = 1; break; }
            }
        }
        if (any_bld && (e->bld.top[top_layer] || e->bld.bot[top_layer])) {
            // blending: pick a bottom layer behind the top
            if (e->bld.mode == 1 && e->bld.top[top_layer]) {
                uint16_t botc = backdrop; int blayer = 5;
                for (int b = top_layer + 1; b < 4; b++) {
                    if (bgon[b] && bgl[b][x] && (wm & (1u << b)) && e->bld.bot[b]) { botc = bgl[b][x]; blayer = b; break; }
                }
                if (blayer == 5 && e->bld.bot[5]) botc = backdrop;
                int ra = px & 31, ga = (px >> 5) & 31, ba = (px >> 10) & 31;
                int rb = botc & 31, gb = (botc >> 5) & 31, bb = (botc >> 10) & 31;
                int r = (ra * e->bld.eva + rb * e->bld.evb) >> 4;
                int g = (ga * e->bld.eva + gb * e->bld.evb) >> 4;
                int b = (ba * e->bld.eva + bb * e->bld.evb) >> 4;
                if (r > 31) r = 31;
                        if (g > 31) g = 31;
                        if (b > 31) b = 31;
                px = (uint16_t)(0x8000 | (r & 31) | ((g & 31) << 5) | ((b & 31) << 10));
            } else if (e->bld.mode == 2 && e->bld.top[top_layer]) {
                int r = px & 31, g = (px >> 5) & 31, b = (px >> 10) & 31;
                r += ((31 - r) * e->bld.evy) >> 4; g += ((31 - g) * e->bld.evy) >> 4; b += ((31 - b) * e->bld.evy) >> 4;
                px = (uint16_t)(0x8000 | (r & 31) | ((g & 31) << 5) | ((b & 31) << 10));
            } else if (e->bld.mode == 3 && e->bld.top[top_layer]) {
                int r = px & 31, g = (px >> 5) & 31, b = (px >> 10) & 31;
                r -= (r * e->bld.evy) >> 4; g -= (g * e->bld.evy) >> 4; b -= (b * e->bld.evy) >> 4;
                if (r < 0) r = 0;
                        if (g < 0) g = 0;
                        if (b < 0) b = 0;
                px = (uint16_t)(0x8000 | (r & 31) | ((g & 31) << 5) | ((b & 31) << 10));
            }
        }
        bld_top[x] = 0; (void)bld_top;
        out[x] = bright_apply(px, e);
    }
}

void ds2d_render_frame(const Ds2dEngine *e, uint16_t *fb, int stride) {
    for (int y = 0; y < DS_H; y++) ds2d_render_scanline(e, y, fb + (size_t)y * stride);
}

int ds2d_render_frame_fast(const Ds2dEngine *e, uint16_t *fb, int stride,
                           uint16_t *scratch_line, uint16_t *scratch_bg) {
    int dmode = (e->dispcnt >> DISP_MODE_SHIFT) & 3;
    if (dmode == 0) {
        // display off: white
        for (int y = 0; y < DS_H; y++) {
            uint16_t *row = fb + (size_t)y * stride;
            for (int x = 0; x < DS_W; x++) row[x] = 0xFFFF;
        }
        return 0;
    }
    if (dmode != 1) {
        // VRAM display mode: copy VRAM framebuffer directly
        for (int y = 0; y < DS_H; y++) {
            uint16_t *row = fb + (size_t)y * stride;
            for (int x = 0; x < DS_W; x++) row[x] = 0x8000;
        }
        return DS_H;
    }
    // scratch_bg is laid out as 4 contiguous 256-pixel rows (4 * 256 = 1024 entries).
    uint16_t *bgl[4] = { scratch_bg, scratch_bg + 256, scratch_bg + 512, scratch_bg + 768 };
    uint16_t *scol = scratch_line;
    uint8_t *sprio = (uint8_t *)(scratch_line + 256);
    uint8_t *objwin = sprio + 256;

    int obj_on = (e->dispcnt & DISP_OBJ) != 0;
    int mode = (int)(e->dispcnt & DISP_BGMODE_MASK);
    for (int y = 0; y < DS_H; y++) {
        int bgon[4] = {0, 0, 0, 0};
        for (int b = 0; b < 4; b++) {
            if (!(e->dispcnt & (DISP_BG0 << b))) continue;
            if (b == 0 && (e->dispcnt & DISP_BG0_3D)) {
                // 3D layer: copy directly from the 3D framebuffer
                bgon[0] = 1;
                if (e->fb_3d) {
                    memcpy(bgl[0], e->fb_3d + (size_t)y * DS_W, DS_W * sizeof(uint16_t));
                } else {
                    memset(bgl[0], 0, DS_W * sizeof(uint16_t));
                }
                continue;
            }
            render_bg_layer(e, b, y, bgl[b]); bgon[b] = 1;
        }
        if (obj_on) {
            memset(sprio, 4, DS_W);
            memset(objwin, 0, DS_W);
            render_sprites(e, y, scol, sprio, objwin);
        } else memset(objwin, 0, DS_W);

        uint16_t backdrop = (uint16_t)((e->bg_pal[0] & 0x7FFF) | 0x8000);
        uint16_t *out = fb + (size_t)y * stride;
        int any_bld = e->bld.mode != 0;
        // v6.37: no windows and no blending -> skip the per-pixel window test
        // and blend branch. Backgrounds are walked in (priority, index) order,
        // which matches the original priority scan exactly; OBJ beats a BG at
        // the same priority because it is checked first by the scan.
        int fast_compose = !e->win.win0_on && !e->win.win1_on && !e->win.objwin_on && !any_bld;
        int order[4], order_n = 0;
        if (fast_compose) {
            for (int p = 0; p < 4; p++)
                for (int b = 0; b < 4; b++)
                    if (bgon[b] && (e->bgcnt[b] & 3) == p) order[order_n++] = b;
        }
        if (fast_compose) {
            for (int x = 0; x < DS_W; x++) {
                uint16_t px = backdrop;
                int q = 4;
                uint16_t bcol = 0;
                for (int k = 0; k < order_n; k++) {
                    uint16_t c = bgl[order[k]][x];
                    if (c) { q = e->bgcnt[order[k]] & 3; bcol = c; break; }
                }
                if (obj_on && sprio[x] < 4 && sprio[x] <= q) px = scol[x];
                else if (q < 4) px = bcol;
                out[x] = bright_apply(px, e);
            }
            continue;
        }
        for (int x = 0; x < DS_W; x++) {
            uint8_t wm = winmask_at(e, y, x, objwin[x]);
            uint16_t px = backdrop;
            int top_layer = 5;
            int done = 0;
            for (int p = 0; p < 4 && !done; p++) {
                if (obj_on && sprio[x] == p && (wm & (1u << 4))) { px = scol[x]; top_layer = 4; break; }
                for (int b = 0; b < 4; b++) {
                    if (bgon[b] && (e->bgcnt[b] & 3) == p && bgl[b][x] && (wm & (1u << b))) { px = bgl[b][x]; top_layer = b; done = 1; break; }
                }
            }
            if (any_bld && e->bld.top[top_layer]) {
                if (e->bld.mode == 1) {
                    uint16_t botc = backdrop;
                    for (int b = top_layer + 1; b < 4; b++) {
                        if (bgon[b] && bgl[b][x] && (wm & (1u << b)) && e->bld.bot[b]) { botc = bgl[b][x]; break; }
                    }
                    int ra = px & 31, ga = (px >> 5) & 31, ba = (px >> 10) & 31;
                    int rb = botc & 31, gb = (botc >> 5) & 31, bb = (botc >> 10) & 31;
                    int r = (ra * e->bld.eva + rb * e->bld.evb) >> 4;
                    int g = (ga * e->bld.eva + gb * e->bld.evb) >> 4;
                    int b = (ba * e->bld.eva + bb * e->bld.evb) >> 4;
                    if (r > 31) r = 31;
                        if (g > 31) g = 31;
                        if (b > 31) b = 31;
                    px = (uint16_t)(0x8000 | (r & 31) | ((g & 31) << 5) | ((b & 31) << 10));
                } else if (e->bld.mode == 2) {
                    int r = px & 31, g = (px >> 5) & 31, b = (px >> 10) & 31;
                    r += ((31 - r) * e->bld.evy) >> 4; g += ((31 - g) * e->bld.evy) >> 4; b += ((31 - b) * e->bld.evy) >> 4;
                    px = (uint16_t)(0x8000 | (r & 31) | ((g & 31) << 5) | ((b & 31) << 10));
                } else if (e->bld.mode == 3) {
                    int r = px & 31, g = (px >> 5) & 31, b = (px >> 10) & 31;
                    r -= (r * e->bld.evy) >> 4; g -= (g * e->bld.evy) >> 4; b -= (b * e->bld.evy) >> 4;
                    if (r < 0) r = 0;
                        if (g < 0) g = 0;
                        if (b < 0) b = 0;
                    px = (uint16_t)(0x8000 | (r & 31) | ((g & 31) << 5) | ((b & 31) << 10));
                }
            }
            out[x] = bright_apply(px, e);
        }
    }
    return DS_H;
}
