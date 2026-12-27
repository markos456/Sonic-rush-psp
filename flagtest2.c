// Differential test: the ARM7 sound driver's division loop instructions:
//   e0b13083  adcs r3, r1, r3, lsl #1
//   30433001  sublo r3, r3, r1
//   e0b00000  adcs r0, r0, r0
// plus a sweep of ADCS/SBCS with shifted operands and all carry-in states.
#define jit_execute jit_execute_native_unused
#include "jit.c"
#undef jit_execute
#include "mips_interp.c"
int s_mips_trace = 0;
void (*g_ds7_blk_hook)(uint32_t pc, uint32_t end, int thumb) = 0;
void (*g_blk_entry_hook)(uint32_t pc, const void *cpu) = 0;
#include "dssys.h"
#include "arm.h"

static uint32_t code_mem[4];
static uint32_t t_r32(void *ctx, uint32_t a) {
    (void)ctx; uint32_t w = a & ~3u;
    if (w == 0x00100000u) return code_mem[0];
    if (w == 0x00100004u) return code_mem[1];
    return 0;
}
static uint16_t t_r16(void *c, uint32_t a) { return (uint16_t)t_r32(c, a); }
static uint8_t t_r8(void *c, uint32_t a) { return (uint8_t)t_r32(c, a); }
static void t_w32(void *ctx, uint32_t a, uint32_t v) { (void)ctx; (void)a; (void)v; }
static void t_w16(void *c, uint32_t a, uint16_t v) { (void)c; (void)a; (void)v; }
static void t_w8(void *c, uint32_t a, uint8_t v) { (void)c; (void)a; (void)v; }

int dbg_watch_enabled(void) { return 1; }
uint32_t dbg_watch_lo(void) { return 0; }
uint32_t dbg_watch_hi(void) { return 0; }
void dbg_watch_hit(int cpu, uint32_t a, uint32_t v, int size) { (void)cpu;(void)a;(void)v;(void)size; }
static uint32_t body_mem[16];
static uint32_t b_r32(void *ctx, uint32_t a) {
    (void)ctx; uint32_t w = a & ~3u;
    if (w >= 0x00100000u && w < 0x00100040u) return body_mem[(w - 0x00100000u) >> 2];
    return 0;
}
static uint16_t b_r16(void *c, uint32_t a) { return (uint16_t)b_r32(c, a); }
static uint8_t b_r8(void *c, uint32_t a) { return (uint8_t)b_r32(c, a); }
static void b_w32(void *ctx, uint32_t a, uint32_t v) { (void)ctx; (void)a; (void)v; }
static void b_w16(void *c, uint32_t a, uint16_t v) { (void)c; (void)a; (void)v; }
static void b_w8(void *c, uint32_t a, uint8_t v) { (void)c; (void)a; (void)v; }

static void body_test(void) {
    static ArmCpu BI, BJ;
    JitCtx JB; memset(&JB, 0, sizeof JB);
    ArmBus bb = {b_r32, b_r16, b_r8, b_w32, b_w16, b_w8, NULL};
    arm_reset(&BI, 5, bb); arm_reset(&BJ, 5, bb);
    jit_init(&JB, &BJ);
    // unrolled division body x3: adcs/sublo/adcs
    for (int i = 0; i < 3; i++) {
        body_mem[i*3+0] = 0xe0b13083u;
        body_mem[i*3+1] = 0x30433001u;
        body_mem[i*3+2] = 0xe0b00000u;
    }
    body_mem[9] = 0xe1a00000u;   // nop
    srand(777);
    unsigned bad = 0;
    for (int trial = 0; trial < 3000; trial++) {
        uint32_t r0 = ((uint32_t)rand() << 16) ^ rand();
        uint32_t r1 = ((uint32_t)rand() << 16) ^ rand();
        uint32_t r3 = ((uint32_t)rand() << 16) ^ rand();
        uint32_t flags = ((uint32_t)rand() << 8) & 0xF0000000u;
        jit_flush_all(&JB, 0);
        for (int pass = 0; pass < 2; pass++) {
            ArmCpu *c = pass ? &BJ : &BI;
            memset(c->r, 0, sizeof c->r);
            c->r[15] = 0x00100000;
            c->cpsr = 0x00000010u | flags;
            c->r[0] = r0; c->r[1] = r1; c->r[3] = r3;
            if (pass) {
                for (int g = 0; g < 32 && c->r[15] < 0x00100024; g++) {
                    int cyc = jit_execute(&JB, c->r[15], 0);
                    if (!cyc) arm_step(c);
                }
            } else {
                for (int g = 0; g < 32 && c->r[15] < 0x00100024; g++) arm_step(c);
            }
            if (pass && (c->cpsr != BI.cpsr || memcmp(c->r, BI.r, 15*4))) {
                if (bad < 4) {
                    printf("BODY MISMATCH trial=%d r0=%08x r1=%08x r3=%08x fin=%08x\n", trial, r0, r1, r3, flags);
                    printf("  INT: cpsr=%08x r0=%08x r1=%08x r3=%08x\n", BI.cpsr, BI.r[0], BI.r[1], BI.r[3]);
                    printf("  JIT: cpsr=%08x r0=%08x r1=%08x r3=%08x\n", c->cpsr, c->r[0], c->r[1], c->r[3]);
                }
                bad++;
            }
        }
    }
    printf("BODY: mismatches=%u/3000\n", bad);
}

static uint32_t bx_mem[4];
static uint32_t bx_r32(void *ctx, uint32_t a) {
    (void)ctx; uint32_t w = a & ~3u;
    if (w == 0x00100000u) return bx_mem[0];
    if (w == 0x00100004u) return 0xe12fff1eu;  // bx lr (second word, for block continuation)
    return 0;
}
static uint16_t bx_r16(void *c, uint32_t a) { return (uint16_t)bx_r32(c, a); }
static uint8_t bx_r8(void *c, uint32_t a) { return (uint8_t)bx_r32(c, a); }
static void bx_w32(void *ctx, uint32_t a, uint32_t v) { (void)ctx; (void)a; (void)v; }
static void bx_w16(void *c, uint32_t a, uint16_t v) { (void)c; (void)a; (void)v; }
static void bx_w8(void *c, uint32_t a, uint8_t v) { (void)c; (void)a; (void)v; }

static void bx_test(void) {
    static ArmCpu XI, XJ;
    JitCtx JX; memset(&JX, 0, sizeof JX);
    ArmBus xb = {bx_r32, bx_r16, bx_r8, bx_w32, bx_w16, bx_w8, NULL};
    arm_reset(&XI, 5, xb); arm_reset(&XJ, 5, xb);
    jit_init(&JX, &XJ);
    // block: 0x00100000: bx lr  (0xe12fff1e)
    bx_mem[0] = 0xe12fff1eu;
    for (int lrbit = 0; lrbit < 2; lrbit++) {
        for (int pass = 0; pass < 2; pass++) {
            ArmCpu *c = pass ? &XJ : &XI;
            memset(c->r, 0, sizeof c->r);
            c->r[15] = 0x00100000;
            c->cpsr = 0x0000001f;           // system, T=0
            c->r[14] = 0x00200004u | lrbit; // target with/without Thumb bit
            if (pass) { for (int g = 0; g < 4 && c->r[15] < 0x00100008; g++) { int cyc = jit_execute(&JX, c->r[15], 0); if (!cyc) arm_step(c); } }
            else { for (int g = 0; g < 4 && c->r[15] < 0x00100008; g++) arm_step(c); }
            printf("BX lr=%08x %s: pc=%08x T=%d\n", 0x00200004u | lrbit, pass ? "JIT" : "INT", c->r[15], (c->cpsr >> 5) & 1);
        }
    }
}

int main(void) {
    bx_test();
    body_test();

    init_helper_addrs();
    static ArmCpu CI, CJ;
    JitCtx J; memset(&J, 0, sizeof J);
    ArmBus bus = {t_r32, t_r16, t_r8, t_w32, t_w16, t_w8, NULL};
    arm_reset(&CI, 5, bus); arm_reset(&CJ, 5, bus);
    jit_init(&J, &CJ);
    srand(12345);
    static const uint32_t insns[] = {
        0xe0b13083u,  // adcs r3, r1, r3, lsl #1
        0x30433001u,  // sublo r3, r3, r1
        0xe0b00000u,  // adcs r0, r0, r0
        0xe0b10081u,  // adcs r0, r1, r1, lsl #1
        0xe0c13083u,  // sbcs r3, r1, r3, lsl #1
        0xe0a13083u,  // adc r3, r1, r3, lsl #1
        0xe0913003u,  // adds r3, r1, r3
        0xe0533001u,  // subs r3, r3, r1
        0xe1b0f083u,  // movs pc... skip (rd=15)
        0xe3b03083u,  // subs r3, #0x83 rot
        0xe0b03103u,  // adcs r0, r0, r3, lsl #1  (rd==rn)
        0xe0812003u,  // add r2, r1, r3 (no S)
        0xe1b03103u,  // movs r3, r3, lsl #1
        0xe1a03143u,  // mov r3, r3, ror #2 (no S)
    };
    unsigned bad = 0;
    for (unsigned t = 0; t < sizeof insns / sizeof insns[0]; t++) {
        uint32_t ins = insns[t];
        if ((ins >> 12 & 15) == 15) continue;
        code_mem[0] = ins;
        code_mem[1] = 0xeaFFFFFEu;  // b . (block end marker never executed)
        for (int trial = 0; trial < 4000; trial++) {
            uint32_t r1 = ((uint32_t)rand() << 16) ^ rand();
            uint32_t r3 = ((uint32_t)rand() << 16) ^ rand();
            uint32_t flags = ((uint32_t)rand() << 8) & 0xF0000000u;
            uint32_t condv = rand() & 1;   // LO/LE etc depend on flags anyway
            (void)condv;
            jit_flush_all(&J, 0);   // code_mem changed — the emulator's write path
                                 // would call jit_notify_write; bypass it here
            for (int pass = 0; pass < 2; pass++) {
                ArmCpu *c = pass ? &CJ : &CI;
                memset(c->r, 0, sizeof c->r);
                c->r[15] = 0x00100000;
                c->cpsr = 0x00000010u | flags;   // system mode + NZCV
                c->r[1] = r1; c->r[3] = r3;
                c->r[0] = r1; c->r[2] = r3;
                if (pass) {
                    for (int g = 0; g < 4 && c->r[15] < 0x00100008; g++) {
                        int cyc = jit_execute(&J, c->r[15], 0);
                        if (!cyc) arm_step(c);
                    }
                } else {
                    arm_step(c);
                }
                if (!pass && trial == 12 && ins == 0xe0533001u) {
                    printf("DBG INT trial12: after arm_step: cpsr=%08x r3=%08x (expect V=1)\n", c->cpsr, c->r[3]);
                }
                if (pass) {
                    // compare
                    if (c->cpsr != CI.cpsr || c->r[0] != CI.r[0] || c->r[1] != CI.r[1] ||
                        c->r[2] != CI.r[2] || c->r[3] != CI.r[3] || c->r[12] != CI.r[12]) {
                        if (bad < 8) {
                            printf("MISMATCH ins=%08x trial=%d r1=%08x r3=%08x flags-in=%08x\n",
                                   ins, trial, r1, r3, flags);
                            printf("  INT: cpsr=%08x r0=%08x r1=%08x r2=%08x r3=%08x\n",
                                   CI.cpsr, CI.r[0], CI.r[1], CI.r[2], CI.r[3]);
                            printf("  JIT: cpsr=%08x r0=%08x r1=%08x r2=%08x r3=%08x\n",
                                   c->cpsr, c->r[0], c->r[1], c->r[2], c->r[3]);
                        }
                        bad++;
                        break;
                    }
                }
            }
        }
        printf("ins=%08x: %s\n", ins, bad ? "FAILURES" : "ok");
    }
    printf("total mismatches: %u\n", bad);
    return 0;
}
