// Host runner: emulates N frames of a .nds with scripted A-button and touch input,
// dumps screens at checkpoints, prints per-CPU step + idle-skip stats.
// v6.40: mirrors the PSP main loop — per-frame 3D drain, fresh-3D dirty marking,
// auto screen layout (dsautolayout.h) and the dirty-based 2D composite cache.
//   cache=1: texA/texB are composited ONLY when the engine changed (v6.40 path);
//   cache=0: both engines re-composite every frame (old behaviour).
// A/B runs with the same inputs must produce byte-identical PPMs, which proves
// the cache never skips a frame that actually changed.
// Build: gcc -O2 -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable
//        -o host_runner host_runner.c dssys.c ds7.c dsmem.c dsio.c ds2d.c ds3d.c arm.c jit.c -lm
// Usage: host_runner rom.nds frames out.ppm [checkpoints=900,1500] [cache=1]
#include "dssys.h"
#include "ds2d.h"
#include "dsautolayout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static DsSys S;
static FILE *fp;
static int fread_cb(void *ctx, uint32_t off, void *dst, uint32_t len) {
    (void)ctx; if (fseek(fp, off, SEEK_SET)) return -1; return fread(dst, 1, len, fp) == len ? 0 : -1;
}
// v6.40: one output buffer per engine — tex[0] always holds engine A and
// tex[1] engine B, exactly like the PSP build now.
static uint16_t tex_eng[2][DS_W * DS_H];
static uint16_t scratch_line[256 + 8];
static uint16_t scratch_bg[4 * 256];
static uint16_t gpu3d_fb[256 * 192];
static int16_t gpu3d_depth[256 * 192];
static uint8_t gpu3d_polyid[256 * 192];

static void dump_frame(const char *path, int layout, int focus) {
    // dump exactly what the PSP display would show: in single-screen layouts
    // the focused engine only, in the two-screen layout both engines.
    int single = (layout == 0 || layout == 1);
    int npanels = single ? 1 : 2;
    uint16_t *p0 = tex_eng[single ? focus : 0];
    uint16_t *p1 = tex_eng[1];
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    fprintf(f, "P6\n%d %d\n255\n", DS_W, DS_H * npanels);
    for (int pass = 0; pass < npanels; pass++) { uint16_t *p = pass ? p1 : p0;
        for (int i = 0; i < DS_W * DS_H; i++) { fputc((p[i] & 31) * 255 / 31, f); fputc(((p[i] >> 5) & 31) * 255 / 31, f); fputc(((p[i] >> 10) & 31) * 255 / 31, f); } }
    fclose(f);
}

static void parse_checkpoints(char *s, int *out, int *n) {
    *n = 0;
    for (char *t = strtok(s, ","); t && *n < 16; t = strtok(NULL, ",")) out[(*n)++] = atoi(t);
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: host_runner rom.nds frames out.ppm [checkpoints=900,1500] [cache=1]\n"); return 2; }
    fp = fopen(argv[1], "rb"); if (!fp) { perror("rom"); return 2; }
    fseek(fp, 0, SEEK_END); uint32_t size = (uint32_t)ftell(fp);
    DsRomSource src = {fread_cb, 0, size};
    int rc = dssys_load_rom(&S, src);
    if (rc) { printf("load failed %d\n", rc); return 1; }
    memset(S.mem.sram, 0xFF, S.mem.sram_size);   // erased flash state (no save.bin on host)
    // wire up the 3D engine exactly like main_psp.c does
    S.mem.gpu3d.fb = gpu3d_fb;
    S.mem.gpu3d.depth = gpu3d_depth;
    S.mem.gpu3d.poly_id_buf = gpu3d_polyid;
    S.mem.gpu3d_fb = gpu3d_fb;
    S.mem.gpu3d_depth = gpu3d_depth;
    S.mem.gpu3d_polyid = gpu3d_polyid;
    S.mem.ea.fb_3d = gpu3d_fb;
    S.mem.gpu3d.tex_data = S.mem.tex_vram;
    S.mem.gpu3d.tex_pal = (const uint16_t *)S.mem.tex_palette;
    int frames = atoi(argv[2]);
    int cps[16], cpn = 0;
    parse_checkpoints(argc > 4 ? argv[4] : (char*)"900,1500,2100", cps, &cpn);
    int cache_on = (argc > 5) ? atoi(argv[5]) : 1;

    // v6.40 state (mirrors main_psp.c)
    int layout = 2, screen_focus = 0;            // boot = MENU view (two screens)
    double vote_a = 0.0, vote_b = 0.0;
    uint32_t prev_swap_rendered = 0;
    DsAutoLayoutState autolay = {0, 0};
    unsigned prof2d_draw = 0, prof2d_skip = 0;
    printf("host: auto layout ON, cache=%d, frame_time_us=200000 (PSP-like ~5 FPS)\n", cache_on);

    for (int i = 0; i < frames; i++) {
        // scripted input: tap A (bit0) every 150 frames for 6 frames;
        // tap the centre of the touch screen every 120 frames after frame 600.
        uint16_t keys = 0;
        if ((i % 150) < 6) keys |= 1;
        dsio_set_keys(&S.mem, keys);
        if (i >= 600 && (i % 120) < 12) ds7_set_pen(&S.io7, 1, 128, 150);
        else ds7_set_pen(&S.io7, 0, 0, 0);
        dssys_run_frame(&S);
        // v6.39/v6.40 main-loop behaviour: drain the 3D FIFO every frame
        if (S.mem.gpu3d_dirty) {
            ds3d_drain(&S.mem.gpu3d);
            S.mem.gpu3d_dirty = 0;
        }
        // fresh-3D detection + focus votes (same constants as the PSP build)
        uint32_t rendered_now = S.mem.gpu3d.diag_swap_render_count;
        int new3d = (int)(rendered_now - prev_swap_rendered);
        prev_swap_rendered = rendered_now;
        if (new3d > 0) S.mem.ea.dirty = 1;
        vote_a *= 0.90; vote_b *= 0.90;
        if (new3d > 0 && (S.mem.ea.dispcnt & 0x8u)) vote_a += 3.0;
        if (S.mem.act_pages_a || S.mem.act_oam_a) vote_a += 1.0;
        if (S.mem.act_pages_b || S.mem.act_oam_b) vote_b += 1.0;
        if (screen_focus == 0 && vote_b > vote_a + 8.0) {
            screen_focus = 1;
            printf("auto-focus A -> B at frame %d (votes A=%.1f B=%.1f)\n", i, vote_a, vote_b);
        } else if (screen_focus == 1 && vote_a > vote_b + 8.0) {
            screen_focus = 0;
            printf("auto-focus B -> A at frame %d (votes A=%.1f B=%.1f)\n", i, vote_a, vote_b);
        }
        int alev = ds_auto_layout_step(&autolay, 1, new3d, 200000ull, vote_b, &layout, &screen_focus);
        if (alev == 1) printf("AUTO-LAYOUT: -> LEVEL (one screen, full PSP res) at frame %d\n", i);
        else if (alev == 2) printf("AUTO-LAYOUT: -> MENU (two screens) at frame %d\n", i);

        dsmem_sync_video(&S.mem);
        // v6.40 2D composite cache (same pattern as main_psp.c)
        int single = (layout == 0 || layout == 1);
        if (!single || screen_focus == 0) {
            if (!cache_on || S.mem.ea.dirty || dsmem_engine_content_changed(&S.mem, 0)) {
                ds2d_render_frame_fast(&S.mem.ea, tex_eng[0], DS_W, scratch_line, scratch_bg);
                S.mem.ea.dirty = 0;
                dsmem_engine_snap_refresh(&S.mem, 0);
                prof2d_draw++;
            } else prof2d_skip++;
        }
        if (!single || screen_focus == 1) {
            if (!cache_on || S.mem.eb.dirty || dsmem_engine_content_changed(&S.mem, 1)) {
                ds2d_render_frame_fast(&S.mem.eb, tex_eng[1], DS_W, scratch_line, scratch_bg);
                S.mem.eb.dirty = 0;
                dsmem_engine_snap_refresh(&S.mem, 1);
                prof2d_draw++;
            } else prof2d_skip++;
        }
        for (int k = 0; k < cpn; k++) if (i == cps[k]) {
            char nm[256]; snprintf(nm, sizeof nm, "%s.f%d.ppm", argv[3], cps[k]);
            dump_frame(nm, layout, screen_focus);
            printf("ckpt %d: layout=%d focus=%c pc9=%08x steps9=%llu sk9=%llu cut9=%llu steps7=%llu sk7=%llu cut7=%llu polys=%u\n",
                   i, layout, screen_focus ? 'B' : 'A', S.c9.cpu.r[15], (unsigned long long)S.c9.steps,
                   (unsigned long long)S.c9.idle_skipped, (unsigned long long)S.c9.idle_cut,
                   (unsigned long long)S.c7.steps,
                   (unsigned long long)S.c7.idle_skipped, (unsigned long long)S.c7.idle_cut,
                   (unsigned)S.mem.gpu3d.poly_n);
        }
    }
    dump_frame(argv[3], layout, screen_focus);
    printf("final: layout=%d focus=%c steps9=%llu (sk=%llu cut=%llu) steps7=%llu (sk=%llu cut=%llu) | 2d draw=%u skip=%u (draw+skip=%u frames*engines)\n",
           layout, screen_focus ? 'B' : 'A',
           (unsigned long long)S.c9.steps, (unsigned long long)S.c9.idle_skipped, (unsigned long long)S.c9.idle_cut,
           (unsigned long long)S.c7.steps, (unsigned long long)S.c7.idle_skipped, (unsigned long long)S.c7.idle_cut,
           prof2d_draw, prof2d_skip, prof2d_draw + prof2d_skip);
    return 0;
}
