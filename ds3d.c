// DS 3D engine — software renderer implementation (v5).
//
// Geometry command IDs follow the Nintendo DS command-port map:
//   0x40 BEGIN_VTXS, 0x41 END_VTXS, 0x50 SWAP_BUFFERS,
//   0x60 VIEWPORT. The command-port address is 0x04000400 + id * 4.
// GXFIFO packed command words are decoded in dsmem.c; the FIFO here stores
// command markers followed by their parameter words.
//
// Pipeline: ARM9 writes -> GXFIFO/command ports -> FIFO -> ds3d_drain()
// -> matrix/vertex assembly -> software rasterizer -> BG0 3D framebuffer.

#include "ds3d.h"
#include "dsmem.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>

#define FIXED_SHIFT 12
#define FIXED_ONE   (1 << FIXED_SHIFT)
#define SEXT10(v)   ((int32_t)((uint32_t)(v) << 22) >> 22)   // sign-extend a 10-bit field

// Detailed per-pixel diagnostics are useful when auditing the rasterizer, but
// updating several counters for every candidate pixel is expensive on PSP.
// Host regression tests define DS3D_DIAGNOSTICS to retain the full counters.
#ifdef DS3D_DIAGNOSTICS
#define DS3D_DIAG_INC(field) (++g->field)
#define DS3D_DIAG_TEXFMT(fmt) (++g->diag_tex_format[(fmt)])
#else
#define DS3D_DIAG_INC(field) ((void)0)
#define DS3D_DIAG_TEXFMT(fmt) ((void)0)
#endif

// =============== Matrix math ===============
static void mat_identity(Ds3dMatrix *m) {
    static const int32_t id[16] = {FIXED_ONE,0,0,0, 0,FIXED_ONE,0,0, 0,0,FIXED_ONE,0, 0,0,0,FIXED_ONE};
    memcpy(m->m, id, sizeof id);
}
// v6.6: matrices are COLUMN-major like the DS hardware / OpenGL: element (row r, column c) is
// m[c*4 + r], so the translation sits in m[12..14] and the perspective "-1" in m[11].
// This is also the order of the 16 parameter words of MTX_LOAD_4x4 / MTX_MULT_4x4.
// The old code read the parameters as row-major, so translation and projection ended up in the
// wrong cells and every 3D model collapsed into a point at the screen centre.
static void mat_mul(Ds3dMatrix *r, const Ds3dMatrix *a, const Ds3dMatrix *b) {   // r = a * b
    Ds3dMatrix out;
    for (int c = 0; c < 4; c++)
        for (int row = 0; row < 4; row++) {
            int64_t s = 0;
            for (int k = 0; k < 4; k++) s += (int64_t)a->m[k*4+row] * b->m[c*4+k];
            out.m[c*4+row] = (int32_t)(s >> FIXED_SHIFT);
        }
    *r = out;
}
// 4x3 / 3x3 operands are expanded to full 4x4 by load_matrix, so the plain product is exact.
static void mat_mul_4x3(Ds3dMatrix *r, const Ds3dMatrix *a, const Ds3dMatrix *b) { mat_mul(r, a, b); }
static void mat_mul_3x3(Ds3dMatrix *r, const Ds3dMatrix *a, const Ds3dMatrix *b) { mat_mul(r, a, b); }
static void mat_translate(Ds3dMatrix *m, int32_t x, int32_t y, int32_t z) {
    Ds3dMatrix t; mat_identity(&t);
    t.m[12] = x; t.m[13] = y; t.m[14] = z;
    mat_mul(m, m, &t);                                   // M = M * T (post-multiply, like glTranslate)
}
static void mat_scale(Ds3dMatrix *m, int32_t x, int32_t y, int32_t z) {
    Ds3dMatrix s; mat_identity(&s);
    s.m[0] = x; s.m[5] = y; s.m[10] = z;
    mat_mul(m, m, &s);
}

// =============== Init ===============
void ds3d_init(Ds3d *g) {
    memset(g, 0, sizeof *g);
    mat_identity(&g->proj);
    mat_identity(&g->pos);
    mat_identity(&g->dir);
    mat_identity(&g->tex);
    g->mode = DS3D_MTX_POSITION;
    g->cur_color = 0x7FFF;
    g->poly_attr = 0x001F00C0;
    g->clear_color = 0x8000;  // opaque black rear plane
    g->clear_depth = 0x7FFF;
    g->vp_x = 0; g->vp_y = 0; g->vp_w = DS3D_W; g->vp_h = DS3D_H;
}
void ds3d_reset(Ds3d *g) { ds3d_init(g); }

// =============== FIFO ===============
void ds3d_write_gxfifo(Ds3d *g, uint32_t word) {
    if (g->fifo_count >= 8192) { g->diag_fifo_dropped++; return;}
    uint8_t cmd = word & 0xFF;
    g->fifo_cmd[g->fifo_tail] = cmd;
    g->fifo_param[g->fifo_tail] = word;
    g->fifo_tail = (g->fifo_tail + 1) & 8191;
    g->fifo_count++;
}
void ds3d_write_cmd_port(Ds3d *g, uint8_t cmd, uint32_t param) {
    if (g->fifo_count >= 8192) { g->diag_fifo_dropped++; return;}
    g->fifo_cmd[g->fifo_tail] = cmd;
    g->fifo_param[g->fifo_tail] = param;
    g->fifo_tail = (g->fifo_tail + 1) & 8191;
    g->fifo_count++;
}

static uint32_t ds3d_vertex_lit_color(const Ds3d *g);

// =============== Vertex transform ===============
static void transform_vertex(Ds3d *g, int32_t inx, int32_t iny, int32_t inz,
                             Ds3dVertex *out) {
    // input vertex in 20.12; matrices are 20.12 column-major
    const Ds3dMatrix *p = &g->pos;
    int32_t x = (int32_t)(((int64_t)p->m[0]*inx + (int64_t)p->m[4]*iny + (int64_t)p->m[8]*inz  + (int64_t)p->m[12]*FIXED_ONE) >> FIXED_SHIFT);
    int32_t y = (int32_t)(((int64_t)p->m[1]*inx + (int64_t)p->m[5]*iny + (int64_t)p->m[9]*inz  + (int64_t)p->m[13]*FIXED_ONE) >> FIXED_SHIFT);
    int32_t z = (int32_t)(((int64_t)p->m[2]*inx + (int64_t)p->m[6]*iny + (int64_t)p->m[10]*inz + (int64_t)p->m[14]*FIXED_ONE) >> FIXED_SHIFT);
    int32_t w = (int32_t)(((int64_t)p->m[3]*inx + (int64_t)p->m[7]*iny + (int64_t)p->m[11]*inz + (int64_t)p->m[15]*FIXED_ONE) >> FIXED_SHIFT);
    const Ds3dMatrix *pr = &g->proj;
    int64_t cx = (int64_t)pr->m[0]*x + (int64_t)pr->m[4]*y + (int64_t)pr->m[8]*z  + (int64_t)pr->m[12]*w;
    int64_t cy = (int64_t)pr->m[1]*x + (int64_t)pr->m[5]*y + (int64_t)pr->m[9]*z  + (int64_t)pr->m[13]*w;
    int64_t cz = (int64_t)pr->m[2]*x + (int64_t)pr->m[6]*y + (int64_t)pr->m[10]*z + (int64_t)pr->m[14]*w;
    int64_t cw = (int64_t)pr->m[3]*x + (int64_t)pr->m[7]*y + (int64_t)pr->m[11]*z + (int64_t)pr->m[15]*w;
    out->x = (int32_t)(cx >> FIXED_SHIFT);               // clip coordinates, 20.12
    out->y = (int32_t)(cy >> FIXED_SHIFT);
    out->z = (int32_t)(cz >> FIXED_SHIFT);
    out->w = (int32_t)(cw >> FIXED_SHIFT);
    if (out->w == 0) out->w = 1;
    if ((g->poly_attr & 0x0Fu) && (g->dif_amb || g->spe_emi) &&
        (g->cur_normal[0] || g->cur_normal[1] || g->cur_normal[2]))
        g->diag_lit_vertices++;
    else
        g->diag_lighting_fallbacks++;
    uint32_t vertex_color = ds3d_vertex_lit_color(g);
    out->r = (uint8_t)(vertex_color & 31);
    out->g = (uint8_t)((vertex_color >> 5) & 31);
    out->b = (uint8_t)((vertex_color >> 10) & 31);
    out->a = (uint8_t)((g->poly_attr >> 16) & 31);

    // TEXIMAGE_PARAM selects one of the DS texture-coordinate generation
    // modes. Mode 1 transforms the supplied TEXCOORD through the texture
    // matrix. cur_texcoord is 8.8 fixed; the matrix uses 20.12 fixed.
    // Convert to 20.12, apply the first two rows of the 4x4 matrix, then
    // convert back to 8.8 for perspective-correct interpolation.
    out->u = g->cur_texcoord[0];
    out->v = g->cur_texcoord[1];
    if (((g->tex_param >> 30) & 3) == 1) {
        int64_t tu = (int64_t)g->cur_texcoord[0] << 4;
        int64_t tv = (int64_t)g->cur_texcoord[1] << 4;
        int64_t tx = (int64_t)g->tex.m[0] * tu +
                     (int64_t)g->tex.m[4] * tv +
                     (int64_t)g->tex.m[12] * FIXED_ONE;
        int64_t ty = (int64_t)g->tex.m[1] * tu +
                     (int64_t)g->tex.m[5] * tv +
                     (int64_t)g->tex.m[13] * FIXED_ONE;
        tx >>= FIXED_SHIFT;
        ty >>= FIXED_SHIFT;
        tx >>= 4;
        ty >>= 4;
        if (tx > INT32_MAX) tx = INT32_MAX;
        if (tx < INT32_MIN) tx = INT32_MIN;
        if (ty > INT32_MAX) ty = INT32_MAX;
        if (ty < INT32_MIN) ty = INT32_MIN;
        out->u = (int32_t)tx;
        out->v = (int32_t)ty;
    }
}

// =============== Polygon emit ===============
static void add_polygon(Ds3d *g, int n) {
    if (g->poly_n >= (int)(sizeof g->polys / sizeof g->polys[0])) { g->diag_poly_overflow++; return; }
    // Keep vertices in homogeneous clip space. Clipping is performed after
    // all geometry commands have been drained, so triangles crossing the
    // near plane are clipped instead of being discarded wholesale.
    Ds3dPolygon *p = &g->polys[g->poly_n++];
    p->n = n;
    for (int i = 0; i < n; i++) p->v[i] = g->pending[i];
    p->poly_attr = g->poly_attr;
    p->tex_param = g->tex_param;
    p->pltt_base = g->pltt_base;
    p->polygon_id = (uint8_t)((g->poly_attr >> 24) & 0x3F);
    p->alpha = (uint8_t)((g->poly_attr >> 16) & 31);
    p->mode = (uint8_t)((g->poly_attr >> 4) & 3);
    p->light_mask = (uint8_t)(g->poly_attr & 0x0F);
}

// Assemble all four DS primitive modes. Triangle/quad strips reuse the
// previous vertices; treating them as independent groups drops most of the
// model geometry (Sonic Rush uses strips extensively).
static void push_vertex(Ds3d *g, const Ds3dVertex *v) {
    g->diag_vertices++;
    if (g->poly_type == 0) {                 // independent triangles
        g->pending[g->poly_vertex_count++] = *v;
        if (g->poly_vertex_count == 3) {
            add_polygon(g, 3);
            g->poly_vertex_count = 0;
        }
    } else if (g->poly_type == 1) {          // independent quads
        g->pending[g->poly_vertex_count++] = *v;
        if (g->poly_vertex_count == 4) {
            add_polygon(g, 4);
            g->poly_vertex_count = 0;
        }
    } else if (g->poly_type == 2) {          // triangle strip
        if (g->poly_vertex_count < 2) {
            g->pending[g->poly_vertex_count++] = *v;
            return;
        }
        if (g->poly_vertex_count == 2) {
            g->pending[2] = *v;
            if (g->poly_strip_flip) {
                Ds3dVertex t = g->pending[0];
                g->pending[0] = g->pending[1];
                g->pending[1] = t;
            }
            add_polygon(g, 3);
            // Keep the last two original strip vertices, not the winding-swapped copy.
            if (g->poly_strip_flip) {
                Ds3dVertex t = g->pending[0];
                g->pending[0] = g->pending[1];
                g->pending[1] = t;
            }
            g->pending[0] = g->pending[1];
            g->pending[1] = g->pending[2];
            g->poly_vertex_count = 2;
            g->poly_strip_flip ^= 1;
        }
    } else {                                 // quad strip: append pairs
        g->pending[g->poly_vertex_count++] = *v;
        if (g->poly_vertex_count == 4) {
            Ds3dVertex quad[4] = {g->pending[0], g->pending[1], g->pending[3], g->pending[2]};
            memcpy(g->pending, quad, sizeof quad);
            add_polygon(g, 4);
            // The next quad starts with the most recently supplied pair.
            g->pending[0] = g->pending[3];
            g->pending[1] = g->pending[2];
            g->poly_vertex_count = 2;
        }
    }
}

// =============== Command parameter table ===============
static const uint8_t cmd_param_count[256] = {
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

static void load_matrix(Ds3dMatrix *m, const uint32_t *params, int n) {
    mat_identity(m);
    if (n == 16) { for (int i = 0; i < 16; i++) m->m[i] = (int32_t)params[i]; }
    else if (n == 12) {                                   // 4 columns x 3 rows, last row = 0 0 0 1
        for (int c = 0; c < 4; c++) for (int r = 0; r < 3; r++) m->m[c*4+r] = (int32_t)params[c*3+r];
    } else if (n == 9) {                                  // 3 columns x 3 rows
        for (int c = 0; c < 3; c++) for (int r = 0; r < 3; r++) m->m[c*4+r] = (int32_t)params[c*3+r];
    }
}

// Evaluate DS fixed-function diffuse/ambient lighting for the next vertex.
// DS lighting is vertex state: NORMAL updates the current normal, while the
// actual color is evaluated when a vertex is submitted. Doing it in NORMAL
// (the old v6.20 behavior) made COLOR/NORMAL command ordering incorrect and
// caused stale colors to leak between vertices.
//
// v6.37: this used double precision + sqrt() per vertex. The PSP has no
// hardware double — every lit vertex paid for software float emulation,
// which showed up as 30-60 ms/frame on Sonic Rush (2000+ lit vertices).
// All math is now int64 fixed-point; the 5-bit output channels are far
// coarser than the 16-bit intermediate precision, so the result matches
// the old one (verified against the reference renderer).
static int64_t lit_isqrt64(int64_t v) {
    if (v <= 0) return 0;
    int64_t root = 0, bit = (int64_t)1 << 62;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= root + bit) { v -= root + bit; root = (root >> 1) + bit; }
        else root >>= 1;
        bit >>= 2;
    }
    return root;
}

static uint32_t ds3d_vertex_lit_color(const Ds3d *g) {
    if ((g->poly_attr & 0x0Fu) == 0 || (g->dif_amb == 0 && g->spe_emi == 0))
        return g->cur_color & 0x7FFFu;

    // transformed normal (dir matrix is 20.12, cur_normal is 1.3.9)
    int64_t nx = ((int64_t)g->dir.m[0] * g->cur_normal[0] +
                  (int64_t)g->dir.m[4] * g->cur_normal[1] +
                  (int64_t)g->dir.m[8] * g->cur_normal[2]) >> 12;
    int64_t ny = ((int64_t)g->dir.m[1] * g->cur_normal[0] +
                  (int64_t)g->dir.m[5] * g->cur_normal[1] +
                  (int64_t)g->dir.m[9] * g->cur_normal[2]) >> 12;
    int64_t nz = ((int64_t)g->dir.m[2] * g->cur_normal[0] +
                  (int64_t)g->dir.m[6] * g->cur_normal[1] +
                  (int64_t)g->dir.m[10] * g->cur_normal[2]) >> 12;
    int64_t nl = lit_isqrt64(nx * nx + ny * ny + nz * nz);
    if (nl <= 0) return g->cur_color & 0x7FFFu;
    // normalize to Q16
    nx = nx * 65536 / nl;
    ny = ny * 65536 / nl;
    nz = nz * 65536 / nl;

    uint16_t diffuse = (uint16_t)(g->dif_amb & 0x7FFFu);
    uint16_t ambient = (uint16_t)((g->dif_amb >> 16) & 0x7FFFu);
    uint16_t emission = (uint16_t)((g->spe_emi >> 16) & 0x7FFFu);
    int dr = (g->dif_amb & 0x8000u) ? (int)(g->cur_color & 31u) : (diffuse & 31);
    int dg = (g->dif_amb & 0x8000u) ? (int)((g->cur_color >> 5) & 31u) : ((diffuse >> 5) & 31);
    int db = (g->dif_amb & 0x8000u) ? (int)((g->cur_color >> 10) & 31u) : ((diffuse >> 10) & 31);
    int64_t rr = (int64_t)(ambient & 31) + (int64_t)(emission & 31);
    int64_t gg = (int64_t)((ambient >> 5) & 31) + (int64_t)((emission >> 5) & 31);
    int64_t bb = (int64_t)((ambient >> 10) & 31) + (int64_t)((emission >> 10) & 31);

    int64_t dr_acc = 0, dg_acc = 0, db_acc = 0;
    for (int i = 0; i < 4; ++i) {
        if (!(g->poly_attr & (1u << i))) continue;
        uint32_t lv = g->light_vec[i], lc = g->light_col[i];
        int64_t lx = SEXT10(lv);
        int64_t ly = SEXT10(lv >> 10);
        int64_t lz = SEXT10(lv >> 20);
        int64_t ll = lit_isqrt64(lx * lx + ly * ly + lz * lz);
        if (ll <= 0) continue;
        lx = lx * 65536 / ll;
        ly = ly * 65536 / ll;
        lz = lz * 65536 / ll;
        int64_t dot = (nx * lx + ny * ly + nz * lz) >> 16;   // Q16 dot product
        if (dot <= 0) continue;
        if (dot > 65536) dot = 65536;
        int lr = (int)(lc & 31u), lg = (int)((lc >> 5) & 31u), lb = (int)((lc >> 10) & 31u);
        dr_acc += (int64_t)dr * lr * dot;
        dg_acc += (int64_t)dg * lg * dot;
        db_acc += (int64_t)db * lb * dot;
    }
    // rr += dr * lr * dot / 31, summed over lights, rounded once at the end
    const int64_t DEN = 31 * 65536;
    int r = (int)((rr * DEN + dr_acc + DEN / 2) / DEN);
    int gr = (int)((gg * DEN + dg_acc + DEN / 2) / DEN);
    int b = (int)((bb * DEN + db_acc + DEN / 2) / DEN);
    if (r > 31) r = 31; if (gr > 31) gr = 31; if (b > 31) b = 31;
    if (r < 0) r = 0; if (gr < 0) gr = 0; if (b < 0) b = 0;
    return (uint32_t)(r | (gr << 5) | (b << 10));
}

static void exec_cmd(Ds3d *g, uint8_t cmd, const uint32_t *params, int np) {
    (void)np;
    g->cmd_hist[cmd]++;
    g->diag_cmd_total++;
    switch (cmd) {
    case 0x00: break;
    case 0x10: g->mode = (int)params[0] & 3; break;
    case 0x11: // MTX_PUSH
        if (g->mode == DS3D_MTX_PROJECTION) g->proj_stack[0] = g->proj;
        else if (g->mode == DS3D_MTX_POSITION && g->pos_sp < 32) g->pos_stack[g->pos_sp++] = g->pos;
        else if (g->mode == DS3D_MTX_POSITION_VECTOR) {
            if (g->pos_sp < 32) g->pos_stack[g->pos_sp++] = g->pos;
            if (g->dir_sp < 32) g->dir_stack[g->dir_sp++] = g->dir;
        }
        break;
    case 0x12: { // MTX_POP
        int off = (int8_t)(params[0] & 0xFF);
        if (g->mode == DS3D_MTX_PROJECTION) g->proj = g->proj_stack[0];
        else if (g->mode == DS3D_MTX_POSITION) {
            g->pos_sp -= off; if (g->pos_sp < 0) g->pos_sp = 0; if (g->pos_sp >= 32) g->pos_sp = 31;
            g->pos = g->pos_stack[g->pos_sp];
        } else if (g->mode == DS3D_MTX_POSITION_VECTOR) {
            g->pos_sp -= off; if (g->pos_sp < 0) g->pos_sp = 0; if (g->pos_sp >= 32) g->pos_sp = 31;
            g->pos = g->pos_stack[g->pos_sp];
            g->dir_sp -= off; if (g->dir_sp < 0) g->dir_sp = 0; if (g->dir_sp >= 32) g->dir_sp = 31;
            g->dir = g->dir_stack[g->dir_sp];
        }
        break;
    }
    case 0x13: { // MTX_STORE
        int slot = (int)params[0] & 31;
        if (g->mode == DS3D_MTX_PROJECTION) g->proj_saved[0] = g->proj;
        else if (g->mode == DS3D_MTX_POSITION && slot < 32) g->pos_saved[slot] = g->pos;
        else if (g->mode == DS3D_MTX_POSITION_VECTOR && slot < 32) { g->pos_saved[slot] = g->pos; g->dir_saved[slot] = g->dir; }
        else if (g->mode == DS3D_MTX_TEXTURE) g->tex_saved[0] = g->tex;
        break;
    }
    case 0x14: { // MTX_RESTORE
        int slot = (int)params[0] & 31;
        if (g->mode == DS3D_MTX_PROJECTION) g->proj = g->proj_saved[0];
        else if (g->mode == DS3D_MTX_POSITION && slot < 32) g->pos = g->pos_saved[slot];
        else if (g->mode == DS3D_MTX_POSITION_VECTOR && slot < 32) { g->pos = g->pos_saved[slot]; g->dir = g->dir_saved[slot]; }
        else if (g->mode == DS3D_MTX_TEXTURE) g->tex = g->tex_saved[0];
        break;
    }
    case 0x15: // MTX_IDENTITY
        if (g->mode == DS3D_MTX_PROJECTION) mat_identity(&g->proj);
        else if (g->mode == DS3D_MTX_POSITION) mat_identity(&g->pos);
        else if (g->mode == DS3D_MTX_POSITION_VECTOR) { mat_identity(&g->pos); mat_identity(&g->dir); }
        else if (g->mode == DS3D_MTX_TEXTURE) mat_identity(&g->tex);
        break;
    case 0x16: case 0x17: { // MTX_LOAD_4x4 / 4x3
        Ds3dMatrix tmp; load_matrix(&tmp, params, cmd == 0x16 ? 16 : 12);
        if (g->mode == DS3D_MTX_PROJECTION) g->proj = tmp;
        else if (g->mode == DS3D_MTX_POSITION) g->pos = tmp;
        else if (g->mode == DS3D_MTX_POSITION_VECTOR) { g->pos = tmp; g->dir = tmp; }
        else if (g->mode == DS3D_MTX_TEXTURE) g->tex = tmp;
        break;
    }
    case 0x18: case 0x19: case 0x1A: { // MTX_MULT_4x4 / 4x3 / 3x3
        Ds3dMatrix tmp; int n = cmd == 0x18 ? 16 : cmd == 0x19 ? 12 : 9;
        load_matrix(&tmp, params, n);
        if (g->mode == DS3D_MTX_PROJECTION) (cmd == 0x1A ? mat_mul_3x3 : cmd == 0x19 ? mat_mul_4x3 : mat_mul)(&g->proj, &g->proj, &tmp);
        else if (g->mode == DS3D_MTX_POSITION) (cmd == 0x1A ? mat_mul_3x3 : cmd == 0x19 ? mat_mul_4x3 : mat_mul)(&g->pos, &g->pos, &tmp);
        else if (g->mode == DS3D_MTX_POSITION_VECTOR) {
            (cmd == 0x1A ? mat_mul_3x3 : cmd == 0x19 ? mat_mul_4x3 : mat_mul)(&g->pos, &g->pos, &tmp);
            mat_mul_3x3(&g->dir, &g->dir, &tmp);
        }
        else if (g->mode == DS3D_MTX_TEXTURE) (cmd == 0x1A ? mat_mul_3x3 : cmd == 0x19 ? mat_mul_4x3 : mat_mul)(&g->tex, &g->tex, &tmp);
        break;
    }
    case 0x1B: { // MTX_SCALE
        int32_t x = (int32_t)params[0], y = (int32_t)params[1], z = (int32_t)params[2];
        if (g->mode == DS3D_MTX_POSITION || g->mode == DS3D_MTX_POSITION_VECTOR) mat_scale(&g->pos, x, y, z);
        else if (g->mode == DS3D_MTX_TEXTURE) mat_scale(&g->tex, x, y, z);
        break;
    }
    case 0x1C: { // MTX_TRANS
        int32_t x = (int32_t)params[0], y = (int32_t)params[1], z = (int32_t)params[2];
        if (g->mode == DS3D_MTX_POSITION || g->mode == DS3D_MTX_POSITION_VECTOR) mat_translate(&g->pos, x, y, z);
        else if (g->mode == DS3D_MTX_TEXTURE) mat_translate(&g->tex, x, y, z);
        break;
    }
    case 0x20: g->cur_color = params[0] & 0x7FFF; g->diag_color_commands++; break;
    case 0x21: {
        int32_t nx = SEXT10(params[0]) << 4;
        int32_t ny = SEXT10(params[0] >> 10) << 4;
        int32_t nz = SEXT10(params[0] >> 20) << 4;
        g->cur_normal[0] = nx; g->cur_normal[1] = ny; g->cur_normal[2] = nz;
        g->diag_normal_commands++;
        break;
    }
    case 0x22:
        g->cur_texcoord[0] = (int32_t)(int16_t)(params[0] & 0xFFFF) << 4;
        g->cur_texcoord[1] = (int32_t)(int16_t)((params[0] >> 16) & 0xFFFF) << 4;
        break;
    case 0x23: { // VTX16
        int32_t x = (int32_t)(int16_t)(params[0] & 0xFFFF);
        int32_t y = (int32_t)(int16_t)((params[0] >> 16) & 0xFFFF);
        int32_t z = (int32_t)(int16_t)(params[1] & 0xFFFF);
        Ds3dVertex v; transform_vertex(g, x, y, z, &v);
        push_vertex(g, &v);
        g->last_vtx[0] = x; g->last_vtx[1] = y; g->last_vtx[2] = z;
        break;
    }
    case 0x24: { // VTX10
        int32_t x = SEXT10(params[0]) << 6;
        int32_t y = SEXT10(params[0] >> 10) << 6;
        int32_t z = SEXT10(params[0] >> 20) << 6;
        Ds3dVertex v; transform_vertex(g, x, y, z, &v);
        push_vertex(g, &v);
        g->last_vtx[0] = x; g->last_vtx[1] = y; g->last_vtx[2] = z;
        break;
    }
    case 0x25: case 0x26: case 0x27: { // VTX_XY/XZ/YZ
        int32_t a = (int32_t)(int16_t)(params[0] & 0xFFFF);
        int32_t b = (int32_t)(int16_t)((params[0] >> 16) & 0xFFFF);
        int32_t x = cmd == 0x25 ? a : (cmd == 0x26 ? a : g->last_vtx[0]);
        int32_t y = cmd == 0x25 ? b : (cmd == 0x26 ? g->last_vtx[1] : a);
        int32_t z = cmd == 0x25 ? g->last_vtx[2] : b;
        Ds3dVertex v; transform_vertex(g, x, y, z, &v);
        push_vertex(g, &v);
        g->last_vtx[0] = x; g->last_vtx[1] = y; g->last_vtx[2] = z;
        break;
    }
    case 0x28: { // VTX_DIFF
        int32_t dx = (int32_t)(int16_t)((params[0] & 0x3FF) << 6) >> 6;
        int32_t dy = (int32_t)(int16_t)(((params[0] >> 10) & 0x3FF) << 6) >> 6;
        int32_t dz = (int32_t)(int16_t)(((params[0] >> 20) & 0x3FF) << 6) >> 6;
        int32_t x = g->last_vtx[0] + dx;
        int32_t y = g->last_vtx[1] + dy;
        int32_t z = g->last_vtx[2] + dz;
        Ds3dVertex v; transform_vertex(g, x, y, z, &v);
        push_vertex(g, &v);
        g->last_vtx[0] = x; g->last_vtx[1] = y; g->last_vtx[2] = z;
        break;
    }
    case 0x29: g->poly_attr = params[0]; break;
    case 0x2A: g->tex_param = params[0]; break;
    case 0x2B: g->pltt_base = params[0]; break;
    case 0x30: g->dif_amb = params[0]; break;
    case 0x31: g->spe_emi = params[0]; break;
    case 0x32: { int i = (params[0] >> 30) & 3; g->light_vec[i] = params[0]; break; }
    case 0x33: { int i = (params[0] >> 30) & 3; g->light_col[i] = params[0]; break; }
    case 0x34:
        for (int i = 0; i < 32; i++) {
            g->shininess[i*4+0] = (params[i] >> 0) & 0xFF;
            g->shininess[i*4+1] = (params[i] >> 8) & 0xFF;
            g->shininess[i*4+2] = (params[i] >> 16) & 0xFF;
            g->shininess[i*4+3] = (params[i] >> 24) & 0xFF;
        }
        break;
    case 0x40: // BEGIN_VTXS
        g->poly_type = (int)(params[0] & 3);
        g->poly_size = (g->poly_type == 0 || g->poly_type == 2) ? 3 : 4;
        g->poly_vertex_count = 0;
        g->poly_strip_flip = 0;
        break;
    case 0x41: // END_VTXS (no-op on hardware; discard an incomplete primitive)
        g->poly_vertex_count = 0;
        break;
    case 0x50: // SWAP_BUFFERS
        ds3d_swap_buffers(g, (int)params[0]);
        break;
    case 0x60: // VIEWPORT
        g->vp_x = (params[0] >> 0) & 0xFF;
        g->vp_y = (params[0] >> 8) & 0xFF;
        g->vp_w = ((params[0] >> 16) & 0xFF) - g->vp_x + 1;
        g->vp_h = ((params[0] >> 24) & 0xFF) - g->vp_y + 1;
        if (g->vp_w < 1) g->vp_w = 1;
        if (g->vp_h < 1) g->vp_h = 1;
        break;
    default: break;
    }
}

void ds3d_drain(Ds3d *g) {
    while (g->fifo_count > 0) {
        uint8_t cmd = g->fifo_cmd[g->fifo_head];
        g->fifo_head = (g->fifo_head + 1) & 8191;
        g->fifo_count--;
        int np = cmd_param_count[cmd];
        uint32_t params[32] = {0};
        for (int i = 0; i < np; i++) {
            // GXFIFO command markers are followed by parameter entries whose
            // command byte is zero. Never consume the next command marker if
            // a malformed/incomplete command is encountered.
            if (g->fifo_count > 0 && g->fifo_cmd[g->fifo_head] == 0) {
                params[i] = g->fifo_param[g->fifo_head];
                g->fifo_head = (g->fifo_head + 1) & 8191;
                g->fifo_count--;
            }
        }
        exec_cmd(g, cmd, params, np);
    }
}

void ds3d_swap_buffers(Ds3d *g, int wbuffer) {
    // On Nintendo DS, SWAP_BUFFERS is the boundary between geometry frames.
    // The old PSP host rendered once per PSP loop and unconditionally cleared
    // poly_n there. That could split a DS display list across host frames and
    // discard geometry before the game had submitted its complete scene.
    // Render exactly at the emulated command boundary instead.
    g->diag_last_swap_param = (uint32_t)wbuffer;
    if (g->poly_n == 0) {
        g->diag_swap_empty_count++;
    } else if (g->skip_raster) {
        g->diag_swap_skipped++;       // v6.44: this frame will not be shown - parse only, no raster
    } else if (g->fb && g->depth && g->poly_id_buf) {
        ds3d_render(g);
        g->diag_swap_render_count++;
    }
    // The command closes the current polygon list regardless of whether it
    // contained visible polygons. Keep the last rendered framebuffer intact
    // until the next completed geometry frame.
    g->poly_n = 0;
    g->poly_vertex_count = 0;
    g->poly_strip_flip = 0;
}

void ds3d_get_clip_matrix(Ds3d *g, int32_t out[16]) {
    // pos * proj
    Ds3dMatrix r;
    mat_mul(&r, &g->proj, &g->pos);
    memcpy(out, r.m, sizeof r.m);
}

// =============== Rasterizer ===============

// Convert a clip-space vertex to screen-space (after perspective divide).
// Output: sx, sy in 16.16 fixed (pixels), sz in 13.3 fixed (depth buffer units),
// and inv_w in 16.16 fixed (1/w, used for perspective-correct interpolation).
typedef struct { int32_t sx, sy, sz, inv_w; int32_t u, v; int32_t r, g, b, a; } ScreenVtx;

// Homogeneous view-volume clipping. The DS clip volume is
// -w <= x,y,z <= w.
static int64_t clip_distance(const Ds3dVertex *v, int plane) {
    switch (plane) {
    case 0: return (int64_t)v->x + v->w; // left
    case 1: return (int64_t)v->w - v->x; // right
    case 2: return (int64_t)v->y + v->w; // bottom
    case 3: return (int64_t)v->w - v->y; // top
    case 4: return (int64_t)v->z + v->w; // near: z >= -w
    default:return (int64_t)v->w - v->z;// far
    }
}

static int32_t clip_lerp_i32(int32_t a, int32_t b, int64_t da, int64_t db) {
    // The clipping distances and coordinate deltas are both 32-bit-scale.
    // Their product can exceed INT64_MAX for extreme/off-screen vertices.
    // Intersections are generated only at clip boundaries, so a double
    // ratio is safe here and avoids signed 64-bit overflow corrupting the
    // generated vertex (which previously could eject an otherwise visible
    // triangle during a later clipping plane).
    double den = (double)da - (double)db;
    if (den == 0.0) return a;
    double t = (double)da / den;
    double value = (double)a + ((double)b - (double)a) * t;
    if (value > 2147483647.0) value = 2147483647.0;
    if (value < -2147483648.0) value = -2147483648.0;
    return (int32_t)value;
}

static Ds3dVertex clip_intersection(const Ds3dVertex *a, const Ds3dVertex *b,
                                    int64_t da, int64_t db) {
    Ds3dVertex o;
    o.x = clip_lerp_i32(a->x, b->x, da, db);
    o.y = clip_lerp_i32(a->y, b->y, da, db);
    o.z = clip_lerp_i32(a->z, b->z, da, db);
    o.w = clip_lerp_i32(a->w, b->w, da, db);
    o.u = clip_lerp_i32(a->u, b->u, da, db);
    o.v = clip_lerp_i32(a->v, b->v, da, db);
    o.r = (uint8_t)clip_lerp_i32(a->r, b->r, da, db);
    o.g = (uint8_t)clip_lerp_i32(a->g, b->g, da, db);
    o.b = (uint8_t)clip_lerp_i32(a->b, b->b, da, db);
    o.a = (uint8_t)clip_lerp_i32(a->a, b->a, da, db);
    return o;
}

// Sutherland-Hodgman clips a triangle/quad into a convex polygon. A quad
// clipped against six planes needs at most ten vertices; use 16 for margin.
static int clip_polygon(const Ds3dVertex *input, int input_n, Ds3dVertex *output, uint32_t empty_plane[6]) {
    Ds3dVertex a[16], b[16];
    int n = input_n;
    if (n < 3 || n > 4) return 0;
    memcpy(a, input, (size_t)n * sizeof(*a));
    for (int plane = 0; plane < 6; ++plane) {
        if (!n) return 0;
        int out_n = 0;
        Ds3dVertex prev = a[n - 1];
        int64_t dp = clip_distance(&prev, plane);
        int prev_in = dp >= 0;
        for (int i = 0; i < n; ++i) {
            Ds3dVertex cur = a[i];
            int64_t dc = clip_distance(&cur, plane);
            int cur_in = dc >= 0;
            if (cur_in != prev_in && out_n < 16)
                b[out_n++] = clip_intersection(&prev, &cur, dp, dc);
            if (cur_in && out_n < 16) b[out_n++] = cur;
            prev = cur; dp = dc; prev_in = cur_in;
        }
        n = out_n;
        if (n == 0) empty_plane[plane]++;
        memcpy(a, b, (size_t)n * sizeof(*a));
    }
    if (n < 3) return 0;
    memcpy(output, a, (size_t)n * sizeof(*output));
    return n;
}

static ScreenVtx to_screen(const Ds3dVertex *v, int vp_x, int vp_y, int vp_w, int vp_h) {
    ScreenVtx s;
    int32_t w = v->w; if (w == 0) w = 1;
    // transform_vertex() keeps clip coordinates in signed 20.12 fixed point.
    // Divide using that scale; inv_w is retained as a 16.16 reciprocal for
    // perspective-correct texture interpolation.
    int32_t inv_w = (int32_t)(((int64_t)1 << 28) / w);
    int32_t nx = (int32_t)(((int64_t)v->x * inv_w) >> 16); // normalized 20.12 [-4096,4096]
    int32_t ny = (int32_t)(((int64_t)v->y * inv_w) >> 16);
    int32_t nz = (int32_t)(((int64_t)v->z * inv_w) >> 16);
    // Map normalized [-1,1] to the viewport, producing 16.16 pixel coords.
    s.sx = (int32_t)(((int64_t)(nx + 4096) * vp_w << 3)) + (vp_x << 16);
    s.sy = (int32_t)(((int64_t)(4096 - ny) * vp_h << 3)) + (vp_y << 16);
    // Map normalized clip-space z [-1,+1] to the 15-bit depth range.
    { int32_t zz = (int32_t)(((int64_t)(nz + 4096) * 0x7FFF) >> 13); s.sz = zz < 0 ? 0 : zz > 0x7FFF ? 0x7FFF : zz; }
    s.inv_w = inv_w;
    // perspective-correct texture: u/w, v/w
    s.u = (int32_t)(((int64_t)v->u * inv_w) >> 16);
    s.v = (int32_t)(((int64_t)v->v * inv_w) >> 16);
    s.r = v->r; s.g = v->g; s.b = v->b; s.a = v->a;
    return s;
}

// Sample a texture. Returns 0 if fully transparent (should be skipped), else
// returns the 15-bit RGB color in bits 0-14 and the 5-bit alpha in bits 15-19.
// v6.6: texture memory is a set of 128 KB slots (VRAM banks A-D) and 16 KB palette slots (E-G).
static inline uint8_t texb(const Ds3d *g, uint32_t addr) {
    const uint8_t *s = g->tex_slot[(addr >> 17) & 3];
    return s ? s[addr & 0x1FFFF] : 0;
}
static inline uint16_t palc(const Ds3d *g, uint32_t addr) {
    const uint8_t *s = g->pal_slot[(addr >> 14) & 7];
    if (!s) return 0;
    addr &= 0x3FFE;
    return (uint16_t)(s[addr] | (s[addr + 1] << 8));
}
static uint32_t sample_tex(Ds3d *g, const Ds3dPolygon *p, int32_t u, int32_t v) {
    if (!g->tex_slot[0] && !g->tex_slot[1] && !g->tex_slot[2] && !g->tex_slot[3]) return (31u << 15) | 0x7FFFu;   // no texture VRAM mapped: opaque white
    uint32_t tp = p->tex_param;
    int fmt = (tp >> 26) & 7;
    int sw = 8 << ((tp >> 20) & 7);   // 8..1024
    int sh = 8 << ((tp >> 23) & 7);
    int rep_s = (tp >> 16) & 1, rep_t = (tp >> 17) & 1;
    int flip_s = (tp >> 18) & 1, flip_t = (tp >> 19) & 1;
    int key_zero = (tp >> 29) & 1;          // TEXIMAGE_PARAM bit 29: colour 0 transparent
    uint32_t offs = (tp & 0xFFFF) * 8;   // byte offset into texture VRAM

    // u,v are 16.16 fixed; convert to integer texel coords
    int tx = u >> 16, ty = v >> 16;
    // wrap/clamp
    if (rep_s) {
        int odd = flip_s && ((tx >> (3 + ((tp >> 20) & 7))) & 1);   // every second repeat is mirrored
        tx &= (sw - 1);
        if (odd) tx = sw - 1 - tx;
    } else {
        if (tx < 0) tx = 0; if (tx >= sw) tx = sw - 1;
    }
    if (rep_t) {
        int odd = flip_t && ((ty >> (3 + ((tp >> 23) & 7))) & 1);
        ty &= (sh - 1);
        if (odd) ty = sh - 1 - ty;
    } else {
        if (ty < 0) ty = 0; if (ty >= sh) ty = sh - 1;
    }
    const uint32_t tex_vram_size = 4u * 128u * 1024u;
    const uint32_t pal_vram_size = 6u * 16u * 1024u;
    if (offs >= tex_vram_size) return (31u << 15) | 0x7C1Fu;
    uint32_t pixel = (uint32_t)ty * (uint32_t)sw + (uint32_t)tx;
    uint32_t byte_index = pixel;
    if (fmt == DS3D_TEX_PAL4) byte_index = pixel >> 2;
    else if (fmt == DS3D_TEX_PAL16) byte_index = pixel >> 1;
    else if (fmt == DS3D_TEX_DIRECT) byte_index = pixel * 2u;
    if (fmt != DS3D_TEX_4X4 &&
        (byte_index >= tex_vram_size - offs ||
         (fmt == DS3D_TEX_DIRECT && byte_index + 1u >= tex_vram_size - offs)))
        return (31u << 15) | 0x7C1Fu;
    // PLTT_BASE is expressed in 8-byte units for 4-color textures and
    // 16-byte units for the other paletted formats.
    uint32_t pal_off = (p->pltt_base & 0x1FFFu) * (fmt == DS3D_TEX_PAL4 ? 8u : 16u);
    uint32_t pal_count = fmt == DS3D_TEX_A3I5 ? 32u :
                         fmt == DS3D_TEX_PAL4 ? 4u :
                         fmt == DS3D_TEX_PAL16 ? 16u :
                         fmt == DS3D_TEX_PAL256 ? 256u :
                         fmt == DS3D_TEX_A5I3 ? 8u : 0u;
    int pal_ok = pal_count && pal_off <= pal_vram_size && pal_count * 2u <= pal_vram_size - pal_off;
    switch (fmt) {
    case DS3D_TEX_NONE: return (31u << 15) | 0x7FFFu;   // opaque white
    case DS3D_TEX_A3I5: {
        uint8_t b = texb(g, offs + (uint32_t)(ty * sw + tx));
        int idx = b & 0x1F, a = b >> 5;
        uint16_t c = (pal_ok ? palc(g, pal_off + (uint32_t)idx * 2u) : 0);
        return ((uint32_t)((a * 31 + 3) / 7) << 15) | (c & 0x7FFF);
    }
    case DS3D_TEX_PAL4: {
        uint8_t byte = texb(g, offs + (((uint32_t)ty * sw + tx) >> 2));
        int idx = (byte >> ((tx & 3) * 2)) & 3;
        if (key_zero && idx == 0) return 0;
        uint16_t c = (pal_ok ? palc(g, pal_off + (uint32_t)idx * 2u) : 0);
        return (31u << 15) | (c & 0x7FFF);
    }
    case DS3D_TEX_PAL16: {
        uint8_t byte = texb(g, offs + (((uint32_t)ty * sw + tx) >> 1));
        int idx = (byte >> ((tx & 1) * 4)) & 0xF;
        if (key_zero && idx == 0) return 0;
        uint16_t c = (pal_ok ? palc(g, pal_off + (uint32_t)idx * 2u) : 0);
        return (31u << 15) | (c & 0x7FFF);
    }
    case DS3D_TEX_PAL256: {
        uint8_t idx = texb(g, offs + (uint32_t)(ty * sw + tx));
        if (key_zero && idx == 0) return 0;
        uint16_t c = (pal_ok ? palc(g, pal_off + (uint32_t)idx * 2u) : 0);
        return (31u << 15) | (c & 0x7FFF);
    }
    case DS3D_TEX_A5I3: {
        uint8_t b = texb(g, offs + (uint32_t)(ty * sw + tx));
        int idx = b & 0x07, a = b >> 3;
        uint16_t c = (pal_ok ? palc(g, pal_off + (uint32_t)idx * 2u) : 0);
        return ((uint32_t)a << 15) | (c & 0x7FFF);
    }
    case DS3D_TEX_DIRECT: {
        uint32_t da = offs + 2u * (uint32_t)(ty * sw + tx);
        uint16_t c = (uint16_t)(texb(g, da) | (texb(g, da + 1) << 8));
        return ((c & 0x8000u) ? (31u << 15) : 0u) | (c & 0x7FFFu);
    }
    case DS3D_TEX_4X4: {
        // DS 4x4 compression (GBATEK "Format 5"): 32-bit 2bpp texel blocks live
        // in slot 0 (offsets 00000h-1FFFFh) or slot 2 (40000h-5FFFFh); the 16-bit
        // per-block palette selectors live in the 20000h-3FFFFh region:
        //   slot1_addr = slot0_addr / 2            (lower 64K of that region)
        //   slot1_addr = slot2_addr / 2 + 10000h   (upper 64K of that region)
        // Keep the block-index calculation in texture-relative coordinates.
        uint32_t block = (uint32_t)(ty >> 2) * (uint32_t)(sw >> 2) + (uint32_t)(tx >> 2);
        uint32_t slot_base = offs & ~0x1FFFFu;
        if (slot_base != 0u && slot_base != 0x40000u)
            return (31u << 15) | 0x7C1Fu;
        uint32_t data_addr = offs + block * 4u;
        uint32_t index_addr;
        if (slot_base == 0u)
            index_addr = 0x20000u + ((offs & 0x1FFFFu) >> 1) + block * 2u;
        else
            index_addr = 0x30000u + ((offs & 0x1FFFFu) >> 1) + block * 2u;
        if (data_addr < slot_base || data_addr + 3u >= slot_base + 0x20000u ||
            index_addr < 0x20000u || index_addr + 1u >= 0x40000u)
            return (31u << 15) | 0x7C1Fu;

        uint32_t packed = (uint32_t)texb(g, data_addr) |
                          ((uint32_t)texb(g, data_addr + 1u) << 8) |
                          ((uint32_t)texb(g, data_addr + 2u) << 16) |
                          ((uint32_t)texb(g, data_addr + 3u) << 24);
        uint16_t selector = (uint16_t)(texb(g, index_addr) |
                                      ((uint16_t)texb(g, index_addr + 1u) << 8));
        uint32_t pal_off = (p->pltt_base & 0x1FFFu) * 16u +
                           (uint32_t)(selector & 0x3FFFu) * 4u;
        if (pal_off > 6u * 16u * 1024u - 4u)
            return (31u << 15) | 0x7C1Fu;
        int mode = selector >> 14;
        uint16_t c0 = palc(g, pal_off);
        uint16_t c1 = palc(g, pal_off + 2u);
        uint16_t c2 = 0, c3 = 0;
        if (mode == 0 || mode == 2) {
            c2 = palc(g, pal_off + 4u);
            c3 = palc(g, pal_off + 6u);
        }
        int px = tx & 3, py = ty & 3;
        int ci = (int)((packed >> (2 * (py * 4 + px))) & 3u);
        uint16_t color = 0;
        int alpha = 31;
        if (ci == 0) color = c0;
        else if (ci == 1) color = c1;
        else if (ci == 2) {
            if (mode == 1 || mode == 3) {
                int r0 = c0 & 31, g0 = (c0 >> 5) & 31, b0 = (c0 >> 10) & 31;
                int r1 = c1 & 31, g1 = (c1 >> 5) & 31, b1 = (c1 >> 10) & 31;
                int wr0 = mode == 1 ? 4 : 5, wr1 = 8 - wr0;
                color = (uint16_t)(((r0 * wr0 + r1 * wr1) / 8) |
                         (((g0 * wr0 + g1 * wr1) / 8) << 5) |
                         (((b0 * wr0 + b1 * wr1) / 8) << 10));
            } else color = c2;
        } else if (mode == 0 || mode == 1) {
            alpha = 0; // transparent fourth entry
        } else if (mode == 2) {
            color = c3;
        } else {
            int r0 = c0 & 31, g0 = (c0 >> 5) & 31, b0 = (c0 >> 10) & 31;
            int r1 = c1 & 31, g1 = (c1 >> 5) & 31, b1 = (c1 >> 10) & 31;
            color = (uint16_t)(((r0 * 3 + r1 * 5) / 8) |
                     (((g0 * 3 + g1 * 5) / 8) << 5) |
                     (((b0 * 3 + b1 * 5) / 8) << 10));
        }
        return ((uint32_t)alpha << 15) | (color & 0x7FFFu);
    }
    }
    return 0;
}

// Small frame-local decoded texture cache, adapted to DS Runner's C renderer.
// The architecture follows the texture-cache approach used by established DS
// renderers.
// v6.38: 4 entries -> 16 (a Sonic Rush scene touches more than 4 distinct
// (tex_param, pltt_base) pairs per frame; with 4 slots the cache thrashed and
// every thrash re-decoded a whole texture — up to 16k sample_tex calls —
// mid-frame), and draw_tri() resolves the entry ONCE per triangle instead of
// probing the cache for every pixel.
#define DS3D_TEX_CACHE_ENTRIES 16
#define DS3D_TEX_CACHE_MAX_DIM 128
#define DS3D_TEX_CACHE_MAX_PIXELS (DS3D_TEX_CACHE_MAX_DIM * DS3D_TEX_CACHE_MAX_DIM)
typedef struct {
    uint32_t tex_param;
    uint32_t pltt_base;
    uint16_t width, height;
    int valid;
    uint32_t pixels[DS3D_TEX_CACHE_MAX_PIXELS];
} Ds3dTexCacheEntry;

static Ds3dTexCacheEntry s_ds3d_tex_cache[DS3D_TEX_CACHE_ENTRIES];
static unsigned s_ds3d_tex_cache_next;

static void ds3d_tex_cache_reset(void) {
    for (unsigned i = 0; i < DS3D_TEX_CACHE_ENTRIES; ++i)
        s_ds3d_tex_cache[i].valid = 0;
    s_ds3d_tex_cache_next = 0;
}

static Ds3dTexCacheEntry *ds3d_tex_resolve(Ds3d *g, const Ds3dPolygon *p);

static uint32_t sample_tex_cached(Ds3d *g, const Ds3dPolygon *p, int32_t u, int32_t v) {
#ifdef DS3D_DISABLE_TEXTURE_CACHE
    return sample_tex(g, p, u, v);
#else
    Ds3dTexCacheEntry *entry = ds3d_tex_resolve(g, p);
    if (!entry) return sample_tex(g, p, u, v);   // too large for the cache

    const uint32_t tp = p->tex_param;
    const int width = entry->width, height = entry->height;
    int tx = u >> 16;
    int ty = v >> 16;
    const int rep_s = (tp >> 16) & 1, rep_t = (tp >> 17) & 1;
    const int flip_s = (tp >> 18) & 1, flip_t = (tp >> 19) & 1;
    if (rep_s) {
        int odd = flip_s && ((tx >> (3 + ((tp >> 20) & 7))) & 1);
        tx &= width - 1;
        if (odd) tx = width - 1 - tx;
    } else {
        if (tx < 0) tx = 0;
        if (tx >= width) tx = width - 1;
    }
    if (rep_t) {
        int odd = flip_t && ((ty >> (3 + ((tp >> 23) & 7))) & 1);
        ty &= height - 1;
        if (odd) ty = height - 1 - ty;
    } else {
        if (ty < 0) ty = 0;
        if (ty >= height) ty = height - 1;
    }
    return entry->pixels[ty * width + tx];
#endif
}

// v6.38: resolve (and if needed decode) the cache entry for a polygon.
// Called ONCE per triangle from draw_tri(); the per-pixel loop then reads
// entry->pixels[] directly with no cache probing at all.
static Ds3dTexCacheEntry *ds3d_tex_resolve(Ds3d *g, const Ds3dPolygon *p) {
    const uint32_t tp = p->tex_param;
    const int width = 8 << ((tp >> 20) & 7);
    const int height = 8 << ((tp >> 23) & 7);
    if (width > DS3D_TEX_CACHE_MAX_DIM || height > DS3D_TEX_CACHE_MAX_DIM)
        return NULL;

    for (unsigned i = 0; i < DS3D_TEX_CACHE_ENTRIES; ++i) {
        Ds3dTexCacheEntry *candidate = &s_ds3d_tex_cache[i];
        if (candidate->valid && candidate->tex_param == tp &&
            candidate->pltt_base == p->pltt_base) {
            return candidate;
        }
    }

    Ds3dTexCacheEntry *entry = &s_ds3d_tex_cache[s_ds3d_tex_cache_next++ % DS3D_TEX_CACHE_ENTRIES];
    entry->valid = 0;
    entry->tex_param = tp;
    entry->pltt_base = p->pltt_base;
    entry->width = (uint16_t)width;
    entry->height = (uint16_t)height;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            entry->pixels[y * width + x] = sample_tex(g, p, x << 16, y << 16);
        }
    }
    entry->valid = 1;
    return entry;
}

// Scanline edge walker, adapted from the software-rasterizer architecture used
// by melonDS. It returns the covered horizontal span for the pixel-centre row.
static int triangle_scanline_span(float fy,
                                  float x0, float y0, float x1, float y1,
                                  float x2, float y2,
                                  float *left, float *right) {
    const float xs[3] = {x0, x1, x2};
    const float ys[3] = {y0, y1, y2};
    float minx = 1.0e30f, maxx = -1.0e30f;
    int count = 0;
    for (int i = 0; i < 3; ++i) {
        int j = (i + 1) % 3;
        float ya = ys[i], yb = ys[j];
        // Half-open edge intervals prevent a shared vertex from being counted
        // twice while preserving the full horizontal span.
        if ((fy >= ya && fy < yb) || (fy >= yb && fy < ya)) {
            float t = (fy - ya) / (yb - ya);
            float x = xs[i] + (xs[j] - xs[i]) * t;
            if (x < minx) minx = x;
            if (x > maxx) maxx = x;
            ++count;
        }
    }
    if (count < 2) return 0;
    *left = minx;
    *right = maxx;
    return 1;
}

// Edge function: returns positive if (x,y) is inside the edge v0->v1 (left of it),
// zero if on the edge, negative if outside. Uses 16.16 fixed.
static inline int64_t edge(int32_t x, int32_t y, const ScreenVtx *v0, const ScreenVtx *v1) {
    return (int64_t)(v1->sx - v0->sx) * (y - v0->sy) - (int64_t)(v1->sy - v0->sy) * (x - v0->sx);
}

// Rasterize a triangle (v0,v1,v2).
// v6.1: float edge/attribute interpolation. The old loop did five 64-bit
// divisions per pixel, which the PSP's 32-bit MIPS core emulates in software
// (that was the ~2 FPS in 3D). Edge functions are now evaluated as planes
// (l = a*x + b*y + c) and only one float reciprocal per textured pixel is left.
static void draw_tri(Ds3d *g, const Ds3dPolygon *p,
                     const ScreenVtx *v0, const ScreenVtx *v1, const ScreenVtx *v2) {
    const float S = 1.0f / 65536.0f;
    float X0 = v0->sx * S, Y0 = v0->sy * S, X1 = v1->sx * S, Y1 = v1->sy * S, X2 = v2->sx * S, Y2 = v2->sy * S;
    float area = (X1 - X0) * (Y2 - Y0) - (X2 - X0) * (Y1 - Y0);
    if (area == 0.0f) { g->diag_degenerate_tris++; return; } // degenerate
    g->diag_triangles++;
    // v6.9 diagnostic: the viewport transform flips screen-space Y, so
    // winding-based face classification must be validated against DS rules.
    // Temporarily draw both faces to detect whether culling hides model parts.
    // Shadow-mode polygons use a stencil/ID algorithm not yet implemented;
    // do not draw them as ordinary black textured polygons.
    if (p->mode == DS3D_POLY_MODE_SHADOW) return;

    float minx = X0 < X1 ? X0 : X1; if (X2 < minx) minx = X2;
    float maxx = X0 > X1 ? X0 : X1; if (X2 > maxx) maxx = X2;
    float miny = Y0 < Y1 ? Y0 : Y1; if (Y2 < miny) miny = Y2;
    float maxy = Y0 > Y1 ? Y0 : Y1; if (Y2 > maxy) maxy = Y2;
    int x0 = (int)minx, x1 = (int)maxx + 1, y0 = (int)miny, y1 = (int)maxy + 1;
    if (minx < 0) x0 = 0;
    if (miny < 0) y0 = 0;
    if (x1 > DS3D_W) x1 = DS3D_W;
    if (y1 > DS3D_H) y1 = DS3D_H;
    if (x0 >= x1 || y0 >= y1) return;

    // l_i(x,y) = a_i*x + b_i*y + c_i is the (normalised) barycentric weight of vertex i.
    float k = 1.0f / area;                          // edge/area is positive inside for either winding
    float a0 = -(Y2 - Y1) * k, b0 = (X2 - X1) * k, c0 = ((Y2 - Y1) * X1 - (X2 - X1) * Y1) * k;
    float a1 = -(Y0 - Y2) * k, b1 = (X0 - X2) * k, c1 = ((Y0 - Y2) * X2 - (X0 - X2) * Y2) * k;
    float a2 = -(Y1 - Y0) * k, b2 = (X1 - X0) * k, c2 = ((Y1 - Y0) * X0 - (X1 - X0) * Y0) * k;

    float z0 = (float)v0->sz, z1 = (float)v1->sz, z2 = (float)v2->sz;
    float r0 = (float)v0->r, r1 = (float)v1->r, r2 = (float)v2->r;
    float g0 = (float)v0->g, g1 = (float)v1->g, g2 = (float)v2->g;
    float bl0 = (float)v0->b, bl1 = (float)v1->b, bl2 = (float)v2->b;
    int fmt = (p->tex_param >> 26) & 7;
    int depth_test_equal = (p->poly_attr >> 14) & 1;
    int depth_write_trans = (p->poly_attr >> 11) & 1;
    // v6.38: resolve the texture cache entry ONCE per triangle. The per-pixel
    // loop then indexes entry->pixels[] directly — the old code probed the
    // cache (linear search) for every textured pixel.
    Ds3dTexCacheEntry *tex_entry = NULL;
    if (fmt) tex_entry = ds3d_tex_resolve(g, p);
    // perspective terms: premultiplied attributes / w, computed in float from the screen vertices
    float iw0 = (float)v0->inv_w, iw1 = (float)v1->inv_w, iw2 = (float)v2->inv_w;
    float u0 = (float)v0->u, u1 = (float)v1->u, u2 = (float)v2->u;
    float t0 = (float)v0->v, t1 = (float)v1->v, t2 = (float)v2->v;

    // Build attribute planes once. The previous loop recomputed each
    // interpolated attribute with three multiplies for every candidate pixel.
    // Keep the same barycentric equations, but step their results across the
    // row. Recalculate row starts per scanline to avoid accumulated Y drift.
    const float dz_dx = a0 * z0 + a1 * z1 + a2 * z2;
    const float dz_dy = b0 * z0 + b1 * z1 + b2 * z2;
    const float dr_dx = a0 * r0 + a1 * r1 + a2 * r2;
    const float dr_dy = b0 * r0 + b1 * r1 + b2 * r2;
    const float dg_dx = a0 * g0 + a1 * g1 + a2 * g2;
    const float dg_dy = b0 * g0 + b1 * g1 + b2 * g2;
    const float db_dx = a0 * bl0 + a1 * bl1 + a2 * bl2;
    const float db_dy = b0 * bl0 + b1 * bl1 + b2 * bl2;
    const float diw_dx = a0 * iw0 + a1 * iw1 + a2 * iw2;
    const float diw_dy = b0 * iw0 + b1 * iw1 + b2 * iw2;
    const float du_dx = a0 * u0 + a1 * u1 + a2 * u2;
    const float du_dy = b0 * u0 + b1 * u1 + b2 * u2;
    const float dv_dx = a0 * t0 + a1 * t1 + a2 * t2;
    const float dv_dy = b0 * t0 + b1 * t1 + b2 * t2;

    for (int py = y0; py < y1; py++) {
        float fy = (float)py + 0.5f, left, right;
        if (!triangle_scanline_span(fy, X0, Y0, X1, Y1, X2, Y2, &left, &right))
            continue;
        int span_x0 = (int)ceilf(left - 0.5f);
        int span_x1 = (int)floorf(right - 0.5f) + 1;
        if (span_x0 < x0) span_x0 = x0;
        if (span_x1 > x1) span_x1 = x1;
        if (span_x0 >= span_x1) continue;
        float fx = (float)span_x0 + 0.5f;
        float l0 = a0 * fx + b0 * fy + c0, l1 = a1 * fx + b1 * fy + c1, l2 = a2 * fx + b2 * fy + c2;
        float iz = l0 * z0 + l1 * z1 + l2 * z2;
        float ir = l0 * r0 + l1 * r1 + l2 * r2;
        float ig = l0 * g0 + l1 * g1 + l2 * g2;
        float ib = l0 * bl0 + l1 * bl1 + l2 * bl2;
        float iiw = l0 * iw0 + l1 * iw1 + l2 * iw2;
        float iu = l0 * u0 + l1 * u1 + l2 * u2;
        float iv = l0 * t0 + l1 * t1 + l2 * t2;
        for (int px = span_x0; px < span_x1; px++,
             l0 += a0, l1 += a1, l2 += a2,
             iz += dz_dx, ir += dr_dx, ig += dg_dx, ib += db_dx,
             iiw += diw_dx, iu += du_dx, iv += dv_dx) {
            DS3D_DIAG_INC(diag_bbox_samples);
            if (l0 < 0.0f || l1 < 0.0f || l2 < 0.0f) continue;
            DS3D_DIAG_INC(diag_covered_samples);
            int idx = py * DS3D_W + px;
            int depth = (int)iz;
            if (depth < 0) depth = 0; else if (depth > 0x7FFF) depth = 0x7FFF;
            if (depth_test_equal) {
                if (g->depth[idx] != depth) { DS3D_DIAG_INC(diag_depth_rejects); continue; }
            } else if (depth > g->depth[idx]) {
                DS3D_DIAG_INC(diag_depth_rejects); continue;  // larger = farther
            }
            int r = (int)(ir + 0.5f);
            int gr = (int)(ig + 0.5f);
            int b = (int)(ib + 0.5f);
            if (r > 31) r = 31; if (gr > 31) gr = 31; if (b > 31) b = 31;
            if (r < 0) r = 0; if (gr < 0) gr = 0; if (b < 0) b = 0;
            int final_r = r, final_g = gr, final_b = b, final_a = p->alpha;
            if (fmt) {
                if (iiw == 0.0f) continue;
                float inv = 1.0f / iiw;
                // (sum l*u_i)/(sum l*inv_w_i) = u / 65536 (u in 8.8 texels); sample_tex wants 16.16 texels = u * 256
                int u = (int)(iu * inv * 16777216.0f);
                int v = (int)(iv * inv * 16777216.0f);
                uint32_t texel;
                if (tex_entry) {
                    const int width = tex_entry->width, height = tex_entry->height;
                    int tx = u >> 16, ty = v >> 16;
                    const uint32_t tp = p->tex_param;
                    if ((tp >> 16) & 1) {
                        int odd = ((tp >> 18) & 1) && ((tx >> (3 + ((tp >> 20) & 7))) & 1);
                        tx &= width - 1;
                        if (odd) tx = width - 1 - tx;
                    } else {
                        if (tx < 0) tx = 0;
                        if (tx >= width) tx = width - 1;
                    }
                    if ((tp >> 17) & 1) {
                        int odd = ((tp >> 19) & 1) && ((ty >> (3 + ((tp >> 23) & 7))) & 1);
                        ty &= height - 1;
                        if (odd) ty = height - 1 - ty;
                    } else {
                        if (ty < 0) ty = 0;
                        if (ty >= height) ty = height - 1;
                    }
                    texel = tex_entry->pixels[ty * width + tx];
                } else {
                    texel = sample_tex(g, p, u, v);   // texture too large to cache
                }
                DS3D_DIAG_INC(diag_texture_samples);
                if (fmt >= 0 && fmt < 8) DS3D_DIAG_TEXFMT(fmt);
                if (texel == 0) DS3D_DIAG_INC(diag_tex_zero);
                else if ((texel & 0x7FFFu) == 0) DS3D_DIAG_INC(diag_tex_black);
                int tex_a = (texel >> 15) & 0x1F;
                if (tex_a == 0 && texel == 0) { DS3D_DIAG_INC(diag_transparent_rejects); continue; }
                int tex_r = texel & 0x1F, tex_g = (texel >> 5) & 0x1F, tex_b = (texel >> 10) & 0x1F;
                if (p->mode == DS3D_POLY_MODE_DECAL) {
                    final_r = (tex_r * tex_a + r * (31 - tex_a) + 15) / 31;
                    final_g = (tex_g * tex_a + gr * (31 - tex_a) + 15) / 31;
                    final_b = (tex_b * tex_a + b * (31 - tex_a) + 15) / 31;
                } else {
                    int mr = r * tex_r, mg = gr * tex_g, mb = b * tex_b;   // /31 without a divide
                    final_r = (mr + (mr >> 5) + 1) >> 5;
                    final_g = (mg + (mg >> 5) + 1) >> 5;
                    final_b = (mb + (mb >> 5) + 1) >> 5;
                    final_a = (p->alpha * tex_a + 15) / 31;
                }
            }
            if (final_a <= 0) { DS3D_DIAG_INC(diag_alpha_rejects); continue; }
            int out_r, out_g, out_b;
            if (final_a >= 31) {
                out_r = final_r; out_g = final_g; out_b = final_b;
            } else {
                uint16_t existing = g->fb[idx];
                int er = existing & 0x1F, eg = (existing >> 5) & 0x1F, eb = (existing >> 10) & 0x1F;
                out_r = (final_r * final_a + er * (31 - final_a)) / 31;
                out_g = (final_g * final_a + eg * (31 - final_a)) / 31;
                out_b = (final_b * final_a + eb * (31 - final_a)) / 31;
            }
            g->fb[idx] = (uint16_t)(0x8000 | (out_r & 0x1F) | ((out_g & 0x1F) << 5) | ((out_b & 0x1F) << 10));
            DS3D_DIAG_INC(diag_pixels);
            if (final_a >= 31 || depth_write_trans) g->depth[idx] = (int16_t)depth;
            g->poly_id_buf[idx] = (uint8_t)p->polygon_id;
        }
        // Re-seed the next scanline from the exact plane equations. This
        // avoids carrying rounding error vertically across the triangle.
        (void)dz_dy; (void)dr_dy; (void)dg_dy; (void)db_dy;
        (void)diw_dy; (void)du_dy; (void)dv_dy;
    }
}

void ds3d_render(Ds3d *g) {
    if (!g->fb) return;
    ds3d_tex_cache_reset();
    g->diag_last_poly_count = (uint32_t)g->poly_n;
    g->diag_last_poly_overflow = g->diag_poly_overflow;
    g->diag_poly_overflow = 0;
    g->diag_clipped_out = g->diag_clipped_partial = 0;
    memset(g->diag_clip_empty_plane, 0, sizeof(g->diag_clip_empty_plane));
    g->diag_nonpositive_w_polys = 0;
    g->diag_triangles = g->diag_pixels = 0;
    g->diag_bbox_samples = g->diag_covered_samples = 0;
    g->diag_depth_rejects = g->diag_transparent_rejects = 0;
    g->diag_alpha_rejects = g->diag_degenerate_tris = g->diag_texture_samples = 0;
    memset(g->diag_tex_format, 0, sizeof(g->diag_tex_format));
    g->diag_tex_black = g->diag_tex_zero = 0;
    // Clear framebuffer to rear-plane color
    for (int i = 0; i < DS3D_W * DS3D_H; i++) {
        g->fb[i] = g->clear_color;
        g->depth[i] = g->clear_depth;
        g->poly_id_buf[i] = g->clear_attr & 0x3F;
    }
    // Clip each primitive in homogeneous coordinates before perspective divide.
    // This preserves the visible portion of models crossing the near/far/side planes.
    for (int i = 0; i < g->poly_n; i++) {
        Ds3dPolygon *p = &g->polys[i];
        Ds3dVertex clipped[16];
        int all_nonpositive_w = 1;
        for (int k = 0; k < p->n; ++k) if (p->v[k].w > 0) all_nonpositive_w = 0;
        if (all_nonpositive_w) g->diag_nonpositive_w_polys++;
        int cn = clip_polygon(p->v, p->n, clipped, g->diag_clip_empty_plane);
        if (cn < 3) { g->diag_clipped_out++; continue; }
        if (cn != p->n) g->diag_clipped_partial++;
        ScreenVtx sv[16];
        for (int j = 0; j < cn; j++)
            sv[j] = to_screen(&clipped[j], g->vp_x, 191 - (g->vp_y + g->vp_h - 1), g->vp_w, g->vp_h);
        // A clipped convex polygon is triangulated as a fan.
        for (int j = 1; j + 1 < cn; ++j)
            draw_tri(g, p, &sv[0], &sv[j], &sv[j + 1]);
    }
}
