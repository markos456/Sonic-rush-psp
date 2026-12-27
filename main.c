// DS screen test for PSP: shows two 256x192 DS-style screens using the DS's
// native 15-bit colour format (BGR555 + alpha bit == PSP GU_PSM_5551, so a DS
// framebuffer can be uploaded as-is). No game data is used.
//
// L: change layout   R: swap screens   Analog stick: move "touch" cursor
// Cross: touch down   START: exit
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspctrl.h>
#include <pspgu.h>
#include <stdint.h>
#include <string.h>

PSP_MODULE_INFO("DS Screen Test", PSP_MODULE_USER, 1, 0);
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU);

#define BUF_W 512
#define SCR_W 480
#define SCR_H 272
#define DS_W 256
#define DS_H 192

typedef struct { float u, v, x, y, z; } Vtx;

static unsigned int __attribute__((aligned(16))) list[262144];
static uint16_t __attribute__((aligned(16))) tex[2][256 * 256]; // [0]=top, [1]=bottom

static int running = 1;
static int exit_cb(int a, int b, void *c) { (void)a; (void)b; (void)c; running = 0; return 0; }
static int cb_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    int id = sceKernelCreateCallback("exit", exit_cb, NULL);
    sceKernelRegisterExitCallback(id);
    sceKernelSleepThreadCB();
    return 0;
}
static void setup_callbacks(void) {
    int t = sceKernelCreateThread("cb", cb_thread, 0x11, 0xFA0, 0, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
}

// DS colour: R in bits 0-4, G in 5-9, B in 10-14, bit 15 = opaque.
static inline uint16_t ds_rgb(int r, int g, int b) {
    return (uint16_t)((r & 31) | ((g & 31) << 5) | ((b & 31) << 10) | 0x8000);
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
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
}

static void draw_top(void) {
    for (int y = 0; y < DS_H; y++)
        for (int x = 0; x < DS_W; x++) {
            int border = (x == 0 || y == 0 || x == DS_W - 1 || y == DS_H - 1);
            int grid = ((x % 32) == 0) || ((y % 32) == 0);
            tex[0][y * 256 + x] = border ? ds_rgb(31, 31, 31)
                                : grid   ? ds_rgb(8, 8, 8)
                                         : ds_rgb(x * 31 / 255, y * 31 / 191, 20);
        }
}

static void draw_bottom(int cx, int cy, int touching) {
    for (int y = 0; y < DS_H; y++)
        for (int x = 0; x < DS_W; x++) {
            int border = (x == 0 || y == 0 || x == DS_W - 1 || y == DS_H - 1);
            int checker = (((x >> 4) + (y >> 4)) & 1);
            tex[1][y * 256 + x] = border ? ds_rgb(31, 31, 31)
                                : checker ? ds_rgb(6, 6, 10) : ds_rgb(3, 3, 5);
        }
    uint16_t c = touching ? ds_rgb(31, 4, 4) : ds_rgb(31, 31, 4);
    for (int dy = -3; dy <= 3; dy++)
        for (int dx = -3; dx <= 3; dx++) {
            int x = cx + dx, y = cy + dy;
            if (x >= 0 && x < DS_W && y >= 0 && y < DS_H) tex[1][y * 256 + x] = c;
        }
}

static void quad(int which, float x, float y, float w, float h) {
    sceGuTexImage(0, 256, 256, 256, tex[which]);
    Vtx *v = (Vtx *)sceGuGetMemory(2 * sizeof(Vtx));
    v[0] = (Vtx){0.0f, 0.0f, x, y, 0.0f};
    v[1] = (Vtx){(float)DS_W, (float)DS_H, x + w, y + h, 0.0f};
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
}

int main(void) {
    setup_callbacks();
    init_gu();
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);

    int layout = 0, swap = 0, cx = DS_W / 2, cy = DS_H / 2;
    unsigned prev = 0;
    draw_top();

    while (running) {
        SceCtrlData pad;
        sceCtrlPeekBufferPositive(&pad, 1);
        unsigned pressed = pad.Buttons & ~prev;
        prev = pad.Buttons;
        if (pad.Buttons & PSP_CTRL_START) break;
        if (pressed & PSP_CTRL_LTRIGGER) layout = (layout + 1) % 3;
        if (pressed & PSP_CTRL_RTRIGGER) swap ^= 1;

        int dx = (int)pad.Lx - 128, dy = (int)pad.Ly - 128;
        if (dx > -24 && dx < 24) dx = 0;
        if (dy > -24 && dy < 24) dy = 0;
        cx += dx / 24; cy += dy / 24;
        if (cx < 0) cx = 0; if (cx > DS_W - 1) cx = DS_W - 1;
        if (cy < 0) cy = 0; if (cy > DS_H - 1) cy = DS_H - 1;
        draw_bottom(cx, cy, (pad.Buttons & PSP_CTRL_CROSS) != 0);
        sceKernelDcacheWritebackAll();

        int a = swap ? 1 : 0, b = swap ? 0 : 1; // a = left/top, b = right/bottom

        sceGuStart(GU_DIRECT, list);
        sceGuClearColor(0xff101010);
        sceGuClear(GU_COLOR_BUFFER_BIT);
        if (layout == 0) {            // side by side, 240x180 each
            quad(a, 0, 46, 240, 180);
            quad(b, 240, 46, 240, 180);
        } else if (layout == 1) {     // stacked, 181x136 each
            quad(a, (SCR_W - 181) / 2.0f, 0, 181, 136);
            quad(b, (SCR_W - 181) / 2.0f, 136, 181, 136);
        } else {                      // one screen full height (bottom if swapped)
            quad(a, (SCR_W - 363) / 2.0f, 0, 363, 272);
        }
        sceGuFinish();
        sceGuSync(0, 0);
        sceDisplayWaitVblankStart();
        sceGuSwapBuffers();
    }
    sceGuTerm();
    sceKernelExitGame();
    return 0;
}
