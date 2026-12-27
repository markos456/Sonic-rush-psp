// v6.37 JIT validation harness (host).
//
// Runs the DS emulator with the JIT enabled, but instead of executing the
// generated MIPS code natively (impossible on x86), a mini MIPS interpreter
// (mips_interp.c) executes the generated instruction words with exact MIPS32
// semantics. Any semantic bug in the translator shows up as diverging screens
// versus the pure interpreter build.
//
// Build:
//   gcc -O1 -DJIT_FORCE -DDS3D_DIAGNOSTICS -w -no-pie -o mipsval mipsval.c \
//       dssys.c ds7.c dsmem.c dsio.c ds2d.c ds3d.c arm.c -lm
// (jit.c is included by mips_interp.c with jit_execute renamed, so this file
//  can supply its own jit_execute() that walks the code cache.)
int s_mips_trace = 0;
#include <stdint.h>
void (*g_ds7_blk_hook)(uint32_t pc, uint32_t end, int thumb) = 0;
void (*g_blk_entry_hook)(uint32_t pc, const void *cpu) = 0;
#define jit_execute jit_execute_native_unused
#include "jit.c"
#undef jit_execute

#include "mips_interp.c"
#include "dssys.h"
#include "dsspu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------- emulator driver (same input script as host_runner) ----------------
static FILE *fp;
static uint16_t fa[DS_W * DS_H], fb[DS_W * DS_H];
static uint16_t scratch_line[256 + 8];
static uint16_t scratch_bg[4 * 256];
static uint16_t gpu3d_fb[256 * 192];
static int16_t gpu3d_depth[256 * 192];
static uint8_t gpu3d_polyid[256 * 192];
static DsSys S;
static JitCtx *g_jd9_attached = 0;   // v6.43: delayed-attach context (stats at exit)

static int fread_cb(void *ctx, uint32_t off, void *dst, uint32_t len) {
    (void)ctx; if (fseek(fp, off, SEEK_SET)) return -1; return fread(dst, 1, len, fp) == len ? 0 : -1;
}
static void dump_frame(const char *path) {
    if (S.mem.gpu3d_dirty) { ds3d_drain(&S.mem.gpu3d); S.mem.gpu3d_dirty = 0; }
    S.mem.gpu3d.fb = gpu3d_fb; S.mem.gpu3d.depth = gpu3d_depth; S.mem.gpu3d.poly_id_buf = gpu3d_polyid;
    S.mem.ea.fb_3d = gpu3d_fb;
    S.mem.gpu3d.tex_data = S.mem.banks;
    S.mem.gpu3d.tex_pal = (const uint16_t *)S.mem.tex_palette;
    ds3d_render(&S.mem.gpu3d);
    S.mem.gpu3d.poly_n = 0;
    dsmem_sync_video(&S.mem);
    ds2d_render_frame_fast(&S.mem.ea, fa, DS_W, scratch_line, scratch_bg);
    ds2d_render_frame_fast(&S.mem.eb, fb, DS_W, scratch_line, scratch_bg);
    FILE *f = fopen(path, "wb");
    fprintf(f, "P6\n%d %d\n255\n", DS_W, DS_H * 2);
    for (int pass = 0; pass < 2; pass++) { uint16_t *p = pass ? fb : fa;
        for (int i = 0; i < DS_W * DS_H; i++) { fputc((p[i] & 31) * 255 / 31, f); fputc(((p[i] >> 5) & 31) * 255 / 31, f); fputc(((p[i] >> 10) & 31) * 255 / 31, f); } }
    fclose(f);
}

// v6.41 debug: per-slice memory-change probe driven by the REAL run_frame
static uint8_t sh_main[4 << 20], sh_w7[0x10000], sh_itcm[0x8000], sh_dtcm[0x4000], sh_sw[0x8000];
static uint8_t sh_banks[656 * 1024], sh_tex[4 * 128 * 1024], sh_tpal[6 * 16 * 1024], sh_io[0x2000], sh_pal[2048], sh_oam[2048];
static uint8_t sh_vbga[512 * 1024], sh_vobja[256 * 1024], sh_vbgb[128 * 1024], sh_vobjb[128 * 1024];
static int g_cur_frame = 0;   // v6.42: gate the probe printing to DS_SLICE_FROM+
static void slice_probe(DsSys *s, unsigned idx) {
    const char *sf = getenv("DS_SLICE_FROM");
    if (sf && g_cur_frame < atoi(sf)) return;
    struct { uint8_t *cur; uint8_t *sh; const char *nm; uint32_t sz; } R[] = {
        {s->mem.main_ram, sh_main, "RAM", sizeof sh_main},
        {s->arm7wram, sh_w7, "W7", sizeof sh_w7},
        {s->itcm, sh_itcm, "ITCM", sizeof sh_itcm},
        {s->dtcm, sh_dtcm, "DTCM", sizeof sh_dtcm},
        {s->swram, sh_sw, "SW", sizeof sh_sw},
        {s->mem.banks, sh_banks, "BANKS", sizeof sh_banks},
        {s->mem.tex_vram, sh_tex, "TEX", sizeof sh_tex},
        {s->mem.tex_palette, sh_tpal, "TPAL", sizeof sh_tpal},
        {s->mem.io, sh_io, "IO", sizeof sh_io},
        {s->mem.pal, sh_pal, "PAL", sizeof sh_pal},
        {s->mem.oam, sh_oam, "OAM", sizeof sh_oam},
        {s->mem.v_bga, sh_vbga, "VBGA", sizeof sh_vbga},
        {s->mem.v_obja, sh_vobja, "VOBJA", sizeof sh_vobja},
        {s->mem.v_bgb, sh_vbgb, "VBGB", sizeof sh_vbgb},
        {s->mem.v_objb, sh_vobjb, "VOBJB", sizeof sh_vobjb},
    };
    for (unsigned r = 0; r < sizeof R / sizeof R[0]; r++) {
        uint32_t n = R[r].sz & ~3u;
        uint32_t *c = (uint32_t *)R[r].cur, *sh = (uint32_t *)R[r].sh;
        for (uint32_t k = 0; k < n / 4; k++)
            if (c[k] != sh[k]) { printf("C%07u %s %08x = %08x\n", idx, R[r].nm, k * 4, c[k]); sh[k] = c[k]; }
    }
    printf("C%07u END pc9=%08x pc7=%08x\n", idx, (unsigned)s->c9.cpu.r[15], (unsigned)s->c7.cpu.r[15]);
    // v6.42: register snapshot for the lockstep differ (diff the reference
    // and JIT runs' "R7" lines to find the first divergent slice)
    if (getenv("DS_REGSNAP"))
        printf("C%07u R7 pc=%08x r0=%08x r4=%08x r5=%08x r6=%08x r7=%08x r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x sp=%08x lr=%08x cpsr=%08x q=%d spsr3=%08x\n",
               idx, (unsigned)s->c7.cpu.r[15], (unsigned)s->c7.cpu.r[0], (unsigned)s->c7.cpu.r[4],
               (unsigned)s->c7.cpu.r[5], (unsigned)s->c7.cpu.r[6], (unsigned)s->c7.cpu.r[7],
               (unsigned)s->c7.cpu.r[8], (unsigned)s->c7.cpu.r[9], (unsigned)s->c7.cpu.r[10],
               (unsigned)s->c7.cpu.r[11], (unsigned)s->c7.cpu.r[12],
               (unsigned)s->c7.cpu.r[13], (unsigned)s->c7.cpu.r[14], (unsigned)s->c7.cpu.cpsr,
               s->c7.quota, (unsigned)s->c7.cpu.spsr[3]);
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: mipsval rom.nds frames [out.ppm] [ckpt]\n"); return 2; }
    fp = fopen(argv[1], "rb");
    fseek(fp, 0, SEEK_END); uint32_t size = (uint32_t)ftell(fp);
    DsRomSource src = {fread_cb, 0, size};
    int rc = dssys_load_rom(&S, src);
    if (rc) { printf("load failed %d\n", rc); return 1; }
    memset(S.mem.sram, 0xFF, S.mem.sram_size);
    // v6.45: attach the SPU; DS_SPU=1 turns on mixing + channel diagnostics
    dsspu_init(&S.io7, 44100);
    int frames = atoi(argv[2]);
    static JitCtx jit9, jit7;
    // v6.41: DS_NOJIT=1 -> same driver, interpreter only (A/B comparison).
    // DS_JIT_START=N -> JIT attaches at frame N (delayed-attach experiment).
    int jit_start = getenv("DS_JIT_START") ? atoi(getenv("DS_JIT_START")) : -1;
    if (getenv("DS_MIPSTRACE")) s_mips_trace = getenv("DS_MIPSTRACE")[0] - 48;   // v6.42: also in delayed-attach mode
    if (!getenv("DS_NOJIT") && jit_start < 0) {
        int rc9 = jit_init(&jit9, &S.c9.cpu); S.c9.cpu.jit = rc9 == 0 ? (struct JitCtx *)&jit9 : NULL;
        int rc7 = jit_init(&jit7, &S.c7.cpu); S.c7.cpu.jit = rc7 == 0 ? (struct JitCtx *)&jit7 : NULL;
        jit9.hle_pcs[0] = S.c9.swi_pc; jit9.hle_pcs[1] = S.c9.irq_pc; jit9.hle_pcs[2] = S.c9.irq_ret;
        jit7.hle_pcs[0] = S.c7.swi_pc; jit7.hle_pcs[1] = S.c7.irq_pc; jit7.hle_pcs[2] = S.c7.irq_ret;
        printf("jit init: rc9=%d rc7=%d\n", rc9, rc7);
    } else if (jit_start >= 0) {
        printf("DS_JIT_START=%d: interpreter until frame %d\n", jit_start, jit_start);
    } else {
        printf("DS_NOJIT: interpreter-only reference run\n");
    }
    int ckpt = argc > 4 ? atoi(argv[4]) : -1;
    // v6.44: enable the anchor idle detector for host runs. DS_ANCHOR=1 arms
    // it from frame 0 (diagnostic mode), DS_ANCHOR_FROM=N arms it at frame N
    // (the PSP default is 1200). With the anchor armed mid-run the timing
    // shifts by design, so only frames BEFORE the arm point are digest-
    // comparable; screens at checkpoints validate the rest.
    int anchor_from = -1;
    if (getenv("DS_ANCHOR")) anchor_from = 0;
    else if (getenv("DS_ANCHOR_FROM")) anchor_from = atoi(getenv("DS_ANCHOR_FROM"));
    int digest = getenv("DS_DIGEST") ? 1 : 0;   // v6.41: per-frame state digest
    if (getenv("DS_SLICEHASH")) dssys_slice_hook = slice_probe;
    if (getenv("DS_CYCTRACE")) { extern int ds_cyc_trace; ds_cyc_trace = 1; }   // v6.42 debug
    { extern int ds_cyc_frame; }
    // v6.45: blind input script. DS_KEYBITS (hex mask), DS_KEYPERIOD and
    // DS_KEYLEN let a host run navigate menus.
    int kb_period = getenv("DS_KEYPERIOD") ? atoi(getenv("DS_KEYPERIOD")) : 150;
    int kb_len = getenv("DS_KEYLEN") ? atoi(getenv("DS_KEYLEN")) : 6;
    uint16_t kb_bits = 1;
    if (getenv("DS_KEYBITS")) kb_bits = (uint16_t)strtol(getenv("DS_KEYBITS"), NULL, 16);
    for (int i = 0; i < frames; i++) {
        uint16_t keys = 0;
        if ((i % kb_period) < kb_len) keys |= kb_bits;
        dsio_set_keys(&S.mem, keys);
        if (jit_start >= 0 && i == jit_start) {
            static JitCtx jd9, jd7;
            int jit9only = getenv("DS_JIT9_ONLY") ? 1 : 0;   // v6.42: ARM9-only experiment
            int r9 = jit_init(&jd9, &S.c9.cpu); S.c9.cpu.jit = r9 == 0 ? (struct JitCtx *)&jd9 : NULL;
            g_jd9_attached = (r9 == 0) ? &jd9 : 0;
            int r7 = jit_init(&jd7, &S.c7.cpu); S.c7.cpu.jit = (r7 == 0 && !jit9only) ? (struct JitCtx *)&jd7 : NULL;
            jd9.hle_pcs[0] = S.c9.swi_pc; jd9.hle_pcs[1] = S.c9.irq_pc; jd9.hle_pcs[2] = S.c9.irq_ret;
            jd7.hle_pcs[0] = S.c7.swi_pc; jd7.hle_pcs[1] = S.c7.irq_pc; jd7.hle_pcs[2] = S.c7.irq_ret;
            printf("JIT attached at frame %d (rc9=%d rc7=%d%s)\n", i, r9, r7, jit9only ? " ARM9-ONLY" : "");
        }
        if (anchor_from >= 0 && i == anchor_from) { ds_idle_anchor7 = ds_idle_anchor9 = 1; printf("anchor armed at frame %d\n", i); }
        { extern int ds_cyc_frame; ds_cyc_frame = i + 1; }   // v6.42 debug
        dssys_run_frame(&S);
        g_cur_frame = i + 1;   // v6.42: for the slice-probe gate
        if (digest) {
            if (getenv("DS_DUMP")) {
                int lo = getenv("DS_DUMP_FROM") ? atoi(getenv("DS_DUMP_FROM")) : 0;
                if (i >= lo) {
                    char nm[64]; snprintf(nm, sizeof nm, "%s.f%03d.bin", getenv("DS_DUMP"), i);
                    FILE *g = fopen(nm, "wb");
                    #define WREG(a) fwrite(a, 1, sizeof a, g)
                    WREG(S.mem.main_ram); WREG(S.mem.pal); WREG(S.mem.oam); WREG(S.mem.banks);
                    WREG(S.mem.tex_vram); WREG(S.mem.tex_palette); WREG(S.mem.io);
                    WREG(S.mem.v_bga); WREG(S.mem.v_obja); WREG(S.mem.v_bgb); WREG(S.mem.v_objb);
                    WREG(S.arm7wram); WREG(S.itcm); WREG(S.dtcm); WREG(S.swram);
                    fclose(g);
                }
            }
            // v6.41: clean digest — ONLY real memory regions (the old span
            // hashed malloc'd pointer fields, whose bytes differ between
            // binaries because of ASLR and polluted every comparison)
            uint64_t h = 1469598103934665603ull;
            #define HASHF(arr) do { const uint32_t *r_ = (const uint32_t *)(arr); \
                for (uint32_t x = 0; x < sizeof(arr) / 4; x++) { h ^= r_[x]; h *= 1099511628211ull; } } while (0)
            HASHF(S.mem.main_ram); HASHF(S.mem.pal); HASHF(S.mem.oam); HASHF(S.mem.banks);
            HASHF(S.mem.tex_vram); HASHF(S.mem.tex_palette); HASHF(S.mem.io);
            HASHF(S.mem.v_bga); HASHF(S.mem.v_obja); HASHF(S.mem.v_bgb); HASHF(S.mem.v_objb);
            HASHF(S.arm7wram); HASHF(S.itcm); HASHF(S.dtcm); HASHF(S.swram);
            extern unsigned long long g_quota9, g_quota7;   // v6.42: timing parity probe
            printf("F%03d steps9=%llu steps7=%llu pc9=%08x pc7=%08x q9=%llu q7=%llu ramfnv=%016llx\n",
                   i, (unsigned long long)S.c9.steps, (unsigned long long)S.c7.steps,
                   (unsigned)S.c9.cpu.r[15], (unsigned)S.c7.cpu.r[15],
                   g_quota9, g_quota7, (unsigned long long)h);
        }
        if (i == ckpt) { char nm[256]; snprintf(nm, sizeof nm, "%s.f%d.ppm", argc > 3 ? argv[3] : "out", ckpt); dump_frame(nm);
            printf("ckpt %d: steps9=%llu steps7=%llu blocks9=%llu blocks7=%llu\n", i,
                (unsigned long long)S.c9.steps, (unsigned long long)S.c7.steps,
                (unsigned long long)jit9.blocks_executed, (unsigned long long)jit7.blocks_executed); }
    }
    {   // block size histogram of the final cache state
        long hist[8] = {0}; long total = 0;
        for (int i = 0; i < 2048; i++) {
            JitBlock *b = &jit9.blocks[i];
            if (!b->valid || b->arm_end <= b->arm_pc) continue;
            unsigned nins = (b->arm_end - b->arm_pc) / (b->thumb ? 2 : 4);
            total++;
            if (nins == 1) hist[0]++;
            else if (nins <= 3) hist[1]++;
            else if (nins <= 7) hist[2]++;
            else if (nins <= 15) hist[3]++;
            else if (nins <= 31) hist[4]++;
            else hist[5]++;
        }
        { extern long g_jit_flushes, g_jit_compiles; printf("jit9: flushes=%ld compiles=%ld\n", g_jit_flushes, g_jit_compiles); }
    { // hot ARM9 blocks
        extern HotBlk g_hot[4096]; extern int g_hot_n;
        for (int a = 0; a < g_hot_n; a++) for (int b = a + 1; b < g_hot_n; b++)
            if (g_hot[b].n > g_hot[a].n) { HotBlk t = g_hot[a]; g_hot[a] = g_hot[b]; g_hot[b] = t; }
        for (int i = 0; i < g_hot_n && i < 8; i++) printf("hot9 pc=%08x n=%u\n", g_hot[i].pc, g_hot[i].n);
    }
    { extern long g_jit_flushes, g_jit_compiles; printf("jit7: flushes=%ld compiles=%ld\n", g_jit_flushes, g_jit_compiles); }
    printf("ARM9 cache blocks=%ld: 1ins=%ld 2-3=%ld 4-7=%ld 8-15=%ld 16-31=%ld 32+=%ld\n",
               total, hist[0], hist[1], hist[2], hist[3], hist[4], hist[5]);
    }
    if (g_jd9_attached) {
        printf("attach9 stats: compiles=%llu exec=%llu fb=%llu inv=%llu drop=%llu fl=%llu code=%uK\n",
               (unsigned long long)g_jd9_attached->blocks_compiled,
               (unsigned long long)g_jd9_attached->blocks_executed,
               (unsigned long long)g_jd9_attached->interpreter_fallbacks,
               (unsigned long long)g_jd9_attached->page_writes,
               (unsigned long long)g_jd9_attached->page_blocks,
               (unsigned long long)g_jd9_attached->flushes,
               g_jd9_attached->code_used / 1024);
        // v6.44: WHICH instructions did the JIT decline? (top per-pc ring)
        int dn = jit_declined_n();
        uint64_t total = 0;
        for (int i = 0; i < dn; i++) total += jit_declined_get(i)->n;
        printf("declined: distinct=%d total=%llu over=%llu\n", dn,
               (unsigned long long)total, (unsigned long long)jit_declined_over());
        for (int i = 0; i < dn; i++) {
            const JitDeclinedInfo *d = jit_declined_get(i);
            printf("decl pc=%08x word=%08x n=%llu\n", d->pc, d->word, (unsigned long long)d->n);
        }
    }
    dump_frame(argc > 3 ? argv[3] : "out.ppm");
    printf("final: steps9=%llu steps7=%llu blocks9=%llu fb9=%llu blocks7=%llu fb7=%llu\n",
        (unsigned long long)S.c9.steps, (unsigned long long)S.c7.steps,
        (unsigned long long)jit9.blocks_executed, (unsigned long long)jit9.interpreter_fallbacks,
        (unsigned long long)jit7.blocks_executed, (unsigned long long)jit7.interpreter_fallbacks);
    return 0;
}

#ifdef DBG_WATCH
// v6.42 debug: bus watchpoint hooks (compiled only with -DDBG_WATCH).
static uint32_t dbg_wl = 0x03807bd0u, dbg_wh = 0x03807be0u;
uint32_t dbg_watch_lo(void) { return dbg_wl; }
uint32_t dbg_watch_hi(void) { return dbg_wh; }
int dbg_watch_enabled(void) {
    static int inited = -1;
    if (inited < 0) {
        const char *e = getenv("DS_WATCH");
        if (e) {
            const char *l = getenv("DS_WATCH_LO"), *h = getenv("DS_WATCH_HI");
            if (l) dbg_wl = (uint32_t)strtoul(l, 0, 16);
            if (h) dbg_wh = (uint32_t)strtoul(h, 0, 16);
        }
        inited = e ? 1 : 0;
    }
    return inited;
}
void dbg_watch_hit(int cpu, uint32_t a, uint32_t v, int size) {
    fprintf(stderr, "WATCH hit: cpu=%d addr=%08x val=%08x size=%d pc9=%08x pc7=%08x\n",
            cpu, a, v, size, (unsigned)S.c9.cpu.r[15], (unsigned)S.c7.cpu.r[15]);
}
#endif
