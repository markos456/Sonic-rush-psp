#include "dslayout.h"
#include <math.h>

#define DSW 256.0f
#define DSH 192.0f
#define PSPW 480.0f
#define PSPH 272.0f

typedef struct { float x, y, w, h; } Rect;

static float fmin_(float a, float b) { return a < b ? a : b; }

// size of one DS screen (after crop) inside a box, according to the scale mode
static void fit_size(const DsConfig *c, float sw, float sh, float bw, float bh, float *ow, float *oh) {
    switch (c->v[CFG_SCALE_MODE]) {
    case DS_SC_ORIGINAL: *ow = sw; *oh = sh; break;
    case DS_SC_FULL:     *ow = bw; *oh = bh; break;
    case DS_SC_CUSTOM:   *ow = sw * c->v[CFG_SCALE_W] / 100.0f; *oh = sh * c->v[CFG_SCALE_H] / 100.0f; break;
    case DS_SC_KEEP:
    case DS_SC_FIT:
    default: { float s = fmin_(bw / sw, bh / sh); *ow = sw * s; *oh = sh * s; } break;
    }
}

static Rect place(const DsConfig *c, float sw, float sh, Rect box, int size_pct, int px, int py) {
    float w, h;
    fit_size(c, sw, sh, box.w, box.h, &w, &h);
    w = w * size_pct / 100.0f; h = h * size_pct / 100.0f;
    Rect r = { box.x + (box.w - w) * 0.5f + px, box.y + (box.h - h) * 0.5f + py, w, h };
    return r;
}

static void emit(DsLayout *L, const DsConfig *c, Rect r, int tex, int alpha, float W, float H) {
    if (L->n >= 2) return;
    DsQuad *q = &L->q[L->n++];
    // 1) group scale about the centre of the layout space
    float s = c->v[CFG_SCALE_ALL] / 100.0f;
    float cx = W * 0.5f, cy = H * 0.5f;
    float px[4] = { r.x, r.x + r.w, r.x, r.x + r.w };
    float py[4] = { r.y, r.y, r.y + r.h, r.y + r.h };
    int rot = c->v[CFG_ROTATION];
    for (int i = 0; i < 4; i++) {
        float rx = (px[i] - cx) * s, ry = (py[i] - cy) * s;
        float ox, oy;
        switch (rot) {                               // clockwise quarter turns (screen y points down)
        case 1:  ox = -ry; oy =  rx; break;
        case 2:  ox = -rx; oy = -ry; break;
        case 3:  ox =  ry; oy = -rx; break;
        default: ox =  rx; oy =  ry; break;
        }
        q->x[i] = floorf(PSPW * 0.5f + ox + c->v[CFG_OFF_X] + 0.5f);
        q->y[i] = floorf(PSPH * 0.5f + oy + c->v[CFG_OFF_Y] + 0.5f);
    }
    int cl = c->v[CFG_CROP_L], cr = c->v[CFG_CROP_R], ct = c->v[CFG_CROP_T], cb = c->v[CFG_CROP_B];
    q->u0 = (float)cl; q->u1 = DSW - cr; q->v0 = (float)ct; q->v1 = DSH - cb;
    q->alpha = alpha; q->tex = tex;
    L->need[tex] = 1;
}

void dslayout_compute(const DsConfig *c, DsLayout *L) {
    L->n = 0; L->need[0] = L->need[1] = 0;
    int rot = c->v[CFG_ROTATION];
    float W = (rot & 1) ? PSPH : PSPW;     // layout space is the PSP held sideways for 90/270
    float H = (rot & 1) ? PSPW : PSPH;
    float sw = DSW - c->v[CFG_CROP_L] - c->v[CFG_CROP_R];
    float sh = DSH - c->v[CFG_CROP_T] - c->v[CFG_CROP_B];
    int swap = c->v[CFG_SWAP];
    int ttop = swap ? 1 : 0, tbot = swap ? 0 : 1;      // which texture plays "top" / "bottom"
    int show_top = !c->v[CFG_HIDE_TOP], show_bot = !c->v[CFG_HIDE_BOT];
    int sz_t = c->v[CFG_SIZE_TOP], sz_b = c->v[CFG_SIZE_BOT];
    int gap = c->v[CFG_GAP];
    int alpha2 = c->v[CFG_EXTRAS] ? c->v[CFG_SEC_ALPHA] * 255 / 100 : 255;
    Rect full = { 0, 0, W, H };
    int mode = c->v[CFG_SCREEN_MODE];
    if (mode == DS_SCR_AUTO) mode = DS_SCR_TOP;     // main_psp.c resolves Auto per frame; standalone it means the top screen
    if (mode == DS_SCR_BOTH) mode = (W >= H) ? DS_SCR_HORIZONTAL : DS_SCR_VERTICAL;   // "Both" picks the orientation
    if (mode == DS_SCR_CUSTOM) mode = (W >= H) ? DS_SCR_HORIZONTAL : DS_SCR_VERTICAL; // custom = both screens + free offsets/sizes

    Rect rt, rb;
    switch (mode) {
    case DS_SCR_TOP:
        if (show_top) emit(L, c, place(c, sw, sh, full, sz_t, c->v[CFG_POS_TOP_X], c->v[CFG_POS_TOP_Y]), ttop, 255, W, H);
        break;
    case DS_SCR_BOTTOM:
        if (show_bot) emit(L, c, place(c, sw, sh, full, sz_b, c->v[CFG_POS_BOT_X], c->v[CFG_POS_BOT_Y]), tbot, 255, W, H);
        break;
    case DS_SCR_HORIZONTAL: {
        float bw = (W - gap) * 0.5f;
        Rect bl = { 0, 0, bw, H }, br = { bw + gap, 0, bw, H };
        rt = place(c, sw, sh, bl, sz_t, c->v[CFG_POS_TOP_X], c->v[CFG_POS_TOP_Y]);
        rb = place(c, sw, sh, br, sz_b, c->v[CFG_POS_BOT_X], c->v[CFG_POS_BOT_Y]);
        if (show_top) emit(L, c, rt, ttop, 255, W, H);
        if (show_bot) emit(L, c, rb, tbot, 255, W, H);
    } break;
    case DS_SCR_VERTICAL: {
        float bh = (H - gap) * 0.5f;
        Rect bt = { 0, 0, W, bh }, bb = { 0, bh + gap, W, bh };
        rt = place(c, sw, sh, bt, sz_t, c->v[CFG_POS_TOP_X], c->v[CFG_POS_TOP_Y]);
        rb = place(c, sw, sh, bb, sz_b, c->v[CFG_POS_BOT_X], c->v[CFG_POS_BOT_Y]);
        if (show_top) emit(L, c, rt, ttop, 255, W, H);
        if (show_bot) emit(L, c, rb, tbot, 255, W, H);
    } break;
    case DS_SCR_TOP_MINI:
    case DS_SCR_BOT_MINI: {
        int top_main = (mode == DS_SCR_TOP_MINI);
        int sm = top_main ? sz_t : sz_b, ss = top_main ? sz_b : sz_t;
        int mt = top_main ? ttop : tbot, st = top_main ? tbot : ttop;
        int main_show = top_main ? show_top : show_bot, sec_show = top_main ? show_bot : show_top;
        int mpx = top_main ? c->v[CFG_POS_TOP_X] : c->v[CFG_POS_BOT_X], mpy = top_main ? c->v[CFG_POS_TOP_Y] : c->v[CFG_POS_BOT_Y];
        int spx = top_main ? c->v[CFG_POS_BOT_X] : c->v[CFG_POS_TOP_X], spy = top_main ? c->v[CFG_POS_BOT_Y] : c->v[CFG_POS_TOP_Y];
        Rect mini_box = { W - W / 3.0f - 4, H - H / 3.0f - 4, W / 3.0f, H / 3.0f };
        // the mini screen keeps the DS aspect regardless of the scale mode so it never looks squashed
        DsConfig keep = *c; keep.v[CFG_SCALE_MODE] = DS_SC_KEEP;
        if (main_show) emit(L, c, place(c, sw, sh, full, sm, mpx, mpy), mt, 255, W, H);
        if (sec_show)  emit(L, c, place(&keep, sw, sh, mini_box, ss, spx, spy), st, alpha2, W, H);
    } break;
    }
}
