// thumbtest: JIT-translated Thumb instructions vs the interpreter.
// v6.42 TRUTH MACHINE — the old version had four blind spots that let every
// v6.41 Thumb codegen bug through (150k "OK" cases on a broken translator):
//   1. only r1/r2/r12 were set — r0, r3-r11 stayed ZERO, so the hi-register
//      mapping bug (ADD/MOV/BX r8-r12 -> r0-r4) produced identical zeros;
//   2. a_val/b_val were always POSITIVE, so the CMP V-flag corruption never
//      changed V (V is only set when a signed overflow actually happens);
//   3. every case was a ONE-instruction block, so $v1 always entered the
//      instruction as 0 — the CMN "sum never computed" bug returned flags of
//      a zero sum and matched;
//   4. the comparison covered r0-r14 and NZCV only — PC (r15) and the T bit
//      were ignored, so wrong BX targets and wrong interworking passed.
// Now: all of r0-r12 (+SP/LR) are randomized, cases are 1- and 2-instruction
// sequences (2-insn blocks expose cross-instruction scratch pollution), and
// the comparison covers r0-r14, PC and CPSR mode|I|F|T|NZCV.
// Build: gcc -O1 -DJIT_FORCE -DDS3D_DIAGNOSTICS -w -no-pie -o thumbtest thumbtest.c arm.c -lm
#define jit_execute jit_execute_native_unused
#include "jit.c"
#undef jit_execute
#include "mips_interp.c"
#include "arm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t code_mem[4];
static uint32_t t_r32(void *ctx, uint32_t a) {
    (void)ctx;
    uint32_t w = a & ~3u;
    if (w == 0x00100000u) return code_mem[0];
    if (w == 0x00100004u) return code_mem[1];
    return 0;
}
// v6.42: address-correct halfword/byte views. The old test returned the LOW
// halfword for EVERY address (and even OR'd the opcode with 0xBF00BF00,
// corrupting the encoding itself) — so the "150k cases" mostly executed
// corrupted instructions that the JIT falls back on, and real codegen bugs
// were invisible.
static uint16_t t_r16(void *c, uint32_t a) {
    uint32_t w = t_r32(c, a);
    return (uint16_t)((a & 2) ? (w >> 16) : w);
}
static uint8_t t_r8(void *c, uint32_t a) {
    uint32_t w = t_r32(c, a);
    return (uint8_t)(w >> ((a & 3) * 8));
}
static void t_w32(void *ctx, uint32_t a, uint32_t v) { (void)ctx; (void)a; (void)v; }
static void t_w16(void *c, uint32_t a, uint16_t v) { (void)c; (void)a; (void)v; }
static void t_w8(void *c, uint32_t a, uint8_t v) { (void)c; (void)a; (void)v; }

static JitCtx J;
static ArmCpu CI, CJ;
int s_mips_trace = 0;
#include <stdint.h>
void (*g_ds7_blk_hook)(uint32_t pc, uint32_t end, int thumb) = 0;
void (*g_blk_entry_hook)(uint32_t pc, const void *cpu) = 0;

#define CMP_MASK 0xF00000FFu   // NZCV + mode + I/F + T — everything a Thumb op may touch

static void fill_regs(ArmCpu *c, const uint32_t *regs) {
    for (int i = 0; i < 13; i++) c->r[i] = regs[i];
    c->r[13] = regs[13];           // SP: keep it inside the benign window below
    c->r[14] = regs[14];
    c->r[15] = 0x00100000u;
    c->cpsr = regs[15];
}

static void run_case(uint32_t hw1, uint32_t hw2, const uint32_t *regs, const char *tag) {
    code_mem[0] = (hw1 & 0xFFFFu) | ((hw2 & 0xFFFFu) << 16);
    code_mem[1] = 0xBF00BF00u;     // Thumb NOP x2
    jit_flush_all(&J, 0);             // code_mem changed: stale blocks at 0x00100000 must go
    ArmBus bus = {t_r32, t_r16, t_r8, t_w32, t_w16, t_w8, NULL};
    memset(&CI, 0, sizeof CI); memset(&CJ, 0, sizeof CJ);
    arm_reset(&CI, 5, bus); arm_reset(&CJ, 5, bus);
    fill_regs(&CI, regs); fill_regs(&CJ, regs);
    // interpreter: run Thumb steps until PC leaves the 2-insn window
    int guard = 0;
    while (CI.r[15] >= 0x00100000u && CI.r[15] < 0x00100004u && guard++ < 8)
        arm_step(&CI);
    // jit: the real arm_step flow — compiled block, else interpreter fallback
    guard = 0;
    while (CJ.r[15] >= 0x00100000u && CJ.r[15] < 0x00100004u && guard++ < 8) {
        int cyc = jit_execute(&J, CJ.r[15], (CJ.cpsr & PSR_T) ? 1 : 0);
        if (!cyc) arm_step(&CJ);
    }
    if (memcmp(CI.r, CJ.r, 15 * 4) != 0 || CI.r[15] != CJ.r[15] ||
        (CI.cpsr & CMP_MASK) != (CJ.cpsr & CMP_MASK)) {
        printf("MISMATCH %s hw=%04x+%04x cpsr0=%08x\n", tag, hw1, hw2, regs[15]);
        printf("  interp: r0=%08x r1=%08x r2=%08x r3=%08x r8=%08x r12=%08x sp=%08x lr=%08x pc=%08x cpsr=%08x\n",
            CI.r[0], CI.r[1], CI.r[2], CI.r[3], CI.r[8], CI.r[12], CI.r[13], CI.r[14], CI.r[15], CI.cpsr);
        printf("  jit   : r0=%08x r1=%08x r2=%08x r3=%08x r8=%08x r12=%08x sp=%08x lr=%08x pc=%08x cpsr=%08x\n",
            CJ.r[0], CJ.r[1], CJ.r[2], CJ.r[3], CJ.r[8], CJ.r[12], CJ.r[13], CJ.r[14], CJ.r[15], CJ.cpsr);
        JitBlock *b2 = jit_lookup(&J, 0x00100000, 1);
        if (!b2) b2 = jit_lookup(&J, 0x00100000, 0);
        if (b2) { uint32_t *w = (uint32_t *)(J.code_cache + b2->mips_code_off);
            printf("  mips:"); for (unsigned i = 0; i < b2->mips_size/4 && i < 80; i++) printf(" %08x", w[i]); printf("\n"); }
        exit(1);
    }
}

static uint32_t rand_thumb(void) {
    switch (rand() % 12) {
    case 0: return (rand() % 3) << 11 | (rand() & 0x7FF);          // fmt 1 shifts
    case 1: return 3 << 11 | (rand() & 0x7FF);                     // fmt 2 add/sub
    case 2: return (4 + rand() % 4) << 11 | (rand() & 0x7FF);      // fmt 3 imm8 ops
    case 3: return 8 << 11 | (rand() & 0x3FF) | (rand() & 1 ? 0x400 : 0); // fmt 4/5 (ALU / hi-reg+BX)
    case 4: return 9 << 11 | (rand() & 0x7FF);                     // fmt 6 PC-rel load
    case 5: return (10 + rand() % 2) << 11 | (rand() & 0x7FF);     // fmt 7/8 reg-offset ls
    case 6: return (12 + rand() % 4) << 11 | (rand() & 0x7FF);     // fmt 9 imm ls
    case 7: return (16 + rand() % 2) << 11 | (rand() & 0x7FF);     // fmt 10 halfword
    case 8: return (18 + rand() % 2) << 11 | (rand() & 0x7FF);     // fmt 11 SP-rel
    case 9: return (20 + rand() % 2) << 11 | (rand() & 0x7FF);     // fmt 12 ADD PC/SP
    case 10: return (22 + rand() % 2) << 11 | (rand() & 0x7FF);    // fmt 13/14
    default: return (24 + rand() % 2) << 11 | (rand() & 0x7FF);    // fmt 15 LDM/STM
    }
}

// targeted pairs that exercise the exact bugs the v6.41 tests missed
static const uint16_t pairs[][2] = {
    {0x4288, 0xDB02},   // CMP r0, r1  + BLT +4        (V flag drives a branch)
    {0x4288, 0xDA02},   // CMP r0, r1  + BGE +4
    {0x4290, 0xD102},   // CMP r2, r4  + BNE +4        (Z/NZ after CMP reg)
    {0x3801, 0xDB01},   // SUB r0, #1  + BLT +4        (V path of imm8 arithmetic)
    {0x2800, 0xDD02},   // CMP r0, #0  + BLE +4        (V path on the imm8 CMP)
    {0x42C8, 0xD502},   // CMN r0, r1  + BMI +4        (N flag of a computed CMN)
    {0x4649, 0x4740},   // MOV r1, r9  + BX r0         (hi-reg read feeding state)
    {0x46C8, 0x4748},   // MOV r8, r9  + BX r8         (hi-reg MOV then BX THROUGH it)
    {0x44A9, 0x4741},   // ADD r9, r9, r5 + BX r1      (hi-reg ADD then indirect branch)
    {0x4680, 0x4288},   // MOV r8, r0  + CMP r0, r1    (hi-reg state must survive CMP)
};
static const uint16_t pair2[][2] = {
    {0x4288, 0x42C8},   // CMP r0, r1  + CMN r0, r1    (CMN right after CMP: stale $v1)
    {0x1848, 0x42C8},   // ADDS r0, r1, r1 + CMN r0, r1
    {0x46A0, 0x46CA},   // MOV r8, r4  + MOV r10, r9
    {0x4448, 0x4449},   // ADD r8, r8, r1 + ADD r9, r9, r1
};

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    memset(&J, 0, sizeof J);
    J.code_cache = malloc(JIT_CODE_SIZE);
    J.code_size = JIT_CODE_SIZE;
    J.cpu = &CJ;
    srand(argc > 1 ? (unsigned)atoi(argv[1]) : 999);
    long tested = 0;
    for (long t = 0; t < 150000; t++) {
        uint32_t regs[16];
        for (int i = 0; i < 13; i++) regs[i] = ((uint32_t)rand() << 17) ^ rand();
        regs[13] = 0x00100200u | (rand() % 8) * 4;   // SP: benign, sometimes offset
        regs[14] = ((uint32_t)rand() << 17) ^ rand();
        regs[15] = (((uint32_t)rand() << 16) & 0xF0000000u) | 0x0000001Fu | PSR_T;
        uint32_t hw1, hw2;
        int mode = rand() % 10;
        if (mode < 3) { hw1 = rand_thumb(); hw2 = 0xBF00; }                       // single insn
        else if (mode < 6) { hw1 = rand_thumb(); hw2 = rand_thumb(); }            // random pair
        else { const uint16_t *p = pairs[rand() % (sizeof pairs / sizeof pairs[0])];
               if (t % 7 == 0) p = pair2[rand() % (sizeof pair2 / sizeof pair2[0])];
               hw1 = p[0]; hw2 = p[1]; }
        // the catalog encodes register numbers that must see negative/hi values:
        // r0-r1 hold fully random words already, so CMP/BLT/CMN/BX pairs run
        // with real overflow and real hi-register contents.
        run_case(hw1, hw2, regs, mode < 6 ? "gen" : "tgt");
        tested++;
    }
    printf("thumbtest OK: %ld cases tested\n", tested);
    return 0;
}
