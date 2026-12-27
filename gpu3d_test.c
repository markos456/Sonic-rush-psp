// Small host regression test for the DS 3D command stream.
#include "dsmem.h"
#include <stdio.h>
#include <string.h>

static void gxcmd(Ds3d *g, uint8_t cmd, uint32_t value) {
    ds3d_write_cmd_port(g, cmd, 0);
    ds3d_write_cmd_port(g, 0, value);
}

int main(void) {
    static DsMem m;
    dsmem_init(&m);

    // Check logical texture VRAM slots are refreshed from physical banks.
    dsmem_w8(&m, 0x04000240u, 0x93u); // VRAM A -> texture slot 2
    dsmem_w16(&m, 0x06800000u, 0x1234u);
    if (m.tex_vram[0x40000] != 0x34 || m.tex_vram[0x40001] != 0x12) {
        fprintf(stderr, "texture image VRAM mapping failed\n");
        return 1;
    }
    dsmem_w8(&m, 0x04000244u, 0x83u); // VRAM E -> texture palette slots 0-3
    dsmem_w16(&m, 0x06880000u, 0x5678u);
    if (m.tex_palette[0] != 0x78 || m.tex_palette[1] != 0x56) {
        fprintf(stderr, "texture palette VRAM mapping failed\n");
        return 1;
    }

    // Check indirect command ports and the corrected VIEWPORT command ID.
    dsmem_w32(&m, 0x04000580u, 0xBFFF0000u);
    ds3d_drain(&m.gpu3d);
    if (m.gpu3d.vp_x != 0 || m.gpu3d.vp_y != 0 ||
        m.gpu3d.vp_w != 256 || m.gpu3d.vp_h != 192) {
        fprintf(stderr, "viewport decode failed: %d,%d %dx%d\n",
                m.gpu3d.vp_x, m.gpu3d.vp_y, m.gpu3d.vp_w, m.gpu3d.vp_h);
        return 1;
    }

    // Packed command word: BEGIN_VTXS + three VTX_16 commands.
    dsmem_w32(&m, 0x04000400u, 0x23232340u);
    dsmem_w32(&m, 0x04000400u, 0u); // triangles
    for (int i = 0; i < 3; ++i) {
        dsmem_w32(&m, 0x04000400u,
                  (uint32_t)(i * 0x1000) | ((uint32_t)(i * 0x1000) << 16));
        dsmem_w32(&m, 0x04000400u, (uint32_t)(i * 0x1000));
    }
    ds3d_drain(&m.gpu3d);
    if (m.gpu3d.poly_n != 1 || m.gpu3d.fifo_count != 0 ||
        m.gpu3d_unpack_remaining != 0) {
        fprintf(stderr, "packed GXFIFO decode failed: polys=%d fifo=%d params=%d\n",
                m.gpu3d.poly_n, m.gpu3d.fifo_count, m.gpu3d_unpack_remaining);
        return 1;
    }

    // Fixed-function lighting is evaluated per submitted vertex, not when
    // NORMAL is written. Verify both command orders and that COLOR state is
    // not permanently overwritten by the lighting calculation.
    Ds3d lighting;
    ds3d_init(&lighting);
    gxcmd(&lighting, 0x29, 0x001F0001u); // alpha 31, light 0 enabled
    gxcmd(&lighting, 0x30, 0x00007FFFu); // white diffuse, black ambient
    gxcmd(&lighting, 0x33, 0x00007FFFu); // light 0 white
    gxcmd(&lighting, 0x32, 0x1FF00000u); // light 0 points +Z
    gxcmd(&lighting, 0x20, 0x00000000u); // COLOR black
    gxcmd(&lighting, 0x21, 0x1FF00000u); // NORMAL +Z
    gxcmd(&lighting, 0x40, 0x00000000u); // BEGIN triangles
    gxcmd(&lighting, 0x24, 0x00000000u); // VTX10 submits one vertex
    ds3d_drain(&lighting);
    if (lighting.poly_n != 0 || lighting.poly_vertex_count != 1 ||
        lighting.pending[0].r != 31 || lighting.pending[0].g != 31 || lighting.pending[0].b != 31 ||
        lighting.cur_color != 0) {
        fprintf(stderr, "per-vertex lighting/order failed: pending=%d color=%04x vertex=%u/%u/%u attr=%08x dif=%08x normal=%d,%d,%d light=%08x,%08x\n",
                lighting.poly_vertex_count, (unsigned)lighting.cur_color,
                lighting.pending[0].r, lighting.pending[0].g, lighting.pending[0].b,
                (unsigned)lighting.poly_attr, (unsigned)lighting.dif_amb,
                lighting.cur_normal[0], lighting.cur_normal[1], lighting.cur_normal[2],
                (unsigned)lighting.light_vec[0], (unsigned)lighting.light_col[0]);
        return 1;
    }

    // Rasterizer regression: a known solid triangle must cover the center
    // of the 256x192 DS 3D framebuffer with its expected non-black color.
    static uint16_t fb[DS3D_W * DS3D_H];
    static int16_t depth[DS3D_W * DS3D_H];
    static uint8_t polyid[DS3D_W * DS3D_H];
    Ds3d g;
    ds3d_init(&g);
    g.fb = fb; g.depth = depth; g.poly_id_buf = polyid;
    g.clear_color = 0x8000; g.clear_depth = 0x7FFF;
    g.poly_n = 1;
    Ds3dPolygon *p = &g.polys[0];
    memset(p, 0, sizeof(*p));
    p->n = 3; p->poly_attr = 0x001F00C0; p->alpha = 31;
    const int xy[3][2] = {{-2048,-2048},{2048,-2048},{0,2048}};
    for (int i = 0; i < 3; ++i) {
        p->v[i].x = xy[i][0]; p->v[i].y = xy[i][1];
        p->v[i].z = 0; p->v[i].w = 4096;
        p->v[i].r = 31; p->v[i].g = 4; p->v[i].b = 2; p->v[i].a = 31;
    }
    ds3d_render(&g);
    int covered = 0;
    for (int i = 0; i < DS3D_W * DS3D_H; ++i)
        if (fb[i] != 0x8000) covered++;
    if (covered < 100 || fb[96 * DS3D_W + 128] == 0x8000) {
        fprintf(stderr, "3D raster test failed: covered=%d center=%04x\n",
                covered, fb[96 * DS3D_W + 128]);
        return 1;
    }

    // A primitive crossing the near clip plane must keep its visible portion
    // instead of being dropped because one vertex lies behind the near plane.
    memset(fb, 0, sizeof fb);
    p->v[0].x = -2048; p->v[0].y = -2048; p->v[0].z = -512; p->v[0].w = 4096;
    p->v[1].x =  2048; p->v[1].y = -2048; p->v[1].z =  512; p->v[1].w = 4096;
    p->v[2].x =     0; p->v[2].y =  2048; p->v[2].z =  512; p->v[2].w = 4096;
    ds3d_render(&g);
    covered = 0;
    for (int i = 0; i < DS3D_W * DS3D_H; ++i)
        if (fb[i] != 0x8000) covered++;
    if (covered < 20) {
        fprintf(stderr, "near-plane clipping test failed: covered=%d\n", covered);
        return 1;
    }

    // Vertices inside the negative half of the homogeneous Z range are valid.
    // This guards against regressing to the old z >= 0 near-plane test.
    memset(fb, 0, sizeof fb);
    p->v[0].x = -2048; p->v[0].y = -2048; p->v[0].z = -512; p->v[0].w = 4096;
    p->v[1].x =  2048; p->v[1].y = -2048; p->v[1].z = -512; p->v[1].w = 4096;
    p->v[2].x =     0; p->v[2].y =  2048; p->v[2].z = -512; p->v[2].w = 4096;
    ds3d_render(&g);
    covered = 0;
    for (int i = 0; i < DS3D_W * DS3D_H; ++i)
        if (fb[i] != 0x8000) covered++;
    if (covered < 100 || fb[96 * DS3D_W + 128] == 0x8000) {
        fprintf(stderr, "negative-Z in-range test failed: covered=%d center=%04x\n",
                covered, fb[96 * DS3D_W + 128]);
        return 1;
    }

    // 4x4 compressed texture: verify slot-0 texels + slot-1 block selector
    // + palette mode 2 (four explicit colors) produce the selected color.
    static uint8_t tex0[0x20000], tex1[0x20000], pal0[0x4000];
    static uint16_t cfb[DS3D_W * DS3D_H];
    static int16_t cdepth[DS3D_W * DS3D_H];
    static uint8_t cpolyid[DS3D_W * DS3D_H];
    memset(tex0, 0xAA, sizeof tex0);       // all 2-bit texels = index 2
    memset(tex1, 0, sizeof tex1);
    memset(pal0, 0, sizeof pal0);
    tex1[0] = 0x00; tex1[1] = 0x80;       // mode 2, selector offset 0
    ((uint16_t *)pal0)[0] = 0x001F;      // red
    ((uint16_t *)pal0)[1] = 0x7C00;      // blue
    ((uint16_t *)pal0)[2] = 0x03E0;      // green (expected)
    ((uint16_t *)pal0)[3] = 0x7FFF;      // white
    Ds3d compressed;
    ds3d_init(&compressed);
    compressed.fb = cfb; compressed.depth = cdepth; compressed.poly_id_buf = cpolyid;
    compressed.tex_slot[0] = tex0; compressed.tex_slot[1] = tex1;
    compressed.pal_slot[0] = pal0;
    compressed.poly_n = 1;
    Ds3dPolygon *cp = &compressed.polys[0];
    memset(cp, 0, sizeof(*cp));
    cp->n = 3; cp->poly_attr = 0x001F00C0; cp->alpha = 31;
    cp->tex_param = (5u << 26); cp->pltt_base = 0;
    const int cxy[3][2] = {{-2048,-2048},{2048,-2048},{0,2048}};
    for (int i = 0; i < 3; ++i) {
        cp->v[i].x = cxy[i][0]; cp->v[i].y = cxy[i][1];
        cp->v[i].z = 0; cp->v[i].w = 4096;
        cp->v[i].r = cp->v[i].g = cp->v[i].b = 31; cp->v[i].a = 31;
        cp->v[i].u = cp->v[i].v = 0;
    }
    ds3d_render(&compressed);
    if (cfb[96 * DS3D_W + 128] != (uint16_t)(0x8000u | 0x03E0u)) {
        fprintf(stderr, "4x4 compressed texture test failed: center=%04x\n",
                cfb[96 * DS3D_W + 128]);
        return 1;
    }
    // Mode 1 interpolates palette entries 0 and 1 for texel index 2.
    tex1[1] = 0x40;
    ds3d_render(&compressed);
    if (cfb[96 * DS3D_W + 128] != (uint16_t)(0x8000u | 0x3C0Fu)) {
        fprintf(stderr, "4x4 mode-1 interpolation test failed: center=%04x\n",
                cfb[96 * DS3D_W + 128]);
        return 1;
    }
    // Slot 2 data is paired with the upper half of texture slot 1.
    static uint8_t tex2[0x20000];
    memset(tex2, 0xAA, sizeof tex2);
    memset(tex1 + 0x10000, 0, 0x10000);
    tex1[0x10000] = 0x00; tex1[0x10001] = 0x80;
    compressed.tex_slot[2] = tex2;
    cp->tex_param = (5u << 26) | (0x40000u / 8u);
    ds3d_render(&compressed);
    if (cfb[96 * DS3D_W + 128] != (uint16_t)(0x8000u | 0x03E0u)) {
        fprintf(stderr, "4x4 slot-2 mapping test failed: center=%04x\n",
                cfb[96 * DS3D_W + 128]);
        return 1;
    }

    // Texture-coordinate matrix mode 1: a +1 texel matrix translation
    // must move an input 8.8 coordinate by exactly 256 (one texel).
    Ds3d texmat;
    ds3d_init(&texmat);
    texmat.tex_param = (1u << 30); // TEXCOORD generation mode
    texmat.tex.m[12] = 4096;       // +1.0 in 20.12 texture space
    texmat.cur_texcoord[0] = 256;  // +1.0 in 8.8 texture space
    texmat.cur_texcoord[1] = 512;  // +2.0 in 8.8 texture space
    texmat.poly_type = 0;
    ds3d_write_cmd_port(&texmat, 0x23, 0);
    ds3d_write_cmd_port(&texmat, 0, 0);
    ds3d_write_cmd_port(&texmat, 0, 0);
    ds3d_write_cmd_port(&texmat, 0x23, 0);
    ds3d_write_cmd_port(&texmat, 0, 0x00010000u);
    ds3d_write_cmd_port(&texmat, 0, 0);
    ds3d_write_cmd_port(&texmat, 0x23, 0);
    ds3d_write_cmd_port(&texmat, 0, 0x00010000u);
    ds3d_write_cmd_port(&texmat, 0, 0);
    ds3d_drain(&texmat);
    if (texmat.poly_n != 1 || texmat.polys[0].v[0].u != 512 ||
        texmat.polys[0].v[0].v != 512) {
        fprintf(stderr, "texture matrix mode-1 test failed: polys=%d uv=%d,%d\n",
                texmat.poly_n, texmat.poly_n ? texmat.polys[0].v[0].u : -1,
                texmat.poly_n ? texmat.polys[0].v[0].v : -1);
        return 1;
    }

    // Triangle-strip assembly must reuse the previous two vertices and
    // alternate winding. Four vertices must produce two triangles.
    Ds3d strip;
    ds3d_init(&strip);
    ds3d_write_cmd_port(&strip, 0x40, 0); ds3d_write_cmd_port(&strip, 0, 2);
    for (int i = 0; i < 4; ++i) {
        ds3d_write_cmd_port(&strip, 0x23, 0);
        ds3d_write_cmd_port(&strip, 0, (uint32_t)(i * 16) | ((uint32_t)(i & 1) * 16 << 16));
        ds3d_write_cmd_port(&strip, 0, 0);
    }
    ds3d_drain(&strip);
    if (strip.poly_n != 2 || strip.polys[0].n != 3 || strip.polys[1].n != 3 ||
        strip.polys[1].v[0].x != strip.polys[0].v[2].x ||
        strip.polys[1].v[2].x == strip.polys[0].v[2].x) {
        fprintf(stderr, "triangle-strip assembly failed: polygons=%d\n", strip.poly_n);
        return 1;
    }

    // Quad strips emit one quad per new pair of vertices.
    Ds3d qstrip;
    ds3d_init(&qstrip);
    ds3d_write_cmd_port(&qstrip, 0x40, 0); ds3d_write_cmd_port(&qstrip, 0, 3);
    for (int i = 0; i < 6; ++i) {
        ds3d_write_cmd_port(&qstrip, 0x23, 0);
        ds3d_write_cmd_port(&qstrip, 0, (uint32_t)(i * 16));
        ds3d_write_cmd_port(&qstrip, 0, 0);
    }
    ds3d_drain(&qstrip);
    if (qstrip.poly_n != 2 || qstrip.polys[0].n != 4 || qstrip.polys[1].n != 4 ||
        qstrip.polys[1].v[0].x != qstrip.polys[0].v[3].x) {
        fprintf(stderr, "quad-strip assembly failed: polygons=%d\n", qstrip.poly_n);
        return 1;
    }

    // VTX_XZ and VTX_YZ must update the documented coordinate pairs.
    Ds3d partial;
    ds3d_init(&partial);
    partial.last_vtx[0] = 7; partial.last_vtx[1] = 8; partial.last_vtx[2] = 9;
    ds3d_write_cmd_port(&partial, 0x26, 0);
    ds3d_write_cmd_port(&partial, 0, (uint32_t)11 | ((uint32_t)13 << 16));
    ds3d_drain(&partial);
    if (partial.last_vtx[0] != 11 || partial.last_vtx[1] != 8 || partial.last_vtx[2] != 13) {
        fprintf(stderr, "VTX_XZ decode failed\n"); return 1;
    }
    ds3d_write_cmd_port(&partial, 0x27, 0);
    ds3d_write_cmd_port(&partial, 0, (uint32_t)17 | ((uint32_t)19 << 16));
    ds3d_drain(&partial);
    if (partial.last_vtx[0] != 11 || partial.last_vtx[1] != 17 || partial.last_vtx[2] != 19) {
        fprintf(stderr, "VTX_YZ decode failed\n"); return 1;
    }


    // Geometry capacity regression: Sonic Rush can submit more than 4096
    // polygons in a single emulated frame. Ensure the renderer can retain
    // and walk at least 5000 entries without truncating the polygon list.
    static Ds3d capacity;
    static uint16_t cap_fb[DS3D_W * DS3D_H];
    static int16_t cap_depth[DS3D_W * DS3D_H];
    static uint8_t cap_polyid[DS3D_W * DS3D_H];
    ds3d_init(&capacity);
    capacity.fb = cap_fb; capacity.depth = cap_depth;
    capacity.poly_id_buf = cap_polyid;
    if ((int)(sizeof capacity.polys / sizeof capacity.polys[0]) < 8192) {
        fprintf(stderr, "polygon capacity regression: expected >=8192\n");
        return 1;
    }
    capacity.poly_n = 5000;
    ds3d_render(&capacity);
    if (capacity.diag_last_poly_count != 5000) {
        fprintf(stderr, "polygon list truncated: rendered=%u expected=5000\n",
                capacity.diag_last_poly_count);
        return 1;
    }

    // SWAP_BUFFERS must be the actual geometry-frame boundary: the command
    // renders the accumulated list and clears it, while a later list remains
    // pending until the next swap.
    static Ds3d swaptest;
    static uint16_t swap_fb[DS3D_W * DS3D_H];
    static int16_t swap_depth[DS3D_W * DS3D_H];
    static uint8_t swap_polyid[DS3D_W * DS3D_H];
    ds3d_init(&swaptest);
    swaptest.fb = swap_fb; swaptest.depth = swap_depth;
    swaptest.poly_id_buf = swap_polyid;
    swaptest.poly_n = 1;
    Ds3dPolygon *sp = &swaptest.polys[0];
    memset(sp, 0, sizeof(*sp));
    sp->n = 3; sp->poly_attr = 0x001F00C0; sp->alpha = 31;
    for (int i = 0; i < 3; ++i) {
        sp->v[i].x = xy[i][0]; sp->v[i].y = xy[i][1];
        sp->v[i].z = 0; sp->v[i].w = 4096;
        sp->v[i].r = 31; sp->v[i].g = 8; sp->v[i].b = 2; sp->v[i].a = 31;
    }
    ds3d_write_cmd_port(&swaptest, 0x50, 0);
    ds3d_write_cmd_port(&swaptest, 0, 0x12345678u);
    ds3d_drain(&swaptest);
    if (swaptest.poly_n != 0 || swaptest.diag_swap_render_count != 1 ||
        swaptest.diag_last_poly_count != 1 ||
        swap_fb[96 * DS3D_W + 128] == 0x8000 ||
        swaptest.diag_last_swap_param != 0x12345678u) {
        fprintf(stderr, "SWAP_BUFFERS did not render/close geometry frame: poly_n=%d rendered=%u last=%u center=%04x\\n",
                swaptest.poly_n, (unsigned)swaptest.diag_swap_render_count,
                (unsigned)swaptest.diag_last_poly_count,
                swap_fb[96 * DS3D_W + 128]);
        return 1;
    }
    // A subsequent frame must not be rendered or discarded before its swap.
    swaptest.poly_n = 1;
    memset(sp, 0, sizeof(*sp)); sp->n = 3; sp->poly_attr = 0x001F00C0; sp->alpha = 31;
    for (int i = 0; i < 3; ++i) {
        sp->v[i].x = xy[i][0]; sp->v[i].y = xy[i][1];
        sp->v[i].z = 0; sp->v[i].w = 4096;
        sp->v[i].r = 2; sp->v[i].g = 31; sp->v[i].b = 4; sp->v[i].a = 31;
    }
    if (swaptest.poly_n != 1 || swaptest.diag_swap_render_count != 1) {
        fprintf(stderr, "SWAP_BUFFERS frame isolation failed\\n"); return 1;
    }
    ds3d_write_cmd_port(&swaptest, 0x50, 0);
    ds3d_write_cmd_port(&swaptest, 0, 0);
    ds3d_drain(&swaptest);
    if (swaptest.poly_n != 0 || swaptest.diag_swap_render_count != 2 ||
        swap_fb[96 * DS3D_W + 128] == 0x8000) {
        fprintf(stderr, "second SWAP_BUFFERS did not render frame\\n"); return 1;
    }

    puts("3D command + rasterizer regression tests passed.");
    return 0;
}
