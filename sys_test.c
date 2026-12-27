// Loads a .nds, runs N frames on the emulated ARM9, prints some state, dumps both screens.
#include "dssys.h"
#include "ds2d.h"
#include <stdio.h>
#include <stdlib.h>
static DsSys S;
static FILE *fp;
static int fread_cb(void *ctx, uint32_t off, void *dst, uint32_t len) {
    (void)ctx; if (fseek(fp, off, SEEK_SET)) return -1; return fread(dst, 1, len, fp) == len ? 0 : -1;
}
static uint16_t fa[DS_W * DS_H], fb[DS_W * DS_H];
static uint16_t scratch_line[256 + 8];
static uint16_t scratch_bg[4 * 256];
static uint16_t gpu3d_fb[256 * 192];
static int16_t gpu3d_depth[256 * 192];
static uint8_t gpu3d_polyid[256 * 192];
static uint16_t gpu3d_fb[256 * 192];
static int16_t gpu3d_depth[256 * 192];
static uint8_t gpu3d_polyid[256 * 192];
static uint16_t scratch_line[256 + 8];
static uint16_t scratch_bg[4 * 256];
#ifdef DS_TRACE
extern int ds_trace_ipc;
void ds_trace_dump(int cpu, int last);
void ds_trace_ipc_dump(int cpu, int last);
#endif
int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: sys_test rom.nds frames out.ppm\n"); return 2; }
    fp = fopen(argv[1], "rb"); if (!fp) { perror("rom"); return 2; }
    fseek(fp, 0, SEEK_END); uint32_t size = (uint32_t)ftell(fp);
    DsRomSource src = {fread_cb, 0, size};
    int rc = dssys_load_rom(&S, src);
    if (rc) { printf("load failed %d\n", rc); return 1; }
    int frames = atoi(argv[2]);
#ifdef DS_TRACE
    ds_trace_ipc = 1;
#endif
    for (int i = 0; i < frames; i++) dssys_run_frame(&S);
    S.mem.gpu3d.fb = gpu3d_fb; S.mem.gpu3d.depth = gpu3d_depth; S.mem.gpu3d.poly_id_buf = gpu3d_polyid;
    S.mem.ea.fb_3d = gpu3d_fb;
    S.mem.gpu3d.tex_data = S.mem.banks;
    S.mem.gpu3d.tex_pal = (const uint16_t *)S.mem.tex_palette;
    ds3d_drain(&S.mem.gpu3d); ds3d_render(&S.mem.gpu3d); S.mem.gpu3d.poly_n = 0;
    S.mem.gpu3d.fb = gpu3d_fb; S.mem.gpu3d.depth = gpu3d_depth; S.mem.gpu3d.poly_id_buf = gpu3d_polyid;
    S.mem.ea.fb_3d = gpu3d_fb;
    S.mem.gpu3d.tex_data = S.mem.banks;
    S.mem.gpu3d.tex_pal = (const uint16_t *)S.mem.tex_palette;
    ds3d_drain(&S.mem.gpu3d); ds3d_render(&S.mem.gpu3d); S.mem.gpu3d.poly_n = 0;
    dsmem_sync_video(&S.mem);
    ds2d_render_frame_fast(&S.mem.ea, fa, DS_W, scratch_line, scratch_bg); ds2d_render_frame_fast(&S.mem.eb, fb, DS_W, scratch_line, scratch_bg);
    printf("title=%s code=%s steps=%llu pc=%08x cpsr=%08x unknown_swi=%u\n", S.title, S.gamecode,
           (unsigned long long)S.c9.steps, S.c9.cpu.r[15], S.c9.cpu.cpsr, S.c9.unknown_swi_count);
    printf("c0=%x c1=%u c2=%u   arm7: pc=%08x halted=%d steps=%llu\n", dsmem_r32(&S.mem, 0x02000400), dsmem_r32(&S.mem, 0x02000404), dsmem_r32(&S.mem, 0x02000408), S.c7.cpu.r[15], S.c7.halted, (unsigned long long)S.c7.steps);
    printf("ipc state: sync_out9=%u sync_out7=%u irq_en9=%u irq_en7=%u fifo9to7=%d fifo7to9=%d cnt9=%04x cnt7=%04x\n", S.io7.ipc.sync_out[0], S.io7.ipc.sync_out[1], S.io7.ipc.sync_irq_en[0], S.io7.ipc.sync_irq_en[1], S.io7.ipc.count[0], S.io7.ipc.count[1], S.io7.ipc.cnt[0], S.io7.ipc.cnt[1]);
    printf("arm7 irq: ime=%u ie=%08x if=%08x   arm9 irq: ime=%u ie=%08x if=%08x\n", S.io7.ime, S.io7.ie, S.io7.ifl, dsmem_r32(&S.mem,0x04000208), dsmem_r32(&S.mem,0x04000210), dsmem_r32(&S.mem,0x04000214));
    { uint32_t a = 0x027FFC00 + 4 + 0x388; printf("flag word at %08x = %08x (c0..: %08x %08x)\n", a, dsmem_r32(&S.mem, a), dsmem_r32(&S.mem, 0x027FFF88), dsmem_r32(&S.mem, 0x027FFF8C)); }
    printf("video: line=%u hblank=%d DISPSTAT=%04x VCOUNT=%04x IE=%08x IF=%08x\n", S.mem.line, S.mem.hblank_done, dsmem_r16(&S.mem,0x04000004), dsmem_r16(&S.mem,0x04000006), dsmem_r32(&S.mem,0x04000210), dsmem_r32(&S.mem,0x04000214));
    printf("halted9=%d swi_wait9=%d wait_mask9=%08x halted7=%d swi_wait7=%d wait_mask7=%08x dispstat9=%04x\n", S.c9.halted, S.c9.swi_wait, S.c9.wait_mask, S.c7.halted, S.c7.swi_wait, S.c7.wait_mask, dsmem_r16(&S.mem,0x04000004));
    printf("irqs taken: arm9=%u arm7=%u | arm9 dtcm_base=%08x handler=%08x flags@3FF8=%08x\n", S.c9.irq_count, S.c7.irq_count, S.dtcm_base, dsmem_r32(&S.mem,0x04000000)*0 + (S.dtcm[0x3FFC] | (S.dtcm[0x3FFD]<<8) | (S.dtcm[0x3FFE]<<16) | ((unsigned)S.dtcm[0x3FFF]<<24)), (S.dtcm[0x3FF8] | (S.dtcm[0x3FF9]<<8) | (S.dtcm[0x3FFA]<<16) | ((unsigned)S.dtcm[0x3FFB]<<24)));
    printf("regs9:"); for (int i = 0; i < 16; i++) printf(" r%d=%08x", i, S.c9.cpu.r[i]); printf("\n");
    printf("regs7:"); for (int i = 0; i < 16; i++) printf(" r%d=%08x", i, S.c7.cpu.r[i]); printf("\n");
    if (getenv("W7DUMP")) { FILE *r = fopen(getenv("W7DUMP"), "wb"); fwrite(S.arm7wram, 1, sizeof S.arm7wram, r); fclose(r); }
    if (getenv("SWDUMP")) { FILE *r = fopen(getenv("SWDUMP"), "wb"); fwrite(S.swram, 1, sizeof S.swram, r); fclose(r); }
    if (getenv("RAMDUMP")) { FILE *r = fopen(getenv("RAMDUMP"), "wb"); fwrite(S.mem.main_ram, 1, sizeof S.mem.main_ram, r); fclose(r); }
    if (getenv("TCMDUMP")) { FILE *r = fopen(getenv("TCMDUMP"), "wb"); fwrite(S.dtcm, 1, sizeof S.dtcm, r); fwrite(S.itcm, 1, sizeof S.itcm, r); fclose(r); }
#ifdef DS_TRACE
    if (getenv("TRACE9")) { printf("last ARM9 I/O accesses (newest first):\n"); ds_trace_dump(9, atoi(getenv("TRACE9"))); }
    if (getenv("TRACEIPC")) { printf("IPC register accesses, ARM9:\n"); ds_trace_ipc_dump(9, atoi(getenv("TRACEIPC"))); printf("IPC register accesses, ARM7:\n"); ds_trace_ipc_dump(7, atoi(getenv("TRACEIPC"))); }
    if (getenv("TRACE7")) { printf("last ARM7 I/O accesses (newest first):\n"); ds_trace_dump(7, atoi(getenv("TRACE7"))); }
#endif
    FILE *f = fopen(argv[3], "wb");
    fprintf(f, "P6\n%d %d\n255\n", DS_W, DS_H * 2);
    for (int pass = 0; pass < 2; pass++) { uint16_t *p = pass ? fb : fa;
        for (int i = 0; i < DS_W * DS_H; i++) { fputc((p[i] & 31) * 255 / 31, f); fputc(((p[i] >> 5) & 31) * 255 / 31, f); fputc(((p[i] >> 10) & 31) * 255 / 31, f); } }
    fclose(f);
    return 0;
}
