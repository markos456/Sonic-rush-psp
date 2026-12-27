// DS 3D engine (software renderer, v5).
//
// Implements the geometry command FIFO, the matrix stacks, the polygon
// assembler, and a software rasterizer that draws into a 256x192 16-bit
// ARGB-1555 framebuffer. The framebuffer is then handed to the 2D engine
// as the BG0 source when DISP_BG0_3D is set.
//
// What works:
//   - Geometry command FIFO (GXFIFO at 0x04000400, plus the indirect ports
//     0x04000440..0x040005FF).
//   - Matrix stacks: projection, position (modelview), direction (3x3),
//     texture. Push/pop/store/restore/load/mult/scale/trans.
//   - Vertex assembly: VTX16/VTX10/VTX_XY/VTX_XZ/VTX_YZ/VTX_DIFF, COLOR,
//     NORMAL, TEXCOORD, polygon begin/end.
//   - Polygon attributes: culling, depth test (less/equal), depth write,
//     polygon ID, alpha, polygon mode (modulation/decal).
//   - Texture sampling: 4/16/256-color palette, A3I5/A5I3 translucent,
//     direct 16-bit, with S/T repeat/flip/clamp.
//   - Gouraud shading (per-vertex color, linearly interpolated across the
//     polygon).
//   - W-buffering (perspective-correct depth), Z-test.
//   - Alpha blending into the framebuffer with polygon-ID-based dest alpha.
//
// What's stubbed / not yet implemented:
//   - Hardware lighting (DIF_AMB/SPE_EMI/LIGHT_VECTOR/LIGHT_COLOR are
//     accepted but only ambient is folded into the vertex color).
//   - Toon/Highlight shading.
//   - Fog.
//   - Anti-aliasing and edge marking.
//   - Shadow polygons.
//   - 4x4 compressed texture edge cases and full hardware validation.
//   - Texture-coordinate generation mode 1 (TEXCOORD matrix transform);
//     NORMAL and VERTEX generation modes remain unimplemented.
#pragma once
#include <stdint.h>

#define DS3D_W 256
#define DS3D_H 192

// Matrix stack selection (MTX_MODE parameter)
#define DS3D_MTX_PROJECTION 0
#define DS3D_MTX_POSITION   1   // "modelview" — applies to vertices
#define DS3D_MTX_POSITION_VECTOR 2  // both pos and direction (paired)
#define DS3D_MTX_TEXTURE    3

// Polygon modes (POLYGON_ATTR bits 4-5)
#define DS3D_POLY_MODE_MODULATION 0
#define DS3D_POLY_MODE_DECAL      1
#define DS3D_POLY_MODE_TOON       2
#define DS3D_POLY_MODE_SHADOW     3

// Texture formats (TEXIMAGE_PARAM bits 26-28)
#define DS3D_TEX_NONE    0
#define DS3D_TEX_A3I5    1   // 8bpp: 3-bit alpha, 5-bit index into palette
#define DS3D_TEX_PAL4    2   // 2bpp: 4-color palette
#define DS3D_TEX_PAL16   3   // 4bpp: 16-color palette
#define DS3D_TEX_PAL256  4   // 8bpp: 256-color palette
#define DS3D_TEX_4X4     5   // 3bpp compressed
#define DS3D_TEX_A5I3    6   // 8bpp: 5-bit alpha, 3-bit index
#define DS3D_TEX_DIRECT  7   // 16bpp direct ARGB-1555

// Texture coordinate transformation mode (TEXIMAGE_PARAM bits 30-31)
#define DS3D_TCM_NONE    0
#define DS3D_TCM_TEXCOORD 1
#define DS3D_TCM_NORMAL  2
#define DS3D_TCM_VERTEX  3

typedef struct {
    int32_t m[16];   // 4x4 column-major, 20.12 fixed-point
} Ds3dMatrix;

typedef struct {
    // 12.4 fixed-point vertex position in clip space (after projection)
    int32_t x, y, z, w;
    // 0..31 each, per-vertex color
    uint8_t r, g, b;
    // 0..31 alpha (only set by POLYGON_ATTR)
    uint8_t a;
    // texture coordinates in 8.8 fixed (0..255.99 for a 256-texel texture)
    int32_t u, v;
} Ds3dVertex;

typedef struct {
    Ds3dVertex v[4];     // up to 4 vertices (triangle or quad)
    int n;               // 3 or 4
    uint32_t poly_attr;
    uint32_t tex_param;
    uint32_t pltt_base;
    uint8_t polygon_id;
    uint8_t alpha;       // 0..31 from poly_attr bits 16-20
    uint8_t mode;        // polygon mode
    uint8_t light_mask;  // which of lights 0..3 affect this polygon
} Ds3dPolygon;

typedef struct Ds3d {
    // ---- Geometry command FIFO ----
    // The DS GXFIFO holds 256 entries, each 40 bits (8-bit command + 32-bit
    // parameter). We store them as a flat array of (cmd,param) pairs.
    // v5: enlarged to 8192 entries because indirect-port writes (which we
    // expand into one entry per parameter word) can produce thousands of
    // entries per frame for complex scenes.
    uint8_t  fifo_cmd[8192];
    uint32_t fifo_param[8192];
    int fifo_head, fifo_tail, fifo_count;
    // For unpacked writes via 0x04000440..0x040005FF, we remember which
    // command is "in progress" and how many params we've collected so far.
    uint8_t  cur_cmd;
    int      cur_cmd_params_remaining;
    uint32_t cur_cmd_params[32];

    // ---- Matrix stacks ----
    Ds3dMatrix proj;            // projection (only current, no stack)
    Ds3dMatrix pos;             // position (modelview)
    Ds3dMatrix pos_stack[32]; int pos_sp;
    Ds3dMatrix dir;             // direction (3x3 in top-left, used for normals)
    Ds3dMatrix dir_stack[32]; int dir_sp;
    Ds3dMatrix tex;             // texture coordinate transform
    Ds3dMatrix proj_stack[1];   // projection has a 1-deep stack
    int mode;                   // current target for MTX_MODE
    // saved slots (MTX_STORE / MTX_RESTORE)
    Ds3dMatrix pos_saved[32];
    Ds3dMatrix dir_saved[32];
    Ds3dMatrix proj_saved[1];
    Ds3dMatrix tex_saved[1];

    // ---- Vertex assembly state ----
    uint32_t cur_color;         // 0..31 in r/g/b (bits 0/5/10)
    int32_t  cur_normal[3];     // 1.19 fixed (vector after dir matrix)
    int32_t  cur_texcoord[2];   // 12.4 fixed
    int32_t  last_vtx[3];       // for VTX_DIFF
    uint32_t poly_attr;
    uint32_t tex_param;
    uint32_t pltt_base;
    int      poly_type;         // 0=triangles,1=quads,2=triangle-strip,3=quad-strip
    int      poly_size;         // 3 or 4 (vertices per polygon)
    int      poly_vertex_count; // how many vertices collected so far (0..4)
    int      poly_strip_flip;   // triangle-strip winding parity
    Ds3dVertex pending[4];

    // ---- Polygon list for the current frame ----
    // Sonic Rush can emit >5000 primitives in one emulated frame; retain
    // headroom above the previous 4096-entry ceiling.
    Ds3dPolygon polys[8192];
    int poly_n;
    // Diagnostic counters: cumulative geometry command traffic and last rendered frame.
    uint32_t cmd_hist[256];
    uint32_t diag_last_poly_count, diag_last_poly_overflow, diag_poly_overflow;
    uint32_t diag_clipped_out, diag_clipped_partial;
    uint32_t diag_clip_empty_plane[6];
    uint32_t diag_nonpositive_w_polys;
    uint32_t diag_triangles, diag_pixels;
    // v6.17 raster diagnostics: explain why candidate fragments do not
    // become visible framebuffer pixels.
    uint32_t diag_bbox_samples, diag_covered_samples;
    uint32_t diag_depth_rejects, diag_transparent_rejects, diag_alpha_rejects;
    uint32_t diag_degenerate_tris, diag_texture_samples;
    uint32_t diag_vertices, diag_fifo_dropped, diag_cmd_total;
    uint32_t diag_swap_render_count, diag_swap_empty_count;
    int skip_raster;                  // v6.44: host sets 1 on frames that will not be displayed: geometry is parsed, raster skipped
    uint32_t diag_swap_skipped;       // v6.44: swaps whose raster was skipped
    uint32_t diag_last_swap_param;
    uint32_t diag_normal_commands, diag_color_commands;
    uint32_t diag_lit_vertices, diag_lighting_fallbacks;
    uint32_t diag_tex_format[8], diag_tex_black, diag_tex_zero;

    // ---- Render state ----
    uint16_t *fb;               // 256x192, ARGB-1555 (A=bit15)
    int16_t  *depth;            // 256x192, signed 13.3 fixed (-32768..32767)
    uint8_t  *poly_id_buf;      // 256x192, polygon ID per pixel (for alpha)
    uint8_t  *clear_poly_id_buf;
    uint16_t clear_color;       // rear-plane color
    int16_t  clear_depth;       // rear-plane depth
    int clear_attr;             // rear-plane attribute (poly id)

    // ---- Material/light state ----
    uint32_t dif_amb;           // diffuse+ambient register
    uint32_t spe_emi;           // specular+emission register
    uint32_t light_vec[4];      // light direction (each: 10-bit signed x/y/z + index in bits 30-31)
    uint32_t light_col[4];      // light color (15-bit RGB + index in bits 30-31)
    uint8_t  shininess[128];    // specular table

    // ---- Viewport ----
    int vp_x, vp_y, vp_w, vp_h; // from VIEWPORT command (1 byte each packed)

    // ---- Texture sampling scratch (one cached texture) ----
    const uint8_t *tex_slot[4]; // v6.6: texture VRAM slots (banks A-D mapped with MST 3), 128 KB each
    const uint8_t *pal_slot[8]; // v6.6: texture palette slots (banks E-G mapped with MST 3), 16 KB each
    const uint8_t *tex_data;    // legacy flat pointer (unused when slots are set)
    const uint16_t *tex_pal;    // pointer into extended palette
    int tex_w, tex_h;           // 8..1024
    int tex_fmt;                // DS3D_TEX_*
    int tex_key_zero;           // POLYGON_ATTR bit 29: color 0 transparent
    int tex_rep_s, tex_rep_t, tex_flip_s, tex_flip_t;
} Ds3d;

void ds3d_init(Ds3d *g);
void ds3d_reset(Ds3d *g);

// Called by dsmem.c when the ARM9 writes to the GXFIFO register (0x04000400)
// or to one of the indirect command ports (0x04000440..0x040005FF).
// `cmd` is 0..0xFF (only the low byte is significant), `param` is the 32-bit
// word that follows. For unpacked writes, cmd is the upper 8 bits of the
// register offset (e.g. writing 0x04000450 sends cmd=0x10, param=value).
void ds3d_write_gxfifo(Ds3d *g, uint32_t word);
void ds3d_write_cmd_port(Ds3d *g, uint8_t cmd, uint32_t param);

// Drain the FIFO and execute all pending commands. SWAP_BUFFERS performs
// the geometry-frame rasterization at the command boundary.
void ds3d_drain(Ds3d *g);

// Render the current polygon list into the framebuffer. SWAP_BUFFERS calls
// this at the DS geometry-frame boundary; the 2D engine samples g->fb as BG0.
void ds3d_render(Ds3d *g);

// SWAP_BUFFERS command: render the completed geometry list and begin a new one.
void ds3d_swap_buffers(Ds3d *g, int wbuffer);

// Read the clip matrix (0x04000640..0x0400067F) — the position*projection
// product. Used by the box/pos/vec test commands and by some games for
// software culling.
void ds3d_get_clip_matrix(Ds3d *g, int32_t out[16]);
