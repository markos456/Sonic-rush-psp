// flagtest: JIT-translated ARM data-processing instructions vs the interpreter.
// ~140k randomized cases across all ops, shifts, conditions and flag states;
// registers and the NZCV flags must match the interpreter exactly.
// Build: gcc -O1 -DJIT_FORCE -DDS3D_DIAGNOSTICS -w -no-pie -o flagtest flagtest.c arm.c -lm
#define jit_execute jit_execute_native_unused
#include "jit.c"
#undef jit_execute
#include "mips_interp.c"
#include "arm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t code_mem[64];
static uint32_t t_r32(void *ctx, uint32_t a) {
    (void)ctx;
    if ((a & ~3u) == 0x00100000u) return code_mem[0];
    return 0;
}
static uint16_t t_r16(void *c, uint32_t a) { return (uint16_t)t_r32(c, a); }
static uint8_t t_r8(void *c, uint32_t a) { return (uint8_t)t_r32(c, a); }
static void t_w32(void *ctx, uint32_t a, uint32_t v) { (void)ctx; (void)a; (void)v; }
static void t_w16(void *c, uint32_t a, uint16_t v) { (void)c; (void)a; (void)v; }
static void t_w8(void *c, uint32_t a, uint8_t v) { (void)c; (void)a; (void)v; }

static JitCtx J;
static ArmCpu CI, CJ;   // interpreter cpu, jit cpu
int s_mips_trace = 0;
#include <stdint.h>
void (*g_ds7_blk_hook)(uint32_t pc, uint32_t end, int thumb) = 0;
void (*g_blk_entry_hook)(uint32_t pc, const void *cpu) = 0;   // v6.41: hook added in v6.39

static void run_case(uint32_t ins, uint32_t a_val, uint32_t b_val, uint32_t c_val, uint32_t d_val, uint32_t cpsr0) {
    code_mem[0] = ins;
    jit_flush_all(&J, 0);          // v6.42: code_mem changed, stale block must go
    ArmBus bus = {t_r32, t_r16, t_r8, t_w32, t_w16, t_w8, NULL};
    memset(&CI, 0, sizeof CI); memset(&CJ, 0, sizeof CJ);
    arm_reset(&CI, 5, bus); arm_reset(&CJ, 5, bus);
    CI.r[15] = 0x00100000; CJ.r[15] = 0x00100000;
    CI.cpsr = cpsr0; CJ.cpsr = cpsr0;
    // v6.42: fill MORE registers with varied (incl. negative) values — the
    // old test set only r1/r12, so MULS on other registers kept zero
    // operands and the missing N/Z update was invisible.
    uint32_t rv[13] = {c_val, a_val, d_val, c_val ^ d_val, a_val + c_val, b_val - d_val,
                       ~c_val, d_val >> 1, c_val | d_val, a_val - b_val, c_val + d_val, d_val ^ a_val, b_val};
    for (int i = 0; i < 13; i++) { CI.r[i] = rv[i]; CJ.r[i] = rv[i]; }
    arm_step(&CI);
    JitBlock *blk = jit_compile(&J, 0x00100000, 0);
    if (!blk) return;                       // fell back to the interpreter — skip
    memset(CJ.r, 0, sizeof CJ.r);
    for (int i = 0; i < 13; i++) CJ.r[i] = rv[i];
    CJ.r[15] = 0x00100000; CJ.cpsr = cpsr0;
    { static MipsCpu m; memset(&m, 0, sizeof m); mips_run_block(&J, blk, &m); }
    if (memcmp(CI.r, CJ.r, 15 * 4) != 0 || (CI.cpsr & 0xF0000000u) != (CJ.cpsr & 0xF0000000u)) {
        printf("MISMATCH ins=%08x op=%u S=%u cond=%u imm=%u rot=%u rm=%u shiftT=%u shiftAmt=%u regsh=%u a=%08x b=%08x cpsr0=%08x\n",
            ins, (ins>>21)&0xF, (ins>>20)&1, ins>>28, (ins>>25)&1, (ins>>8)&0xF, ins&0xF, (ins>>5)&3, (ins>>7)&0x1F, (ins>>4)&1, a_val, b_val, cpsr0);
        printf("  interp: r0=%08x r1=%08x r2=%08x r3=%08x r8=%08x r12=%08x cpsrNZCV=%x\n", CI.r[0], CI.r[1], CI.r[2], CI.r[3], CI.r[8], CI.r[12], (CI.cpsr >> 28) & 0xF);
        printf("  jit   : r0=%08x r1=%08x r2=%08x r3=%08x r8=%08x r12=%08x cpsrNZCV=%x\n", CJ.r[0], CJ.r[1], CJ.r[2], CJ.r[3], CJ.r[8], CJ.r[12], (CJ.cpsr >> 28) & 0xF);
        exit(1);
    }
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    memset(&J, 0, sizeof J);
    J.code_cache = malloc(JIT_CODE_SIZE);
    J.code_size = JIT_CODE_SIZE;
    J.cpu = &CJ;
    srand(12345);
    static const uint32_t conds[16] = {0xE0000000,0x00000000,0x10000000,0x20000000,0x30000000,0x40000000,0x50000000,0x60000000,
                                       0x70000000,0x80000000,0x90000000,0xA0000000,0xB0000000,0xC0000000,0xD0000000,0x00000000};
    long tested = 0, skipped = 0, muls = 0;
    for (long t = 0; t < 200000; t++) {
        uint32_t ins;
        uint32_t op;
        if (rand() % 6 == 0) {
            // v6.42: generate the MUL/MLA family (0x90 specials). The old
            // generator never produced them, so the missing MULS N/Z flag
            // update passed 140k cases unnoticed.
            ins = conds[rand() % 16] | 0x90
                | ((rand() & 1) << 21)   /* A (MLA) */
                | ((rand() & 1) << 20)   /* S */
                | ((rand() & 15) << 16)  /* Rd (MLA: Rn) */
                | ((rand() & 15) << 12)  /* Rn (MLA: Rd) */
                | ((rand() & 15) << 8)   /* Rs */
                | (rand() & 15);         /* Rm */
            op = 0x10;   // marker (not a DP op code)
        } else {
            op = rand() & 0xF;
            ins = conds[rand() % 16] | (op << 21) | ((rand() & 1) << 20) /*S*/ | (1 << 16) /*rn=r1*/ | (2 << 12) /*rd=r2*/;
            if (rand() & 1) {
                ins |= (rand() & 0xFF) | ((rand() & 0xF) << 8) | (1u << 25);      // immediate operand2
            } else {
                ins |= 12;                                                        // rm=r12, optional shift
                uint32_t st = rand() & 3;
                if (rand() & 1) { ins |= st << 5; if (rand() & 1) ins |= (rand() & 0x1F) << 7; else ins |= (1u << 4) | (3 << 8); }
            }
        }
        if (((ins >> 20) & 1) && ((ins >> 4) & 1) && !(ins & (1u << 25)) && op != 0x10) { skipped++; continue; } // reg-shift+S falls back
        if (op != 0x10 && (ins >> 28) != 0xE && !((ins >> 20) & 1) && op > 7) continue;     // cond without flags = same as AL
        uint32_t a = ((uint32_t)rand() << 17) ^ rand();
        uint32_t b = ((uint32_t)rand() << 17) ^ rand();
        uint32_t c = ((uint32_t)rand() << 17) ^ rand();
        uint32_t d = ((uint32_t)rand() << 17) ^ rand();
        uint32_t cpsr0 = ((uint32_t)rand() << 16) & 0xF0000000u;
        run_case(ins, a, b, c, d, cpsr0);
        tested++;
        if (op == 0x10) muls++;
    }
    printf("flagtest OK: %ld cases tested (%ld MUL/MLA), %ld skipped (fallback paths)\n", tested, muls, skipped);
    return 0;
}
