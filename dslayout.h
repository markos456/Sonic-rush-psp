// DS Runner v6.48 — screen layout maths (no PSP dependencies, host-testable).
#ifndef DSLAYOUT_H
#define DSLAYOUT_H
#include "dsconfig.h"

typedef struct {
    float x[4], y[4];        // corners in PSP pixels: TL, TR, BL, BR (triangle-strip order)
    float u0, v0, u1, v1;    // source rectangle in texels of the 256x256 DS texture
    int   alpha;             // 0..255
    int   tex;               // 0 = engine A texture, 1 = engine B texture
} DsQuad;

typedef struct {
    DsQuad q[2];             // draw in order (index 0 first)
    int    n;                // number of quads (0..2)
    int    need[2];          // which engine textures must be up to date
} DsLayout;

void dslayout_compute(const DsConfig *c, DsLayout *out);
#endif
