// Texture-cache parity test: renders full-screen textured quads over a matrix of
// formats / sizes / wrap / flip / palette modes, and hashes fb+depth.
// Build twice: default (cache on) and -DDS3D_DISABLE_TEXTURE_CACHE (cache off).
// Both binaries must print the same hash and produce byte-identical dumps.
#include "dsmem.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static uint32_t fnv(const void *data, size_t n, uint32_t h) {
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

int main(int argc, char **argv) {
    static uint8_t texv[4 * 128 * 1024];
    static uint8_t palv[6 * 16 * 1024];
    static uint16_t fb[DS3D_W * DS3D_H];
    static int16_t depth[DS3D_W * DS3D_H];
    static uint8_t polyid[DS3D_W * DS3D_H];

    uint32_t seed = argc > 1 ? (uint32_t)atoi(argv[1]) : 0x1234567u;
    for (size_t i = 0; i < sizeof texv; i++) { seed = seed * 1103515245u + 12345u; texv[i] = (uint8_t)(seed >> 16); }
    for (size_t i = 0; i < sizeof palv; i++) { seed = seed * 1103515245u + 12345u; palv[i] = (uint8_t)(seed >> 16); }
    // keep palette entry 0 non-special so PAL* colour-0 transparency stays deterministic
    ((uint16_t *)palv)[0] = 0x1234;

    uint32_t hash = 2166136261u;
    long total_covered = 0, total_transparent = 0;
    int cases = 0;

    static const int fmts[] = {1, 2, 3, 4, 6, 7, 5};   // 5 (4x4) handled with slot data
    for (int fi = 0; fi < (int)(sizeof fmts / sizeof fmts[0]); fi++) {
        for (int wp = 0; wp < 5; wp++) {                    // width 8..128 (cacheable)
            for (int hp = 0; hp < 5; hp++) {                // height 8..128
                for (int wrap = 0; wrap < 4; wrap++) {      // 0 clamp, 1 repS, 2 repT, 3 rep both
                    int fmt = fmts[fi];
                    for (int slot2 = 0; slot2 < (fmt == 5 ? 2 : 1); slot2++) {
                        Ds3d g;
                        ds3d_init(&g);
                        g.fb = fb; g.depth = depth; g.poly_id_buf = polyid;
                        g.clear_color = 0x8000; g.clear_depth = 0x7FFF;
                        g.tex_slot[0] = texv; g.tex_slot[1] = texv + 0x20000;
                        g.tex_slot[2] = texv + 0x40000; g.tex_slot[3] = texv + 0x60000;
                        for (int ps = 0; ps < 6; ps++) g.pal_slot[ps] = palv + ps * 0x4000;

                        uint32_t tp = ((uint32_t)fmt << 26) | ((uint32_t)wp << 20) | ((uint32_t)hp << 23);
                        if (wrap & 1) tp |= 1u << 16;
                        if (wrap & 2) tp |= 1u << 17;
                        tp |= (1u << 18) | (1u << 19);      // flip both, only active with rep
                        tp |= 1u << 29;                     // colour-0 transparent
                        if (fmt == 5 && slot2) tp |= (0x40000u / 8u);

                        g.poly_n = 1;
                        Ds3dPolygon *p = &g.polys[0];
                        memset(p, 0, sizeof *p);
                        p->n = 4; p->poly_attr = 0x001F00C0; p->alpha = 31;
                        p->tex_param = tp; p->pltt_base = 0x0010;
                        const int cx[4] = {-2048, 2048, 2048, -2048};
                        const int cy[4] = {-2048, -2048, 2048, 2048};
                        const int u4[4] = {-64, 320, 320, -64};     // spans beyond the texture
                        const int v4[4] = {-64, -64, 320, 320};
                        for (int i = 0; i < 4; i++) {
                            p->v[i].x = cx[i]; p->v[i].y = cy[i];
                            p->v[i].z = 0; p->v[i].w = 4096;
                            p->v[i].r = p->v[i].g = p->v[i].b = 31; p->v[i].a = 31;
                            p->v[i].u = u4[i] << 16; p->v[i].v = v4[i] << 16;
                        }
                        memset(fb, 0, sizeof fb); memset(depth, 0, sizeof depth);
                        ds3d_render(&g);
                        int covered = 0, transparent = 0;
                        for (int i = 0; i < DS3D_W * DS3D_H; i++) {
                            if ((fb[i] & 0x7FFF) != 0) { if (fb[i] == 0x8000) transparent++; covered++; }
                        }
                        hash = fnv(fb, sizeof fb, hash);
                        hash = fnv(depth, sizeof depth, hash);
                        total_covered += covered; total_transparent += transparent;
                        cases++;
                    }
                }
            }
        }
    }
    // a few non-cacheable sizes must bypass the cache and still match
    for (int i = 0; i < 3; i++) {
        static const int dims[3][2] = {{256, 256}, {256, 128}, {512, 8}};
        Ds3d g;
        ds3d_init(&g);
        g.fb = fb; g.depth = depth; g.poly_id_buf = polyid;
        g.clear_color = 0x8000; g.clear_depth = 0x7FFF;
        g.tex_slot[0] = texv; g.tex_slot[1] = texv + 0x20000;
        g.tex_slot[2] = texv + 0x40000; g.tex_slot[3] = texv + 0x60000;
        for (int ps = 0; ps < 6; ps++) g.pal_slot[ps] = palv + ps * 0x4000;
        uint32_t fmt = (uint32_t)(const int[]){4, 7, 3}[i];
        uint32_t tp = (fmt << 26);
        int wp = dims[i][0] >> 3, hp = dims[i][1] >> 3;
        tp |= ((uint32_t)(wp - 1) << 20) | ((uint32_t)(hp - 1) << 23);
        tp |= (1u << 16) | (1u << 17) | (1u << 18) | (1u << 19) | (1u << 29);
        g.poly_n = 1;
        Ds3dPolygon *p = &g.polys[0];
        memset(p, 0, sizeof *p);
        p->n = 4; p->poly_attr = 0x001F00C0; p->alpha = 31;
        p->tex_param = tp; p->pltt_base = 0x0008;
        const int cx[4] = {-2048, 2048, 2048, -2048};
        const int cy[4] = {-2048, -2048, 2048, 2048};
        const int u4[4] = {-100, 400, 400, -100};
        const int v4[4] = {-100, -100, 400, 400};
        for (int k = 0; k < 4; k++) {
            p->v[k].x = cx[k]; p->v[k].y = cy[k];
            p->v[k].z = 0; p->v[k].w = 4096;
            p->v[k].r = p->v[k].g = p->v[k].b = 31; p->v[k].a = 31;
            p->v[k].u = u4[k] << 16; p->v[k].v = v4[k] << 16;
        }
        memset(fb, 0, sizeof fb); memset(depth, 0, sizeof depth);
        ds3d_render(&g);
        int covered = 0, transparent = 0;
        for (int k = 0; k < DS3D_W * DS3D_H; k++)
            if ((fb[k] & 0x7FFF) != 0) { if (fb[k] == 0x8000) transparent++; covered++; }
        hash = fnv(fb, sizeof fb, hash);
        hash = fnv(depth, sizeof depth, hash);
        total_covered += covered; total_transparent += transparent;
        cases++;
    }

    printf("texcache parity: cases=%d covered=%ld transparent=%ld hash=%08x\n",
           cases, total_covered, total_transparent, hash);
    if (argc > 2) {
        FILE *f = fopen(argv[2], "wb");
        if (f) { fwrite(fb, sizeof fb, 1, f); fwrite(depth, sizeof depth, 1, f); fclose(f); }
    }
    return 0;
}
