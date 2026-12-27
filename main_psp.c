// DS runner for PSP (v5). Loads a .nds from the Memory Stick, runs the ARM9
// and ARM7 in the interpreter, draws both screens, writes a diagnostic log
// (ms0:/PSP/GAME/DSRun/log.txt).
//
// v5 improvements over v3:
//   * Fast main-RAM path in the memory bus (~1.5x-2x more IPS).
//   * Affine BGs, rot/scale sprites, windows, alpha blending, master
//     brightness — many more games will draw correctly.
//   * IPC FIFO drain at end of each frame — fixes the Sonic Rush "display
//     off" boot hang.
//   * Per-frame texture upload is skipped when the VRAM didn't change
//     (dsmem_sync_video is now aware of dirty bits).
//   * Frame-skip (default: auto), fast-forward (hold R), save-state
//     (Select+Square = save, Select+Triangle = load).
//   * On-screen FPS, game title, and CPU-state overlay (hold L).
//   * Touch input: hold Triangle and use the analog nub to touch the
//     lower screen.
//
// Controls:
//   D-pad ........ DS D-pad
//   Cross ........ A   Circle ...... B
//   Triangle ..... X (or pen-down when held with analog nub)
//   Square ....... Y
//   L / R ........ DS L / R
//   L+R together . cycle screen layout (single full / single aspect / two / stacked)
//   Select+Start . swap screens
//   Select+Square . save state
//   Select+Triangle . load state
//   Select+R held  . fast-forward (v6.45: was R alone — R is the DS boost
//                    button in Sonic Rush and the old binding froze the
//                    display whenever it was pressed)
//   L held (alone) . on-screen debug overlay
//   HOME ......... quit
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspctrl.h>
#include <pspgu.h>
#include <pspdebug.h>
#include <pspiofilemgr.h>
#include <psppower.h>
#include <pspaudio.h>
#include <pspthreadman.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "dssys.h"
#include "dsspu.h"
#include "jit.h"
#include "arm.h"
#include "dsautolayout.h"
#include "dsconfig.h"
#include "dsui.h"
#include "dslayout.h"
#include "dsdiag.h"
#include "dsext.h"
#include <psprtc.h>

// v6.42: JIT compile/flush counters (defined in jit.c) for the UND forensics
extern long g_jit_compiles, g_jit_flushes;
extern unsigned long long g_quota9, g_quota7;   // cumulative emulated cycles charged
// v6.43: per-core wall-time split (dssys.c)
extern uint64_t g_prof9_us, g_prof7_us, g_profdev_us, g_profdrain_us;

PSP_MODULE_INFO("DS Runner v6.48", PSP_MODULE_USER, 4, 0);
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU);
// v6: Leave 2MB free for JIT code cache (was -1024 = only 1MB free)
PSP_HEAP_SIZE_KB(-2048);

#define BUF_W 512
#define SCR_W 480
#define SCR_H 272
#define LOG_PATH "ms0:/PSP/GAME/DSRun/log.txt"
#define SAVE_PATH "ms0:/PSP/GAME/DSRun/state.bin"
#define SRAM_PATH "ms0:/PSP/GAME/DSRun/save.bin"

typedef struct { float u, v, x, y, z; } Vtx;
static unsigned int __attribute__((aligned(16))) list[262144];
static uint16_t __attribute__((aligned(16))) tex[2][256 * 256];
// scratch buffers for the fast 2D renderer (avoid 8 KB stack alloc per scanline)
static uint16_t __attribute__((aligned(16))) scratch_line[256 + 8];
static uint16_t __attribute__((aligned(16))) scratch_bg[4 * 256];
// v5: 3D engine framebuffer + depth buffer + polygon ID buffer.
// The framebuffer is 256x192 in ARGB-1555 (same format as the 2D engine uses).
static uint16_t __attribute__((aligned(16))) gpu3d_fb[DS3D_W * DS3D_H];
static int16_t  __attribute__((aligned(16))) gpu3d_depth[DS3D_W * DS3D_H];
static uint8_t  __attribute__((aligned(16))) gpu3d_polyid[DS3D_W * DS3D_H];
// debug-overlay uses pspDebugScreenPrintf directly (no custom font needed)
static DsSys S;
static FILE *rom_fp;
static int running = 1;
// v6: JIT context for the ARM9 and ARM7.
static JitCtx jit9, jit7;
static int auto_frame_skip = 1;
static int manual_frame_skip = 0;
static int auto_skip_max = 2;   // v6.44: auto frame-skip ceiling (skip.txt = fixed 0..3)
static int show_debug = 0;
static int frames_since_render = 0;

static int exit_cb(int a, int b, void *c) { (void)a; (void)b; (void)c; running = 0; return 0; }
static int cb_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    sceKernelRegisterExitCallback(sceKernelCreateCallback("exit", exit_cb, NULL));
    sceKernelSleepThreadCB();
    return 0;
}

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
// v6.48: the log is buffered in RAM and written with ONE fopen/fwrite/fclose per flush. Until v6.47 every
// logf_() call opened and closed log.txt on the Memory Stick (about 45 open/close pairs per 120 frames);
// each fclose() on a Memory Stick can stall for tens to hundreds of milliseconds, which is one of the
// suspects for the random 2-3 second freezes (the freeze diagnostics below measure it as LOG-IO).
static char logbuf[16384];
static unsigned loglen;
static void log_flush(void) {
    if (!loglen) return;
    FILE *f = fopen(LOG_PATH, "a");
    if (f) { fwrite(logbuf, 1, loglen, f); fclose(f); }
    loglen = 0;
}
static void logf_(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(logbuf + loglen, sizeof logbuf - loglen, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (loglen + (unsigned)n >= sizeof logbuf - 1) {            // does not fit: flush what we have, then retry
        logbuf[loglen] = 0; log_flush();
        va_start(ap, fmt);
        n = vsnprintf(logbuf, sizeof logbuf, fmt, ap);
        va_end(ap);
        if (n < 0) return;
        if ((unsigned)n >= sizeof logbuf) n = (int)sizeof logbuf - 1;
    }
    loglen += (unsigned)n;
}

// v6.44 (ported from the FPS variant): where does a core spend its steps? Top sampled PCs, code
// around the hottest one, the most-read IO registers, and why spin loops are (not) recognised.
// Counters restart after each print.
static int hot_code_ok(uint32_t a) {
    return (a >= 0x02000000u && a < 0x02400000u) || (a >= 0x037F8000u && a < 0x03810000u);
}
static void log_hot(DsCore *k, int cpu7) {
    unsigned idx[6]; int n = 0;
    for (int pass = 0; pass < 6; pass++) {
        int best = -1; uint32_t bc = 0;
        for (int i = 0; i < 64; i++) {
            if (k->hot_cnt[i] > bc) {
                int used = 0; for (int j2 = 0; j2 < n; j2++) if (idx[j2] == (unsigned)i) used = 1;
                if (!used) { bc = k->hot_cnt[i]; best = i; }
            }
        }
        if (best < 0) break;
        idx[n++] = (unsigned)best;
    }
    logf_("  HOT%d: pc", cpu7 ? 7 : 9);
    for (int i = 0; i < n; i++) logf_(" %08X x%u", (unsigned)k->hot_pc[idx[i]], (unsigned)k->hot_cnt[idx[i]]);
    logf_("\n");
    if (n > 0 && hot_code_ok(k->hot_pc[idx[0]])) {
        uint32_t base = (k->hot_pc[idx[0]] - 16) & ~3u;
        logf_("  HOTCODE%d @%08X:", cpu7 ? 7 : 9, (unsigned)base);
        for (int w = 0; w < 14; w++) {
            uint32_t a = base + w * 4;
            logf_(" %08X", hot_code_ok(a) ? (unsigned)k->cpu.bus.r32(k->cpu.bus.ctx, a) : 0u);
        }
        logf_("\n");
    }
    logf_("  IOHOT%d:", cpu7 ? 7 : 9);
    for (int i = 0; i < 32; i++) if (S.ioh_cnt[cpu7][i] > 50) logf_(" %08X x%u", (unsigned)S.ioh_addr[cpu7][i], (unsigned)S.ioh_cnt[cpu7][i]);
    logf_("\n");
    logf_("  ANCHOR%d: revisits=%llu equal=%llu blocked_by_writes=%llu diff_regs=%05X | skipped=%llu cut=%llu\n", cpu7 ? 7 : 9,
          (unsigned long long)k->dg_revisit, (unsigned long long)k->dg_equal, (unsigned long long)k->dg_wblock, (unsigned)k->dg_diffmask,
          (unsigned long long)k->idle_askipped, (unsigned long long)k->idle_acut);
    memset(k->hot_pc, 0, sizeof k->hot_pc); memset(k->hot_cnt, 0, sizeof k->hot_cnt);
    memset(S.ioh_addr[cpu7], 0, sizeof S.ioh_addr[cpu7]); memset(S.ioh_cnt[cpu7], 0, sizeof S.ioh_cnt[cpu7]);
    k->dg_revisit = k->dg_equal = k->dg_wblock = 0; k->dg_diffmask = 0;
}

// v6.48: the game streams data from the cartridge during play (dsio.c cart commands), and every such read is a
// synchronous fseek+fread on the Memory Stick inside the emulated frame. A Memory Stick read can stall for a long
// time at random, so each read is timed as ROM-READ (events >=100/500/1000 ms are logged with the CPU state)
// and counted per log window. This is a MEASUREMENT only: it changes no emulation behaviour.
static uint32_t g_diag_frame, g_rom_reads, g_rom_bytes;
static DsReplTable repl;                 // v6.48 Mod Manager: file replacements applied while the game reads the cartridge
static int rom_read(void *ctx, uint32_t off, void *dst, uint32_t len) {
    (void)ctx;
    uint64_t t0 = dsdiag_now();
    int r = 0;
    if (fseek(rom_fp, (long)off, SEEK_SET)) r = -1;
    else r = fread(dst, 1, len, rom_fp) == len ? 0 : -1;
    if (r == 0 && repl.n) dsext_repl_read(&repl, off, dst, len);      // ROM file itself is never modified
    dsdiag_end(DG_ROM, t0, g_diag_frame);
    g_rom_reads++; g_rom_bytes += len;
    return r;
}

static int has_nds_ext(const char *n) {
    size_t l = strlen(n);
    return l > 4 && (n[l - 4] == '.') && (n[l - 3] | 32) == 'n' && (n[l - 2] | 32) == 'd' && (n[l - 1] | 32) == 's';
}
static int find_rom(char *out, size_t cap) {
    static const char *dirs[] = {"ms0:/PSP/GAME/DSRun", "ms0:/PSP/GAME/SONICRUSH", "ms0:/ROM", "ms0:/ROMS", "ms0:/PSP/GAME"};
    for (unsigned i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        SceUID d = sceIoDopen(dirs[i]);
        if (d < 0) continue;
        SceIoDirent e; memset(&e, 0, sizeof e);
        while (sceIoDread(d, &e) > 0) {
            if (!FIO_S_ISDIR(e.d_stat.st_mode) && has_nds_ext(e.d_name)) {
                snprintf(out, cap, "%s/%s", dirs[i], e.d_name);
                sceIoDclose(d); return 1;
            }
            memset(&e, 0, sizeof e);
        }
        sceIoDclose(d);
    }
    return 0;
}

static void fail(const char *msg, const char *detail) {
    log_flush();
    pspDebugScreenInit();
    pspDebugScreenPrintf("DS Runner v6.48\n\n%s\n%s\n\nPress HOME to quit.\n", msg, detail ? detail : "");
    while (running) sceDisplayWaitVblankStart();
    sceKernelExitGame();
}

static void init_gu(void) {
    sceGuInit();
    sceGuStart(GU_DIRECT, list);
    sceGuDrawBuffer(GU_PSM_8888, (void *)0, BUF_W);
    sceGuDispBuffer(SCR_W, SCR_H, (void *)0x88000, BUF_W);
    sceGuDepthBuffer((void *)0x110000, BUF_W);
    sceGuOffset(2048 - (SCR_W / 2), 2048 - (SCR_H / 2));
    sceGuViewport(2048, 2048, SCR_W, SCR_H);
    sceGuDepthRange(65535, 0);
    sceGuScissor(0, 0, SCR_W, SCR_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_BLEND);
    sceGuEnable(GU_TEXTURE_2D);
    // CRITICAL: set the texture format to 16-bit 5551. Without this the PSP
    // uses the default (32-bit 8888), reads 4 bytes per texel instead of 2,
    // and the colors come out completely wrong.
    // DS and PSP GU_PSM_5551 use the same 16-bit channel bit positions;
    // no per-pixel conversion is required.
    sceGuTexMode(GU_PSM_5551, 0, 0, 0);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);   // v6.48: HUD / menu / mini-screen / brightness veil
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
}
static void quad(int which, float x, float y, float w, float h) {
    sceGuTexImage(0, 256, 256, 256, tex[which]);
    Vtx *v = (Vtx *)sceGuGetMemory(2 * sizeof(Vtx));
    v[0] = (Vtx){0.0f, 0.0f, x, y, 0.0f};
    v[1] = (Vtx){(float)DS_W, (float)DS_H, x + w, y + h, 0.0f};
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
}

// Nintendo DS 3D/2D pixels and PSP GU_PSM_5551 textures both use the
// same 16-bit ABGR-5551 memory layout: R bits 0..4, G 5..9, B 10..14,
// alpha bit 15. Keep the pixels unchanged; repacking them swaps channels
// and moves alpha into the wrong bit, making opaque pixels transparent.

// tiny on-screen text using pspDebugScreenPrintf into a tiny buffer
static char overlay_buf[32 * 16];
static void draw_overlay(int fps, int skip, int ff) {
    pspDebugScreenSetXY(0, 0);
    pspDebugScreenSetTextColor(0xFFFFFFFF);
    snprintf(overlay_buf, sizeof overlay_buf, "v6.48 fps:%d sk:%d ff:%d", fps, skip, ff);
    pspDebugScreenPrintf("%s", overlay_buf);
    pspDebugScreenSetXY(0, 1);
    pspDebugScreenPrintf("%.12s %.4s", S.title, S.gamecode);
}

// v6.41: wall clock for the mid-frame JIT hang guard (dssys_time_us hook)
static uint64_t psp_wall_us(void) { return (uint64_t)sceKernelGetSystemTimeWide(); }


// ============ v6.45/v6.48: audio output ============
// The SPU (dsspu.c) renders one emulated frame (735 stereo samples = 1/60 s at 44100 Hz) per
// dssys_run_frame() and hands it to au_sink(). A dedicated thread drains the ring in the 768-sample
// blocks the PSP requires (sceAudioChReserve: channel, sample count 64-aligned, FORMAT - not rate).
// v6.48: the thread honours a PAUSE flag (Quick Menu open: the ring is left untouched, nothing is
// consumed, nothing is played, so the queue is not damaged and play resumes seamlessly), a master volume
// / mute, and counts buffer underruns (the thread had to wait for samples) for the HUD / log.
#define AU_RATE 44100
#define AU_BLK  735                      // 44100/60 = one emulated frame (SPU side)
#define AU_OUT  PSP_AUDIO_SAMPLE_ALIGN(AU_BLK)  // 768: PSP output block, 64-aligned
#define AU_RING 8192                     // stereo sample pairs (power of two)
static int16_t au_ring[AU_RING * 2];
static volatile int au_head, au_tail;    // sample-pair counters, monotonic
static int au_ch = -1;
static volatile uint32_t au_dropped, au_underruns;
static volatile int au_paused;
static volatile int au_vol = PSP_AUDIO_VOLUME_MAX;
static volatile int au_quit, au_mono, au_prebuf, au_ramp;
static int au_thread_started;

static void au_sink(const int16_t *st, int n) {
    if (au_head - au_tail > AU_RING - n) { au_dropped += n; return; }   // ring full: drop, never block the emulator
    for (int i = 0; i < n; i++) {
        int idx = (int)((uint32_t)(au_head + i) & (AU_RING - 1));
        int l = st[2 * i], r = st[2 * i + 1];
        if (au_mono) l = r = (l + r) / 2;
        au_ring[2 * idx] = (int16_t)l;
        au_ring[2 * idx + 1] = (int16_t)r;
    }
    au_head += n;
}

static int au_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    static int16_t blk[AU_OUT * 2];
    int starved = 0;
    while (!au_quit) {
        if (au_paused) { sceKernelDelayThread(4000); continue; }
        int need = AU_OUT + (starved ? au_prebuf * 2 * AU_OUT : 0);   // after an underrun optionally refill 2/4 extra blocks first
        if (au_head - au_tail < need) {
            // wait for a full 768 block (never pad with silence - that discarded queued audio before v6.47).
            // The wait is bounded by the pause flag and the quit flag, never infinite.
            if (!starved) { starved = 1; au_underruns++; }
            sceKernelDelayThread(1000);
            continue;
        }
        starved = 0;
        for (int i = 0; i < AU_OUT; i++) {
            int idx = (int)((uint32_t)(au_tail + i) & (AU_RING - 1));
            blk[2 * i] = au_ring[2 * idx];
            blk[2 * i + 1] = au_ring[2 * idx + 1];
        }
        au_tail += AU_OUT;
        if (au_ramp) { for (int i = 0; i < AU_OUT; i++) { blk[2 * i] = (int16_t)(blk[2 * i] * i / AU_OUT); blk[2 * i + 1] = (int16_t)(blk[2 * i + 1] * i / AU_OUT); } au_ramp = 0; }   // no click when the menu closes
        sceAudioOutputBlocking(au_ch, au_vol, blk);
    }
    return 0;
}

static void au_bind(void) {      // (re)attach the SPU to the current emulator state (also after a restart)
    dsspu_init(&S.io7, AU_RATE);
    dsspu_set_sink(au_sink);
    dsspu_set_enable(1);
}
static void au_start(void) {
    au_ch = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, AU_OUT, PSP_AUDIO_FORMAT_STEREO);
    if (au_ch < 0) { logf_("audio: sceAudioChReserve failed %d (no sound)\n", au_ch); return; }
    au_bind();
    int t = sceKernelCreateThread("dsrun_audio", au_thread, 0x10, 0x1000, 0, NULL);
    if (t >= 0) { sceKernelStartThread(t, 0, NULL); au_thread_started = 1; }
    logf_("audio: SPU enabled, %d Hz, ch=%d\n", AU_RATE, au_ch);
}
static void au_flush_queue(void) { au_tail = au_head; }

// ============ v6.48: settings, menu, HUD, layout state ============
static DsConfig cfg;
static UiMenu menu;
static DsLayout lay;
static DsAutoLayoutState autolay;
static UiHud hud;
static int hud_h = 12;
static int cfg_dirty_save;             // settings changed since the last save to config.ini

#define MENU_COMBO (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_START)
static uint16_t __attribute__((aligned(16))) ui_px[512 * 512];     // Quick Menu canvas (480x272, pitch 512), ABGR-4444
static uint16_t __attribute__((aligned(16))) hud_px[256 * 128];    // HUD canvas, ABGR-4444

// per-frame profile accumulators (microseconds); the periodic log prints and clears the prof_* ones,
// the HUD keeps its own copies (hacc) so both can run on different clocks
static uint64_t prof_run, prof_3d, prof_2d, prof_sync, prof_gu, prof_wait;
static unsigned prof2d_draw, prof2d_skip;
static struct { uint64_t run, t3d, t2d, sync, gu, wait; unsigned frames, verts0, cmds0; } hacc;
static int tex_valid[2];

#define PT() sceKernelGetSystemTimeWide()

static void diag_snapshot(DgState *d) {
    d->pc9 = S.c9.cpu.r[15]; d->pc7 = S.c7.cpu.r[15];
    d->cpsr9 = S.c9.cpu.cpsr; d->cpsr7 = S.c7.cpu.cpsr;
    d->halted9 = S.c9.halted; d->halted7 = S.c7.halted;
    d->wait9 = S.c9.swi_wait; d->wait7 = S.c7.swi_wait;
    d->au_fill = au_head - au_tail; d->au_dropped = (int)au_dropped;
    d->fifo3d = S.mem.gpu3d.fifo_count; d->sram_dirty = S.mem.sram_dirty;
    d->swaps = (uint32_t)S.mem.gpu3d.diag_swap_render_count;
    d->jit9 = S.c9.cpu.jit != NULL; d->jit7 = S.c7.cpu.jit != NULL;
}

// ---- GU drawing helpers ----
typedef struct { float u, v; uint32_t col; float x, y, z; } QVtx;
typedef struct { uint32_t col; float x, y, z; } CVtx;

static void draw_quad_q(const DsQuad *q, int linear) {
    sceGuTexImage(0, 256, 256, 256, tex[q->tex]);
    sceGuTexFilter(linear ? GU_LINEAR : GU_NEAREST, linear ? GU_LINEAR : GU_NEAREST);
    uint32_t col = 0xFFFFFFFFu;
    if (q->alpha < 255) {
        sceGuEnable(GU_BLEND);
        sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGB);          // alpha comes from the vertex colour only
        col = ((uint32_t)q->alpha << 24) | 0x00FFFFFFu;
    } else {
        sceGuDisable(GU_BLEND);
        sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    }
    QVtx *v = (QVtx *)sceGuGetMemory(4 * sizeof(QVtx));
    v[0] = (QVtx){q->u0, q->v0, col, q->x[0], q->y[0], 0.0f};   // TL
    v[1] = (QVtx){q->u1, q->v0, col, q->x[1], q->y[1], 0.0f};   // TR
    v[2] = (QVtx){q->u0, q->v1, col, q->x[2], q->y[2], 0.0f};   // BL
    v[3] = (QVtx){q->u1, q->v1, col, q->x[3], q->y[3], 0.0f};   // BR
    sceGuDrawArray(GU_TRIANGLE_STRIP, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 4, 0, v);
}

// Brightness: the PSP GPU has no per-pixel colour matrix, so brightness is a translucent black (darker) or
// white (brighter) veil over the picture. Contrast / saturation are NOT possible and are shown as unavailable.
static void draw_veil(int b) {
    if (b == 0) return;
    int a = (b < 0 ? -b : b) * 255 / 100;
    uint32_t col = ((uint32_t)a << 24) | (b < 0 ? 0u : 0x00FFFFFFu);
    sceGuDisable(GU_TEXTURE_2D);
    sceGuEnable(GU_BLEND);
    CVtx *v = (CVtx *)sceGuGetMemory(2 * sizeof(CVtx));
    v[0] = (CVtx){col, 0.0f, 0.0f, 0.0f};
    v[1] = (CVtx){col, (float)SCR_W, (float)SCR_H, 0.0f};
    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
    sceGuEnable(GU_TEXTURE_2D);
}

static void draw_canvas(const void *px, int tw, int th, int pitch, float x, float y, float w, float h, float uw, float uh, uint32_t col) {
    sceGuTexMode(GU_PSM_4444, 0, 0, 0);
    sceGuTexImage(0, tw, th, pitch, px);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuEnable(GU_BLEND);
    QVtx *v = (QVtx *)sceGuGetMemory(2 * sizeof(QVtx));
    v[0] = (QVtx){0.0f, 0.0f, col, x, y, 0.0f};
    v[1] = (QVtx){uw, uh, col, x + w, y + h, 0.0f};
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
    sceGuTexMode(GU_PSM_5551, 0, 0, 0);
}

// Bring the DS engine textures up to date (only the ones the current layout shows) and draw the scene.
// menu_on: draw the Quick Menu over the picture. Called for every presented frame, also while paused.
static int resolve_layout(DsConfig *ce) {
    *ce = cfg;
    int mode = ce->v[CFG_SCREEN_MODE];
    if (mode == DS_SCR_AUTO) {
        if (autolay.in_level) mode = DS_SCR_TOP;
        else { mode = DS_SCR_HORIZONTAL; if (ce->v[CFG_SCALE_MODE] == DS_SC_FULL) ce->v[CFG_SCALE_MODE] = DS_SC_KEEP; }
        ce->v[CFG_SCREEN_MODE] = mode;
    }
    return mode;
}

static void draw_scene(int menu_on, int show_hud, const UiLive *live, int dbg_overlay, int dbg_fps, int dbg_ff, uint32_t frame_no) {
    DsConfig ce; int mode = resolve_layout(&ce);
    (void)mode;
    dslayout_compute(&ce, &lay);
    // engine textures: render an engine only when the layout shows it and its content changed (or it was never rendered)
    int need_sync = 0;
    for (int e = 0; e < 2; e++) if (lay.need[e] && !tex_valid[e]) need_sync = 1;
    if (need_sync) dsmem_sync_video(&S.mem);
    uint64_t tp2b = PT();
    for (int e = 0; e < 2; e++) {
        if (!lay.need[e]) continue;
        Ds2dEngine *en = e ? &S.mem.eb : &S.mem.ea;
        if (!tex_valid[e] || en->dirty || dsmem_engine_content_changed(&S.mem, e)) {
            ds2d_render_frame_fast(en, tex[e], 256, scratch_line, scratch_bg);
            en->dirty = 0;
            dsmem_engine_snap_refresh(&S.mem, e);
            tex_valid[e] = 1;
            prof2d_draw++;
        } else prof2d_skip++;
    }
    uint64_t t2 = PT() - tp2b; prof_2d += t2; hacc.t2d += t2;
    if (menu_on) {
        UiCanvas cv = { ui_px, 480, 272, 512 };
        ui_menu_draw(&menu, &cfg, live, &cv);
    }
    uint64_t tpg = PT();
    sceKernelDcacheWritebackAll();
    sceGuStart(GU_DIRECT, list);
    sceGuClearColor(0xff101010);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    sceGuTexMode(GU_PSM_5551, 0, 0, 0);
    int lin = cfg.v[CFG_FILTER] ? 1 : 0;
    for (int i = 0; i < lay.n; i++) draw_quad_q(&lay.q[i], lin);
    if (cfg.v[CFG_EXTRAS]) draw_veil(cfg.v[CFG_BRIGHTNESS]);
    if (show_hud && !menu_on) {
        int sc = cfg.v[CFG_HUD_SIZE] ? 2 : 1;
        float w = 256.0f * sc, h = (float)hud_h * sc;
        int p = cfg.v[CFG_HUD_POS];
        float x = (p & 1) ? SCR_W - w - 2 : 2, y = (p & 2) ? SCR_H - h - 2 : 2;
        uint32_t col = ((uint32_t)(cfg.v[CFG_HUD_ALPHA] * 255 / 100) << 24) | 0x00FFFFFFu;
        draw_canvas(hud_px, 256, 128, 256, x, y, w, h, 256.0f, (float)hud_h, col);
    }
    if (menu_on) draw_canvas(ui_px, 512, 512, 512, 0.0f, 0.0f, (float)SCR_W, (float)SCR_H, 480.0f, 272.0f, 0xFFFFFFFFu);
    sceGuDisable(GU_BLEND);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    if (dbg_overlay) draw_overlay(dbg_fps, S.frame_skip, dbg_ff);
    sceGuFinish();
    sceGuSync(0, 0);
    sceGuSwapBuffers();
    uint64_t tg = PT() - tpg; prof_gu += tg; hacc.gu += tg;
    (void)frame_no;
}

// ---- input mapping (config.ini remap table -> DS keys) ----
static void build_input(unsigned b, const SceCtrlData *pad, uint16_t *keys, uint16_t *ext, int *pen, int *px, int *py, unsigned phase) {
    unsigned k = 0;
    if (b & cfg.v[CFG_MAP_A]) k |= 1u << 0;
    if (b & cfg.v[CFG_MAP_B]) k |= 1u << 1;
    if (b & cfg.v[CFG_MAP_SELECT]) k |= 1u << 2;
    if (b & cfg.v[CFG_MAP_START]) k |= 1u << 3;
    if (b & cfg.v[CFG_MAP_RIGHT]) k |= 1u << 4;
    if (b & cfg.v[CFG_MAP_LEFT]) k |= 1u << 5;
    if (b & cfg.v[CFG_MAP_UP]) k |= 1u << 6;
    if (b & cfg.v[CFG_MAP_DOWN]) k |= 1u << 7;
    if (b & cfg.v[CFG_MAP_R]) k |= 1u << 8;
    if (b & cfg.v[CFG_MAP_L]) k |= 1u << 9;
    int xd = (b & cfg.v[CFG_MAP_X]) != 0, yd = (b & cfg.v[CFG_MAP_Y]) != 0;
    *ext = (uint16_t)(0x7F & ~(xd ? 1 : 0) & ~(yd ? 2 : 0));
    *pen = 0; *px = 0; *py = 0;
    int ax = (int)pad->Lx - 128, ay = (int)pad->Ly - 128;
    int dz = cfg.v[CFG_ANALOG_DEAD] * 128 / 100;
    int sens = cfg.v[CFG_ANALOG_SENS];
    int mode = cfg.v[CFG_ANALOG_MODE];
    if (mode == 1) {                              // analog stick acts as the D-pad
        int sx = ax * sens / 100, sy = ay * sens / 100;
        if (sx > dz) k |= 1u << 4; else if (sx < -dz) k |= 1u << 5;
        if (sy > dz) k |= 1u << 7; else if (sy < -dz) k |= 1u << 6;
    } else if (mode == 0 && xd) {                 // hold the DS-X button: the stick moves the touch pointer
        if (ax < -dz || ax > dz || ay < -dz || ay > dz) {
            int tx = 128 + ax * 2 * sens / 100; if (tx < 0) tx = 0; if (tx > 255) tx = 255;
            int ty = 96 + ay * 2 * sens / 100;  if (ty < 0) ty = 0; if (ty > 191) ty = 191;
            *pen = 1; *px = tx; *py = ty;
        }
    }
    // v6.48 Turbo: while the DS button is held it is released on every second emulated frame (autofire at half the frame rate)
    if ((phase & 1) && cfg.v[CFG_TURBO_A]) k &= ~(1u << 0);
    if ((phase & 1) && cfg.v[CFG_TURBO_B]) k &= ~(1u << 1);
    *keys = (uint16_t)k;
}

// ---- emulator boot (first start and "Restart Emulator") ----
static DsRomSource rom_src;
static int jit9_en, jit7_en, jit_start_frame, jit_pending, anchor_pending, jit_ok;
static int skip_file_mode;           // skip.txt present: fixed frame-skip from the file, config ignored
static int skip_file_value;

static void jit_slot_reset(JitCtx *j) { if (j->code_cache) free(j->code_cache); memset(j, 0, sizeof *j); }

static int emu_boot(int first) {
    int rc = dssys_load_rom(&S, rom_src);
    if (rc) return rc;
    if (dsmem_sram_load(&S.mem, SRAM_PATH) == 0) logf_("sram loaded from %s\n", SRAM_PATH);
    else logf_("no sram file at %s (starting fresh)\n", SRAM_PATH);
    S.mem.gpu3d.fb = gpu3d_fb; S.mem.gpu3d.depth = gpu3d_depth; S.mem.gpu3d.poly_id_buf = gpu3d_polyid;
    S.mem.gpu3d_fb = gpu3d_fb; S.mem.gpu3d_depth = gpu3d_depth; S.mem.gpu3d_polyid = gpu3d_polyid;
    S.mem.ea.fb_3d = gpu3d_fb;
    S.mem.gpu3d.tex_data = S.mem.tex_vram;
    S.mem.gpu3d.tex_pal = (const uint16_t *)S.mem.tex_palette;

    // ---- JIT (experimental, OFF by default; see the v6.41-v6.43 notes in the changelog) ----
    // Enable sources: config.ini (Quick Menu -> CPU / JIT) or the legacy usejit*.txt files.
    // v6.42 policy kept: the master switch / "ARM9 JIT" attach the ARM9 JIT only; the ARM7 JIT needs its own
    // switch (its task-switcher still diverges on the host validator). Never enabled automatically.
    int f9 = 0, f7 = 0;
    { FILE *nj = fopen("ms0:/PSP/GAME/DSRun/usejit.txt", "r");  if (nj) { f9 = 1; fclose(nj); } }
    { FILE *nj = fopen("ms0:/PSP/GAME/DSRun/usejit9.txt", "r"); if (nj) { f9 = 1; fclose(nj); } }
    { FILE *nj = fopen("ms0:/PSP/GAME/DSRun/usejit7.txt", "r"); if (nj) { f7 = 1; fclose(nj); } }
    jit9_en = f9 || cfg.v[CFG_JIT9] || cfg.v[CFG_JIT_ALL];
    jit7_en = f7 || cfg.v[CFG_JIT7];
    jit_start_frame = 1200;
    { FILE *f = fopen("ms0:/PSP/GAME/DSRun/jitboot.txt", "r"); if (f) { jit_start_frame = 0; fclose(f); } }
    { FILE *f = fopen("ms0:/PSP/GAME/DSRun/jitframe.txt", "r");
      if (f) { int v = 0; if (fscanf(f, "%d", &v) == 1 && v >= 0) jit_start_frame = v; fclose(f); } }
    jit_slot_reset(&jit9); jit_slot_reset(&jit7);
    logf_("JIT: available=%d ARM9=%d ARM7=%d attach=frame %d (default OFF; interpreter is the safe mode)\n",
          jit_available(), jit9_en, jit7_en, jit_start_frame);
    if (jit9_en && jit_available()) {
        int rc9 = jit_init(&jit9, &S.c9.cpu);
        logf_("JIT ARM9 init rc=%d\n", rc9);
        if (rc9 == 0 && jit_start_frame == 0) S.c9.cpu.jit = (struct JitCtx *)&jit9;
        if (rc9 != 0) jit9_en = 0;               // init failed: stay on the interpreter
    }
    if (jit7_en && jit_available()) {
        int rc7 = jit_init(&jit7, &S.c7.cpu);
        logf_("JIT ARM7 init rc=%d\n", rc7);
        if (rc7 == 0 && jit_start_frame == 0) S.c7.cpu.jit = (struct JitCtx *)&jit7;
        if (rc7 != 0) jit7_en = 0;
    }
    jit_pending = ((jit9_en || jit7_en) && jit_available() && jit_start_frame > 0) ? 1 : 0;
    if ((jit9_en || jit7_en) && jit_available()) {
        jit9.hle_pcs[0] = S.c9.swi_pc; jit9.hle_pcs[1] = S.c9.irq_pc; jit9.hle_pcs[2] = S.c9.irq_ret;
        jit7.hle_pcs[0] = S.c7.swi_pc; jit7.hle_pcs[1] = S.c7.irq_pc; jit7.hle_pcs[2] = S.c7.irq_ret;
    }
    jit_ok = (S.c9.cpu.jit || S.c7.cpu.jit) ? 1 : 0;

    skip_file_mode = 0;
    { FILE *sk = fopen("ms0:/PSP/GAME/DSRun/skip.txt", "r");
      if (sk) { int ch = fgetc(sk); fclose(sk); if (ch >= '0' && ch <= '3') { skip_file_mode = 1; skip_file_value = ch - '0'; } } }
    anchor_pending = 0;
    { FILE *na = fopen("ms0:/PSP/GAME/DSRun/noanchor.txt", "r");
      if (na) { fclose(na); logf_("Idle anchor detector: off (noanchor.txt)\n"); }
      else { anchor_pending = 1; logf_("Idle anchor detector: arms at frame 1200 (noanchor.txt turns it off)\n"); } }
    ds_idle_anchor7 = ds_idle_anchor9 = 0;
    ds_idle_skip = 1;
    { FILE *ni = fopen("ms0:/PSP/GAME/DSRun/noidle.txt", "r"); if (ni) { ds_idle_skip = 0; fclose(ni); } }
    logf_("Idle-loop skipping: %s (create noidle.txt to turn it off)\n", ds_idle_skip ? "on" : "off");
    ds_arm7_slice = 32;
    { FILE *af = fopen("ms0:/PSP/GAME/DSRun/arm7full.txt", "r"); if (af) { ds_arm7_slice = 64; fclose(af); } }
    logf_("ARM7 time share: %d/64 (create arm7full.txt for the old 64/64)\n", ds_arm7_slice);
    tex_valid[0] = tex_valid[1] = 0;
    memset(&autolay, 0, sizeof autolay);
    (void)first;
    return 0;
}

// ================= v6.48 extension layer: slots, mods, plugins, screenshots, stats, power =================
#define STATE_BYTES ((uint32_t)(16u + sizeof(DsSys) + sizeof(DsMem) + sizeof(Ds7)))
#define MAX_ROM_FILES 4096
static DsRomFile rom_files[MAX_ROM_FILES]; static int n_rom_files;
static DsMod mods[DSEXT_MAX_MODS]; static int n_mods;
static DsPlugin plugs[DSEXT_MAX_PLUGS]; static int n_plugs;
static UiLive live;
static unsigned g_frame;
static int restart_req, shot_req, state_loaded_req, lowbat_done, frames_skipped_reset_req;
static uint64_t play_acc_us, play_last_t; static uint32_t play_base_s, play_saved_s;
static int clk_applied = -1;

static uint32_t play_seconds(void) { return play_base_s + (uint32_t)(play_acc_us / 1000000u); }
static void stamp_now(char *out, size_t n) {
    ScePspDateTime t; if (sceRtcGetCurrentClockLocalTime(&t) == 0) snprintf(out, n, "%04d-%02d-%02d %02d:%02d", t.year, t.month, t.day, t.hour, t.minute);
    else snprintf(out, n, "unknown time");
}

static int cfg_save_file(const char *path) {      // keeps the previous good config.ini as config.bak
    if (!strcmp(path, DSCFG_PATH)) {
        FILE *f = fopen(path, "rb");
        if (f) { fclose(f); dsext_copy_file(path, "ms0:/PSP/GAME/DSRun/config.bak"); }
    }
    return dscfg_save(&cfg, path);
}

static void live_refresh_files(void) {
    for (int n = 0; n <= 8; n++) {
        DsSlotInfo si; dsext_slot_info(n, &si);
        live.slot_used[n] = si.used;
        if (si.used) snprintf(live.slot_txt[n], sizeof live.slot_txt[n], "%.16s%s", si.when, si.size_ok ? "" : " BAD");
        else snprintf(live.slot_txt[n], sizeof live.slot_txt[n], "(empty)");
    }
    live.n_mod = n_mods;
    for (int i = 0; i < 8; i++) {
        live.mod_txt[i][0] = 0; live.plug_txt[i][0] = 0;
        if (i < n_mods) snprintf(live.mod_txt[i], sizeof live.mod_txt[i], "%.12s %s", mods[i].name, mods[i].status != DSEXT_OK ? "(not usable)" : mods[i].enabled ? "ON" : "off");
        if (i < n_plugs) snprintf(live.plug_txt[i], sizeof live.plug_txt[i], "%.12s %s", plugs[i].name, plugs[i].status != DSEXT_OK ? "(not usable)" : plugs[i].enabled ? "ON" : "off");
    }
    live.n_plug = n_plugs;
    uint32_t ps = play_seconds();
    snprintf(live.play_txt, sizeof live.play_txt, "%uh %02um", (unsigned)(ps / 3600), (unsigned)(ps / 60 % 60));
    int bp = scePowerGetBatteryLifePercent();
    snprintf(live.batt_txt, sizeof live.batt_txt, bp < 0 ? "n/a" : "%d%%%s", bp, scePowerIsBatteryCharging() ? " chg" : "");
}

static void mods_rebuild(void) {
    repl.n = 0;
    if (n_rom_files > 0) dsext_mods_build(mods, n_mods, rom_files, n_rom_files, S.gamecode, &repl);
    ui_set_theme(-1, 0, 0, 0, 0, 0);
    for (int i = 0; i < n_mods; i++)
        if (mods[i].enabled && mods[i].status == DSEXT_OK && mods[i].has_theme) { const int *t = mods[i].theme; ui_set_theme(t[0], t[1], t[2], t[3], t[4], t[5]); break; }
    logf_("mods: %d found, %d ROM files indexed, %d file replacements active\n", n_mods, n_rom_files, repl.n);
}
static void ext_boot(void) {        // after every emulator (re)boot
    n_mods = dsext_mods_scan(mods, DSEXT_MAX_MODS); if (n_mods < 0) n_mods = 0;
    n_rom_files = dsext_nitro_scan(rom_read, NULL, rom_src.size, rom_files, MAX_ROM_FILES); if (n_rom_files < 0) { logf_("NitroFS scan failed (%d): mods disabled\n", n_rom_files); n_rom_files = 0; }
    mods_rebuild();
    n_plugs = dsext_plugins_scan(plugs, DSEXT_MAX_PLUGS); if (n_plugs < 0) n_plugs = 0;
    dsext_plugins_resolve(plugs, n_plugs, S.gamecode);
    logf_("plugins: %d found\n", n_plugs);
}
static void plug_wr(void *ctx, uint32_t addr, int size, uint32_t v) {      // the ONLY way a plugin touches the game: main RAM, bounds-checked
    (void)ctx;
    if (addr < 0x02000000u || addr + (uint32_t)size > 0x02400000u || (size != 1 && size != 2 && size != 4)) return;
    uint8_t *p = S.mem.main_ram + (addr - 0x02000000u);
    for (int i = 0; i < size; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static void post_state_load(void) {
    S.c9.cpu.jit = NULL; S.c7.cpu.jit = NULL; jit_ok = 0;            // compiled blocks belong to the old memory image
    if (jit9.code_cache) jit_flush_all(&jit9, 0);
    if (jit7.code_cache) jit_flush_all(&jit7, 0);
    jit_start_frame = (int)g_frame + 1; jit_pending = (jit9_en || jit7_en) ? 1 : 0;
    tex_valid[0] = tex_valid[1] = 0; S.mem.ea.dirty = S.mem.eb.dirty = 1;
    au_flush_queue();
    dsext_plugins_rearm(plugs, n_plugs);
    state_loaded_req = 1;
}
static int slot_save(int n, const char *name) {
    char sav[160], meta[160], tmp[160], bak[160], nm[32], when[20];
    dsext_slot_paths(n, sav, meta, tmp, bak, sizeof sav);
    uint64_t t0 = dsdiag_now();
    int rc = dssys_save_state(&S, tmp);
    if (rc == 0) {
        if (name) snprintf(nm, sizeof nm, "%s", name); else if (n == 0) snprintf(nm, sizeof nm, "Quick"); else snprintf(nm, sizeof nm, "Slot %d", n);
        stamp_now(when, sizeof when);
        rc = dsext_slot_commit(n, nm, when, STATE_BYTES, g_frame, play_seconds());
    }
    dsdiag_end(DG_SRAM, t0, g_frame);                 // counted with the other big Memory Stick writes
    logf_("slot %d save rc=%d\n", n, rc);
    return rc;
}
static int slot_load(int n) {       // 0 = ok; negative = refused BEFORE the running state was touched
    int v = dsext_slot_verify(n, STATE_BYTES);
    if (v) { logf_("slot %d verify failed (%d)\n", n, v); return v; }
    char sav[160]; dsext_slot_paths(n, sav, NULL, NULL, NULL, sizeof sav);
    int rc = dssys_load_state(&S, sav);
    logf_("slot %d load rc=%d\n", n, rc);
    if (rc == 0) post_state_load();
    if (rc == -3) return -4;          // saved by another build / old format (refused before the running state was touched)
    return rc ? -10 + rc : 0;
}
static void take_shot(void) {
    sceIoMkdir("ms0:/PSP/GAME/DSRun/shots", 0777);
    static int no; char p[96];
    for (;;) { snprintf(p, sizeof p, "ms0:/PSP/GAME/DSRun/shots/shot_%04d.bmp", no); FILE *f = fopen(p, "rb"); if (!f) break; fclose(f); no++; if (no > 9999) return; }
    int rc = dsext_write_bmp5551(p, tex[0], tex_valid[1] ? tex[1] : NULL, 256, 192);
    logf_("screenshot %s rc=%d\n", p, rc);
    ui_menu_message(&menu, rc == 0 ? "Screenshot saved to DSRun/shots." : "Screenshot failed (card full?).");
}
static void apply_cpu_clock(int announce) {
    static const int clk[6] = { 333, 222, 266, 366, 400, 444 };
    int i = cfg.v[CFG_CPU_CLOCK];
    if (i == clk_applied) return;
    int mhz = clk[i], bus = mhz / 2 > 166 ? 166 : mhz / 2;
    int rc = scePowerSetClockFrequency(mhz, mhz, bus);
    int got = scePowerGetCpuClockFrequency();
    logf_("CPU clock: requested %d MHz -> rc=%d, now %d MHz\n", mhz, rc, got);
    clk_applied = i;
    if (announce) { char t[72]; snprintf(t, sizeof t, got == mhz ? "CPU clock is now %d MHz." : "Not accepted by this firmware: %d MHz active.", got); ui_menu_message(&menu, t); }
}

// ---- Quick Menu actions needing file I/O or an emulator restart ----
static void cfg_after_load(void) { dscfg_clamp(&cfg); cfg_dirty_save = 0; }

static int handle_menu_action(int act) {      // returns 1 = close the menu
    char t[72];
    if (act == UI_ACT_RESUME) return 1;
    if (act == UI_ACT_SAVE_CFG) {
        uint64_t t0 = dsdiag_now();
        int r = cfg_save_file(DSCFG_PATH);
        dsdiag_end(DG_CONFIG, t0, 0);
        if (r == 0) cfg_dirty_save = 0;
        ui_menu_message(&menu, r == 0 ? "Settings saved to config.ini." : "Could not write config.ini (card read-only?).");
    } else if (act == UI_ACT_LOAD_CFG) {
        DsConfig tmp; int r = dscfg_load(&tmp, DSCFG_PATH);
        if (r == 1) ui_menu_message(&menu, "No config.ini yet: nothing loaded.");
        else { cfg = tmp; cfg_after_load(); ui_menu_message(&menu, r == 2 ? "Loaded (some bad lines ignored)." : "Settings loaded."); }
    } else if (act == UI_ACT_RESET_CFG) {
        dscfg_defaults(&cfg); cfg_dirty_save = 1; ui_menu_message(&menu, "Default configuration restored (saved on close).");
    } else if (act == UI_ACT_RESTART) { restart_req = 1; return 1;
    } else if (act == UI_ACT_EXIT) {
        if (cfg.v[CFG_AUTO_RESUME]) slot_save(0, "Auto-resume");
        running = 0; return 1;
    } else if (act == UI_ACT_QSAVE) {
        ui_menu_message(&menu, slot_save(0, NULL) == 0 ? "Quick save done." : "Quick save FAILED (old one kept).");
        live_refresh_files();
    } else if (act == UI_ACT_QLOAD) {
        int r = slot_load(0);
        ui_menu_message(&menu, r == 0 ? "Quick load done." : r == -1 ? "Quick slot is empty." : r == -2 ? "Quick slot has a wrong size (other build?)." : r == -3 ? "Quick slot is damaged (CRC)." : r == -4 ? "Quick slot is from another build." : "Quick load failed.");
        if (r == 0) return 1;
    } else if (act == UI_ACT_SHOT) { shot_req = 1;
    } else if (act == UI_ACT_HUD_RESET) {
        dsdiag_reset_stats(); frames_skipped_reset_req = 1; ui_menu_message(&menu, "HUD statistics reset.");
    } else if (act == UI_ACT_CHECK_CFG) {
        char s[72]; int o = snprintf(s, sizeof s, "cfg:"); DsConfig tmp; int r;
        r = dscfg_load(&tmp, DSCFG_PATH); o += snprintf(s + o, sizeof s - o, "%s", r == 0 ? "ok" : r == 1 ? "none" : "bad-lines");
        for (int n = 1; n <= 3; n++) { char p[80]; snprintf(p, sizeof p, DSCFG_PROFILE_FMT, n); r = dscfg_load(&tmp, p); o += snprintf(s + o, sizeof s - o, " p%d:%s", n, r == 0 ? "ok" : r == 1 ? "-" : "bad"); }
        ui_menu_message(&menu, s);
    } else if (act == UI_ACT_MODS_RELOAD) {
        ext_boot(); live_refresh_files(); ui_menu_message(&menu, "Mods and plugins rescanned.");
    } else if (act == UI_ACT_PLUGS_RELOAD) {
        n_plugs = dsext_plugins_scan(plugs, DSEXT_MAX_PLUGS); if (n_plugs < 0) n_plugs = 0;
        dsext_plugins_resolve(plugs, n_plugs, S.gamecode); live_refresh_files(); ui_menu_message(&menu, "Plugins rescanned.");
    } else if (act >= UI_ACT_PRESET && act < UI_ACT_PRESET + 3) {
        dscfg_apply_preset(&cfg, act - UI_ACT_PRESET); cfg_dirty_save = 1; ui_menu_message(&menu, "Preset applied (controls/sound/JIT untouched).");
    } else if (act > UI_ACT_PROFILE_SAVE && act <= UI_ACT_PROFILE_SAVE + 3) {
        int n = act - UI_ACT_PROFILE_SAVE; char p[80]; snprintf(p, sizeof p, DSCFG_PROFILE_FMT, n);
        cfg.v[CFG_LAST_PROFILE] = n;
        int r = dscfg_save(&cfg, p);
        snprintf(t, sizeof t, r == 0 ? "Profile %d saved." : "Profile %d: write failed.", n); ui_menu_message(&menu, t);
        if (r == 0) cfg_dirty_save = 1;
    } else if (act > UI_ACT_PROFILE_LOAD && act <= UI_ACT_PROFILE_LOAD + 3) {
        int n = act - UI_ACT_PROFILE_LOAD; char p[80]; snprintf(p, sizeof p, DSCFG_PROFILE_FMT, n);
        DsConfig tmp; int r = dscfg_load(&tmp, p);
        if (r == 1) { snprintf(t, sizeof t, "Profile %d is empty.", n); ui_menu_message(&menu, t); }
        else { cfg = tmp; cfg.v[CFG_LAST_PROFILE] = n; cfg_after_load(); cfg_dirty_save = 1;
               snprintf(t, sizeof t, "Profile %d loaded.", n); ui_menu_message(&menu, t); }
    } else if (act > UI_ACT_PROFILE_DEL && act <= UI_ACT_PROFILE_DEL + 3) {
        int n = act - UI_ACT_PROFILE_DEL; char p[80]; snprintf(p, sizeof p, DSCFG_PROFILE_FMT, n);
        snprintf(t, sizeof t, remove(p) == 0 ? "Profile %d deleted." : "Profile %d: nothing to delete.", n); ui_menu_message(&menu, t);
    } else if (act > UI_ACT_SLOT_SAVE && act <= UI_ACT_SLOT_SAVE + 8) {
        int n = act - UI_ACT_SLOT_SAVE;
        snprintf(t, sizeof t, slot_save(n, NULL) == 0 ? "Saved to slot %d (old one kept as .bak)." : "Slot %d save FAILED: old slot untouched.", n);
        ui_menu_message(&menu, t); live_refresh_files();
    } else if (act > UI_ACT_SLOT_LOAD && act <= UI_ACT_SLOT_LOAD + 8) {
        int n = act - UI_ACT_SLOT_LOAD, r = slot_load(n);
        snprintf(t, sizeof t, r == 0 ? "Slot %d loaded." : r == -1 ? "Slot %d is empty." : r == -2 ? "Slot %d: wrong size (other build?)." : r == -3 ? "Slot %d is damaged (CRC)." : r == -4 ? "Slot %d is from another build." : "Slot %d load failed.", n);
        ui_menu_message(&menu, t); if (r == 0) return 1;
    } else if (act > UI_ACT_SLOT_DEL && act <= UI_ACT_SLOT_DEL + 8) {
        int n = act - UI_ACT_SLOT_DEL;
        snprintf(t, sizeof t, dsext_slot_delete(n) == 0 ? "Slot %d deleted." : "Slot %d: nothing to delete.", n); ui_menu_message(&menu, t); live_refresh_files();
    } else if (act > UI_ACT_MOD_TOGGLE && act <= UI_ACT_MOD_TOGGLE + 8) {
        int i = act - UI_ACT_MOD_TOGGLE - 1;
        if (i >= n_mods) ui_menu_message(&menu, "No mod in this row.");
        else if (mods[i].status != DSEXT_OK && !mods[i].enabled) { snprintf(t, sizeof t, "Not usable: %.40s", mods[i].why); ui_menu_message(&menu, t); }
        else { mods[i].enabled ^= 1; dsext_mods_save_enabled(mods, n_mods); mods_rebuild(); live_refresh_files();
               ui_menu_message(&menu, "Mod switched. Restart Emulator for a clean start."); }
    } else if (act > UI_ACT_PLUG_TOGGLE && act <= UI_ACT_PLUG_TOGGLE + 8) {
        int i = act - UI_ACT_PLUG_TOGGLE - 1;
        if (i >= n_plugs) ui_menu_message(&menu, "No plugin in this row.");
        else if (plugs[i].status != DSEXT_OK && !plugs[i].enabled) { snprintf(t, sizeof t, "Not usable: %.40s", plugs[i].why); ui_menu_message(&menu, t); }
        else { plugs[i].enabled ^= 1; dsext_plugins_save_enabled(plugs, n_plugs); dsext_plugins_resolve(plugs, n_plugs, S.gamecode); dsext_plugins_rearm(plugs, n_plugs); live_refresh_files();
               ui_menu_message(&menu, "Plugin switched."); }
    }
    return 0;
}

static void au_apply_volume(void) {
    int v = cfg.v[CFG_MUTE] ? 0 : cfg.v[CFG_VOL_MASTER] * PSP_AUDIO_VOLUME_MAX / 100;
    au_vol = v;
}

int main(void) {
    int t = sceKernelCreateThread("cb", cb_thread, 0x11, 0xFA0, 0, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
    scePowerSetClockFrequency(333, 333, 166);
    sceIoMkdir("ms0:/PSP/GAME/DSRun", 0777);
    { FILE *f = fopen(LOG_PATH, "w"); if (f) { fprintf(f, "DS Runner v6.48 Control Center - performance log\n"); fclose(f); } }

    // settings first: a missing/corrupt config.ini never blocks the start (safe defaults are used)
    { int cr = dscfg_load(&cfg, DSCFG_PATH);
      logf_("config.ini: %s\n", cr == 0 ? "loaded" : cr == 1 ? "not found - defaults" : "had bad lines - good lines applied, rest = defaults");
      ui_menu_init(&menu); }
    apply_cpu_clock(0);
    play_base_s = play_saved_s = dsext_stats_load();
    dsdiag_init(psp_wall_us, diag_snapshot);

    char path[256];
    if (!find_rom(path, sizeof path)) fail("No .nds file found.", "Copy your game to ms0:/PSP/GAME/DSRun/");
    rom_fp = fopen(path, "rb");
    if (!rom_fp) fail("Cannot open the ROM:", path);
    fseek(rom_fp, 0, SEEK_END); long size = ftell(rom_fp);
    rom_src = (DsRomSource){rom_read, 0, (uint32_t)size};
    int rc = emu_boot(1);
    logf_("rom=%s size=%ld load_rc=%d\n", path, size, rc);
    if (rc) fail("ROM header not valid (error code in log.txt).", path);
    logf_("title=%s code=%s arm9_entry=%08x arm7_entry=%08x arm7_ram=%08x arm7_size=%u\n",
          S.title, S.gamecode, (unsigned)S.arm9_entry, (unsigned)S.arm7_entry, (unsigned)S.arm7_ram, (unsigned)S.arm7_size);

    ext_boot();
    init_gu();
    logf_("GU ready, entering main loop\n");
    pspDebugScreenInit();
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
    logf_("Screens: mode=%d scale=%d rot=%d (Quick Menu = L+R+START)\n", cfg.v[CFG_SCREEN_MODE], cfg.v[CFG_SCALE_MODE], cfg.v[CFG_ROTATION]);
    int layout = 0, logged_io = 0, logged_io7 = 0;
    int screen_focus = 0;
    double vote_a = 0.0, vote_b = 0.0;
    uint32_t prev_swap_rendered = 0;
    unsigned prev = 0, blocked = 0;
    uint64_t last_steps9 = 0, last_steps7 = 0; uint64_t t0 = PT();
    unsigned long long last_quota9 = 0, last_quota7 = 0;
    uint64_t last_j9_exec = 0, last_j9_comp = 0, last_j9_fb = 0, last_j9_inv = 0, last_j9_drop = 0, last_j9_flr = 0, last_j9_flf = 0;
    uint64_t last_j7_exec = 0, last_j7_comp = 0, last_j7_fb = 0, last_j7_inv = 0, last_j7_drop = 0, last_j7_flr = 0, last_j7_flf = 0;
    unsigned frame = 0, last_frame = 0;
    uint32_t last_sram_save = 0;
    int fast_forward_held = 0;
    int display_fps = 60;
    uint32_t last_swap_total = 0, last_swap_frame = 0;
    unsigned frames_skipped = 0;
    // HUD statistics window
    uint64_t hud_t0 = PT(); unsigned hud_f0 = 0; uint64_t hud_p9 = 0, hud_p7 = 0;
    uint64_t fps_start = PT(); unsigned fps_total = 0; int fps_min_v = 999; uint64_t fps_min_t = PT();
    uint32_t last_events = 0;
    (void)last_events;
    dssys_time_us = psp_wall_us;
    au_start();
    au_apply_volume();
    if (cfg.v[CFG_AUTO_RESUME] && dsext_slot_verify(0, STATE_BYTES) == 0) {
        if (slot_load(0) == 0) logf_("auto-resume: continued from the quick slot\n");
    }
    log_flush();

    while (running) {
        SceCtrlData pad;
        sceCtrlPeekBufferPositive(&pad, 1);
        unsigned pressed = pad.Buttons & ~prev; prev = pad.Buttons;
        blocked &= pad.Buttons;                       // buttons held when the menu closed stay hidden from the game until released

        // ===== Quick Menu: L+R+START (only when all three are down and at least one was just pressed) =====
        if (((pad.Buttons & MENU_COMBO) == MENU_COMBO) && (pressed & MENU_COMBO)) {
            if (!menu.open) {
                ui_menu_open(&menu);
                live_refresh_files();
                play_last_t = 0;
                au_paused = 1;                        // the audio queue is kept untouched, playback stops
                log_flush();
            } else {
                ui_menu_close(&menu);
                menu.cfg_changed = 0;
                blocked = pad.Buttons; au_paused = 0; au_ramp = 1;
                if (cfg_dirty_save) { uint64_t tc = dsdiag_now(); if (cfg_save_file(DSCFG_PATH) == 0) cfg_dirty_save = 0; dsdiag_end(DG_CONFIG, tc, frame); }
                S.last_fps_time = PT(); S.fps_frame_count = 0; t0 = PT(); hud_t0 = PT(); hud_f0 = frame; hacc.verts0 = S.mem.gpu3d.diag_vertices; hacc.cmds0 = S.mem.gpu3d.diag_cmd_total; hacc.run = hacc.t3d = hacc.t2d = hacc.sync = hacc.gu = hacc.wait = 0;
            }
            continue;
        }

        if (menu.open) {
            // ===== PAUSED: no emulation runs, ARM9/ARM7/GPU/timers/audio all stand still =====
            uint64_t tm = dsdiag_now();
            play_last_t = 0;
            live.jit_available = jit_available(); live.jit9_active = S.c9.cpu.jit != NULL; live.jit7_active = S.c7.cpu.jit != NULL;
            live.au_fill_pct = (au_head - au_tail) * 100 / AU_RING; live.au_dropped = (int)au_dropped; live.au_underruns = (int)au_underruns; live.fps = display_fps;
            int act = ui_menu_input(&menu, &cfg, pressed, pad.Buttons, &live);
            if (menu.cfg_changed) { menu.cfg_changed = 0; cfg_dirty_save = 1; au_apply_volume(); apply_cpu_clock(1); }
            int close = act ? handle_menu_action(act) : 0;
            if (close) {
                ui_menu_close(&menu);
                blocked = pad.Buttons; au_paused = 0; au_ramp = 1;
                if (cfg_dirty_save) { uint64_t tc = dsdiag_now(); if (cfg_save_file(DSCFG_PATH) == 0) cfg_dirty_save = 0; dsdiag_end(DG_CONFIG, tc, frame); }
                S.last_fps_time = PT(); S.fps_frame_count = 0; t0 = PT(); hud_t0 = PT(); hud_f0 = frame; hacc.verts0 = S.mem.gpu3d.diag_vertices; hacc.cmds0 = S.mem.gpu3d.diag_cmd_total; hacc.run = hacc.t3d = hacc.t2d = hacc.sync = hacc.gu = hacc.wait = 0;
            } else {
                draw_scene(1, 0, &live, 0, 0, 0, frame);
                if (shot_req) { shot_req = 0; take_shot(); }
                sceDisplayWaitVblankStart();
            }
            dsdiag_end(DG_MENU, tm, frame);
            if (!restart_req) continue;
        }

        // ===== restart requested from the menu: clean re-boot of the emulated DS (settings kept) =====
        if (restart_req) {
            restart_req = 0;
            logf_("Restart Emulator requested at frame %u (JIT: ARM9=%d ARM7=%d from config)\n", frame, cfg.v[CFG_JIT9] || cfg.v[CFG_JIT_ALL], cfg.v[CFG_JIT7]);
            au_paused = 1;
            if (S.mem.sram_dirty) dsmem_sram_save(&S.mem, SRAM_PATH);   // progress is never lost on a restart
            int rr = emu_boot(0);
            if (rr) { logf_("Restart failed rc=%d - exiting\n", rr); running = 0; continue; }
            ext_boot(); live_refresh_files();
            au_flush_queue(); au_bind(); au_paused = 0; au_ramp = 1;
            frame = last_frame = 0; last_steps9 = last_steps7 = 0; last_sram_save = 0;
            last_swap_total = 0; last_swap_frame = 0; prev_swap_rendered = 0; frames_since_render = 0;
            last_quota9 = g_quota9; last_quota7 = g_quota7;
            ds_idle_anchor7 = ds_idle_anchor9 = 0;
            S.last_fps_time = PT(); S.fps_frame_count = 0; t0 = PT(); hud_t0 = PT(); hud_f0 = 0;
            log_flush();
        }

        g_diag_frame = frame;
        if (state_loaded_req) {
            state_loaded_req = 0; prev_swap_rendered = S.mem.gpu3d.diag_swap_render_count;
            last_swap_total = (uint32_t)(S.mem.gpu3d.diag_swap_render_count + S.mem.gpu3d.diag_swap_empty_count); last_swap_frame = frame;
            frames_since_render = 0; S.last_fps_time = PT(); S.fps_frame_count = 0;
        }
        if (frames_skipped_reset_req) {
            frames_skipped_reset_req = 0; frames_skipped = 0; fps_total = 0; fps_start = PT(); fps_min_v = 999; fps_min_t = PT();
            g_rom_reads = g_rom_bytes = 0;
        }
        { uint64_t nowp = PT(); if (play_last_t && nowp - play_last_t < 2000000) play_acc_us += nowp - play_last_t; play_last_t = nowp; }
        au_mono = cfg.v[CFG_MONO]; au_prebuf = cfg.v[CFG_AU_PREBUF];
        const int ffn = 2 + cfg.v[CFG_FF_SPEED];
        uint64_t t_loop = dsdiag_now();
        uint64_t t_in = dsdiag_now();
        unsigned b = pad.Buttons & ~blocked;          // what the game may see
        // quick slot hotkeys (Select + Square = quick save, Select + Triangle = quick load); CRC-checked, old slot kept as .bak
        if (cfg.v[CFG_HK_STATES] && (b & PSP_CTRL_SELECT) && (pressed & PSP_CTRL_SQUARE) && !(blocked & PSP_CTRL_SQUARE)) {
            logf_("quick save %s\n", slot_save(0, NULL) == 0 ? "ok" : "FAILED");
        }
        if (cfg.v[CFG_HK_STATES] && (b & PSP_CTRL_SELECT) && (pressed & PSP_CTRL_TRIANGLE) && !(blocked & PSP_CTRL_TRIANGLE)) {
            int lr = slot_load(0);
            logf_("quick load rc=%d\n", lr);
        }
        if (cfg.v[CFG_HK_SHOT] && (b & PSP_CTRL_SELECT) && (pressed & PSP_CTRL_CIRCLE) && !(blocked & PSP_CTRL_CIRCLE)) shot_req = 1;
        // Select+R = fast-forward (R alone is the DS R button; Sonic Rush uses it as boost)
        fast_forward_held = (b & PSP_CTRL_SELECT) && (b & PSP_CTRL_RTRIGGER) && !(b & PSP_CTRL_LTRIGGER);
        // Select+L toggles the old debug text overlay (moved here from "tap L": L is a game button and the
        // Quick Menu combo starts with it)
        if ((b & PSP_CTRL_SELECT) && (pressed & PSP_CTRL_LTRIGGER)) show_debug ^= 1;
        // HUD hotkey (configurable): SELECT + a D-pad direction
        {
            static const unsigned hk[5] = { 0, PSP_CTRL_DOWN, PSP_CTRL_UP, PSP_CTRL_LEFT, PSP_CTRL_RIGHT };
            int h = cfg.v[CFG_HUD_HOTKEY];
            if (h && (b & PSP_CTRL_SELECT) && (pressed & hk[h])) { cfg.v[CFG_HUD_ON] ^= 1; cfg_dirty_save = 1; hud_t0 = PT(); hud_f0 = frame; hacc.verts0 = S.mem.gpu3d.diag_vertices; hacc.cmds0 = S.mem.gpu3d.diag_cmd_total; hacc.run = hacc.t3d = hacc.t2d = hacc.sync = hacc.gu = hacc.wait = 0; }
        }
        uint16_t keys, ext; int pen, px, py;
        build_input(b, &pad, &keys, &ext, &pen, &px, &py, g_frame);
        dsio_set_keys(&S.mem, keys);
        S.io7.extkeys = ext;
        if (pen) ds7_set_pen(&S.io7, 1, px, py); else ds7_set_pen(&S.io7, 0, 0, 0);
        dsdiag_end(DG_INPUT, t_in, frame);

        // config-driven frame pacing / skip (skip.txt, if present, still wins)
        int fsk = cfg.v[CFG_FRAMESKIP];
        if (skip_file_mode) { auto_frame_skip = 0; manual_frame_skip = skip_file_value; }
        else if (fsk == 0) { auto_frame_skip = 1; static const int qmax[4] = { 3, 2, 1, 0 }; auto_skip_max = qmax[cfg.v[CFG_QUALITY]]; if (manual_frame_skip > auto_skip_max) manual_frame_skip = auto_skip_max; }
        else { auto_frame_skip = 0; manual_frame_skip = fsk - 1; }

        // ===== run one emulation frame =====
        if (frame < 3) logf_("emu frame %u: begin\n", frame + 1);
        uint64_t tp0 = PT();
        uint64_t t_emu = dsdiag_now();
        dssys_run_frame(&S);
        dsdiag_end(DG_EMU, t_emu, frame);
        prof_run += PT() - tp0; hacc.run += PT() - tp0;
        uint64_t frame_time_us = PT() - tp0;
        if (dssys_overrun == 1)
            logf_("JIT mid-frame watchdog: emu frame %u took >~4 s wall time (pc9=%08x pc7=%08x) - JIT detached, interpreter resumes\n",
                  frame + 1, (unsigned)S.c9.cpu.r[15], (unsigned)S.c7.cpu.r[15]);
        else if (dssys_overrun == 2)
            logf_("Frame watchdog: emu frame %u took >~8 s wall time - frame cut short (pc9=%08x pc7=%08x)\n",
                  frame + 1, (unsigned)S.c9.cpu.r[15], (unsigned)S.c7.cpu.r[15]);
        if (frame < 3) logf_("emu frame %u: done (ARM9 pc=%08x ARM7 pc=%08x)\n", frame + 1, (unsigned)S.c9.cpu.r[15], (unsigned)S.c7.cpu.r[15]);
        if (fast_forward_held) { for (int ff = 1; ff < ffn; ff++) dssys_run_frame(&S); }
        frame++; hacc.frames++; g_frame = frame;
        if (n_plugs) dsext_plugins_apply(plugs, n_plugs, plug_wr, NULL);

        if (anchor_pending && frame >= (unsigned)jit_start_frame) {
            ds_idle_anchor7 = ds_idle_anchor9 = 1; anchor_pending = 0;
            logf_("Idle anchor detector armed at frame %u\n", frame);
        }
        if (jit_pending && frame >= (unsigned)jit_start_frame) {
            if (jit9_en && S.c9.cpu.jit == NULL && jit9.code_cache) S.c9.cpu.jit = (struct JitCtx *)&jit9;
            if (jit7_en && S.c7.cpu.jit == NULL && jit7.code_cache) S.c7.cpu.jit = (struct JitCtx *)&jit7;
            jit_pending = 0;
            jit_ok = (S.c9.cpu.jit || S.c7.cpu.jit) ? 1 : 0;
            logf_("JIT attached at frame %u (pc9=%08x pc7=%08x)%s - interpreter state preserved\n",
                  frame, (unsigned)S.c9.cpu.r[15], (unsigned)S.c7.cpu.r[15],
                  (S.c7.cpu.jit == NULL && (jit9_en || jit7_en)) ? " ARM9-ONLY" : "");
        }
        // JIT exception watchdog: a compiled block that jumped into the weeds leaves the CPU in UND mode
        if (jit_ok && (((S.c9.cpu.cpsr & 0x1F) == 0x1B) || ((S.c7.cpu.cpsr & 0x1F) == 0x1B))) {
            for (int ci = 0; ci < 2; ci++) {
                ArmCpu *cc = ci ? &S.c7.cpu : &S.c9.cpu;
                if ((cc->cpsr & 0x1F) != 0x1B) continue;
                uint32_t pc = cc->r[15];
                uint32_t w32 = cc->bus.r32(cc->bus.ctx, pc & ~3u);
                uint32_t h16 = cc->bus.r16(cc->bus.ctx, pc & ~1u);
                logf_("  UND@%s: pc=%08lx word=%08lx thumb-word=%04lx cpsr=%08lx sp=%08lx lr=%08lx\n",
                      ci ? "7" : "9", (unsigned long)pc, (unsigned long)w32, (unsigned long)h16,
                      (unsigned long)cc->cpsr, (unsigned long)cc->r[13], (unsigned long)cc->r[14]);
                for (int sl = 0; sl < 8; sl++) {
                    uint32_t rpc, rcpsr;
                    jit_ring_get(ci, sl, &rpc, &rcpsr);
                    logf_("  blk-%s[%d] pc=%08lx cpsr=%08lx\n", ci ? "7" : "9", sl, (unsigned long)rpc, (unsigned long)rcpsr);
                }
            }
            logf_("  jit stats: compiles=%ld flushes=%ld\n", g_jit_compiles, g_jit_flushes);
            jit_ok = 0;
            S.c9.cpu.jit = NULL; S.c7.cpu.jit = NULL;
            logf_("JIT watchdog: CPU entered UND mode at frame %u (pc9=%08x pc7=%08x) - JIT detached, interpreter resumes\n",
                  frame, (unsigned)S.c9.cpu.r[15], (unsigned)S.c7.cpu.r[15]);
        }
        if (jit_ok) {
            uint32_t swap_total = (uint32_t)(S.mem.gpu3d.diag_swap_render_count + S.mem.gpu3d.diag_swap_empty_count);
            if (swap_total != last_swap_total) { last_swap_total = swap_total; last_swap_frame = frame; }
            else if (frame > 450 && frame - last_swap_frame > 450) {
                jit_ok = 0;
                S.c9.cpu.jit = NULL; S.c7.cpu.jit = NULL;
                logf_("JIT watchdog: no SWAP_BUFFERS for 450 frames - disabled JIT at frame %u, interpreter resumes\n", frame);
            }
        }

        // periodic SRAM save (every ~5 s of emulation, only when the game changed it) - timed as SRAM-SAVE
        if (S.mem.sram_dirty && (frame - last_sram_save) > 300) {
            uint64_t ts = dsdiag_now();
            dsmem_sram_save(&S.mem, SRAM_PATH);
            dsdiag_end(DG_SRAM, ts, frame);
            last_sram_save = frame;
        }

        // frame-skip decision
        int do_render = 1;
        S.frame_skip = manual_frame_skip;
        if (fast_forward_held) do_render = (frame % (unsigned)ffn) == 0;
        else if (S.frame_skip > 0) {
            if (frames_since_render < S.frame_skip) { do_render = 0; frames_since_render++; }
            else frames_since_render = 0;
        }
        if (!do_render) frames_skipped++;
        {
            int raster_ok = do_render || (!fast_forward_held && S.frame_skip > 0 && frames_since_render >= S.frame_skip);
            S.mem.gpu3d.skip_raster = !raster_ok;
        }
        if (S.mem.gpu3d_dirty) {
            uint64_t tp3 = PT();
            uint64_t t_3d = dsdiag_now();
            ds3d_drain(&S.mem.gpu3d);
            dsdiag_end(DG_3D, t_3d, frame);
            S.mem.gpu3d_dirty = 0;
            uint64_t d3 = PT() - tp3; prof_3d += d3; hacc.t3d += d3;
        }

        {   // 3D activity -> engine A dirty; votes + auto layout state (used by screen mode "Auto")
            uint32_t rendered_now = S.mem.gpu3d.diag_swap_render_count;
            int new3d = (int)(rendered_now - prev_swap_rendered);
            prev_swap_rendered = rendered_now;
            if (new3d > 0) S.mem.ea.dirty = 1;
            vote_a *= 0.90; vote_b *= 0.90;
            if (new3d > 0 && (S.mem.ea.dispcnt & 0x8u)) vote_a += 3.0;
            if (S.mem.act_pages_a || S.mem.act_oam_a) vote_a += 1.0;
            if (S.mem.act_pages_b || S.mem.act_oam_b) vote_b += 1.0;
            int alev = ds_auto_layout_step(&autolay, cfg.v[CFG_SCREEN_MODE] == DS_SCR_AUTO, new3d, frame_time_us, vote_b, &layout, &screen_focus);
            if (alev == 1) logf_("DISPLAY: auto layout -> LEVEL (one screen) at frame %u\n", frame);
            else if (alev == 2) logf_("DISPLAY: auto layout -> MENU (two screens) at frame %u\n", frame);
        }

        if (do_render) {
            if (S.mem.gpu3d.cmd_hist[0x50] == 0) {
                ds3d_render(&S.mem.gpu3d);
                S.mem.gpu3d.poly_n = 0;
            }
            uint64_t tp2 = PT();
            uint64_t t_sy = dsdiag_now();
            dsmem_sync_video(&S.mem);
            dsdiag_end(DG_SYNC, t_sy, frame);
            uint64_t dsy = PT() - tp2; prof_sync += dsy; hacc.sync += dsy;
            uint64_t t_2d = dsdiag_now();
            UiLive nolive = {0};
            draw_scene(0, cfg.v[CFG_HUD_ON], &nolive, show_debug, display_fps, fast_forward_held, frame);   // 2D + GU
            dsdiag_end(DG_GU, t_2d, frame);
            if (shot_req) { shot_req = 0; take_shot(); }                   // (2D + blit together here; the 2D part is also in the PROF line)
        }
        uint64_t tpw = PT();
        uint64_t t_vb = dsdiag_now();
        if (frame_time_us < 15500) sceDisplayWaitVblankStart();
        {   // FPS limit: cap the emulated frame rate (30/20/15) by sleeping off the rest of the frame period
            static const int lim_tab[4] = { 0, 30, 20, 15 };
            int lim = lim_tab[cfg.v[CFG_FPS_LIMIT]];
            if (lim && !fast_forward_held) {
                uint64_t period = 1000000u / (unsigned)lim, used = PT() - tp0;
                if (used < period) sceKernelDelayThread((SceUInt)(period - used));
            }
        }
        dsdiag_end(DG_VBLANK, t_vb, frame);
        { uint64_t dw = PT() - tpw; prof_wait += dw; hacc.wait += dw; }

        // FPS counter (every 30 frames) + auto frame-skip hysteresis
        S.fps_frame_count++;
        if (S.fps_frame_count >= 30) {
            uint64_t now = PT();
            double secs = (now - S.last_fps_time) / 1e6;
            if (secs > 0) display_fps = (int)(S.fps_frame_count / secs + 0.5);
            S.last_fps_time = now;
            S.fps_frame_count = 0;
            if (auto_frame_skip) {
                if (display_fps < 14 && manual_frame_skip < auto_skip_max) manual_frame_skip++;
                else if (display_fps > 40 && manual_frame_skip > 0) manual_frame_skip--;
            }
        }

        // ===== HUD statistics: refreshed at a limited rate (1/2/4 Hz), never every frame =====
        if (cfg.v[CFG_HUD_ON]) {
            uint64_t now = PT();
            uint64_t win = 1000000u >> cfg.v[CFG_DIAG_RATE];
            if (now - hud_t0 >= win || hud_t0 == 0) {
                if (hud_t0 == 0) { hud_t0 = now - win; hud_f0 = frame ? frame - 1 : 0; }
                uint64_t wall = now - hud_t0; if (!wall) wall = 1;
                unsigned nf = frame - hud_f0; if (!nf) nf = 1;
                int fps_now = (int)((uint64_t)nf * 1000000u / wall);
                fps_total += nf;
                if (fps_now < fps_min_v || now - fps_min_t > 10000000u) { fps_min_v = fps_now; fps_min_t = now; }
                hud.fps = fps_now; hud.fps_avg = (int)((uint64_t)fps_total * 1000000u / (now - fps_start + 1)); hud.fps_min = fps_min_v;
                uint64_t d9 = g_prof9_us >= hud_p9 ? g_prof9_us - hud_p9 : g_prof9_us, d7 = g_prof7_us >= hud_p7 ? g_prof7_us - hud_p7 : g_prof7_us;
                hud_p9 = g_prof9_us; hud_p7 = g_prof7_us;
                int pct;
                pct = (int)(d9 * 64 * 100 / wall); hud.a9_pct = pct > 100 ? 100 : pct;
                pct = (int)(d7 * 64 * 100 / wall); hud.a7_pct = pct > 100 ? 100 : pct;
                pct = (int)(hacc.t2d * 100 / wall); hud.p2d_pct = pct > 100 ? 100 : pct;
                pct = (int)(hacc.t3d * 100 / wall); hud.p3d_pct = pct > 100 ? 100 : pct;
                unsigned v1 = S.mem.gpu3d.diag_vertices, c1 = S.mem.gpu3d.diag_cmd_total;
                hud.verts = (v1 - hacc.verts0) / nf; hud.cmds = (c1 - hacc.cmds0) / nf; hacc.verts0 = v1; hacc.cmds0 = c1;
                hud.polys = S.mem.gpu3d.diag_last_poly_count;
                hud.mem_free_kb = (unsigned)(sceKernelTotalFreeMemSize() / 1024); hud.mem_max_kb = (unsigned)(sceKernelMaxFreeMemSize() / 1024);
                hud.au_fill_pct = (au_head - au_tail) * 100 / AU_RING; hud.au_dropped = au_dropped; hud.au_underruns = au_underruns;
                hud.frames_skipped = frames_skipped; hud.frame = frame; hud.frameskip = S.frame_skip;
                hud.ms10_cpu = (unsigned)(hacc.run / (nf * 100)); hud.ms10_3d = (unsigned)(hacc.t3d / (nf * 100));
                hud.ms10_sync = (unsigned)(hacc.sync / (nf * 100)); hud.ms10_2d = (unsigned)(hacc.t2d / (nf * 100));
                hud.ms10_gu = (unsigned)(hacc.gu / (nf * 100)); hud.ms10_wait = (unsigned)(hacc.wait / (nf * 100));
                hud.max_ms_emu = dsdiag_stat(DG_EMU)->max_us / 1000; hud.max_ms_2d = dsdiag_stat(DG_2D)->max_us / 1000;
                hud.max_ms_log = dsdiag_stat(DG_LOGIO)->max_us / 1000; hud.max_ms_sram = dsdiag_stat(DG_SRAM)->max_us / 1000;
                hud.jit9 = S.c9.cpu.jit != NULL; hud.jit7 = S.c7.cpu.jit != NULL;
                if (cfg.v[CFG_HUD_CLOCK]) { ScePspDateTime pt; hud.batt_pct = scePowerGetBatteryLifePercent(); if (sceRtcGetCurrentClockLocalTime(&pt) == 0) snprintf(hud.clock_txt, sizeof hud.clock_txt, "%02d:%02d", pt.hour, pt.minute); }
                hud.freezes_warn = dsdiag_count_level(1); hud.freezes_serious = dsdiag_count_level(2); hud.freezes_crit = dsdiag_count_level(3);
                UiCanvas hc = { hud_px, 256, 128, 256 };
                hud_h = ui_hud_draw(&hud, &cfg, &hc);
                if (hud_h > 128) hud_h = 128;
                hacc.run = hacc.t3d = hacc.t2d = hacc.sync = hacc.gu = hacc.wait = 0;
                hud_t0 = now; hud_f0 = frame;
            }
        }

        // ===== freeze diagnostics: drain events into the log; critical events flush the log at once =====
        dsdiag_end(DG_LOOP, t_loop, frame);
        if (dsdiag_events_pending()) {
            char eb[2048];
            uint32_t crit = dsdiag_critical_pending();
            size_t n = dsdiag_drain(eb, sizeof eb - 1); eb[n] = 0;
            logf_("%s", eb);
            if (crit) log_flush();
        }

        if ((frame % 120) == 0) {
            if (cfg.v[CFG_LOWBAT_SAVE]) {       // battery nearly empty and not charging: protect progress once
                int bp = scePowerGetBatteryLifePercent();
                if (bp >= 0 && bp <= 5 && !scePowerIsPowerOnline() && !lowbat_done) {
                    lowbat_done = 1; slot_save(0, "Low battery"); if (S.mem.sram_dirty) dsmem_sram_save(&S.mem, SRAM_PATH);
                    logf_("low battery (%d%%): quick slot + SRAM saved\n", bp);
                } else if (bp > 10) lowbat_done = 0;
            }
            if (play_seconds() - play_saved_s >= 300) { dsext_stats_save(play_seconds()); play_saved_s = play_seconds(); }
        }
        if (cfg.v[CFG_LOG_MODE] == 0 && (frame == 1 || frame == 10 || frame % 120 == 0)) {
            uint64_t tl = dsdiag_now();
            uint64_t now = sceKernelGetSystemTimeWide();
            double secs = (now - t0) / 1e6; if (secs <= 0) secs = 1;
            unsigned nf = frame - last_frame; if (!nf) nf = 1;
            logf_("frame=%u fps=%d | ARM9 pc=%08x cpsr=%08x lr=%08x halted=%d steps/frame=%llu unk_swi=%u(%02x) | ARM7 pc=%08x cpsr=%08x halted=%d steps/frame=%llu unk_swi=%u(%02x) | dispcntA=%08x dispcntB=%08x\n",
                  frame, display_fps,
                  (unsigned)S.c9.cpu.r[15], (unsigned)S.c9.cpu.cpsr, (unsigned)S.c9.cpu.r[14], S.c9.halted,
                  (unsigned long long)((S.c9.steps - last_steps9) / nf), (unsigned)S.c9.unknown_swi_count, (unsigned)S.c9.last_unknown_swi,
                  (unsigned)S.c7.cpu.r[15], (unsigned)S.c7.cpu.cpsr, S.c7.halted,
                  (unsigned long long)((S.c7.steps - last_steps7) / nf), (unsigned)S.c7.unknown_swi_count, (unsigned)S.c7.last_unknown_swi,
                  (unsigned)S.mem.ea.dispcnt, (unsigned)S.mem.eb.dispcnt);
            logf_("  ARM9WAIT: wait=%d mask=%08X irq_count=%u saved_lr=%08X IE=%08X IF=%08X IME=%08X\n",
                  S.c9.swi_wait, (unsigned)S.c9.wait_mask,
                  (unsigned)S.c9.irq_count, (unsigned)S.c9.swi_saved_lr,
                  (unsigned)dsmem_r32(&S.mem, 0x04000210),
                  (unsigned)dsmem_r32(&S.mem, 0x04000214),
                  (unsigned)dsmem_r32(&S.mem, 0x04000208));
            logf_("  ARM7WAIT: wait=%d mask=%08X irq_count=%u IE=%08X IF=%08X IME=%08X\n",
                  S.c7.swi_wait, (unsigned)S.c7.wait_mask,
                  (unsigned)S.c7.irq_count, (unsigned)S.io7.ie,
                  (unsigned)S.io7.ifl, (unsigned)S.io7.ime);
            logf_("  3D: fifo=%d dropped=%u cmds=%u verts=%u polys=%u overflow=%u clipped=%u partial=%u tris=%u pixels=%u | GX VTX_16=%u VTX_10=%u VTX_DIFF=%u BEGIN=%u SWAP=%u\n",
                  S.mem.gpu3d.fifo_count, (unsigned)S.mem.gpu3d.diag_fifo_dropped,
                  (unsigned)S.mem.gpu3d.diag_cmd_total, (unsigned)S.mem.gpu3d.diag_vertices,
                  (unsigned)S.mem.gpu3d.diag_last_poly_count, (unsigned)S.mem.gpu3d.diag_last_poly_overflow,
                  (unsigned)S.mem.gpu3d.diag_clipped_out, (unsigned)S.mem.gpu3d.diag_clipped_partial,
                  (unsigned)S.mem.gpu3d.diag_triangles, (unsigned)S.mem.gpu3d.diag_pixels,
                  (unsigned)S.mem.gpu3d.cmd_hist[0x23], (unsigned)S.mem.gpu3d.cmd_hist[0x24],
                  (unsigned)S.mem.gpu3d.cmd_hist[0x28], (unsigned)S.mem.gpu3d.cmd_hist[0x40],
                  (unsigned)S.mem.gpu3d.cmd_hist[0x50]);
            logf_("  SWAP_RENDER: rendered=%u empty=%u last_param=%08X\n",
                  (unsigned)S.mem.gpu3d.diag_swap_render_count,
                  (unsigned)S.mem.gpu3d.diag_swap_empty_count,
                  (unsigned)S.mem.gpu3d.diag_last_swap_param);
            logf_("  LIGHT: NORMAL=%u COLOR=%u lit_vertices=%u fallback_vertices=%u\n",
                  (unsigned)S.mem.gpu3d.diag_normal_commands,
                  (unsigned)S.mem.gpu3d.diag_color_commands,
                  (unsigned)S.mem.gpu3d.diag_lit_vertices,
                  (unsigned)S.mem.gpu3d.diag_lighting_fallbacks);
            logf_("  LIGHTSTATE: POLY_ATTR=%08X DIF_AMB=%08X SPE_EMI=%08X MASK=%X L0=%08X LC0=%08X\n",
                  (unsigned)S.mem.gpu3d.poly_attr,
                  (unsigned)S.mem.gpu3d.dif_amb,
                  (unsigned)S.mem.gpu3d.spe_emi,
                  (unsigned)(S.mem.gpu3d.poly_attr & 0x0F),
                  (unsigned)S.mem.gpu3d.light_vec[0],
                  (unsigned)S.mem.gpu3d.light_col[0]);
            logf_("  LIGHTCMDS: DIF_AMB=%u SPE_EMI=%u LIGHT_VECTOR=%u LIGHT_COLOR=%u\n",
                  (unsigned)S.mem.gpu3d.cmd_hist[0x30],
                  (unsigned)S.mem.gpu3d.cmd_hist[0x31],
                  (unsigned)S.mem.gpu3d.cmd_hist[0x32],
                  (unsigned)S.mem.gpu3d.cmd_hist[0x33]);
            logf_("  CLIP: empty L/R/B/T/N/F=%u/%u/%u/%u/%u/%u nonpositive_w=%u\n",
                  (unsigned)S.mem.gpu3d.diag_clip_empty_plane[0],
                  (unsigned)S.mem.gpu3d.diag_clip_empty_plane[1],
                  (unsigned)S.mem.gpu3d.diag_clip_empty_plane[2],
                  (unsigned)S.mem.gpu3d.diag_clip_empty_plane[3],
                  (unsigned)S.mem.gpu3d.diag_clip_empty_plane[4],
                  (unsigned)S.mem.gpu3d.diag_clip_empty_plane[5],
                  (unsigned)S.mem.gpu3d.diag_nonpositive_w_polys);
            logf_("  TEX: fmt0..7=%u/%u/%u/%u/%u/%u/%u/%u black=%u zero=%u slots=",
                  (unsigned)S.mem.gpu3d.diag_tex_format[0], (unsigned)S.mem.gpu3d.diag_tex_format[1],
                  (unsigned)S.mem.gpu3d.diag_tex_format[2], (unsigned)S.mem.gpu3d.diag_tex_format[3],
                  (unsigned)S.mem.gpu3d.diag_tex_format[4], (unsigned)S.mem.gpu3d.diag_tex_format[5],
                  (unsigned)S.mem.gpu3d.diag_tex_format[6], (unsigned)S.mem.gpu3d.diag_tex_format[7],
                  (unsigned)S.mem.gpu3d.diag_tex_black, (unsigned)S.mem.gpu3d.diag_tex_zero);
            for (int ts = 0; ts < 4; ++ts) logf_("%d", S.mem.gpu3d.tex_slot[ts] != 0);
            logf_(" pal=");
            for (int ps = 0; ps < 8; ++ps) logf_("%d", S.mem.gpu3d.pal_slot[ps] != 0);
            logf_("\n");
            logf_("  VRAMCNT: %02X/%02X/%02X/%02X/%02X/%02X/%02X HI=%02X/%02X\n",
                  S.mem.vramcnt[0], S.mem.vramcnt[1], S.mem.vramcnt[2], S.mem.vramcnt[3],
                  S.mem.vramcnt[4], S.mem.vramcnt[5], S.mem.vramcnt[6],
                  S.mem.vramcnt[7], S.mem.vramcnt[8]);
            logf_("  RASTER: bbox=%u covered=%u depth_rej=%u tex_samples=%u transparent=%u alpha_rej=%u degenerate=%u\n",
                  (unsigned)S.mem.gpu3d.diag_bbox_samples,
                  (unsigned)S.mem.gpu3d.diag_covered_samples,
                  (unsigned)S.mem.gpu3d.diag_depth_rejects,
                  (unsigned)S.mem.gpu3d.diag_texture_samples,
                  (unsigned)S.mem.gpu3d.diag_transparent_rejects,
                  (unsigned)S.mem.gpu3d.diag_alpha_rejects,
                  (unsigned)S.mem.gpu3d.diag_degenerate_tris);
            {
                double per = 1.0 / (1000.0 * (double)(nf ? nf : 1));   // accumulated us -> ms per frame
                logf_("  PROF ms/frame: cpu=%.1f 3d=%.1f sync=%.1f 2d=%.1f gpu_blit=%.1f vblank_wait=%.1f | 2d draw=%u skip=%u | idle: arm9 skipped=%llu cut=%llu arm7 skipped=%llu cut=%llu\n",
                      (double)prof_run * per, (double)prof_3d * per, (double)prof_sync * per, (double)prof_2d * per,
                      (double)prof_gu * per, (double)prof_wait * per,
                      prof2d_draw, prof2d_skip,
                      (unsigned long long)S.c9.idle_skipped, (unsigned long long)S.c9.idle_cut,
                      (unsigned long long)S.c7.idle_skipped, (unsigned long long)S.c7.idle_cut);
                prof2d_draw = prof2d_skip = 0;
                // v6.43: cpu split + emulated-cycle charges. cpu9/cpu7/dev are
                // sampled over every 64th slice pair and extrapolated (x64);
                // drain is the frame-end IPC flush, measured in full.
                // q9/q7 = emulated cycles charged per frame (ARM9 budget
                // = 560k, ARM7 budget = 280k at share 32/64; drain adds up
                // to 49k/32k) — a core pinned at its budget is saturated.
                logf_("  CPUSPLIT ms/frame: cpu9=%.1f cpu7=%.1f dev=%.1f drain=%.1f | q9=%.0fk q7=%.0fk cyc/frame\n",
                      (double)(g_prof9_us * 64) * per, (double)(g_prof7_us * 64) * per,
                      (double)(g_profdev_us * 64) * per, (double)g_profdrain_us * per,
                      (double)(g_quota9 - last_quota9) / nf / 1000.0,
                      (double)(g_quota7 - last_quota7) / nf / 1000.0);
                last_quota9 = g_quota9; last_quota7 = g_quota7;
                g_prof9_us = g_prof7_us = g_profdev_us = g_profdrain_us = 0;
                // v6.43: what did the JIT actually do in this window? exec =
                // block entries, comp = new blocks compiled, fb = lookups that
                // fell back to the interpreter, inv = writes into code pages
                // (each drops just the overlapping blocks — v6.43),
                // fl = full-cache flushes. Healthy JIT: exec large,
                // fb/comp/inv/fl small. If inv is huge and exec tiny, the
                // game keeps invalidating its own code pages and the JIT is
                // a net loss.
                if (jit9.code_cache) {
                    logf_("  JIT9: exec=%llu comp=%llu fb=%llu inv=%llu drop=%llu flr=%llu flf=%llu code=%uK\n",
                          (unsigned long long)(jit9.blocks_executed - last_j9_exec),
                          (unsigned long long)(jit9.blocks_compiled - last_j9_comp),
                          (unsigned long long)(jit9.interpreter_fallbacks - last_j9_fb),
                          (unsigned long long)(jit9.page_writes - last_j9_inv),
                          (unsigned long long)(jit9.page_blocks - last_j9_drop),
                          (unsigned long long)(jit9.flushes_remap - last_j9_flr),
                          (unsigned long long)(jit9.flushes_full - last_j9_flf), (unsigned)(jit9.code_used / 1024));
                    last_j9_exec = jit9.blocks_executed; last_j9_comp = jit9.blocks_compiled;
                    last_j9_fb = jit9.interpreter_fallbacks;
                    last_j9_inv = jit9.page_writes; last_j9_drop = jit9.page_blocks;
                    last_j9_flr = jit9.flushes_remap; last_j9_flf = jit9.flushes_full;
                }
                if (jit7.code_cache) {
                    logf_("  JIT7: exec=%llu comp=%llu fb=%llu inv=%llu drop=%llu flr=%llu flf=%llu code=%uK\n",
                          (unsigned long long)(jit7.blocks_executed - last_j7_exec),
                          (unsigned long long)(jit7.blocks_compiled - last_j7_comp),
                          (unsigned long long)(jit7.interpreter_fallbacks - last_j7_fb),
                          (unsigned long long)(jit7.page_writes - last_j7_inv),
                          (unsigned long long)(jit7.page_blocks - last_j7_drop),
                          (unsigned long long)(jit7.flushes_remap - last_j7_flr),
                          (unsigned long long)(jit7.flushes_full - last_j7_flf), (unsigned)(jit7.code_used / 1024));
                    last_j7_exec = jit7.blocks_executed; last_j7_comp = jit7.blocks_compiled;
                    last_j7_fb = jit7.interpreter_fallbacks;
                    last_j7_inv = jit7.page_writes; last_j7_drop = jit7.page_blocks;
                    last_j7_flr = jit7.flushes_remap; last_j7_flf = jit7.flushes_full;
                }
                logf_("  RASTER-SKIP: swaps_skipped=%u frame_skip=%d\n", (unsigned)S.mem.gpu3d.diag_swap_skipped, S.frame_skip);
                log_hot(&S.c9, 0);
                log_hot(&S.c7, 1);
                logf_("  DISPLAY: layout=%d focus=%s va=%.1f vb=%.1f actA=%u/%u actB=%u/%u\n",
                      layout, screen_focus ? "B" : "A", vote_a, vote_b,
                      (unsigned)S.mem.act_pages_a, (unsigned)S.mem.act_oam_a,
                      (unsigned)S.mem.act_pages_b, (unsigned)S.mem.act_oam_b);
                prof_run = prof_3d = prof_2d = prof_sync = prof_gu = prof_wait = 0;
            }
            for (; logged_io < S.mem.io_seen_n; logged_io++)
                logf_("  ARM9 io %08x %s%s not implemented\n", (unsigned)(0x04000000u + S.mem.io_seen[logged_io]),
                      (S.mem.io_seen_rw[logged_io] & 1) ? "R" : "", (S.mem.io_seen_rw[logged_io] & 2) ? "W" : "");
            for (; logged_io7 < S.io7.io_seen_n; logged_io7++) {
                unsigned e = S.io7.io_seen[logged_io7];
                logf_("  ARM7 io %08x %s%s not implemented\n", 0x04000000u + (e & 0xFFFFFFF), (e >> 28) & 1 ? "R" : "", (e >> 28) & 2 ? "W" : "");
            }
            {   // v6.48: freeze-diagnostics summary for this window (max/avg ms per section), then restart the window
                char sb[640]; size_t sn = dsdiag_format_stats(sb, sizeof sb - 1); sb[sn] = 0;
                logf_("  DIAG %s | events: warn=%u serious=%u critical=%u lost=%u | audio: fill=%d/%d dropped=%u underruns=%u | skipped=%u | rom reads=%u bytes=%u\n",
                      sb, (unsigned)dsdiag_count_level(1), (unsigned)dsdiag_count_level(2), (unsigned)dsdiag_count_level(3),
                      (unsigned)dsdiag_events_lost(), (int)(au_head - au_tail), AU_RING, (unsigned)au_dropped, (unsigned)au_underruns, frames_skipped, (unsigned)g_rom_reads, (unsigned)g_rom_bytes);
                g_rom_reads = g_rom_bytes = 0;
                dsdiag_reset_stats();
            }
            last_steps9 = S.c9.steps; last_steps7 = S.c7.steps; last_frame = frame; t0 = now;
            log_flush();
            dsdiag_end(DG_LOGIO, tl, frame);
        } else if (cfg.v[CFG_LOG_MODE] != 0 && frame % 600 == 0) {      // Short: one line per ~10 s; Off: no periodic lines (freeze events are always kept)
            if (cfg.v[CFG_LOG_MODE] == 1) {
                logf_("frame=%u fps=%d skipped=%u au_under=%u warn=%u serious=%u crit=%u\n", frame, display_fps, frames_skipped, (unsigned)au_underruns,
                      (unsigned)dsdiag_count_level(1), (unsigned)dsdiag_count_level(2), (unsigned)dsdiag_count_level(3));
                log_flush();
            }
            dsdiag_reset_stats();
        }

    }

    // ===== shutdown: stop audio, never lose the save or the settings =====
    au_quit = 1; au_paused = 1;
    sceKernelDelayThread(40000);
    if (S.mem.sram_dirty) dsmem_sram_save(&S.mem, SRAM_PATH);
    dsext_stats_save(play_seconds()); dsext_repl_close();
    if (cfg_dirty_save) cfg_save_file(DSCFG_PATH);
    logf_("exit at frame %u\n", frame);
    log_flush();
    sceGuTerm();
    sceKernelExitGame();
    return 0;
}
