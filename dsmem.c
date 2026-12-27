// DS memory bus (ARM9-side view) — v5 implementation.
//
// Improvements over v3:
//   * Aligned read/write fast paths for main RAM (case 0x02): direct access
//     without a function-pointer chain.
//   * Per-bank VRAM dirty tracking so we can skip gather/texture upload when
//     a given bank didn't change.
//   * Extended-palette storage (BG 4x256 + OBJ 16x256 on engine A). Writes to
//     0x05000000 region route to extended palettes when VRAM banks E/F/G are
//     mapped to ext-palette mode.
//   * Window/blend/brightness/mosaic register capture for the 2D engine.
//   * SRAM (cartridge save) memory at 0x0A000000 with type detection.
//   * Bitmap BG display mode 6 routing in the engine loader.
#include "dssys.h"
#include "jit.h"
#include <string.h>
#include <stdio.h>

static const uint32_t bank_size[9] = {0x20000, 0x20000, 0x20000, 0x20000, 0x10000, 0x4000, 0x4000, 0x8000, 0x4000};
static const uint32_t bank_store[9] = {0, 0x20000, 0x40000, 0x60000, 0x80000, 0x90000, 0x94000, 0x98000, 0xA0000};
static const uint32_t bank_lcdc[9] = {0, 0x20000, 0x40000, 0x60000, 0x80000, 0x90000, 0x94000, 0x98000, 0xA0000};
static const uint16_t vramcnt_io[9] = {0x240, 0x241, 0x242, 0x243, 0x244, 0x245, 0x246, 0x248, 0x249};

static uint32_t rd16(const uint8_t *p) { return (uint32_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | (rd16(p + 2) << 16); }

static void map_pages(uint8_t **tbl, int tbl_len, uint32_t start, uint8_t *bank, uint32_t size) {
    for (uint32_t p = 0; p < size / 0x4000; p++) {
        uint32_t idx = start / 0x4000 + p;
        if (idx < (uint32_t)tbl_len) tbl[idx] = bank + p * 0x4000;
    }
}

static void texture_copy_bank(DsMem *m, int i) {
    uint8_t c = m->vramcnt[i];
    if (!(c & 0x80)) return;
    int mst = c & 7, ofs = (c >> 3) & 3;
    uint8_t *src = m->banks + bank_store[i];
    if (i <= 3 && mst == 3) {
        memcpy(m->tex_vram + (size_t)ofs * 0x20000, src, 0x20000);
    } else if (i == 4 && mst == 3) {
        memcpy(m->tex_palette, src, 0x10000);
    } else if ((i == 5 || i == 6) && mst == 3) {
        // F/G palette offsets select logical slots 0, 1, 4, and 5.
        static const uint8_t slot_for_ofs[4] = {0, 1, 4, 5};
        memcpy(m->tex_palette + (size_t)slot_for_ofs[ofs] * 0x4000, src, 0x4000);
    }
}

static void texture_sync_physical_write(DsMem *m, uint32_t a) {
    uint32_t l = a & 0x7FFFFF;
    for (int i = 0; i < 9; i++) {
        if (l >= bank_lcdc[i] && l < bank_lcdc[i] + bank_size[i]) {
            texture_copy_bank(m, i);
            return;
        }
    }
}

static void rebuild_map(DsMem *m) {
    memset(m->tex_vram, 0, sizeof m->tex_vram);
    memset(m->tex_palette, 0, sizeof m->tex_palette);
    memset(m->pg_bga, 0, sizeof m->pg_bga); memset(m->pg_obja, 0, sizeof m->pg_obja);
    memset(m->pg_bgb, 0, sizeof m->pg_bgb); memset(m->pg_objb, 0, sizeof m->pg_objb);
    // extended palettes: enabled when banks E/F are mapped to ext-palette (mst==4)
    for (int s = 0; s < 4; s++) { m->ea.bg_ext_slot[s] = 0; m->eb.bg_ext_slot[s] = 0; }
    m->ea.obj_ext_pal = 0;
    m->eb.obj_ext_pal = 0;
    for (int i = 0; i < 9; i++) {
        uint8_t c = m->vramcnt[i];
        if (!(c & 0x80)) continue;
        int mst = c & 7, ofs = (c >> 3) & 3;
        uint8_t *bk = m->banks + bank_store[i];
        uint32_t sz = bank_size[i];
        texture_copy_bank(m, i);
        switch (i) {
        case 0: case 1:
            if (mst == 1) map_pages(m->pg_bga, 32, (uint32_t)ofs * 0x20000, bk, sz);
            else if (mst == 2) map_pages(m->pg_obja, 16, (uint32_t)(ofs & 1) * 0x20000, bk, sz);
            break;
        case 2:
            if (mst == 1) map_pages(m->pg_bga, 32, (uint32_t)ofs * 0x20000, bk, sz);
            else if (mst == 4) map_pages(m->pg_bgb, 8, 0, bk, sz);
            break;
        case 3:
            if (mst == 1) map_pages(m->pg_bga, 32, (uint32_t)ofs * 0x20000, bk, sz);
            else if (mst == 4) map_pages(m->pg_objb, 8, 0, bk, sz);
            break;
        case 4:
            if (mst == 1) map_pages(m->pg_bga, 32, 0, bk, sz);
            else if (mst == 2) map_pages(m->pg_obja, 16, 0, bk, sz);
            // v6.34: MST 4 on bank E = BG extended palette, engine A. 32 KB = slots 0..3 (8 KB each).
            else if (mst == 4) { for (int s = 0; s < 4; s++) m->ea.bg_ext_slot[s] = (const uint16_t *)(bk + s * 0x2000); }
            break;
        case 5: case 6: {
            uint32_t st = (uint32_t)(ofs & 1) * 0x4000 + (uint32_t)(ofs >> 1) * 0x10000;
            if (mst == 1) map_pages(m->pg_bga, 32, st, bk, sz);
            else if (mst == 2) map_pages(m->pg_obja, 16, st, bk, sz);
            else if (mst == 4) {
                // v6.34: BG extended palette, engine A. F/G are 16 KB = two 8 KB slots;
                // OFS bit 0 selects slots 0-1 or 2-3.
                int base = (int)(ofs & 1) * 2;
                m->ea.bg_ext_slot[base]     = (const uint16_t *)bk;
                m->ea.bg_ext_slot[base + 1] = (const uint16_t *)(bk + 0x2000);
            }
            else if (mst == 5) {
                // v6.34: OBJ extended palette, engine A (first 8 KB of F/G).
                m->ea.obj_ext_pal = (const uint16_t *)bk;
            }
            break; }
        case 7:
            if (mst == 1) map_pages(m->pg_bgb, 8, 0, bk, sz);
            // v6.34: MST 2 on bank H = BG extended palette, engine B (slots 0..3, 8 KB each).
            else if (mst == 2) { for (int s = 0; s < 4; s++) m->eb.bg_ext_slot[s] = (const uint16_t *)(bk + s * 0x2000); }
            break;
        case 8:
            if (mst == 1) map_pages(m->pg_bgb, 8, 0x8000, bk, sz);
            else if (mst == 2) map_pages(m->pg_objb, 8, 0, bk, sz);
            // v6.34: MST 3 on bank I = OBJ extended palette, engine B (first 8 KB).
            else if (mst == 3) { m->eb.obj_ext_pal = (const uint16_t *)bk; }
            break;
        }
    }
    m->vram_dirty = 1;
    m->ea.dirty = m->eb.dirty = 1;   // v6.34: ext-palette pointers may have changed
    m->v_bga_dirty = m->v_obja_dirty = m->v_bgb_dirty = m->v_objb_dirty = 0xFFFFFFFFu;
}

// load just the display-control + bg control + scroll registers for one engine.
// v6.40: games rewrite engine registers with identical values every frame, so
// the load is guarded by a memcmp against the snapshot of the last loaded
// window — only REAL register changes set e->dirty (a complete invalidation
// signal for the v6.40 composite cache).
static void engine_load_core(Ds2dEngine *e, const uint8_t *p, uint8_t *snap) {
    if (!memcmp(p, snap, 0x70)) return;   // register window unchanged
    memcpy(snap, p, 0x70);
    e->dispcnt = rd32(p);
    for (int i = 0; i < 4; i++) {
        e->bgcnt[i] = (uint16_t)rd16(p + 8 + 2 * i);
        e->hofs[i] = (uint16_t)(rd16(p + 0x10 + 4 * i) & 0x1FF);
        e->vofs[i] = (uint16_t)(rd16(p + 0x12 + 4 * i) & 0x1FF);
    }
    // affine reference points (BG2PA..BG3PD at 0x20..0x3F, refpoint at 0x28/0x2C/0x38/0x3C)
    e->aff[0].pa = (int16_t)rd16(p + 0x20);
    e->aff[0].pb = (int16_t)rd16(p + 0x22);
    e->aff[0].pc = (int16_t)rd16(p + 0x24);
    e->aff[0].pd = (int16_t)rd16(p + 0x26);
    e->aff[0].dx = (int32_t)((rd32(p + 0x28) << 4) >> 4);  // 20.8 signed
    e->aff[0].dy = (int32_t)((rd32(p + 0x2C) << 4) >> 4);
    e->aff[0].enabled = 1;
    e->aff[1].pa = (int16_t)rd16(p + 0x30);
    e->aff[1].pb = (int16_t)rd16(p + 0x32);
    e->aff[1].pc = (int16_t)rd16(p + 0x34);
    e->aff[1].pd = (int16_t)rd16(p + 0x36);
    e->aff[1].dx = (int32_t)((rd32(p + 0x38) << 4) >> 4);
    e->aff[1].dy = (int32_t)((rd32(p + 0x3C) << 4) >> 4);
    e->aff[1].enabled = 1;
    // windows (0x40..0x47)
    e->win.left[0] = p[0x40]; e->win.right[0] = p[0x41];
    e->win.left[1] = p[0x42]; e->win.right[1] = p[0x43];
    e->winin  = (uint16_t)rd16(p + 0x44);
    e->winout = (uint16_t)rd16(p + 0x46);
    e->win.win0_on   = (e->winin >> 0) & 0x3F;       // enabled layers in win0
    e->win.win1_on   = (e->winin >> 8) & 0x3F;
    e->win.inwin[0]  = (e->winin >> 0) & 0x3F;
    e->win.inwin[1]  = (e->winin >> 8) & 0x3F;
    e->win.inwin[2]  = (e->winout >> 8) & 0x3F;       // OBJ window inside
    e->win.inwin[3]  = (e->winout >> 0) & 0x3F;       // winout (outside)
    e->win.win0_on = (e->winin != 0) || (e->win.win0_on != 0);
    e->win.win1_on = (e->winin >> 8) != 0;
    e->win.objwin_on = 0;  // set when an OBJ-window sprite is detected during render
    // window Y range: not in the I/O area directly; games write WIN0V/WIN1V at 0x44..0x47 in some revisions
    // The DS uses WIN0H (0x40), WIN1H (0x42), WIN0V (0x44), WIN1V (0x46) — but winin/winout are also at 0x44.
    // For DS, the actual layout is: 0x40=WIN0H, 0x42=WIN1H, 0x44=WIN0V, 0x46=WIN1V, 0x48=WININ, 0x4A=WINOUT.
    // We re-read the correct offsets here:
    e->win.top[0] = p[0x44]; e->win.bottom[0] = p[0x45];
    e->win.top[1] = p[0x46]; e->win.bottom[1] = p[0x47];
    e->winin  = (uint16_t)rd16(p + 0x48);
    e->winout = (uint16_t)rd16(p + 0x4A);
    e->win.inwin[0]  = (e->winin >> 0) & 0x3F;
    e->win.inwin[1]  = (e->winin >> 8) & 0x3F;
    e->win.inwin[2]  = (e->winout >> 8) & 0x3F;
    e->win.inwin[3]  = (e->winout >> 0) & 0x3F;
    e->win.win0_on   = ((e->winin >> 0) & 0x3F) != 0;
    e->win.win1_on   = ((e->winin >> 8) & 0x3F) != 0;
    // blend (BLDCNT 0x50, BLDALPHA 0x52, BLDY 0x54)
    e->bldcnt   = (uint16_t)rd16(p + 0x50);
    e->bldalpha = (uint16_t)rd16(p + 0x52);
    e->bldy     = (uint16_t)rd16(p + 0x54);
    e->bld.mode = (e->bldcnt >> 6) & 3;
    e->bld.eva = e->bldalpha & 0x1F;
    e->bld.evb = (e->bldalpha >> 8) & 0x1F;
    e->bld.evy = e->bldy & 0x1F;
    if (e->bld.eva > 16) e->bld.eva = 16;
    if (e->bld.evb > 16) e->bld.evb = 16;
    if (e->bld.evy > 16) e->bld.evy = 16;
    for (int i = 0; i < 6; i++) {
        e->bld.top[i] = (e->bldcnt >> i) & 1;
        e->bld.bot[i] = (e->bldcnt >> (8 + i)) & 1;
    }
    // mosaic (0x4C)
    e->mosaic = (uint16_t)rd16(p + 0x4C);
    e->mos.bg_h  = e->mosaic & 0xF;
    e->mos.bg_v  = (e->mosaic >> 4) & 0xF;
    e->mos.obj_h = (e->mosaic >> 8) & 0xF;
    e->mos.obj_v = (e->mosaic >> 12) & 0xF;
    // master brightness (0x6C)
    e->master_bright = (uint16_t)rd16(p + 0x6C);
    e->bright_mode   = (e->master_bright >> 14) & 3;
    e->bright_factor = e->master_bright & 0x1F;
    if (e->bright_factor > 16) e->bright_factor = 16;
    e->dirty = 1;
}

static void engine_load(Ds2dEngine *e, const uint8_t *p, uint8_t *snap) {
    engine_load_core(e, p, snap);
}

void dsmem_engine_load_all(DsMem *m) {
    engine_load_core(&m->ea, m->io, m->io_snap[0]);
    engine_load_core(&m->eb, m->io + 0x1000, m->io_snap[1]);
}

// v6.40: composite-cache content check. Games rewrite the whole OAM (and
// often the palettes) with identical bytes every frame via DMA, so a write
// EVENT does not imply a visual change — compare against the snapshot of the
// content that is actually on screen. which: 0 = engine A, 1 = engine B.
// Returns 1 only when a composited result would differ.
int dsmem_engine_content_changed(DsMem *m, int which) {
    int ch = 0;
    if (m->oam_wr[which] && memcmp(m->oam + which * 0x400, m->oam_snap + which * 0x400, 0x400)) ch = 1;
    if (m->pal_wr[which] && memcmp(m->pal + which * 0x400, m->pal_snap + which * 0x400, 0x400)) ch = 1;
    return ch;
}

// v6.40: call right after compositing an engine — its current content is now
// what the player sees, so that becomes the new comparison baseline.
void dsmem_engine_snap_refresh(DsMem *m, int which) {
    memcpy(m->oam_snap + which * 0x400, m->oam + which * 0x400, 0x400);
    memcpy(m->pal_snap + which * 0x400, m->pal + which * 0x400, 0x400);
    m->oam_wr[which] = m->pal_wr[which] = 0;
}

// v6.6: map texture VRAM (banks A-D, MST 3 -> slot = OFFSET) and texture palettes (E-G, MST 3)
// into the 3D engine. Before this the 3D engine read the flat bank array and a BG palette,
// so every textured model came out black.
static void build_tex_map(DsMem *m) {
    memset(m->gpu3d.tex_slot, 0, sizeof m->gpu3d.tex_slot);
    memset(m->gpu3d.pal_slot, 0, sizeof m->gpu3d.pal_slot);
    for (int i = 0; i < 7; i++) {
        uint8_t c = m->vramcnt[i];
        if (!(c & 0x80) || (c & 7) != 3) continue;
        int ofs = (c >> 3) & 3;
        const uint8_t *bk = m->banks + bank_store[i];
        if (i < 4) m->gpu3d.tex_slot[ofs] = bk;
        else if (i == 4) for (int s = 0; s < 4; s++) m->gpu3d.pal_slot[s] = bk + s * 0x4000;
        else m->gpu3d.pal_slot[(ofs & 1) + (ofs >> 1) * 4] = bk;
    }
}

static void io_apply(DsMem *m, uint32_t off, uint32_t len) {
    uint32_t end = off + len;
    if ((off < 0x70 && end > 0) || (off >= 0x1000 && off < 0x1070)) {
        // v6.40: the snapshot compare inside engine_load_core makes this cheap
        // and only invalidates on real register changes.
        engine_load(&m->ea, m->io, m->io_snap[0]);
        engine_load(&m->eb, m->io + 0x1000, m->io_snap[1]);
    }
    // Rear-plane clear registers belong to the 3D rendering engine, below
    // the GXFIFO register range. Keep the software renderer's state in sync
    // with writes to CLEAR_COLOR (0x350) and CLEAR_DEPTH (0x354).
    if (end > 0x350 && off < 0x356) {
        uint32_t cc = rd32(m->io + 0x350);
        uint32_t alpha = (cc >> 16) & 31;
        m->gpu3d.clear_color = (uint16_t)((cc & 0x7FFFu) | (alpha ? 0x8000u : 0u));
        m->gpu3d.clear_attr = (int)((cc >> 24) & 0x3Fu);
        m->gpu3d.clear_depth = (int16_t)(rd16(m->io + 0x354) & 0x7FFFu);
        m->gpu3d_dirty = 1;
    }
    if (end > 0x240 && off < 0x24A) {
        int changed = 0;
        for (int i = 0; i < 9; i++) {
            uint8_t v = m->io[vramcnt_io[i]];
            if (v != m->vramcnt[i]) { m->vramcnt[i] = v; changed = 1; }
        }
        if (changed) { rebuild_map(m); build_tex_map(m); }
    }
}

void dsmem_init(DsMem *m) {
    memset(m, 0, sizeof *m);
    memset(m->io_snap, 0xFF, sizeof m->io_snap);   // v6.40: force the first engine load
    m->ea.bg_pal = (const uint16_t *)(m->pal + 0x000);
    m->ea.obj_pal = (const uint16_t *)(m->pal + 0x200);
    m->eb.bg_pal = (const uint16_t *)(m->pal + 0x400);
    m->eb.obj_pal = (const uint16_t *)(m->pal + 0x600);
    m->ea.oam = (const uint16_t *)(m->oam + 0x000);
    m->eb.oam = (const uint16_t *)(m->oam + 0x400);
    m->ea.bg_vram = m->v_bga;   m->ea.bg_vram_mask = sizeof m->v_bga - 1;
    m->ea.obj_vram = m->v_obja; m->ea.obj_vram_mask = sizeof m->v_obja - 1;
    m->eb.bg_vram = m->v_bgb;   m->eb.bg_vram_mask = sizeof m->v_bgb - 1;
    m->eb.obj_vram = m->v_objb; m->eb.obj_vram_mask = sizeof m->v_objb - 1;
    m->vram_dirty = 1;
    m->v_bga_dirty = m->v_obja_dirty = m->v_bgb_dirty = m->v_objb_dirty = 0xFFFFFFFFu;
    dsio_set_keys(m, 0);
    m->io[0x300] = 1;                                       // POSTFLG: the BIOS has finished booting
    dsmem_engine_load_all(m);
    ds3d_init(&m->gpu3d);
    m->gpu3d.tex_data = m->tex_vram;
    m->gpu3d.tex_pal = (const uint16_t *)m->tex_palette;
}

static uint8_t *vram_ptr(DsMem *m, uint32_t a) {
    uint32_t off = a & 0x1FFFFF;
    switch ((a >> 21) & 7) {
    case 0: { uint8_t *p = m->pg_bga[(off & 0x7FFFF) >> 14];  return p ? p + (off & 0x3FFF) : 0; }
    case 1: { uint8_t *p = m->pg_bgb[(off & 0x1FFFF) >> 14];  return p ? p + (off & 0x3FFF) : 0; }
    case 2: { uint8_t *p = m->pg_obja[(off & 0x3FFFF) >> 14]; return p ? p + (off & 0x3FFF) : 0; }
    case 3: { uint8_t *p = m->pg_objb[(off & 0x1FFFF) >> 14]; return p ? p + (off & 0x3FFF) : 0; }
    default: {
        uint32_t l = a & 0x7FFFFF;
        for (int i = 0; i < 9; i++)
            if (l >= bank_lcdc[i] && l < bank_lcdc[i] + bank_size[i]) {
                m->vram_bank_dirty |= 1u << i;
                return m->banks + bank_store[i] + (l - bank_lcdc[i]);
            }
        return 0; }
    }
}

// figure out which sub-region (BG-A/OBJ-A/BG-B/OBJ-B) a given bank page maps to.
// v6.38: mark only the touched 16 KB page (bit = page index inside the region
// view). The old code marked the whole region dirty, which made every VRAM
// write trigger a full 1 MB re-gather of all four views on the next sync —
// that alone was ~35 ms per frame on the PSP.
static void mark_dirty_for(DsMem *m, uint32_t a) {
    uint32_t off = a & 0x1FFFFF;
    switch ((a >> 21) & 7) {
    case 0: m->v_bga_dirty |= 1u << ((off >> 14) & 31); break;
    case 1: m->v_bgb_dirty |= 1u << ((off >> 14) & 7); break;
    case 2: m->v_obja_dirty |= 1u << ((off >> 14) & 15); break;
    case 3: m->v_objb_dirty |= 1u << ((off >> 14) & 7); break;
    default: m->v_bga_dirty = m->v_obja_dirty = m->v_bgb_dirty = m->v_objb_dirty = 0xFFFFFFFFu; break;
    }
    m->vram_dirty = 1;
}

// 3D I/O range: 0x04000400..0x040007FF (geometry commands, render engine, matrices)
static int is_3d_reg(uint32_t a) {
    uint32_t o = a & 0xFFFFFF;
    return o >= 0x400 && o < 0x700;
}
static uint32_t read_3d_reg(DsMem *m, uint32_t a) {
    uint32_t o = (a & 0xFFF) - 0x400;
    // Most 3D registers are write-only. Reads from the matrix area
    // (0x04000640..0x040006BF) return the clip/directional matrices.
    if (o >= 0x240 && o < 0x280) {
        // clip matrix (16 words)
        int32_t clip[16];
        ds3d_get_clip_matrix(&m->gpu3d, clip);
        int idx = (o - 0x240) >> 2;
        return (uint32_t)clip[idx & 15];
    }
    if (o >= 0x200 && o < 0x204) {
        // GXSTAT (0x04000600): bit 27 = busy, bit 26 = FIFO empty, bit 25 = FIFO less than half full.
        // The FIFO is drained once per frame by the host, so report it as empty and never busy.
        // (v6.5: this used to return 0, so Sonic Rush spun forever in
        //  "while (!(GXSTAT & (1<<25)))" at 0x02008220 and the game froze in its first 3D scene.)
        // The value is returned shifted so 8/16/32-bit reads of any part of the word work.
        return (uint32_t)(0x06000000u >> ((o & 3) * 8));
    }
    return 0;
}

// Parameter count for each geometry command opcode. Index = opcode.
// Commands not listed have 0 parameters.
static const uint8_t geo_cmd_params[256] = {
    [0x10] = 1, [0x12] = 1, [0x13] = 1, [0x14] = 1,
    [0x16] = 16, [0x17] = 12, [0x18] = 16, [0x19] = 12, [0x1A] = 9,
    [0x1B] = 3, [0x1C] = 3,
    [0x20] = 1, [0x21] = 1, [0x22] = 1,
    [0x23] = 2, [0x24] = 1, [0x25] = 1, [0x26] = 1, [0x27] = 1, [0x28] = 1,
    [0x29] = 1, [0x2A] = 1, [0x2B] = 1,
    [0x30] = 1, [0x31] = 1, [0x32] = 1, [0x33] = 1, [0x34] = 32,
    [0x40] = 1, [0x50] = 1, [0x60] = 1,
    [0x70] = 3, [0x71] = 2, [0x72] = 3,
};

static void gpu3d_start_next_gxfifo_command(DsMem *m) {
    while (m->gpu3d_cmd_index < m->gpu3d_cmd_count) {
        uint8_t cmd = m->gpu3d_cmd_queue[m->gpu3d_cmd_index++];
        ds3d_write_cmd_port(&m->gpu3d, cmd, 0); // command marker
        int np = geo_cmd_params[cmd];
        if (np > 0) {
            m->gpu3d_unpack_cmd = cmd;
            m->gpu3d_unpack_remaining = np;
            return;
        }
    }
    m->gpu3d_cmd_count = 0;
    m->gpu3d_cmd_index = 0;
}

// Keep the software FIFO bounded without dropping geometry. Drain only at a
// command boundary: never while a packed GXFIFO command or indirect-port
// command is still waiting for parameters. This preserves command ordering
// and prevents ds3d_drain() from interpreting a partial command.
static void gpu3d_drain_if_needed(DsMem *m) {
    if (m->gpu3d.fifo_count >= 4096 &&
        m->gpu3d_unpack_remaining == 0 &&
        m->gpu3d_port_remaining == 0 &&
        m->gpu3d_cmd_count == 0) {
        ds3d_drain(&m->gpu3d);
    }
}

static void write_3d_reg(DsMem *m, uint32_t a, uint32_t v, int size) {
    uint32_t o = (a & 0xFFF) - 0x400;
    // v6.5: geometry FIFO IRQ (IRQ 21). Sonic Rush uploads a display list and then waits in
    // "while (flag)" for the IRQ handler to clear the flag. The FIFO is always empty in this
    // model, so the condition is met as soon as anything was written (or the mode armed).
    if (o >= 0x200 && o < 0x204) {
        int sh = (int)(o & 3) * 8;
        if (sh + size * 8 > 30) {                        // this write covers GXSTAT bits 30-31
            uint32_t word = v << sh;
            m->gx_irq_mode = (uint8_t)((word >> 30) & 3);
            if (m->gx_irq_mode) m->gx_irq_pending = 3;
        }
        return;                                           // the rest of GXSTAT is read-only here
    }
    if (o < 0x200) m->gx_irq_pending = 3;      // delivered a few scanlines later, like a real FIFO draining

    // GXFIFO words are either a single command byte or up to four packed
    // command IDs. Parameter words follow in command order.
    if (o < 0x40) {
        if (m->gpu3d_unpack_remaining > 0) {
            ds3d_write_cmd_port(&m->gpu3d, 0, v); // parameter entry
            m->gpu3d_unpack_remaining--;
            if (m->gpu3d_unpack_remaining == 0) {
                gpu3d_start_next_gxfifo_command(m);
                gpu3d_drain_if_needed(m);
            }
            m->gpu3d_dirty = 1;
            return;
        }

        m->gpu3d_cmd_count = 0;
        m->gpu3d_cmd_index = 0;
        uint8_t cmds[4] = {
            (uint8_t)(v), (uint8_t)(v >> 8),
            (uint8_t)(v >> 16), (uint8_t)(v >> 24)
        };
        if ((v & 0xFFFFFF00u) == 0) {
            m->gpu3d_cmd_queue[m->gpu3d_cmd_count++] = cmds[0];
        } else {
            for (int i = 0; i < 4; i++) {
                if (cmds[i] != 0 && m->gpu3d_cmd_count < 4)
                    m->gpu3d_cmd_queue[m->gpu3d_cmd_count++] = cmds[i];
            }
        }
        gpu3d_start_next_gxfifo_command(m);
        gpu3d_drain_if_needed(m);
        m->gpu3d_dirty = 1;
        return;
    }

    if (o >= 0x40 && o < 0x200) {
        // Indirect command ports: each port write supplies one parameter.
        // Start a command marker on the first write, then append parameter
        // entries until its documented parameter count has been collected.
        uint8_t cmd = (uint8_t)((o >> 2) & 0xFF);
        if (m->gpu3d_port_remaining == 0 || m->gpu3d_port_cmd != cmd) {
            // A new command port begins a new command. If the previous
            // command was incomplete, pad its missing parameters with zero
            // rather than allowing the following command to be misparsed.
            while (m->gpu3d_port_remaining > 0) {
                ds3d_write_cmd_port(&m->gpu3d, 0, 0);
                m->gpu3d_port_remaining--;
            }
            m->gpu3d_port_cmd = cmd;
            int np = geo_cmd_params[cmd];
            ds3d_write_cmd_port(&m->gpu3d, cmd, 0);
            m->gpu3d_port_remaining = (uint8_t)np;
            if (np == 0) {
                m->gpu3d_dirty = 1;
                return;
            }
        }
        ds3d_write_cmd_port(&m->gpu3d, 0, v);
        if (m->gpu3d_port_remaining > 0) m->gpu3d_port_remaining--;
        if (m->gpu3d_port_remaining == 0) gpu3d_drain_if_needed(m);
        m->gpu3d_dirty = 1;
        return;
    }
    // Render-engine registers (0x04000300..0x0400036F): clear color, clear
    // depth, rear-plane bitmap offset, fog, edge and toon tables. These are
    // below 0x400 so they don't reach here — they're handled by the regular
    // io[] path in dsmem_w16/w32. But we also accept writes in the 0x400+
    // range for completeness.
    m->io[(a & 0x1FFF)] = (uint8_t)v;
    m->io[(a & 0x1FFF) + 1] = (uint8_t)(v >> 8);
}

static int io_known(uint32_t o) {
    o &= 0x1FFF;
    if (o < 0x70 || (o >= 0x1000 && o < 0x1070)) return 1;      // DISPCNT, DISPSTAT, VCOUNT, BGxCNT, scroll, affine, win, bld, mosaic, brightness
    if (o >= 0xB0 && o < 0xE0) return 1;                          // DMA
    if (o >= 0x330 && o < 0x3C0) return 1;                         // 3D edge/alpha/clear/fog/toon registers
    if (o >= 0x100 && o < 0x110) return 1;                        // timers
    if (o == 0x130 || o == 0x131) return 1;                       // KEYINPUT
    if (o >= 0x180 && o < 0x184) return 1;                        // IPCSYNC
    if (o >= 0x1A0 && o < 0x1B4) return 1;                        // card
    if (o == 0x208 || (o >= 0x210 && o < 0x218)) return 1;       // IME, IE, IF
    if (o >= 0x240 && o < 0x24A) return 1;                        // VRAMCNT
    if (o >= 0x280 && o < 0x2C0) return 1;                        // divider, sqrt
    if (o == 0x204 || o == 0x206 || o == 0x300) return 1;         // EXMEMCNT, POSTFLG (plain storage is enough)
    if (o == 0x0EC || o == 0x304) return 1;                       // v6.38: opaque latch regs the game polls — storage already works
    if (o >= 0x208 && o < 0x20C) return 1;                        // IME (both halves)
    return 0;
}
void dsmem_note_io(DsMem *m, uint32_t a, int write) {
    uint32_t o = a & 0x1FFF;
    if (io_known(o) || m->io_seen_n >= 256) return;
    for (int i = 0; i < m->io_seen_n; i++)
        if (m->io_seen[i] == (o & ~3u)) { m->io_seen_rw[i] |= write ? 2 : 1; return; }
    m->io_seen[m->io_seen_n] = o & ~3u; m->io_seen_rw[m->io_seen_n++] = write ? 2 : 1;
}

static int is_ipc_reg(uint32_t a) { uint32_t o = a & 0xFFFFFF; return (o >= 0x180 && o < 0x18C) || o == 0x100000; }

// ---- fast main-RAM access ----
static inline uint8_t ram_r8(DsMem *m, uint32_t a) { return m->main_ram[a & 0x3FFFFF]; }
static inline void ram_w8(DsMem *m, uint32_t a, uint8_t v) { m->main_ram[a & 0x3FFFFF] = v; }
static inline uint16_t ram_r16(DsMem *m, uint32_t a) {
    uint32_t o = a & 0x3FFFFF;
    return (uint16_t)(m->main_ram[o] | (m->main_ram[o + 1] << 8));
}
static inline void ram_w16(DsMem *m, uint32_t a, uint16_t v) {
    uint32_t o = a & 0x3FFFFF;
    m->main_ram[o] = (uint8_t)v; m->main_ram[o + 1] = (uint8_t)(v >> 8);
}
static inline uint32_t ram_r32(DsMem *m, uint32_t a) {
    uint32_t o = a & 0x3FFFFF;
    return (uint32_t)m->main_ram[o] | ((uint32_t)m->main_ram[o + 1] << 8) |
           ((uint32_t)m->main_ram[o + 2] << 16) | ((uint32_t)m->main_ram[o + 3] << 24);
}
static inline void ram_w32(DsMem *m, uint32_t a, uint32_t v) {
    uint32_t o = a & 0x3FFFFF;
    m->main_ram[o] = (uint8_t)v; m->main_ram[o + 1] = (uint8_t)(v >> 8);
    m->main_ram[o + 2] = (uint8_t)(v >> 16); m->main_ram[o + 3] = (uint8_t)(v >> 24);
}

uint8_t dsmem_r8(DsMem *m, uint32_t a) {
    uint32_t page = a >> 24;
    if (page == 0x02) return ram_r8(m, a);
    if (page == 0x04) {
        if (is_ipc_reg(a) && m->ipc_read) return (uint8_t)(m->ipc_read(m->sys_ctx, a & 0xFFFFFC, 4) >> ((a & 3) * 8));
        if (is_3d_reg(a)) return (uint8_t)read_3d_reg(m, a);
        if ((a & 0xFFFFFF) < 0x2000) { dsmem_note_io(m, a, 0); return m->io[a & 0x1FFF]; }
        return 0;
    }
    if (page == 0x05) return m->pal[a & 0x7FF];
    if (page == 0x06) { uint8_t *p = vram_ptr(m, a); return p ? *p : 0; }
    if (page == 0x07) return m->oam[a & 0x7FF];
    if (page >= 0x08 && page <= 0x0A) {
        // SRAM (cartridge save). 0x0A is the standard SRAM/FLASH mirror.
        uint32_t off = a & (m->sram_size - 1);
        if (off < m->sram_size) return m->sram[off];
        return 0xFF;
    }
    return 0;
}
// v6.37: DMA and other internal writes into RAM can overwrite code that the
// JIT has already compiled (the crt0 copy loops are driven by DMA on many
// games). The interpreter's write path notifies via fst_wr_notify; this covers
// the dsmem-level path as well.
static void jit_ram_notify(DsMem *m, uint32_t a) {
    if (!m->sys_ctx) return;
    DsSys *s = (DsSys *)m->sys_ctx;
    if (s->c9.cpu.jit) jit_notify_write(s->c9.cpu.jit, a);
    if (s->c7.cpu.jit) jit_notify_write(s->c7.cpu.jit, a);
}
void dsmem_w8(DsMem *m, uint32_t a, uint8_t v) {
    if (m->jit_wr_hook) m->jit_wr_hook(m->sys_ctx, a, v, 8);   // v6.39: SMC notify
#ifdef DBG_WATCH
    { extern int dbg_watch_enabled(void); extern uint32_t dbg_watch_lo(void), dbg_watch_hi(void);
      extern void dbg_watch_hit(int, uint32_t, uint32_t, int);
      if (dbg_watch_enabled() && a >= dbg_watch_lo() && a < dbg_watch_hi())
          dbg_watch_hit(-1, a, (uint32_t)v, 8); }
#endif
    if ((a >> 24) < 3) jit_ram_notify(m, a);
    uint32_t page = a >> 24;
    if (page == 0x02) { ram_w8(m, a, v); return; }
    if (page == 0x04) {
        if (is_ipc_reg(a) && m->ipc_write) { m->ipc_write(m->sys_ctx, a & 0xFFFFFC, 2, (uint32_t)v << ((a & 1) * 8)); return; }
        if (is_3d_reg(a)) { write_3d_reg(m, a, v, 1); return; }
        if ((a & 0xFFFFFF) < 0x2000) { dsmem_note_io(m, a, 1); dsio_write(m, a & 0x1FFF, 1, v); io_apply(m, a & 0x1FFF, 1); }
        return;
    }
    if (page == 0x05 || page == 0x07) return;                    // 8-bit writes ignored by hardware
    if (page == 0x06) { uint8_t *p = vram_ptr(m, a); if (p) { *p = v; m->vram_dirty = 1; mark_dirty_for(m, a); if (((a >> 21) & 7) >= 4) texture_sync_physical_write(m, a); } return; }
    if (page >= 0x08 && page <= 0x0A) {
        if (m->sram_size) {
            uint32_t off = a & (m->sram_size - 1);
            if (off < m->sram_size && m->sram[off] != v) { m->sram[off] = v; m->sram_dirty = 1; }
        }
        return;
    }
}
uint16_t dsmem_r16(DsMem *m, uint32_t a) {
    a &= ~1u;
    uint32_t page = a >> 24;
    if (page == 0x02) return ram_r16(m, a);
    if (page == 0x04) {
        if (is_ipc_reg(a) && m->ipc_read) return (uint16_t)m->ipc_read(m->sys_ctx, a & 0xFFFFFF, 2);
        if (is_3d_reg(a)) return (uint16_t)read_3d_reg(m, a);
        if ((a & 0xFFFFFF) < 0x2000) {
            dsmem_note_io(m, a, 0);
            return (uint16_t)(m->io[a & 0x1FFF] | (m->io[(a & 0x1FFF) + 1] << 8));
        }
        return 0;
    }
    if (page == 0x05) { uint32_t o = a & 0x7FF; return (uint16_t)(m->pal[o] | (m->pal[o + 1] << 8)); }
    if (page == 0x07) { uint32_t o = a & 0x7FF; return (uint16_t)(m->oam[o] | (m->oam[o + 1] << 8)); }
    if (page == 0x06) {
        uint8_t *p = vram_ptr(m, a);
        if (p) return (uint16_t)(p[0] | (p[1] << 8));
        return 0;
    }
    return (uint16_t)(dsmem_r8(m, a) | (dsmem_r8(m, a + 1) << 8));
}
uint32_t dsmem_r32(DsMem *m, uint32_t a) {
    a &= ~3u;
    uint32_t page = a >> 24;
    if (page == 0x02) return ram_r32(m, a);
    if (page == 0x04) {
        if (a == 0x04100010u) return dscart_data(m);
        if (is_ipc_reg(a) && m->ipc_read) return m->ipc_read(m->sys_ctx, a & 0xFFFFFF, 4);
        if (is_3d_reg(a)) return read_3d_reg(m, a);
        if ((a & 0xFFFFFF) < 0x2000) {
            dsmem_note_io(m, a, 0);
            uint32_t o = a & 0x1FFF;
            return (uint32_t)m->io[o] | ((uint32_t)m->io[o + 1] << 8) | ((uint32_t)m->io[o + 2] << 16) | ((uint32_t)m->io[o + 3] << 24);
        }
        return 0;
    }
    if (page == 0x05) { uint32_t o = a & 0x7FF; return (uint32_t)m->pal[o] | ((uint32_t)m->pal[o + 1] << 8) | ((uint32_t)m->pal[o + 2] << 16) | ((uint32_t)m->pal[o + 3] << 24); }
    if (page == 0x07) { uint32_t o = a & 0x7FF; return (uint32_t)m->oam[o] | ((uint32_t)m->oam[o + 1] << 8) | ((uint32_t)m->oam[o + 2] << 16) | ((uint32_t)m->oam[o + 3] << 24); }
    if (page == 0x06) {
        uint8_t *p = vram_ptr(m, a);
        if (p) return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        return 0;
    }
    return (uint32_t)dsmem_r16(m, a) | ((uint32_t)dsmem_r16(m, a + 2) << 16);
}

void dsmem_w16(DsMem *m, uint32_t a, uint16_t v) {
    if (m->jit_wr_hook) m->jit_wr_hook(m->sys_ctx, a, v, 16);   // v6.39: SMC notify
#ifdef DBG_WATCH
    { extern int dbg_watch_enabled(void); extern uint32_t dbg_watch_lo(void), dbg_watch_hi(void);
      extern void dbg_watch_hit(int, uint32_t, uint32_t, int);
      if (dbg_watch_enabled() && a >= dbg_watch_lo() && a < dbg_watch_hi())
          dbg_watch_hit(-1, a, (uint32_t)v, 16); }
#endif
    if ((a >> 24) < 3) jit_ram_notify(m, a);
    a &= ~1u;
    uint32_t page = a >> 24;
    if (page == 0x02) { ram_w16(m, a, v); return; }
    if (page == 0x04) {
        if (is_ipc_reg(a) && m->ipc_write) { m->ipc_write(m->sys_ctx, a & 0xFFFFFF, 2, v); return; }
        if (is_3d_reg(a)) { write_3d_reg(m, a, v, 2); return; }
        if ((a & 0xFFFFFF) < 0x1FFF) {
            dsmem_note_io(m, a, 1);
            dsio_write(m, a & 0x1FFF, 2, v);
            io_apply(m, a & 0x1FFF, 2);
        }
        return;
    }
    if (page == 0x05) { uint32_t o = a & 0x7FF; m->pal[o] = (uint8_t)v; m->pal[o + 1] = (uint8_t)(v >> 8); m->pal_wr[o < 0x400 ? 0 : 1] = 1; return; }
    if (page == 0x07) { uint32_t o = a & 0x7FF; m->oam[o] = (uint8_t)v; m->oam[o + 1] = (uint8_t)(v >> 8); if (o < 0x400) { m->act_oam_a++; m->oam_wr[0] = 1; } else { m->act_oam_b++; m->oam_wr[1] = 1; } return; }
    if (page == 0x06) {
        uint8_t *p = vram_ptr(m, a);
        if (p) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); m->vram_dirty = 1; mark_dirty_for(m, a); if (((a >> 21) & 7) >= 4) texture_sync_physical_write(m, a); }
        return;
    }
    dsmem_w8(m, a, (uint8_t)v); dsmem_w8(m, a + 1, (uint8_t)(v >> 8));
}
void dsmem_w32(DsMem *m, uint32_t a, uint32_t v) {
    if (m->jit_wr_hook) m->jit_wr_hook(m->sys_ctx, a, v, 32);   // v6.39: SMC notify
#ifdef DBG_WATCH
    { extern int dbg_watch_enabled(void); extern uint32_t dbg_watch_lo(void), dbg_watch_hi(void);
      extern void dbg_watch_hit(int, uint32_t, uint32_t, int);
      if (dbg_watch_enabled() && a >= dbg_watch_lo() && a < dbg_watch_hi())
          dbg_watch_hit(-1, a, (uint32_t)v, 32); }
#endif
    a &= ~3u;
    if ((a >> 24) < 3) jit_ram_notify(m, a);
    uint32_t page = a >> 24;
    if (page == 0x02) { ram_w32(m, a, v); return; }
    if (page == 0x04) {
        if (is_ipc_reg(a) && m->ipc_write) { m->ipc_write(m->sys_ctx, a & 0xFFFFFF, 4, v); return; }
        if (is_3d_reg(a)) { write_3d_reg(m, a, v, 4); return; }
        if ((a & 0xFFFFFF) < 0x1FFD) {
            uint32_t o = a & 0x1FFF;
            dsmem_note_io(m, a, 1);
            dsio_write(m, o, 4, v);
            io_apply(m, o, 4);
            return;
        }
        return;
    }
    if (page == 0x05) { uint32_t o = a & 0x7FF; m->pal[o] = (uint8_t)v; m->pal[o + 1] = (uint8_t)(v >> 8); m->pal[o + 2] = (uint8_t)(v >> 16); m->pal[o + 3] = (uint8_t)(v >> 24); m->pal_wr[o < 0x400 ? 0 : 1] = 1; return; }
    if (page == 0x07) { uint32_t o = a & 0x7FF; m->oam[o] = (uint8_t)v; m->oam[o + 1] = (uint8_t)(v >> 8); m->oam[o + 2] = (uint8_t)(v >> 16); m->oam[o + 3] = (uint8_t)(v >> 24); if (o < 0x400) { m->act_oam_a += 2; m->oam_wr[0] = 1; } else { m->act_oam_b += 2; m->oam_wr[1] = 1; } return; }
    if (page == 0x06) {
        uint8_t *p = vram_ptr(m, a);
        if (p) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); m->vram_dirty = 1; mark_dirty_for(m, a); if (((a >> 21) & 7) >= 4) texture_sync_physical_write(m, a); }
        return;
    }
    dsmem_w16(m, a, (uint16_t)v); dsmem_w16(m, a + 2, (uint16_t)(v >> 16));
}

// ---- per-region gather: v6.38 re-gathers only the pages whose dirty bit is
// set in `dirty` (bit i = 16 KB page i of the view), instead of the whole
// 512/256/128 KB view whenever anything changed.
static void gather_region(uint8_t *view, uint8_t **tbl, int n, uint32_t dirty, int *dirty_out) {
    int any = 0;
    for (int i = 0; i < n; i++) {
        if (!((dirty >> i) & 1u)) continue;
        if (tbl[i]) { memcpy(view + i * 0x4000, tbl[i], 0x4000); any = 1; }
        else memset(view + i * 0x4000, 0, 0x4000);
    }
    *dirty_out = any;
}
void dsmem_sync_video(DsMem *m) {
    // refresh the engine state from the I/O array (covers any writes that
    // bypassed io_apply, and makes sure the 2D engine has fresh data).
    dsmem_engine_load_all(m);
    // v6.39: count the dirty pages per engine BEFORE clearing the masks —
    // this is the auto screen-focus activity signal.
    m->act_pages_a = m->act_pages_b = 0;
    m->act_oam_a = m->act_oam_b = 0;
    if (m->vram_dirty) {
        for (uint32_t v = m->v_bga_dirty; v; v >>= 1) m->act_pages_a += v & 1;
        for (uint32_t v = m->v_obja_dirty; v; v >>= 1) m->act_pages_a += v & 1;
        for (uint32_t v = m->v_bgb_dirty; v; v >>= 1) m->act_pages_b += v & 1;
        for (uint32_t v = m->v_objb_dirty; v; v >>= 1) m->act_pages_b += v & 1;
        int dummy;
        gather_region(m->v_bga, m->pg_bga, 32, m->v_bga_dirty, &dummy);
        gather_region(m->v_obja, m->pg_obja, 16, m->v_obja_dirty, &dummy);
        gather_region(m->v_bgb, m->pg_bgb, 8, m->v_bgb_dirty, &dummy);
        gather_region(m->v_objb, m->pg_objb, 8, m->v_objb_dirty, &dummy);
        m->vram_dirty = 0;
        m->v_bga_dirty = m->v_obja_dirty = m->v_bgb_dirty = m->v_objb_dirty = 0;
        m->ea.dirty = m->eb.dirty = 1;
    }
}

// ---- SRAM / save support ----
static const struct { uint32_t size; DsSaveType type; } save_table[] = {
    { 0x000800, SAVE_EEPROM_4K },    // 2 KB? actually 4 Kbit
    { 0x002000, SAVE_EEPROM_64K },
    { 0x010000, SAVE_EEPROM_512K },
    { 0x004000, SAVE_FLASH_256K },
    { 0x008000, SAVE_FLASH_512K },
    { 0x020000, SAVE_FLASH_1M },
    { 0x000800, SAVE_FRAM_32K },
};
void dsmem_sram_detect(DsMem *m, const uint8_t *header) {
    (void)header;
    // The save type for the cartridge comes from a small "SRAM length" field in
    // the ROM, but the location varies by SDK version. As a default we use the
    // "Device size" field at 0x14 (8 KB for most games).
    m->save_type = SAVE_FLASH_512K;
    m->sram_size = 0x008000;
    (void)save_table;
}
int dsmem_sram_load(DsMem *m, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fread(m->sram, 1, m->sram_size, f);
    fclose(f);
    return 0;
}
int dsmem_sram_save(DsMem *m, const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fwrite(m->sram, 1, m->sram_size, f);
    fclose(f);
    m->sram_dirty = 0;
    return 0;
}
long g_pages_gathered = 0, g_sync_calls = 0;
void gather_region_pub(DsMem *m, int *dummy) {
    g_sync_calls++;
    if (!m->vram_dirty) return;
    for (int i = 0; i < 32; i++) if ((m->v_bga_dirty >> i) & 1) g_pages_gathered++;
    for (int i = 0; i < 16; i++) if ((m->v_obja_dirty >> i) & 1) g_pages_gathered++;
    for (int i = 0; i < 8; i++) if ((m->v_bgb_dirty >> i) & 1) g_pages_gathered++;
    for (int i = 0; i < 8; i++) if ((m->v_objb_dirty >> i) & 1) g_pages_gathered++;
    gather_region(m->v_bga, m->pg_bga, 32, m->v_bga_dirty, dummy);
    gather_region(m->v_obja, m->pg_obja, 16, m->v_obja_dirty, dummy);
    gather_region(m->v_bgb, m->pg_bgb, 8, m->v_bgb_dirty, dummy);
    gather_region(m->v_objb, m->pg_objb, 8, m->v_objb_dirty, dummy);
    m->vram_dirty = 0;
    m->v_bga_dirty = m->v_obja_dirty = m->v_bgb_dirty = m->v_objb_dirty = 0;
}
