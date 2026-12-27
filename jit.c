// JIT compiler implementation: ARM → MIPS (PSP).
//
// This file is the core of the dynamic recompiler. It translates ARM
// (and later Thumb) instruction sequences into native MIPS code that
// runs directly on the PSP's R4000 CPU.
//
// Register mapping (MIPS → ARM):
//   $s0-$s7   → ARM r0-r7   (caller-saved in MIPS, persistent across blocks)
//   $t0-$t9   → ARM r8-r12, temp, r14(LR), r15(PC)
//   $gp       → &ArmCpu (for accessing CPSR, banked regs, bus callbacks)
//   $sp       → MIPS stack (for calling C helper functions)
//   $ra       → return address (back to dispatcher)
//
// The code cache holds generated MIPS instructions. Each compiled block
// ends with an epilogue that updates the ARM PC and returns to the
// dispatcher (or chains to the next block).
//
// On non-PSP platforms (host testing), JIT is disabled and the interpreter
// is used instead. The code is still compiled for testing the translator
// logic, but jit_execute() is a no-op.
#include "jit.h"
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#ifdef JIT_WR_DEBUG
#include <stdio.h>
#endif

#if defined(__PSP__) || defined(PSP)
#include <pspkernel.h>
#include <pspsysmem.h>
#endif

// =============== Code cache allocation ===============

long g_jit_flushes = 0, g_jit_compiles = 0;   // v6.38 test counters
static uint32_t jit_code_page(uint32_t addr);  // v6.39 forward decl (used by jit_compile marking)

#if JIT_ENABLED
// v6: Use static BSS arrays for code cache instead of dynamic allocation.
// sceKernelAllocPartitionMemory fails because the C library heap grabs
// most of the user partition. Static BSS is allocated by the EBOOT loader
// and is always available. On PSP user mode, BSS memory is executable
// (no W^X protection).
static uint8_t __attribute__((aligned(16))) jit_code_buf_9[JIT_CODE_SIZE];
static uint8_t __attribute__((aligned(16))) jit_code_buf_7[JIT_CODE_SIZE];
#endif

int jit_init(JitCtx *j, ArmCpu *cpu) {
    memset(j, 0, sizeof *j);
    j->cpu = cpu;
    j->code_size = JIT_CODE_SIZE;

#if JIT_ENABLED
    // Use the static buffer corresponding to this CPU.
    // The ArmCpu struct has an 'is7' flag... actually no, the DsCore has it.
    // We identify by checking the cpu->arch: ARM7=arch 4, ARM9=arch 5.
    if (cpu->arch == 4) {
        j->code_cache = jit_code_buf_7;
    } else {
        j->code_cache = jit_code_buf_9;
    }
#else
    j->code_cache = (uint8_t *)malloc(j->code_size);
    if (!j->code_cache) return -1;
#endif

    memset(j->code_cache, 0, j->code_size);
    j->code_used = 0;
    return 0;
}

void jit_shutdown(JitCtx *j) {
    // Static arrays don't need freeing.
    j->code_cache = NULL;
}

// =============== Hash table ===============

static uint32_t jit_hash(uint32_t pc) {
    return (pc >> 2) & (JIT_HASH_SIZE - 1);
}

JitBlock *jit_lookup(JitCtx *j, uint32_t pc, int thumb) {
    // v6.42: match the ISA too — the same word-aligned address can legally
    // hold both an ARM block and a Thumb block (interworked code); the old
    // lookup returned whichever was compiled first and executed the other
    // ISA's bytes as the wrong instruction stream.
    uint32_t h = jit_hash(pc);
    for (JitBlock *b = j->hash[h]; b; b = b->next) {
        if (b->valid && b->arm_pc == pc && b->thumb == (thumb ? 1 : 0))
            return b;
    }
    return NULL;
}

// =============== MIPS instruction encoding ===============
// We emit raw 32-bit MIPS instructions into the code cache.

typedef struct {
    JitCtx *ctx;
    uint32_t *ptr;      // current write position (word-aligned)
    uint32_t *start;    // start of the current block's code
    int blk_ins;        // v6.37: ARM instructions translated so far (cycle estimate)
    int blk_cyc;        // v6.38: interpreter-parity cycle sum charged by this block
    uint32_t *ins_start; // v6.37: emission point at the start of the current instruction
    // v6.42: slice-boundary parity checks. The interpreter stops a slice after
    // the instruction that exhausts the quota (or crosses the 48-cycle idle
    // window); a compiled block must stop at the SAME instruction or the
    // slice-end state (and with it the IRQ delivery point) drifts. Each
    // translated instruction gets a check: $fp = the limit (passed in $a1),
    // $t7 = this instruction's exit PC, $t9 = the cycle accumulator; exit when
    // $t9 >= limit. The check branches are backpatched to one shared exit.
    int check_slots[JIT_BLOCK_MAX];
    int n_checks;
} EmitCtx;

static void emit_init(EmitCtx *e, JitCtx *j) {
    e->ctx = j;
    e->start = (uint32_t *)(j->code_cache + j->code_used);
    e->ptr = e->start;
    e->blk_ins = 0;
    e->n_checks = 0;
}

static void emit_word(EmitCtx *e, uint32_t mips_insn) {
    *e->ptr++ = mips_insn;
}

// MIPS instruction encoders (MIPS32, little-endian on PSP)
// Format: op rs rt rd shamt funct (R-type)
//         op rs rt imm            (I-type)
//         op target               (J-type)

// R-type: add, addu, sub, subu, and, or, xor, nor, sll, srl, sra, slt, sltu
#define MIPS_R(op,rs,rt,rd,sh,fu) ((((op)<<26)|((rs)<<21)|((rt)<<16)|((rd)<<11)|((sh)<<6)|(fu)))
// I-type: addi, addiu, andi, ori, xori, lui, lw, sw, lhu, sh, lb, sb, beq, bne, lui
#define MIPS_I(op,rs,rt,imm) ((((op)<<26)|((rs)<<21)|((rt)<<16)|((imm)&0xFFFF)))
// J-type: j, jal
#define MIPS_J(op,target) ((((op)<<26)|(((target)>>2)&0x3FFFFFF)))

// Common MIPS registers
#define R_ZERO  0
#define R_AT    1   // assembler temp (we use as scratch)
#define R_V0    2   // return value / temp
#define R_V1    3
#define R_A0    4   // argument 0
#define R_A1    5
#define R_A2    6
#define R_A3    7
#define R_T0    8   // ARM r8
#define R_T1    9   // ARM r9
#define R_T2    10  // ARM r10
#define R_T3    11  // ARM r11
#define R_T4    12  // ARM r12
#define R_T5    13  // temp
#define R_T6    14  // ARM r14 (LR)
#define R_T7    15
#define R_S0    16  // ARM r0
#define R_S1    17  // ARM r1
#define R_S2    18  // ARM r2
#define R_S3    19  // ARM r3
#define R_S4    20  // ARM r4
#define R_S5    21  // ARM r5
#define R_S6    22  // ARM r6
#define R_S7    23  // ARM r7
#define R_T8    24  // ARM r15 (PC) — special, kept in temp
#define R_T9    25
#define R_SP    29
#define R_FP    30
#define R_RA    31

// Map ARM register index to MIPS register
static int arm_reg_map[16] = {
    R_S0, R_S1, R_S2, R_S3, R_S4, R_S5, R_S6, R_S7,  // r0-r7
    R_T0, R_T1, R_T2, R_T3, R_T4, R_T5, R_T6, R_T7   // r8-r15
};

// MIPS instruction functions
static void mips_nop(EmitCtx *e) { emit_word(e, 0); }

// addu rd, rs, rt  (no overflow trap)
static void mips_addu(EmitCtx *e, int rd, int rs, int rt) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x21));
}
// subu rd, rs, rt
static void mips_subu(EmitCtx *e, int rd, int rs, int rt) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x23));
}
// and rd, rs, rt
static void mips_and(EmitCtx *e, int rd, int rs, int rt) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x24));
}
// or rd, rs, rt
static void mips_or(EmitCtx *e, int rd, int rs, int rt) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x25));
}
// xor rd, rs, rt
static void mips_xor(EmitCtx *e, int rd, int rs, int rt) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x26));
}
// nor rd, rs, rt
static void mips_nor(EmitCtx *e, int rd, int rs, int rt) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x27));
}
// sll rd, rt, shamt  (logical shift left)
static void mips_sll(EmitCtx *e, int rd, int rt, int sh) {
    emit_word(e, MIPS_R(0, 0, rt, rd, sh, 0x00));
}
// srl rd, rt, shamt  (logical shift right)
static void mips_srl(EmitCtx *e, int rd, int rt, int sh) {
    emit_word(e, MIPS_R(0, 0, rt, rd, sh, 0x02));
}
// sra rd, rt, shamt  (arithmetic shift right)
static void mips_sra(EmitCtx *e, int rd, int rt, int sh) {
    emit_word(e, MIPS_R(0, 0, rt, rd, sh, 0x03));
}
// sllv rd, rt, rs  (variable shift left)
static void mips_sllv(EmitCtx *e, int rd, int rt, int rs) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x04));
}
// srlv rd, rt, rs
static void mips_srlv(EmitCtx *e, int rd, int rt, int rs) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x06));
}
// srav rd, rt, rs
static void mips_srav(EmitCtx *e, int rd, int rt, int rs) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x07));
}
// slt rd, rs, rt  (set less than, signed)
static void mips_slt(EmitCtx *e, int rd, int rs, int rt) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x2A));
}
// sltu rd, rs, rt
static void mips_sltu(EmitCtx *e, int rd, int rs, int rt) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x2B));
}
static void mips_sltiu(EmitCtx *e, int rt, int rs, uint16_t imm) {
    emit_word(e, MIPS_I(0x0B, rs, rt, imm));
}
// addiu rt, rs, imm
static void mips_addiu(EmitCtx *e, int rt, int rs, int16_t imm) {
    emit_word(e, MIPS_I(0x09, rs, rt, imm));
}
// andi rt, rs, imm
static void mips_andi(EmitCtx *e, int rt, int rs, uint16_t imm) {
    emit_word(e, MIPS_I(0x0C, rs, rt, imm));
}
// ori rt, rs, imm
static void mips_ori(EmitCtx *e, int rt, int rs, uint16_t imm) {
    emit_word(e, MIPS_I(0x0D, rs, rt, imm));
}
// xori rt, rs, imm
static void mips_xori(EmitCtx *e, int rt, int rs, uint16_t imm) {
    emit_word(e, MIPS_I(0x0E, rs, rt, imm));
}
// lui rt, imm
static void mips_lui(EmitCtx *e, int rt, uint16_t imm) {
    emit_word(e, MIPS_I(0x0F, 0, rt, imm));
}
// lw rt, off(base)
static void mips_lw(EmitCtx *e, int rt, int base, int16_t off) {
    emit_word(e, MIPS_I(0x23, base, rt, off));
}
// sw rt, off(base)
static void mips_sw(EmitCtx *e, int rt, int base, int16_t off) {
    emit_word(e, MIPS_I(0x2B, base, rt, off));
}
// lhu rt, off(base)
static void mips_lhu(EmitCtx *e, int rt, int base, int16_t off) {
    emit_word(e, MIPS_I(0x25, base, rt, off));
}
// sh rt, off(base)
static void mips_sh(EmitCtx *e, int rt, int base, int16_t off) {
    emit_word(e, MIPS_I(0x29, base, rt, off));
}
// lbu rt, off(base)
static void mips_lbu(EmitCtx *e, int rt, int base, int16_t off) {
    emit_word(e, MIPS_I(0x24, base, rt, off));
}
// sb rt, off(base)
static void mips_sb(EmitCtx *e, int rt, int base, int16_t off) {
    emit_word(e, MIPS_I(0x28, base, rt, off));
}
// beq rs, rt, offset
static void mips_beq(EmitCtx *e, int rs, int rt, int16_t off) {
    emit_word(e, MIPS_I(0x04, rs, rt, off));
}
// bne rs, rt, offset
static void mips_bne(EmitCtx *e, int rs, int rt, int16_t off) {
    emit_word(e, MIPS_I(0x05, rs, rt, off));
}
// j target
static void mips_j(EmitCtx *e, uint32_t target) {
    emit_word(e, ((0x02u << 26) | ((target >> 2) & 0x3FFFFFF)));
}
// jr rs
static void mips_jr(EmitCtx *e, int rs) {
    emit_word(e, MIPS_R(0, rs, 0, 0, 0, 0x08));
}
// jal target
static void mips_jal(EmitCtx *e, uint32_t target) {
    emit_word(e, ((0x03u << 26) | ((target >> 2) & 0x3FFFFFF)));
}
// movz rd, rs, rt (move if zero)
static void mips_movz(EmitCtx *e, int rd, int rs, int rt) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x0A));
}
// movn rd, rs, rt (move if not zero)
static void mips_movn(EmitCtx *e, int rd, int rs, int rt) {
    emit_word(e, MIPS_R(0, rs, rt, rd, 0, 0x0B));
}
// mult rs, rt
static void mips_mult(EmitCtx *e, int rs, int rt) {
    emit_word(e, MIPS_R(0, rs, rt, 0, 0, 0x18));
}
// mflo rd
static void mips_mflo(EmitCtx *e, int rd) {
    emit_word(e, MIPS_R(0, 0, 0, rd, 0, 0x12));
}
// mfhi rd
static void mips_mfhi(EmitCtx *e, int rd) {
    emit_word(e, MIPS_R(0, 0, 0, rd, 0, 0x10));
}

// Load a 32-bit immediate into a MIPS register using lui+ori
static void mips_load32(EmitCtx *e, int reg, uint32_t val) {
    mips_lui(e, reg, (uint16_t)(val >> 16));
    if (val & 0xFFFF)
        mips_ori(e, reg, reg, (uint16_t)(val & 0xFFFF));
}

// v6.42: emit the slice-boundary parity check for the instruction that just
// finished (its cycles are already in $t9). Exit PC = cur_pc (the NEXT
// instruction's address, post-increment). The shared exit is emitted once at
// the end of the block and the branches are backpatched to it.
static void emit_limit_check(EmitCtx *e, uint32_t exit_pc) {
    // $at carries the exit PC: it is DEAD at the tail of every translated
    // instruction (every body that uses it sets it first) and emit_call_save
    // spills/restores it across helper calls. $t7 would NOT survive (the flag
    // helpers and the C helpers clobber it freely). The PC is materialised
    // with a FULL lui+ori pair every time — a bodies may leave ANY value in
    // $at (e.g. MOV rX, #0 emits xor $at, $zero, $zero), so sharing the lui
    // across checks is not safe.
    mips_lui(e, R_AT, (uint16_t)(exit_pc >> 16));
    mips_ori(e, R_AT, R_AT, (uint16_t)(exit_pc & 0xFFFF));
    // continue while $t9 < limit; exit when the accumulator reaches it
    mips_sltu(e, R_V1, R_T9, R_FP);
    int slot = (int)((uint8_t *)e->ptr - (uint8_t *)e->start);
    mips_beq(e, R_V1, R_ZERO, 0);
    mips_nop(e);
    if (e->n_checks < JIT_BLOCK_MAX) e->check_slots[e->n_checks++] = slot;
}

// backpatch every check branch to the shared mid-block exit at `exit_pos`
static void patch_limit_checks(EmitCtx *e, uint32_t *exit_pos) {
    for (int i = 0; i < e->n_checks; i++) {
        uint32_t *branch = (uint32_t *)((uint8_t *)e->start + e->check_slots[i]);
        int32_t off = (int32_t)(exit_pos - (branch + 1));
        *branch = (*branch & 0xFFFF0000u) | ((uint32_t)off & 0xFFFFu);
    }
    e->n_checks = 0;
}

// =============== Block prologue / epilogue ===============
// Register mapping (updated v6):
//   $s0-$s7   → ARM r0-r7
//   $t0-$t4   → ARM r8-r12
//   $t5       → ARM r13 (SP)
//   $t6       → ARM r14 (LR)
//   $t8       → CPSR (flags, loaded/stored each block)
//   $t9       → temp (address computation)
//   $at       → operand2 temp
//   $v0/$v1   → call results / condition checks

static void emit_prologue(EmitCtx *e) {
    // v6.41 ABI FIX: the generated block is called from C (arm_step -> fn(cpu)),
    // so under the MIPS o32 ABI it is a CALLEE and must preserve every
    // register it trashes. It overwrites $s0-$s7 (ARM r0-r7 live there) and
    // $ra (helper jal writes into it). Without saving them the caller's live
    // state (psp-gcc -O3 keeps loop counters in $s regs) and the return
    // address are destroyed: the first LDR/STR block froze the real PSP at
    // emu frame 1. The old host validator never saw this — its mini-MIPS
    // keeps modeled registers pristine across helper calls (mips_interp.c is
    // ABI-honest since v6.41 and reproduces the freeze without this fix).
    mips_addiu(e, R_SP, R_SP, -48);
    for (int i = 0; i < 8; i++) mips_sw(e, R_S0 + i, R_SP, i * 4);
    mips_sw(e, R_RA, R_SP, 32);
    // Load r0-r7 (offsets 0-28)
    for (int i = 0; i < 8; i++)
        mips_lw(e, R_S0 + i, R_A0, i * 4);
    // Load r8-r12 (offsets 32-52)
    for (int i = 0; i < 5; i++)
        mips_lw(e, R_T0 + i, R_A0, (8 + i) * 4);
    // Load r13 (SP, offset 52)
    mips_lw(e, R_T5, R_A0, 13 * 4);
    // Load r14 (LR, offset 56)
    mips_lw(e, R_T6, R_A0, 14 * 4);
    // Load CPSR (offset 64) into $t8 for flag updates
    mips_lw(e, R_T8, R_A0, 64);
    // v6.38: cycle accumulator in $t9 — charged per executed instruction,
    // matching arm_step()/thumb_step() exactly (cond-failed = 1 cycle).
    mips_addiu(e, R_T9, R_ZERO, 0);
    // v6.42: $fp = the slice-boundary limit, passed by the caller in $a1
    // (min(quota remaining, cycles to the next idle-window crossing)). $fp is
    // callee-saved, so it survives the C helper calls. The validator passes
    // 0xC0DE0030 — huge enough to never fire AND equal to its $fp sentinel.
    mips_or(e, R_FP, R_A1, R_ZERO);
}

// Epilogue: store MIPS registers back to ArmCpu struct, update PC.
// v6.38: ncyc < 0 -> return the per-block cycle accumulator ($t9, updated by
// each translated instruction, exact cond-pass/cond-fail parity with the
// interpreter). ncyc >= 0 -> return the static count (used by block-ending
// branch sites). dyn_reg >= 0 stores a REGISTER as PC with ARM/Thumb
// interworking (BX/BLX) instead of a static address. dyn_reg == -2 (v6.42)
// stores $at as the PC — the slice-limit mid-block exit (the exit PC was
// materialised per check site; no interworking — the CPU state is unchanged).
static void emit_epilogue_ex(EmitCtx *e, uint32_t new_pc, int dyn_reg, int ncyc) {
    // Store r0-r7
    for (int i = 0; i < 8; i++)
        mips_sw(e, R_S0 + i, R_A0, i * 4);
    // Store r8-r12
    for (int i = 0; i < 5; i++)
        mips_sw(e, R_T0 + i, R_A0, (8 + i) * 4);
    // Store r13 (SP)
    mips_sw(e, R_T5, R_A0, 13 * 4);
    // Store r14 (LR)
    mips_sw(e, R_T6, R_A0, 14 * 4);
    // v6.41: the CPSR store moved BELOW the dyn/static exit code — the BX
    // interworking updates $t8 (T bit), and the old pre-store wrote the
    // PRE-update CPSR, so every Thumb->ARM BX kept T=1 (the ARM7 UND hang).
    if (ncyc < 0) {
        mips_or(e, R_V0, R_T9, R_ZERO);             // cycles from the accumulator
    } else {
        if (ncyc < 1) ncyc = 1;
        if (ncyc > 32000) ncyc = 32000;
        mips_addiu(e, R_V0, R_ZERO, (int16_t)ncyc);
    }
    if (dyn_reg == -2) {
        // v6.42: slice-limit exit — PC was materialised into $at per check site
        mips_sw(e, R_AT, R_A0, 15 * 4);
    } else if (dyn_reg >= 0) {
        // BX/BLX reg: target = Rm. Interworking mirrors the interpreter
        // (arm.c BX / thumb_bx): bit0 set -> Thumb, PC = Rm & ~1;
        // bit0 clear -> ARM, PC = Rm & ~3.
        // v6.41 CRITICAL FIX: the old sequence cleared T only on the THUMB
        // path (cpsr &= ~0x20 then |= 0x20 = net zero) and did NOTHING on
        // the ARM path (cpsr &= ~0 = unchanged) — so a BX from Thumb code
        // to ARM code kept T=1 and executed ARM words as Thumb halfwords.
        // The ARM7 died on exactly this (its glue BXes Thumb->ARM into the
        // IPC functions): garbage decode -> jumped into a data table ->
        // UND vector -> frame-1 hang. Now: clear T unconditionally, then
        // set it from bit0.
        int t = dyn_reg;
        mips_andi(e, R_A3, t, 1);                       // A3 = bit0
        mips_sll(e, R_A2, R_A3, 5);                     // A2 = 0x20 (PSR_T) or 0 (new T)
        mips_lui(e, R_A1, 0xFFFF);
        mips_ori(e, R_A1, R_A1, 0xFFDF);                // A1 = 0xFFFFFFDF (~PSR_T)
        mips_and(e, R_T8, R_T8, R_A1);                  // CPSR &= ~T (always)
        mips_or(e, R_T8, R_T8, R_A2);                   // CPSR |= T (if Thumb)
        // v6.38 fix: explicit branch offsets (the previous patch arithmetic
        // pointed the ARM path at the PC store, so the exit PC became the
        // cycle accumulator — the game jumped to garbage on every BX).
        //   b1: beq bit0==0 -> ARM path (srl/sll)
        //   thumb path: PC = Rm & ~1
        //   b2: beq always   -> PC store (past the ARM path)
        // v6.42 CRITICAL FIX: the Thumb path masked the target with
        // `andi $t9, Rm, 0xFFFE` — a 16-BIT immediate — so EVERY Thumb
        // BX/BLX-reg jumped to (target & 0xFFFF): the game derailed both
        // cores within the first attached frame (pc7 walking away as
        // garbage on the real PSP and in the validator alike). srl/sll is
        // a 32-bit mask; branch offsets recomputed for the new layout.
        mips_beq(e, R_A3, R_ZERO, 5); mips_nop(e);      // bit0==0 -> ARM target
        mips_srl(e, R_T9, t, 1);                        // Thumb: PC = Rm & ~1 (32-bit!)
        mips_sll(e, R_T9, R_T9, 1);
        mips_beq(e, R_ZERO, R_ZERO, 3); mips_nop(e);    // jump over the ARM path
        mips_srl(e, R_T9, t, 2);                        // ARM:  PC = Rm & ~3
        mips_sll(e, R_T9, R_T9, 2);
        mips_sw(e, R_T9, R_A0, 15 * 4);
    } else {
        // Store r15 (PC) = new_pc
        mips_load32(e, R_T9, new_pc);
        mips_sw(e, R_T9, R_A0, 15 * 4);
    }
    // v6.41: CPSR store AFTER the exit code — $t8 now holds the final flags
    // including the BX interworking's T-bit update.
    mips_sw(e, R_T8, R_A0, 64);
    // v6.41 ABI FIX: restore what the prologue saved — the caller's $s0-$s7,
    // $ra — and rebalance the stack before returning. This MUST be the last
    // thing the block does (ARM state above was stored via $a0, still valid).
    for (int i = 0; i < 8; i++)
        mips_lw(e, R_S0 + i, R_SP, i * 4);
    mips_lw(e, R_RA, R_SP, 32);
    mips_addiu(e, R_SP, R_SP, 48);
    mips_jr(e, R_RA);
    mips_nop(e);
}

// v6.37-style wrapper: static exit charging the accumulated block cycles.
static void emit_epilogue(EmitCtx *e, uint32_t new_pc) {
    emit_epilogue_ex(e, new_pc, -1, -1);
}

// v6.38: interpreter-parity cycle estimates, mirroring arm_step() and
// thumb_step() exactly for every instruction class the JIT translates.
static int jit_arm_cycles(uint32_t ins) {
    if ((ins >> 28) == 0xF) return 1;                       // NOP space
    switch ((ins >> 25) & 7) {
    case 0: case 1:
        if ((ins & 0x0FFFFFF0) == 0x012FFF10 || (ins & 0x0FFFFFF0) == 0x012FFF30) return 3; // BX/BLX reg
        if ((ins & 0x0FC000F0) == 0x00000090 || (ins & 0x0FC000F0) == 0x00200090) return 3; // MUL/MLA
        if ((ins & 0x0F8000F0) == 0x00800090 || (ins & 0x0F8000F0) == 0x00C00090) return 4; // long mul
        if ((ins & 0x0FB00FF0) == 0x01000090) return 4;                                     // SWP
        if ((ins & 0x0E000090) == 0x00000090 && (ins & 0x60)) return 2;                     // halfword xfer
        if ((ins & 0x0FBF0FFF) == 0x010F0000) return 1;                                     // MRS
        if ((ins & 0x0FB0FFF0) == 0x0120F000 || (ins & 0x0FB0F000) == 0x0320F000) return 1; // MSR
        if (!(ins & (1u << 25)) && (ins & 0x10) && (ins & 0x10u)) return 2;                 // reg-shift operand2
        return 1;                                                                          // DP
    case 2: case 3:
        return ((ins >> 20) & 1) ? 3 : 2;                  // LDR 3 / STR 2
    case 4: {
        int n = 0; for (int i = 0; i < 16; i++) n += (int)((ins >> i) & 1);
        // v6.41 parity fix: the interpreter charges n+4 for LDM{..PC} (the
        // exception-return path) — the old flat n+1 made every ARM function
        // epilogue cheaper than the interpreter, shifting the interleave.
        if (((ins >> 20) & 1) && (ins & 0x8000)) return n + 4;             // LDM{..PC}
        return n + 1;                                      // LDM/STM
    }
    case 5: return 3;                                      // B/BL (ends the block)
    case 6: return 1;                                      // coprocessor
    case 7: return 3;                                      // SWI (ends the block)
    }
    return 1;
}

static int jit_thumb_cycles(uint16_t ins) {
    switch (ins >> 11) {
    case 0: case 1: case 2: return 1;                      // shift by immediate
    case 3: return 1;                                      // add/subtract
    case 4: case 5: case 6: case 7: return 1;              // immediate ops
    case 8: {
        if ((ins & 0x0400) == 0) {                         // ALU ops
            uint32_t op = (ins >> 6) & 15;
            if (op == 2 || op == 3 || op == 7) return 2;   // register shifts
            if (op == 13) return 3;                        // MUL
            return 1;
        }
        uint32_t op = (ins >> 8) & 3;                      // hi-register ops
        if (op == 3) return 3;                             // BX/BLX
        if ((ins & 0x380) == 0x300 && (((ins >> 4) & 8) | (ins & 7)) == 15) return 3; // MOV PC
        if (((ins >> 4) & 8) == 8 && (ins & 0x87) == 0x07 && ((ins >> 3) & 15) == 15) return 3;
        return 1;
    }
    case 9: return 3;                                      // PC-relative load
    case 10: case 11: return 2;                            // register-offset LD/ST
    case 12: case 13: case 14: case 15: return 2;          // imm-offset LD/ST
    case 16: case 17: return 2;                            // halfword LD/ST
    case 18: case 19: return 2;                            // SP-relative LD/ST
    case 20: case 21: return 1;                            // load address
    case 22: case 23: {                                    // v6.41 parity fix
        // 0xB0xx = ADD SP (1 cycle). 0xB4xx = PUSH, 0xB8xx = POP: the
        // interpreter charges n+2 (n+5 for POP{PC}, which falls back anyway).
        // The old flat 1 undercharged every Thumb prologue/epilogue.
        if ((ins & 0xFF00) == 0xB000) return 1;            // ADD SP
        if ((ins & 0x0600) == 0x0400) {                    // PUSH (0xB4xx) / POP (0xB8xx)
            int n = 0; for (int i = 0; i < 9; i++) n += (int)((ins >> i) & 1);
            return n + 2;
        }
        return 1;                                          // anything else in the space
    }
    case 24: case 25: {
        int n = 0; for (int i = 0; i < 8; i++) n += (int)((ins >> i) & 1);
        return n + 1;                                      // LDM/STM
    }
    case 26: case 27: return 3;                            // cond branch (ends the block)
    case 28: return 3;                                     // B (ends the block)
    default: return 3;                                     // BL halves (end the block)
    }
}

// =============== ARM instruction translators ===============

// Emit a conditional check: if the ARM condition code doesn't pass,
// branch over the instruction body. v6.37: reads CPSR from $t8 (the
// register copy updated in-block by flag writers) — the old code loaded
// CPSR from memory and saw stale flags after CMP inside the same block.
// Returns the offset of the branch for backpatching.
// For AL (0xE = always) nothing is emitted.
static int emit_cond_check(EmitCtx *e, uint32_t cond) {
    if (cond == 0xE) return -1;  // AL: always execute, no check needed

    uint32_t *cpsr = NULL; (void)cpsr;   // CPSR lives in $t8 for the whole block
#define CPSR_REG R_T8
    int branch_slot = -1;

    switch (cond) {
    case 0x0: // EQ: Z=1
        mips_srl(e, R_V0, R_T8, 30);   mips_andi(e, R_V0, R_V0, 1);
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_beq(e, R_V0, R_ZERO, 0);  mips_nop(e);
        break;
    case 0x1: // NE: Z=0
        mips_srl(e, R_V0, R_T8, 30);   mips_andi(e, R_V0, R_V0, 1);
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_bne(e, R_V0, R_ZERO, 0);  mips_nop(e);
        break;
    case 0x2: // CS: C=1 (bit 29)
        mips_srl(e, R_V0, R_T8, 29);   mips_andi(e, R_V0, R_V0, 1);
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_beq(e, R_V0, R_ZERO, 0);  mips_nop(e);
        break;
    case 0x3: // CC: C=0
        mips_srl(e, R_V0, R_T8, 29);   mips_andi(e, R_V0, R_V0, 1);
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_bne(e, R_V0, R_ZERO, 0);  mips_nop(e);
        break;
    case 0x4: // MI: N=1
        mips_srl(e, R_V0, R_T8, 31);
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_beq(e, R_V0, R_ZERO, 0);  mips_nop(e);
        break;
    case 0x5: // PL: N=0
        mips_srl(e, R_V0, R_T8, 31);
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_bne(e, R_V0, R_ZERO, 0);  mips_nop(e);
        break;
    case 0x6: // VS: V=1 (bit 28)
        mips_srl(e, R_V0, R_T8, 28);   mips_andi(e, R_V0, R_V0, 1);
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_beq(e, R_V0, R_ZERO, 0);  mips_nop(e);
        break;
    case 0x7: // VC: V=0
        mips_srl(e, R_V0, R_T8, 28);   mips_andi(e, R_V0, R_V0, 1);
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_bne(e, R_V0, R_ZERO, 0);  mips_nop(e);
        break;
    case 0x8: // HI: C=1 && Z=0 → need both
        // $v0 = (C && !Z) = C && (Z==0)
        mips_srl(e, R_V0, R_T8, 29);   mips_andi(e, R_V0, R_V0, 1);  // C
        mips_srl(e, R_V1, R_T8, 30);   mips_andi(e, R_V1, R_V1, 1);  // Z
        mips_xori(e, R_V1, R_V1, 1);   // !Z
        mips_and(e, R_V0, R_V0, R_V1);  // C && !Z
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_beq(e, R_V0, R_ZERO, 0);  mips_nop(e);
        break;
    case 0x9: // LS: C=0 || Z=1 → !HI
        mips_srl(e, R_V0, R_T8, 29);   mips_andi(e, R_V0, R_V0, 1);  // C
        mips_srl(e, R_V1, R_T8, 30);   mips_andi(e, R_V1, R_V1, 1);  // Z
        mips_xori(e, R_V0, R_V0, 1);   // !C
        mips_or(e, R_V0, R_V0, R_V1);   // !C || Z
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_beq(e, R_V0, R_ZERO, 0);  mips_nop(e);
        break;
    case 0xA: // GE: N=V → N bit31 == V bit28
        mips_srl(e, R_V0, R_T8, 31);   // N
        mips_srl(e, R_V1, R_T8, 28);   mips_andi(e, R_V1, R_V1, 1); // V
        // If N==V, condition passes. Use XOR: if N^V==0, pass.
        mips_xor(e, R_V0, R_V0, R_V1);
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_bne(e, R_V0, R_ZERO, 0);  // skip if N!=V
        mips_nop(e);
        break;
    case 0xB: // LT: N!=V
        mips_srl(e, R_V0, R_T8, 31);
        mips_srl(e, R_V1, R_T8, 28);   mips_andi(e, R_V1, R_V1, 1);
        mips_xor(e, R_V0, R_V0, R_V1);
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_beq(e, R_V0, R_ZERO, 0);  // skip if N==V
        mips_nop(e);
        break;
    case 0xC: // GT: Z=0 && N=V → !Z && (N==V)
        mips_srl(e, R_V0, R_T8, 31);   // N
        mips_srl(e, R_V1, R_T8, 28);   mips_andi(e, R_V1, R_V1, 1); // V
        mips_xor(e, R_V0, R_V0, R_V1); // N^V (0 if equal)
        mips_srl(e, R_V1, R_T8, 30);   mips_andi(e, R_V1, R_V1, 1); // Z
        mips_or(e, R_V0, R_V0, R_V1);  // (N!=V) || Z → fail
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_bne(e, R_V0, R_ZERO, 0);  // skip if (N!=V || Z)
        mips_nop(e);
        break;
    case 0xD: // LE: Z=1 || N!=V → !GT
        mips_srl(e, R_V0, R_T8, 31);   // N
        mips_srl(e, R_V1, R_T8, 28);   mips_andi(e, R_V1, R_V1, 1); // V
        mips_xor(e, R_V0, R_V0, R_V1); // N^V (0 if equal)
        mips_srl(e, R_V1, R_T8, 30);   mips_andi(e, R_V1, R_V1, 1); // Z
        mips_or(e, R_V0, R_V0, R_V1);  // (N!=V) || Z → pass
        branch_slot = (uint8_t *)e->ptr - (uint8_t *)e->start;
        mips_beq(e, R_V0, R_ZERO, 0);  // skip if !(Z || N!=V)
        mips_nop(e);
        break;
    default:
        return -2;
    }

    return branch_slot;
}

// Patch the conditional branch to skip to the current position.
// v6.37: correct MIPS branch-offset semantics. The offset field counts WORDS
// relative to the instruction AFTER the branch (PC_branch + 4).
static void patch_cond_skip(EmitCtx *e, int branch_slot) {
    if (branch_slot < 0) return;
    uint32_t *branch = (uint32_t *)((uint8_t *)e->start + branch_slot);
    int32_t offset = (int32_t)(e->ptr - (branch + 1));      // words from delay slot
    *branch = (*branch & 0xFFFF0000u) | ((uint32_t)offset & 0xFFFFu);
}

// Load an ARM immediate operand2 value into $at.
// ARM imm: 8-bit value rotated right by rot*2.
static void emit_arm_imm(EmitCtx *e, uint32_t ins) {
    uint32_t imm = ins & 0xFF;
    uint32_t rot = (ins >> 8) & 0xF;
    if (rot == 0) {
        // No rotation — just load the 8-bit value
        if (imm == 0) {
            // xor $at, $zero, $zero
            mips_xor(e, R_AT, R_ZERO, R_ZERO);
        } else if (imm <= 0xFFFF) {
            mips_ori(e, R_AT, R_ZERO, imm);
        } else {
            mips_lui(e, R_AT, 0);
            mips_ori(e, R_AT, R_AT, imm);
        }
    } else {
        // Rotated immediate — compute at compile time and load
        uint32_t val = (imm >> (rot * 2)) | (imm << (32 - rot * 2));
        if (rot * 2 >= 32) val = imm; // guard
        mips_load32(e, R_AT, val);
    }
}

// =============== flag helpers (v6.37) ===============
// CPSR lives in $t8 for the whole block. N=bit31, Z=bit30, C=bit29, V=bit28.
// These helpers use $v0/$v1/$t7/$a3 as scratch (never $s*, $t5/$t6 = SP/LR).

// N/Z from result register.
static void emit_set_nz(EmitCtx *e, int result_reg) {
    mips_lui(e, R_V0, 0x3FFF);
    mips_ori(e, R_V0, R_V0, 0xFFFF);          // 0x3FFFFFFF: clear N,Z
    mips_and(e, R_T8, R_T8, R_V0);
    mips_srl(e, R_V0, result_reg, 31);
    mips_sll(e, R_V0, R_V0, 31);
    mips_or(e, R_T8, R_T8, R_V0);             // N
    mips_sltu(e, R_V0, R_ZERO, result_reg);   // 1 if result != 0
    mips_xori(e, R_V0, R_V0, 1);              // Z
    mips_sll(e, R_V0, R_V0, 30);
    mips_or(e, R_T8, R_T8, R_V0);             // Z
}

// OR a C(0/1)/V(0/1) pair into $t8. c_reg/v_reg hold boolean 0/1.
static void emit_pack_cv(EmitCtx *e, int c_reg, int v_reg) {
    mips_sll(e, c_reg, c_reg, 29);
    mips_sll(e, v_reg, v_reg, 28);
    mips_or(e, c_reg, c_reg, v_reg);
    mips_lui(e, v_reg, 0xCFFF);
    mips_ori(e, v_reg, v_reg, 0xFFFF);        // 0xCFFFFFFF: clear C,V
    mips_and(e, R_T8, R_T8, v_reg);
    mips_or(e, R_T8, R_T8, c_reg);
}

// ADD-type carry/overflow: C = carry out of a+b(+c), V = signed overflow.
// Result must already be in result_reg; a_reg/b_reg are the raw operands.
static void emit_add_flags(EmitCtx *e, int with_flags, int result_reg, int a_reg, int b_reg, int has_cin) {
    // v6.39: a_reg MUST already be a saved copy (R_A3) when the caller wrote
    // the sum into result_reg before calling (adds r0, r0, r1 pattern).
    // Scratch regs here: R_V0 (C), R_V1, R_T7, R_A2 — never R_T9 (cycles)!
    if (has_cin) {
        mips_srl(e, R_V1, R_T8, 29);  mips_andi(e, R_V1, R_V1, 1);   // c_in
        mips_addu(e, R_T7, a_reg, b_reg);                             // t0 = a+b
        mips_sltu(e, R_V0, R_T7, a_reg);                              // c1
        mips_addu(e, R_A2, R_T7, R_V1);                               // r = t0 + cin
        mips_sltu(e, R_V1, R_A2, R_T7);                               // c2
        mips_or(e, R_V0, R_V0, R_V1);                                 // C = c1|c2
        if (with_flags) {
            mips_xor(e, R_V1, a_reg, b_reg);
            mips_nor(e, R_V1, R_V1, R_ZERO);                          // ~(a^b)
            mips_xor(e, R_T7, a_reg, R_A2);                           // a^r
            mips_and(e, R_V1, R_V1, R_T7);
            mips_srl(e, R_V1, R_V1, 31);                              // V
            emit_pack_cv(e, R_V0, R_V1);
        }
        if (result_reg != R_A2) { mips_or(e, result_reg, R_A2, R_ZERO); }
    } else {
        mips_sltu(e, R_V0, result_reg, a_reg);                        // C = (r < a_saved)
        if (with_flags) {
            mips_xor(e, R_V1, a_reg, b_reg);
            mips_nor(e, R_V1, R_V1, R_ZERO);                          // ~(a^b)
            mips_xor(e, R_T7, a_reg, result_reg);                     // a^r
            mips_and(e, R_V1, R_V1, R_T7);
            mips_srl(e, R_V1, R_V1, 31);                              // V
            emit_pack_cv(e, R_V0, R_V1);
        }
    }
}

static void emit_sub_flags(EmitCtx *e, int with_flags, int result_reg, int a_reg, int b_reg) {
    // v6.39: a_reg must be the saved copy of the subtrahend (R_A3) when the
    // caller already computed the result (subs r0, r0, r1 pattern).
    mips_sltu(e, R_V0, a_reg, b_reg);                                 // borrow
    mips_xori(e, R_V0, R_V0, 1);                                      // C = !borrow
    if (!with_flags) return;
    mips_xor(e, R_V1, a_reg, b_reg);
    mips_xor(e, R_T7, a_reg, result_reg);
    mips_and(e, R_V1, R_V1, R_T7);
    mips_srl(e, R_V1, R_V1, 31);                                      // V
    emit_pack_cv(e, R_V0, R_V1);
}

// SBC: result = a - b - (1 - C). C = !borrow_out with 33-bit precision.
// Reads a_reg before writing result_reg, so a_reg may equal result_reg.
static void emit_sbc(EmitCtx *e, int with_flags, int result_reg, int a_reg, int b_reg) {
    mips_or(e, R_A3, a_reg, R_ZERO);                             // v6.39: a_saved
    mips_srl(e, R_V1, R_T8, 29);  mips_andi(e, R_V1, R_V1, 1);
    mips_xori(e, R_V1, R_V1, 1);                                 // borrow_in = 1-C
    mips_subu(e, R_T7, R_A3, b_reg);
    mips_subu(e, R_A2, R_T7, R_V1);                              // r = a - b - borrow
    if (!with_flags) { if (result_reg != R_A2) mips_or(e, result_reg, R_A2, R_ZERO); return; }
    mips_addu(e, R_V1, b_reg, R_V1);                             // t = b + borrow
    mips_sltu(e, R_V0, R_V1, b_reg);                             // t wrapped
    mips_sltu(e, R_T7, R_A3, R_V1);                              // v6.41: was R_T9 — the cycle accumulator!
    mips_or(e, R_V0, R_V0, R_T7);                                // borrow_out
    mips_xori(e, R_V0, R_V0, 1);                                 // C = !borrow_out
    mips_xor(e, R_V1, R_A3, b_reg);                              // v6.41 FIX: V for SUB-family is
    mips_xor(e, R_T7, R_A3, R_A2);                               //   ((a^b) & (a^r)) >> 31 — the old
    mips_and(e, R_V1, R_V1, R_T7);                               //   ~(a^b) here was the ADD formula
    mips_srl(e, R_V1, R_V1, 31);                                 // V
    emit_pack_cv(e, R_V0, R_V1);
    if (result_reg != R_A2) mips_or(e, result_reg, R_A2, R_ZERO);
}

// RSC: result = b - a - (1 - C). a_reg read before the result write.
static void emit_rsc(EmitCtx *e, int with_flags, int result_reg, int a_reg, int b_reg) {
    mips_or(e, R_A3, a_reg, R_ZERO);                             // v6.39: a_saved
    mips_srl(e, R_V1, R_T8, 29);  mips_andi(e, R_V1, R_V1, 1);
    mips_xori(e, R_V1, R_V1, 1);                                 // borrow_in = 1-C
    mips_subu(e, R_T7, b_reg, R_A3);
    mips_subu(e, R_A2, R_T7, R_V1);                              // r = b - a - borrow
    if (!with_flags) { if (result_reg != R_A2) mips_or(e, result_reg, R_A2, R_ZERO); return; }
    mips_addu(e, R_V1, R_A3, R_V1);                              // t = a + borrow
    mips_sltu(e, R_V0, R_V1, R_A3);
    mips_sltu(e, R_T7, b_reg, R_V1);                             // v6.41: was R_T9 — the cycle accumulator!
    mips_or(e, R_V0, R_V0, R_T7);
    mips_xori(e, R_V0, R_V0, 1);                                 // C = !borrow_out
    mips_xor(e, R_V1, b_reg, R_A3);                              // v6.41 FIX: V for SUB-family (RSC = b-a-borrow):
    mips_xor(e, R_T7, b_reg, R_A2);                              //   ((b^a) & (b^r)) >> 31 — the old
    mips_and(e, R_V1, R_V1, R_T7);                               //   ~(b^a) was the ADD formula
    mips_srl(e, R_V1, R_V1, 31);                                 // V
    emit_pack_cv(e, R_V0, R_V1);
    if (result_reg != R_A2) mips_or(e, result_reg, R_A2, R_ZERO);
}

// C flag for an immediate-rotated operand2 (logical ops): bit31 of op2,
// or the previous C when rot==0. Expects emit_arm_imm() to have filled $at.
static void emit_imm_shift_carry(EmitCtx *e, uint32_t ins) {
    uint32_t rot = (ins >> 8) & 0xF;
    if (rot) mips_srl(e, R_V0, R_AT, 31);
    else     { mips_srl(e, R_V0, R_T8, 29); mips_andi(e, R_V0, R_V0, 1); }
    mips_sll(e, R_V0, R_V0, 29);
    mips_lui(e, R_V1, 0xDFFF);
    mips_ori(e, R_V1, R_V1, 0xFFFF);          // 0xDFFFFFFF: clear C only (bit 29)
    mips_and(e, R_T8, R_T8, R_V1);
    mips_or(e, R_T8, R_T8, R_V0);
}

// C flag pack for register-operand immediate shifts (logical S ops).
static void emit_pack_c_only(EmitCtx *e) {
    mips_sll(e, R_V0, R_V0, 29);
    mips_lui(e, R_V1, 0xDFFF);
    mips_ori(e, R_V1, R_V1, 0xFFFF);
    mips_and(e, R_T8, R_T8, R_V1);
    mips_or(e, R_T8, R_T8, R_V0);
}

// Shifter carry for a register operand with an immediate shift amount.
static void emit_reg_imm_shift_carry(EmitCtx *e, uint32_t ins) {
    uint32_t shift_type = (ins >> 5) & 3;
    uint32_t shift_amt = (ins >> 7) & 0x1F;
    int rm_m = arm_reg_map[ins & 0xF];
    switch (shift_type) {
    case 0: // LSL #n (n>0): C = bit(32-n); n==0: C unchanged
        if (!shift_amt) return;
        mips_srl(e, R_V0, rm_m, 32 - shift_amt);
        break;
    case 1: // LSR #n: C = bit(n-1); #0 means 32 -> bit31
        mips_srl(e, R_V0, rm_m, shift_amt ? shift_amt - 1 : 31);
        break;
    case 2: // ASR #n: C = bit(n-1); #0 means 32 -> bit31
        mips_srl(e, R_V0, rm_m, shift_amt ? shift_amt - 1 : 31);
        break;
    default: // ROR #n: C = bit(n-1); #0 = RRX: C = bit0
        if (shift_amt) mips_srl(e, R_V0, rm_m, shift_amt - 1);
        else           mips_srl(e, R_V0, rm_m, 0);
        break;
    }
    mips_andi(e, R_V0, R_V0, 1);
    emit_pack_c_only(e);
}

// Translate a data-processing instruction.
// Returns 1 if block ends, 0 otherwise, -1 if can't handle.
static int translate_arm_dp(EmitCtx *e, uint32_t ins, uint32_t cur_pc) {
    uint32_t op = (ins >> 21) & 0xF;
    uint32_t S = (ins >> 20) & 1;
    uint32_t rn = (ins >> 16) & 0xF;
    uint32_t rd = (ins >> 12) & 0xF;
    uint32_t imm_flag = (ins >> 25) & 1;

    // Don't handle PC as operand — fall back
    if (rd == 15 || rn == 15) return -1;
    // TST/TEQ/CMP/CMN with S=0 are unallocated encodings: the interpreter
    // executes them as NOP (no flags) — match that exactly.
    if (op >= 8 && op <= 11 && !S) return 0;

    uint32_t rot = (ins >> 8) & 0xF;
    uint32_t reg_shift = 0;
    if (!imm_flag) {
        reg_shift = (ins >> 4) & 1;
        uint32_t shift_type = (ins >> 5) & 3;
        if (reg_shift && shift_type == 3) return -1;   // ROR by register
        if (reg_shift && S) return -1;                 // reg-shifted + flags: rare, interpreter
    }

    // Load operand2 into $at
    if (imm_flag) {
        emit_arm_imm(e, ins);
    } else {
        uint32_t rm = ins & 0xF;
        uint32_t shift_type = (ins >> 5) & 3;
        uint32_t shift_amt = (ins >> 7) & 0x1F;
        if (rm == 15) return -1;
        int rm_mips = arm_reg_map[rm];
        if (reg_shift) {
            // Register-shifted operand2: shift by Rs (bottom byte)
            uint32_t rs = (ins >> 8) & 0xF;
            if (rs == 15) return -1;
            int rs_mips = arm_reg_map[rs];
            mips_andi(e, R_V1, rs_mips, 0xFF);
            switch (shift_type) {
            case 0: // LSL by register: amt==0 unchanged; amt>=32 -> 0
                // v6.38: the amt>=32 exit branch was off by one word and
                // swallowed the instruction's result write (flagtest missed
                // it because its shift-amount register was always 0).
                mips_sltiu(e, R_V0, R_V1, 32);
                mips_bne(e, R_V0, R_ZERO, 4); mips_nop(e);
                mips_xor(e, R_AT, R_ZERO, R_ZERO);
                mips_beq(e, R_ZERO, R_ZERO, 2); mips_nop(e);
                mips_sllv(e, R_AT, rm_mips, R_V1);
                break;
            case 1: // LSR by register: amt==0 unchanged (ARM reg-shift rule); amt>=32 -> 0
                mips_sltiu(e, R_V0, R_V1, 32);
                mips_bne(e, R_V0, R_ZERO, 4); mips_nop(e);
                mips_xor(e, R_AT, R_ZERO, R_ZERO);
                mips_beq(e, R_ZERO, R_ZERO, 2); mips_nop(e);
                mips_srlv(e, R_AT, rm_mips, R_V1);
                break;
            case 2: // ASR by register: amt==0 unchanged; amt>=32 sign-replicate
                mips_sltiu(e, R_V0, R_V1, 32);
                mips_bne(e, R_V0, R_ZERO, 5); mips_nop(e);
                mips_srl(e, R_T7, rm_mips, 31);
                mips_subu(e, R_AT, R_ZERO, R_T7);
                mips_beq(e, R_ZERO, R_ZERO, 3); mips_nop(e);
                mips_srav(e, R_AT, rm_mips, R_V1);
                mips_nop(e);
                break;
            default:
                return -1;
            }
        } else if (shift_amt == 0 && shift_type == 0) {
            mips_or(e, R_AT, rm_mips, R_ZERO);
            // v6.41 FIX: LSL #0 means NO shift — the shifter carry-out is the
            // OLD C, and the logical-ops flag path below (emit_pack_c_only)
            // always packs $a2 into CPSR.C. Nothing captured it here before,
            // so a stale $a2 corrupted the C flag (flagtest: ORRS r?,r?,r12
            // lsl #0 with C=1 cleared C). Capture the old C from $t8.
            if (S) { mips_srl(e, R_A2, R_T8, 29); mips_andi(e, R_A2, R_A2, 1); }
        } else {
            mips_or(e, R_AT, rm_mips, R_ZERO);
            switch (shift_type) {
            case 0: mips_sll(e, R_AT, R_AT, shift_amt); break;   // LSL #0 = no shift
            case 1: // LSR #imm — #0 means shift by 32 -> 0
                if (shift_amt) mips_srl(e, R_AT, R_AT, shift_amt);
                else mips_xor(e, R_AT, R_ZERO, R_ZERO);
                break;
            case 2: // ASR #imm — #0 means shift by 32 -> sign fill
                if (shift_amt) mips_sra(e, R_AT, R_AT, shift_amt);
                else { mips_srl(e, R_V1, R_AT, 31); mips_subu(e, R_AT, R_ZERO, R_V1); }
                break;
            case 3: // ROR #imm or RRX
                if (shift_amt == 0) return -1;  // RRX — interpreter
                mips_srl(e, R_V1, R_AT, shift_amt);
                mips_sll(e, R_AT, R_AT, 32 - shift_amt);
                mips_or(e, R_AT, R_AT, R_V1);
                break;
            }
            // v6.39: capture the shifter carry-out BEFORE the result write —
            // for MOVS r3, r3, lsl #2 (Rd==Rm) the result write would clobber
            // Rm and the C flag would come from the shifted value.
            if (S) {
                switch (shift_type) {
                case 0: if (shift_amt) { mips_srl(e, R_A2, rm_mips, 32 - shift_amt); mips_andi(e, R_A2, R_A2, 1); } else mips_or(e, R_A2, R_V0, R_ZERO); break;
                case 1: mips_srl(e, R_A2, rm_mips, shift_amt ? shift_amt - 1 : 31); mips_andi(e, R_A2, R_A2, 1); break;
                case 2: mips_srl(e, R_A2, rm_mips, shift_amt ? shift_amt - 1 : 31); mips_andi(e, R_A2, R_A2, 1); break;
                default: if (shift_amt) { mips_srl(e, R_A2, rm_mips, shift_amt - 1); mips_andi(e, R_A2, R_A2, 1); } else { mips_srl(e, R_A2, rm_mips, 0); mips_andi(e, R_A2, R_A2, 1); } break;
                }
            }
        }
    }
    int rd_mips = arm_reg_map[rd];
    int rn_mips = arm_reg_map[rn];

    // CMP/CMN/TST/TEQ: test only (no writeback to rd, but update flags)
    int is_test = (op >= 0x8 && op <= 0xB);
    // v6.41 FIX: the result of test ops used to live in $v1 — but
    // emit_add_flags/emit_sub_flags use $v1 as their own temp (a^b) and
    // destroyed the result before computing V (flagtest: CMN r1,#imm set a
    // bogus V). $a3 is untouched in the test-op flag paths, so the result
    // lives there now.
    int result_reg = is_test ? R_A3 : rd_mips;
    // v6.39: for SUB/ADD (and RSB's b operand) the result lands in rd BEFORE
    // the flags helpers run; when Rd==Rn the operand must be snapshotted first.
    int a_saved = 0;   // 1 -> rn snapshotted into $a3
    if (!is_test && S && rd == rn && (op == 0x2 || op == 0x4)) {
        mips_or(e, R_A3, rn_mips, R_ZERO);
        a_saved = 1;
    }
    int b_saved = 0;   // 1 -> rn snapshotted into $a2 (RSB with Rd==Rn)
    if (!is_test && S && rd == rn && op == 0x3) {
        mips_or(e, R_A2, rn_mips, R_ZERO);
        b_saved = 1;
    }

    switch (op) {
    case 0x0: mips_and(e, result_reg, rn_mips, R_AT); break;       // AND/TST
    case 0x1: mips_xor(e, result_reg, rn_mips, R_AT); break;       // EOR/TEQ
    case 0x2: mips_subu(e, result_reg, rn_mips, R_AT); break;      // SUB/CMP
    case 0x3: mips_subu(e, result_reg, R_AT, rn_mips); break;      // RSB
    case 0x4: mips_addu(e, result_reg, rn_mips, R_AT); break;      // ADD
    case 0xC: mips_or(e, result_reg, rn_mips, R_AT); break;        // ORR
    case 0xD: mips_or(e, result_reg, R_AT, R_ZERO); break;         // MOV
    case 0xE: mips_nor(e, R_T7, R_ZERO, R_AT); mips_and(e, result_reg, rn_mips, R_T7); break; // BIC
    case 0xF: mips_nor(e, result_reg, R_ZERO, R_AT); break;        // MVN
    case 0x8: mips_and(e, result_reg, rn_mips, R_AT); break;   // TST
    case 0x9: mips_xor(e, result_reg, rn_mips, R_AT); break;   // TEQ
    case 0xA: mips_subu(e, result_reg, rn_mips, R_AT); break;  // CMP
    case 0xB: mips_addu(e, result_reg, rn_mips, R_AT); break;  // CMN
    case 0x5: // ADC: Rd = Rn + op2 + C
        emit_add_flags(e, (int)S, result_reg, rn_mips, R_AT, 1);
        break;
    case 0x6: // SBC
        emit_sbc(e, (int)S, result_reg, rn_mips, R_AT);
        break;
    case 0x7: // RSC
        emit_rsc(e, (int)S, result_reg, rn_mips, R_AT);
        break;
    default: return -1;
    }

    // Flags
    if (S || is_test) {
        if (op == 0x2 || op == 0xA) {                 // SUB / CMP
            emit_set_nz(e, result_reg);
            emit_sub_flags(e, 1, result_reg, a_saved ? R_A3 : rn_mips, R_AT);
        } else if (op == 0x3 || op == 0xB) {          // RSB / CMN
            emit_set_nz(e, result_reg);
            if (op == 0xB) emit_add_flags(e, 1, result_reg, rn_mips, R_AT, 0);
            else emit_sub_flags(e, 1, result_reg, R_AT, b_saved ? R_A2 : rn_mips);  // RSB: r = op2 - rn
        } else if (op == 0x4) {                        // ADD (S)
            emit_set_nz(e, result_reg);
            emit_add_flags(e, 1, result_reg, a_saved ? R_A3 : rn_mips, R_AT, 0);
        } else if (op == 0x5) {                        // ADC (S): C/V already set
            emit_set_nz(e, result_reg);
        } else if (op == 0x6) {                        // SBC (S): C/V already set
            emit_set_nz(e, result_reg);
        } else if (op == 0x7) {                        // RSC (S): C/V already set
            emit_set_nz(e, result_reg);
        } else {                                       // logical: AND/EOR/ORR/MOV/BIC/MVN/TST/TEQ
            emit_set_nz(e, result_reg);
            if (imm_flag) emit_imm_shift_carry(e, ins);
            else { mips_or(e, R_V0, R_A2, R_ZERO); emit_pack_c_only(e); }  // v6.39: carry captured before the result write
        }
    }

    (void)cur_pc;
    return 0;
}


// =============== C helpers for load/store ===============
// These are called from JIT-compiled MIPS code via jal.
// $a0 = cpu pointer, $a1 = address, $a2 = value (for stores).
// Return value in $v0 (for loads).

// v6.37: MIPS jal can only target 4-byte-aligned addresses. Force alignment
// on every helper — an unaligned helper made the JIT jump to addr & ~3 and
// execute garbage (this alone broke every compiled block on the PSP).
#define JIT_HELPER __attribute__((aligned(16), noinline))
JIT_HELPER uint32_t jit_helper_r32(ArmCpu *c, uint32_t addr) {
    // v6.37: match the interpreter's rot_load32 — ARM LDR rotates unaligned
    // word accesses instead of faulting.
    if (addr & 3) {
        uint32_t v = c->bus.r32(c->bus.ctx, addr & ~3u);
        unsigned s = (addr & 3) * 8;
        return s ? ((v >> s) | (v << (32 - s))) : v;
    }
    return c->bus.r32(c->bus.ctx, addr);
}
JIT_HELPER uint8_t jit_helper_r8(ArmCpu *c, uint32_t addr) {
    return c->bus.r8(c->bus.ctx, addr);
}
JIT_HELPER void jit_helper_w32(ArmCpu *c, uint32_t addr, uint32_t val) {
    // v6.42: the interpreter aligns word stores (WR32(c, addr & ~3u, v)) —
    // an unaligned STR wrote different bytes through the JIT. This also
    // fixes STM/LDM/PUSH with a temporarily unaligned base, which the
    // interpreter always walked from `start & ~3`.
    c->bus.w32(c->bus.ctx, addr & ~3u, val);
}
JIT_HELPER void jit_helper_w8(ArmCpu *c, uint32_t addr, uint8_t val) {
    c->bus.w8(c->bus.ctx, addr, val);
}
JIT_HELPER uint16_t jit_helper_r16(ArmCpu *c, uint32_t addr) {
    // v6.42: the interpreter masks halfword addresses (RD16(c, addr & ~1u));
    // match that so an unaligned LDRH reads the same bytes.
    return c->bus.r16(c->bus.ctx, addr & ~1u);
}
JIT_HELPER void jit_helper_w16(ArmCpu *c, uint32_t addr, uint16_t val) {
    c->bus.w16(c->bus.ctx, addr & ~1u, val);
}
JIT_HELPER int8_t jit_helper_r8s(ArmCpu *c, uint32_t addr) {
    return (int8_t)c->bus.r8(c->bus.ctx, addr);
}
JIT_HELPER int16_t jit_helper_r16s(ArmCpu *c, uint32_t addr) {
    return (int16_t)c->bus.r16(c->bus.ctx, addr & ~1u);   // v6.42: align like RD16
}

// Store the helper function addresses so the JIT can emit jal to them.
static uint32_t helper_addr_r32, helper_addr_r8, helper_addr_w32, helper_addr_w8;
static uint32_t helper_addr_r16, helper_addr_w16, helper_addr_r8s, helper_addr_r16s;
static int helpers_initialized = 0;

static void init_helpers(void) {
    if (helpers_initialized) return;
    helper_addr_r32 = (uint32_t)(uintptr_t)jit_helper_r32;
    helper_addr_r8  = (uint32_t)(uintptr_t)jit_helper_r8;
    helper_addr_w32 = (uint32_t)(uintptr_t)jit_helper_w32;
    helper_addr_w8  = (uint32_t)(uintptr_t)jit_helper_w8;
    helper_addr_r16 = (uint32_t)(uintptr_t)jit_helper_r16;
    helper_addr_w16 = (uint32_t)(uintptr_t)jit_helper_w16;
    helper_addr_r8s  = (uint32_t)(uintptr_t)jit_helper_r8s;
    helper_addr_r16s = (uint32_t)(uintptr_t)jit_helper_r16s;
    helpers_initialized = 1;
}

// Emit a jal to a C function at the given address.
// IMPORTANT: MIPS C functions clobber caller-saved registers ($t0-$t9, $at,
// $v0-$v1). We must save $t5 (SP), $t6 (LR), $t8 (CPSR) before each call
// and restore them after, otherwise the ARM state gets corrupted.
static void emit_call_save(EmitCtx *e) {
    // Save ALL caller-saved registers that hold ARM state or live temps.
    // $t0-$t9, $at, $v0-$v1 are all clobbered by C calls under the MIPS ABI.
    // v6.41 ABI FIX: $a0 (the ArmCpu pointer) is clobbered too — the helper
    // receives (cpu, addr[, val]) through $a0-$a2 and may reuse the registers
    // freely. Without saving it, the block epilogue stored the ARM state
    // through a corrupted base pointer on the real PSP (invisible on the old
    // host validator, which never clobbered modeled registers).
    mips_addiu(e, R_SP, R_SP, -80);
    mips_sw(e, R_T0, R_SP, 0);
    mips_sw(e, R_T1, R_SP, 4);
    mips_sw(e, R_T2, R_SP, 8);
    mips_sw(e, R_T3, R_SP, 12);
    mips_sw(e, R_T4, R_SP, 16);
    mips_sw(e, R_T5, R_SP, 20);   // ARM SP
    mips_sw(e, R_T6, R_SP, 24);   // ARM LR
    mips_sw(e, R_T8, R_SP, 28);   // ARM CPSR
    mips_sw(e, R_T9, R_SP, 32);
    mips_sw(e, R_AT, R_SP, 36);
    mips_sw(e, R_V0, R_SP, 40);
    mips_sw(e, R_V1, R_SP, 44);
    mips_sw(e, R_A1, R_SP, 48);
    mips_sw(e, R_A2, R_SP, 52);
    mips_sw(e, R_A0, R_SP, 56);   // v6.41: cpu pointer
}
static void emit_call_restore(EmitCtx *e) {
    mips_lw(e, R_T0, R_SP, 0);
    mips_lw(e, R_T1, R_SP, 4);
    mips_lw(e, R_T2, R_SP, 8);
    mips_lw(e, R_T3, R_SP, 12);
    mips_lw(e, R_T4, R_SP, 16);
    mips_lw(e, R_T5, R_SP, 20);   // ARM SP
    mips_lw(e, R_T6, R_SP, 24);   // ARM LR
    mips_lw(e, R_T8, R_SP, 28);   // ARM CPSR
    mips_lw(e, R_T9, R_SP, 32);
    mips_lw(e, R_AT, R_SP, 36);
    mips_lw(e, R_V0, R_SP, 40);
    mips_lw(e, R_V1, R_SP, 44);
    mips_lw(e, R_A1, R_SP, 48);
    mips_lw(e, R_A2, R_SP, 52);
    mips_lw(e, R_A0, R_SP, 56);   // v6.41: cpu pointer
    mips_addiu(e, R_SP, R_SP, 80);
}

static void mips_jal_addr(EmitCtx *e, uint32_t addr) {
    // On MIPS, jal takes a 26-bit immediate (target >> 2).
    // The target must be in the same 256MB region as PC.
    emit_word(e, ((0x03u << 26) | ((addr >> 2) & 0x3FFFFFF)));
}

// Translate a load/store instruction (LDR/STR single word/byte).
// Returns 0 on success, -1 if can't handle.
static int translate_arm_ls(EmitCtx *e, uint32_t ins, uint32_t cur_pc) {
    uint32_t P = (ins >> 24) & 1;  // pre/post index
    uint32_t U = (ins >> 23) & 1;  // add/subtract offset
    uint32_t B = (ins >> 22) & 1;  // byte/word
    uint32_t W = (ins >> 21) & 1;  // writeback
    uint32_t L = (ins >> 20) & 1;  // load/store
    uint32_t rn = (ins >> 16) & 0xF;
    uint32_t rd = (ins >> 12) & 0xF;
    // v6.38 CRITICAL fix: the immediate/register-offset flag was inverted.
    // Bit 25 selects the LDR/STR class: 0 = immediate offset (type 2), 1 =
    // register offset (type 3). The old code translated the REGISTER-offset
    // encodings while treating their shift/Rm fields as a 12-bit immediate,
    // and fell back on every immediate load/store.
    uint32_t is_imm = (((ins >> 25) & 7) == 2);

    // Limitations: no PC, no writeback, no register offset, no halfword
    if (rn == 15 || rd == 15 || W || !is_imm) return -1;
    // Also skip LDRH/STRH (halfword) — those use a different encoding
    if ((ins & 0x0E000090) == 0x00000090) return -1;

    init_helpers();

    uint32_t offset = ins & 0xFFF;
    int rn_mips = arm_reg_map[rn];
    int rd_mips = arm_reg_map[rd];

    // Compute address in $a1
    if (offset == 0) {
        mips_or(e, R_A1, rn_mips, R_ZERO);
    } else if (U) {
        mips_addiu(e, R_A1, rn_mips, (int16_t)offset);
    } else {
        mips_addiu(e, R_A1, rn_mips, -(int16_t)offset);
    }

    // Post-index: use Rn as address, then writeback
    if (!P) {
        mips_or(e, R_A1, rn_mips, R_ZERO);
        // Writeback will be done below after the load/store
    }

    if (L) {
        // LOAD: helper_r32 / helper_r8.
        // v6.38 CRITICAL fix: the call MUST be wrapped in emit_call_save/
        // restore — the helper is a C call and clobbers $t0-$t9/$at/$v*,
        // which hold ARM r8-r12, SP, LR, CPSR and the cycle accumulator.
        // The old unwrapped call destroyed ARM state on every LDR (this is
        // invisible on the host validator, whose mini-MIPS does not clobber,
        // and it is what stalled the game on the real PSP).
        emit_call_save(e);
        if (B) mips_jal_addr(e, helper_addr_r8);
        else   mips_jal_addr(e, helper_addr_r32);
        mips_nop(e);
        mips_or(e, R_A3, R_V0, R_ZERO);   // v6.38: keep the result across the restore
        emit_call_restore(e);
        // v6.42 ORDER FIX: the interpreter writes the base back BEFORE the
        // loaded value (arm.c case 2/3: `if (!P || W) c->r[rn] = wb;` then
        // `c->r[rd] = v`) — for post-index LDR with Rd==Rn the LOADED value
        // wins. The old order let the writeback clobber the result.
        if (!P) {
            if (U) mips_addiu(e, rn_mips, rn_mips, (int16_t)offset);
            else   mips_addiu(e, rn_mips, rn_mips, -(int16_t)offset);
        }
        // For byte loads, ARM zero-extends; helper_r8 returns uint8_t.
        mips_or(e, rd_mips, R_A3, R_ZERO);
    } else {
        // STORE: $a2 = value
        mips_or(e, R_A2, rd_mips, R_ZERO);
        emit_call_save(e);
        if (B) mips_jal_addr(e, helper_addr_w8);
        else   mips_jal_addr(e, helper_addr_w32);
        mips_nop(e);
        emit_call_restore(e);
        if (!P) {
            if (U) mips_addiu(e, rn_mips, rn_mips, (int16_t)offset);
            else   mips_addiu(e, rn_mips, rn_mips, -(int16_t)offset);
        }
    }

    (void)cur_pc;
    return 0;
}

// =============== Block compilation ===============

JitBlock *jit_compile(JitCtx *j, uint32_t pc, int thumb) {
    // v6.37: a full block can be much larger than 4 KB (up to 256 ARM
    // instructions × ~30 emitted words) — reserve accordingly.
    if (j->block_count >= 2048 || j->code_used + JIT_BLOCK_MAX * 40 + 512 >= j->code_size) {
        // Cache full — flush and start over.
        jit_flush_all(j, 0);
    }

    JitBlock *blk = &j->blocks[j->block_count++];
    memset(blk, 0, sizeof *blk);
    blk->arm_pc = pc;
    blk->thumb = thumb ? 1 : 0;
    blk->valid = 1;

    EmitCtx e;
    emit_init(&e, j);
    e.blk_cyc = 0;
    blk->mips_code_off = j->code_used;

    // Prologue: load ARM state
    emit_prologue(&e);

    // Translate instructions
    uint32_t cur_pc = pc;
    int count = 0;
    int ended = 0;

    while (count < JIT_BLOCK_MAX && !ended) {
        if (thumb) {
            // ====== Thumb JIT ======
            // Thumb instructions are 16-bit (some are 32-bit BL).
            uint16_t ins = j->cpu->bus.r16(j->cpu->bus.ctx, cur_pc);
            uint32_t fmt = ins >> 11;  // top 5 bits = format

            int ret = -1;
            e.ins_start = e.ptr;

            switch (fmt) {
            // v6.37: dispatch fixed to match the interpreter's decode. The old
            // cases were offset by four from ~case 10 on, so conditional
            // branches executed as "ADD SP" and register-offset loads as
            // "PC-relative load" — corrupting every Thumb core (the ARM7).
            case 0: case 1: case 2: {
                // Format 1: shift by immediate (LSL/LSR/ASR Rd, Rs, #imm) — flags N/Z/C
                uint32_t op = (ins >> 11) & 3;
                uint32_t rd = ins & 7;
                uint32_t rs = (ins >> 3) & 7;
                uint32_t amt = (ins >> 6) & 0x1F;
                int rd_m = arm_reg_map[rd];
                int rs_m = arm_reg_map[rs];
                // v6.42 FIX: the shifter carry is captured from the SOURCE
                // register BEFORE the result write in every branch. The old
                // code shifted first and read the carry afterwards — for
                // Rd==Rm (LSLS r3, r3, #n / LSRS r0, r0, #imm: everywhere in
                // real code) the carry came from the SHIFTED value. The ARM
                // DP path had this fixed since v6.39; the Thumb path did not.
                if (op == 0 && amt == 0) {
                    mips_or(&e, rd_m, rs_m, R_ZERO);              // MOV: N/Z only
                } else if (op == 0) {                             // LSL #n (n>0)
                    mips_srl(&e, R_V0, rs_m, 32 - amt);           // C = bit(32-amt) of the SOURCE
                    mips_andi(&e, R_V0, R_V0, 1);
                    mips_sll(&e, rd_m, rs_m, amt);
                    mips_sll(&e, R_V0, R_V0, 29);
                    mips_lui(&e, R_V1, 0xDFFF); mips_ori(&e, R_V1, R_V1, 0xFFFF);
                    mips_and(&e, R_T8, R_T8, R_V1);
                    mips_or(&e, R_T8, R_T8, R_V0);                // C
                } else if (op == 1) {                             // LSR #n (#0 = 32)
                    if (amt == 0) {
                        mips_srl(&e, R_V0, rs_m, 31);             // C = bit31 of the SOURCE
                        mips_andi(&e, R_V0, R_V0, 1);
                        mips_xor(&e, rd_m, R_ZERO, R_ZERO);
                    } else {
                        mips_srl(&e, R_V0, rs_m, amt - 1);        // C = bit(amt-1) of the SOURCE
                        mips_andi(&e, R_V0, R_V0, 1);
                        mips_srl(&e, rd_m, rs_m, amt);
                    }
                    mips_sll(&e, R_V0, R_V0, 29);
                    mips_lui(&e, R_V1, 0xDFFF); mips_ori(&e, R_V1, R_V1, 0xFFFF);
                    mips_and(&e, R_T8, R_T8, R_V1);
                    mips_or(&e, R_T8, R_T8, R_V0);                // C
                } else if (op == 2) {                             // ASR #n (#0 = 32)
                    if (amt == 0) {
                        mips_srl(&e, R_V0, rs_m, 31);             // C = bit31 of the SOURCE
                        mips_subu(&e, rd_m, R_ZERO, R_V0);        // 0 or 0xFFFFFFFF (sign fill)
                    } else {
                        mips_srl(&e, R_V0, rs_m, amt - 1);        // C = bit(amt-1) of the SOURCE
                        mips_andi(&e, R_V0, R_V0, 1);
                        mips_sra(&e, rd_m, rs_m, amt);
                    }
                    mips_sll(&e, R_V0, R_V0, 29);
                    mips_lui(&e, R_V1, 0xDFFF); mips_ori(&e, R_V1, R_V1, 0xFFFF);
                    mips_and(&e, R_T8, R_T8, R_V1);
                    mips_or(&e, R_T8, R_T8, R_V0);                // C
                } else {
                    ret = -1; break; // ROR not in format 1
                }
                emit_set_nz(&e, rd_m);
                ret = 0;
                break;
            }
            case 3: {
                // Format 2: add/subtract — flags N/Z/C/V
                uint32_t rd = ins & 7;
                uint32_t rs = (ins >> 3) & 7;
                uint32_t is_imm = (ins >> 10) & 1;
                uint32_t is_sub = (ins >> 9) & 1;
                int rd_m = arm_reg_map[rd];
                int rs_m = arm_reg_map[rs];
                if (is_imm) {
                    mips_ori(&e, R_AT, R_ZERO, (uint16_t)((ins >> 6) & 7));
                } else {
                    mips_or(&e, R_AT, arm_reg_map[(ins >> 6) & 7], R_ZERO);
                }
                if (is_sub) {
                    mips_or(&e, R_A3, rs_m, R_ZERO);              // v6.39: save a
                    mips_subu(&e, rd_m, rs_m, R_AT);
                    emit_sub_flags(&e, 1, rd_m, R_A3, R_AT);
                } else {
                    mips_or(&e, R_A3, rs_m, R_ZERO);              // v6.39: save a
                    mips_addu(&e, rd_m, rs_m, R_AT);
                    emit_add_flags(&e, 1, rd_m, R_A3, R_AT, 0);
                }
                emit_set_nz(&e, rd_m);
                ret = 0;
                break;
            }
            case 4: case 5: case 6: case 7: {
                // Format 3: move/compare/add/subtract immediate — flags
                uint32_t op = (ins >> 11) & 3;
                uint32_t rd = (ins >> 8) & 7;
                uint32_t imm = ins & 0xFF;
                int rd_m = arm_reg_map[rd];
                switch (op) {
                case 0: mips_ori(&e, rd_m, R_ZERO, imm);          // MOV: N/Z
                    emit_set_nz(&e, rd_m); ret = 0; break;
                case 1: // CMP imm8: N/Z/C/V
                    // v6.42 FIX: the result lived in $v1 — which
                    // emit_sub_flags uses as its own temp — so V was computed
                    // from ((a^b)&b) instead of ((a^b)&(a^r)): wrong V after
                    // every CMP with a negative operand. Use $a3 (untouched
                    // by the flag helpers), same as the fixed ARM path.
                    mips_ori(&e, R_AT, R_ZERO, imm);
                    mips_subu(&e, R_A3, rd_m, R_AT);
                    emit_set_nz(&e, R_A3);
                    emit_sub_flags(&e, 1, R_A3, rd_m, R_AT);
                    ret = 0; break;
                case 2: mips_ori(&e, R_AT, R_ZERO, imm);          // ADD: N/Z/C/V
                    mips_or(&e, R_A3, rd_m, R_ZERO);              // v6.39: save a
                    mips_addu(&e, rd_m, rd_m, R_AT);
                    emit_add_flags(&e, 1, rd_m, R_A3, R_AT, 0);
                    emit_set_nz(&e, rd_m); ret = 0; break;
                case 3: mips_ori(&e, R_AT, R_ZERO, imm);          // SUB: N/Z/C/V
                    mips_or(&e, R_A3, rd_m, R_ZERO);              // v6.39: save a
                    mips_subu(&e, rd_m, rd_m, R_AT);
                    emit_sub_flags(&e, 1, rd_m, R_A3, R_AT);
                    emit_set_nz(&e, rd_m); ret = 0; break;
                }
                break;
            }
            case 8: {
                if ((ins & 0x0400) == 0) {
                    // Format 4: ALU operations — correct ops + flags.
                    // Shifts by register (ops 2,3,4,7) fall back to the interpreter.
                    uint32_t op = (ins >> 6) & 0xF;
                    uint32_t rd = ins & 7;
                    uint32_t rs = (ins >> 3) & 7;
                    int rd_m = arm_reg_map[rd];
                    int rs_m = arm_reg_map[rs];
                    switch (op) {
                    case 0: mips_and(&e, rd_m, rd_m, rs_m);          // AND
                        emit_set_nz(&e, rd_m); break;
                    case 1: mips_xor(&e, rd_m, rd_m, rs_m);          // EOR
                        emit_set_nz(&e, rd_m); break;
                    case 2: case 3: case 4: case 7: ret = -1; break; // LSL/LSR/ASR/ROR by reg
                    case 5: emit_add_flags(&e, 1, rd_m, rd_m, rs_m, 1);  // ADC
                        emit_set_nz(&e, rd_m); break;
                    case 6: emit_sbc(&e, 1, rd_m, rd_m, rs_m);       // SBC
                        emit_set_nz(&e, rd_m); break;
                    case 8: mips_and(&e, R_V1, rd_m, rs_m);          // TST (AND, no writeback)
                        emit_set_nz(&e, R_V1); break;
                    case 9: mips_subu(&e, rd_m, R_ZERO, rs_m);       // RSB (neg)
                        emit_sub_flags(&e, 1, rd_m, R_ZERO, rs_m);
                        emit_set_nz(&e, rd_m); break;
                    case 10: mips_subu(&e, R_A3, rd_m, rs_m);        // CMP — v6.42: result in $a3 (was $v1: V flag corrupt)
                        emit_set_nz(&e, R_A3);
                        emit_sub_flags(&e, 1, R_A3, rd_m, rs_m); break;
                    case 11: // CMN — v6.42 FIX: the sum was NEVER computed; flags
                             // came from whatever $v1 held (stale scratch of the
                             // previous instruction). Compute a+b, then flags.
                        mips_addu(&e, R_A3, rd_m, rs_m);
                        emit_add_flags(&e, 1, R_A3, rd_m, rs_m, 0);
                        emit_set_nz(&e, R_A3); break;
                    case 12: mips_or(&e, rd_m, rd_m, rs_m);          // ORR
                        emit_set_nz(&e, rd_m); break;
                    case 13: mips_mult(&e, rd_m, rs_m);              // MUL
                        mips_mflo(&e, rd_m);
                        emit_set_nz(&e, rd_m); break;
                    case 14: mips_nor(&e, R_T7, R_ZERO, rs_m);       // BIC
                        mips_and(&e, rd_m, rd_m, R_T7);
                        emit_set_nz(&e, rd_m); break;
                    case 15: mips_nor(&e, rd_m, R_ZERO, rs_m);       // MVN
                        emit_set_nz(&e, rd_m); break;
                    default: ret = -1; break;
                    }
                    if (ret != -1) ret = 0;
                } else {
                    // Format 5: hi-register operations (ADD/MOV/CMP/BX with r8-r15)
                    uint32_t op = (ins >> 8) & 3;
                    uint32_t h1 = (ins >> 7) & 1;
                    uint32_t h2 = (ins >> 6) & 1;
                    uint32_t rs = (h2 << 3) | ((ins >> 3) & 7);
                    uint32_t rd = (h1 << 3) | (ins & 7);

                    if (op == 3) {
                        // BX Rs / BLX Rs — end block. v6.38: dynamic
                        // interworking exit (the old code exited to the static
                        // cur_pc+2, ignoring the register target).
                        // v6.42 CRITICAL FIX: the target register was mapped
                        // with `rs & 7`, so BX r8-r12 read ARM r0-r4 (garbage
                        // jump target) and BX PC read r7 instead of the
                        // interpreter's pc+4. The game's interworked indirect
                        // jumps through hi registers derailed both cores
                        // within frames of the v6.41 attach.
                        if (rs == 15) { ret = -1; break; }   // BX PC: interpreter (uses pc+4)
                        int t = (rs == 13) ? R_T5 : (rs == 14) ? R_T6 : arm_reg_map[rs];
                        if (ins & 0x80) {                                   // BLX reg: LR = next|1
                            // v6.42 FIX: the interpreter reads the TARGET
                            // register BEFORE writing LR. For BLX r13/r14 the
                            // old sequence loaded LR into $t5/$t6 first and the
                            // exit then branched to the NEW LR (-> UND loop).
                            // Keep the target in $t7 across the LR write.
                            if (t == R_T5 || t == R_T6) { mips_or(&e, R_T7, t, R_ZERO); t = R_T7; }
                            mips_load32(&e, R_T6, (cur_pc + 2) | 1);
                        }
                        mips_addiu(&e, R_T9, R_T9, 3);
                        emit_epilogue_ex(&e, 0, t, -1);
                        ended = 1;
                        ret = 0;
                        break;
                    }
                    if (rd == 15 || rs == 15) { ret = -1; break; }
                    // v6.42 CRITICAL FIX: same mapping bug for ADD/MOV —
                    // `arm_reg_map[rd & 7]` mapped r8-r12 onto r0-r4, so
                    // `ADD r8, r8, r1` corrupted r0 instead of r8 (and the
                    // hi-register state the glue code keeps there).
                    int rd_m, rs_m;
                    if (rd == 13) rd_m = R_T5; else if (rd == 14) rd_m = R_T6; else rd_m = arm_reg_map[rd];
                    if (rs == 13) rs_m = R_T5; else if (rs == 14) rs_m = R_T6; else rs_m = arm_reg_map[rs];

                    if (op == 0) {
                        mips_addu(&e, rd_m, rd_m, rs_m);
                        ret = 0;
                    } else if (op == 1) {
                        ret = -1;                                   // CMP hi — interpreter
                    } else if (op == 2) {
                        mips_or(&e, rd_m, rs_m, R_ZERO);
                        ret = 0;
                    }
                }
                break;
            }
            case 9: {
                // Format 6: PC-relative load (LDR Rd, [PC, #imm8*4])
                uint32_t rd = (ins >> 8) & 7;
                uint32_t imm = (ins & 0xFF) * 4;
                uint32_t addr = ((cur_pc + 4) & ~3) + imm;
                int rd_m = arm_reg_map[rd];
                init_helpers();
                mips_load32(&e, R_A1, addr);
                emit_call_save(&e); mips_jal_addr(&e, helper_addr_r32); mips_nop(&e); mips_or(&e, R_A3, R_V0, R_ZERO);   // v6.38: keep the helper result across the restore
 emit_call_restore(&e);
                mips_or(&e, rd_m, R_A3, R_ZERO);
                ret = 0;
                break;
            }
            case 10: case 11: {
                // Format 7/8: load/store with register offset (0x5000-0x5FFF)
                uint32_t rd = ins & 7;
                uint32_t rb = (ins >> 3) & 7;
                uint32_t ro = (ins >> 6) & 7;
                int rd_m = arm_reg_map[rd];
                init_helpers();
                mips_addu(&e, R_A1, arm_reg_map[rb], arm_reg_map[ro]);
                if (!(ins & 0x200)) {
                    // Format 7: byte/word with register offset
                    int L = (ins >> 11) & 1, B = (ins >> 10) & 1;
                    if (L) {
                        emit_call_save(&e);
                        if (B) mips_jal_addr(&e, helper_addr_r8);
                        else   mips_jal_addr(&e, helper_addr_r32);  // helper rotates unaligned
                        mips_nop(&e); mips_or(&e, R_A3, R_V0, R_ZERO);   // v6.38: keep the helper result across the restore
 emit_call_restore(&e);
                        mips_or(&e, rd_m, R_A3, R_ZERO);
                    } else if (B) {
                        mips_or(&e, R_A2, rd_m, R_ZERO);
                        emit_call_save(&e); mips_jal_addr(&e, helper_addr_w8); mips_nop(&e); emit_call_restore(&e);
                    } else {
                        mips_andi(&e, R_V1, R_A1, 3);
                        mips_subu(&e, R_A1, R_A1, R_V1);            // word stores use the aligned address
                        mips_or(&e, R_A2, rd_m, R_ZERO);
                        emit_call_save(&e); mips_jal_addr(&e, helper_addr_w32); mips_nop(&e); emit_call_restore(&e);
                    }
                } else {
                    // Format 8: halfword / sign-extended byte-halfword
                    int H = (ins >> 11) & 1, S = (ins >> 10) & 1;
                    if (!S && !H) {                       // STRH
                        mips_andi(&e, R_V1, R_A1, 1);
                        mips_subu(&e, R_A1, R_A1, R_V1);
                        mips_or(&e, R_A2, rd_m, R_ZERO);
                        emit_call_save(&e); mips_jal_addr(&e, helper_addr_w16); mips_nop(&e); emit_call_restore(&e);
                    } else if (!S && H) {                 // LDRH
                        mips_andi(&e, R_V1, R_A1, 1);
                        mips_subu(&e, R_A1, R_A1, R_V1);
                        emit_call_save(&e); mips_jal_addr(&e, helper_addr_r16); mips_nop(&e); mips_or(&e, R_A3, R_V0, R_ZERO);   // v6.38: keep the helper result across the restore
 emit_call_restore(&e);
                        mips_or(&e, rd_m, R_A3, R_ZERO);
                    } else if (S && !H) {                 // LDSB
                        emit_call_save(&e); mips_jal_addr(&e, helper_addr_r8s); mips_nop(&e); mips_or(&e, R_A3, R_V0, R_ZERO);   // v6.38: keep the helper result across the restore
 emit_call_restore(&e);
                        mips_or(&e, rd_m, R_A3, R_ZERO);
                    } else {                              // LDSH
                        mips_andi(&e, R_V1, R_A1, 1);
                        mips_subu(&e, R_A1, R_A1, R_V1);
                        emit_call_save(&e); mips_jal_addr(&e, helper_addr_r16s); mips_nop(&e); mips_or(&e, R_A3, R_V0, R_ZERO);   // v6.38: keep the helper result across the restore
 emit_call_restore(&e);
                        mips_or(&e, rd_m, R_A3, R_ZERO);
                    }
                }
                ret = 0;
                break;
            }
            case 12: case 13: case 14: case 15: {
                // Format 9: load/store with immediate offset
                uint32_t B = (ins >> 12) & 1;  // byte?
                uint32_t L = (ins >> 11) & 1;  // load?
                uint32_t rd = ins & 7;
                uint32_t rb = (ins >> 3) & 7;
                uint32_t offset = (ins >> 6) & 0x1F;
                int rd_m = arm_reg_map[rd];
                int rb_m = arm_reg_map[rb];

                init_helpers();

                // Compute address in $a1
                if (B) {
                    mips_addiu(&e, R_A1, rb_m, (int16_t)offset);
                } else {
                    mips_addiu(&e, R_A1, rb_m, (int16_t)(offset * 4));
                }

                if (L) {
                    emit_call_save(&e);
                    if (B) mips_jal_addr(&e, helper_addr_r8);
                    else   mips_jal_addr(&e, helper_addr_r32);
                    mips_nop(&e); mips_or(&e, R_A3, R_V0, R_ZERO);   // v6.38: keep the helper result across the restore
 emit_call_restore(&e);
                    mips_or(&e, rd_m, R_A3, R_ZERO);
                } else {
                    mips_or(&e, R_A2, rd_m, R_ZERO);
                    emit_call_save(&e);
                    if (B) mips_jal_addr(&e, helper_addr_w8);
                    else   mips_jal_addr(&e, helper_addr_w32);
                    mips_nop(&e); emit_call_restore(&e);
                }
                ret = 0;
                break;
            }
            case 16: case 17: {
                // Format 10: halfword load/store (LDRH/STRH Rd, [Rn, #imm5*2])
                uint32_t L = (ins >> 11) & 1;
                uint32_t rd = ins & 7;
                uint32_t rb = (ins >> 3) & 7;
                uint32_t offset = ((ins >> 6) & 0x1F) * 2;
                int rd_m = arm_reg_map[rd];
                int rb_m = arm_reg_map[rb];
                init_helpers();
                mips_addiu(&e, R_A1, rb_m, (int16_t)offset);
                if (L) {
                    emit_call_save(&e); mips_jal_addr(&e, helper_addr_r16); mips_nop(&e); mips_or(&e, R_A3, R_V0, R_ZERO);   // v6.38: keep the helper result across the restore
 emit_call_restore(&e);
                    mips_or(&e, rd_m, R_A3, R_ZERO);
                } else {
                    mips_or(&e, R_A2, rd_m, R_ZERO);
                    emit_call_save(&e); mips_jal_addr(&e, helper_addr_w16); mips_nop(&e); emit_call_restore(&e);
                }
                ret = 0;
                break;
            }
            case 18: case 19: {
                // Format 11: SP-relative load/store (LDR/STR Rd, [SP, #imm8*4])
                uint32_t L = (ins >> 11) & 1;
                uint32_t rd = (ins >> 8) & 7;
                uint32_t offset = (ins & 0xFF) * 4;
                int rd_m = arm_reg_map[rd];
                init_helpers();
                mips_addiu(&e, R_A1, R_T5, (int16_t)offset);
                if (L) {
                    emit_call_save(&e); mips_jal_addr(&e, helper_addr_r32); mips_nop(&e); mips_or(&e, R_A3, R_V0, R_ZERO);   // v6.38: keep the helper result across the restore
 emit_call_restore(&e);
                    mips_or(&e, rd_m, R_A3, R_ZERO);
                } else {
                    mips_or(&e, R_A2, rd_m, R_ZERO);
                    emit_call_save(&e); mips_jal_addr(&e, helper_addr_w32); mips_nop(&e); emit_call_restore(&e);
                }
                ret = 0;
                break;
            }
            case 20: case 21: {
                // Format 12: ADD Rd, PC/SP, #imm8*4. bit11 set -> SP, clear -> PC
                // (the old code had the two inverted).
                uint32_t is_sp = (ins >> 11) & 1;
                uint32_t rd = (ins >> 8) & 7;
                uint32_t imm = (ins & 0xFF) * 4;
                int rd_m = arm_reg_map[rd];
                if (!is_sp) {
                    uint32_t pc_val = (cur_pc + 4) & ~3;
                    mips_load32(&e, rd_m, pc_val + imm);
                } else {
                    mips_addiu(&e, rd_m, R_T5, (int16_t)imm);
                }
                ret = 0;
                break;
            }
            case 22: case 23: {
                // 0xB000-0xB0FF: format 13 ADD SP; 0xB4xx/0xB5xx push; 0xBCxx/0xBDxx pop
                if ((ins & 0xFF00) == 0xB000) {
                    // Format 13: ADD/SUB SP, #imm7*4
                    uint32_t is_sub = (ins >> 7) & 1;
                    uint32_t imm = (ins & 0x7F) * 4;
                    if (is_sub) mips_addiu(&e, R_T5, R_T5, -(int16_t)imm);
                    else        mips_addiu(&e, R_T5, R_T5, (int16_t)imm);
                    ret = 0;
                } else if ((ins & 0x0600) == 0x0400) {
                    // Format 14: PUSH/POP
                    uint32_t is_pop = (ins >> 11) & 1;
                    uint32_t has_lr_pc = (ins >> 8) & 1;
                    uint32_t reglist = ins & 0xFF;
                    init_helpers();

                    if (!is_pop) {
                        int cnt = 0;
                        for (int i = 0; i < 8; i++) if (reglist & (1 << i)) cnt++;
                        if (has_lr_pc) cnt++;
                        mips_addiu(&e, R_T5, R_T5, -(cnt * 4));
                        int off = 0;
                        for (int i = 0; i < 8; i++) {
                            if (reglist & (1 << i)) {
                                mips_addiu(&e, R_A1, R_T5, off);
                                mips_or(&e, R_A2, arm_reg_map[i], R_ZERO);
                                emit_call_save(&e); mips_jal_addr(&e, helper_addr_w32); mips_nop(&e); emit_call_restore(&e);
                                off += 4;
                            }
                        }
                        if (has_lr_pc) {
                            mips_addiu(&e, R_A1, R_T5, off);
                            mips_or(&e, R_A2, R_T6, R_ZERO); // LR
                            emit_call_save(&e); mips_jal_addr(&e, helper_addr_w32); mips_nop(&e); emit_call_restore(&e);
                        }
                        ret = 0;
                    } else {
                        // v6.37: POP with PC falls back — the return address sets
                        // the Thumb bit (interworking), the interpreter does that.
                        if (has_lr_pc) { ret = -1; break; }
                        int off = 0;
                        for (int i = 0; i < 8; i++) {
                            if (reglist & (1 << i)) {
                                mips_addiu(&e, R_A1, R_T5, off);
                                emit_call_save(&e); mips_jal_addr(&e, helper_addr_r32); mips_nop(&e); mips_or(&e, R_A3, R_V0, R_ZERO);   // v6.38: keep the helper result across the restore
 emit_call_restore(&e);
                                mips_or(&e, arm_reg_map[i], R_A3, R_ZERO);
                                off += 4;
                            }
                        }
                        mips_addiu(&e, R_T5, R_T5, off);
                        ret = 0;
                    }
                } else {
                    ret = -1;    // UND — interpreter raises the exception
                }
                break;
            }
            case 24: case 25: {
                // Format 15: LDM/STM (multiple register)
                uint32_t L = (ins >> 11) & 1;
                uint32_t rb = (ins >> 8) & 7;
                uint32_t reglist = ins & 0xFF;
                int rb_m = arm_reg_map[rb];
                if (reglist == 0 || (L && (reglist & (1u << rb)))) { ret = -1; break; }
                init_helpers();
                int off = 0;
                for (int i = 0; i < 8; i++) {
                    if (reglist & (1 << i)) {
                        if (L) {
                            mips_addiu(&e, R_A1, rb_m, off);
                            emit_call_save(&e); mips_jal_addr(&e, helper_addr_r32); mips_nop(&e); mips_or(&e, R_A3, R_V0, R_ZERO);   // v6.38: keep the helper result across the restore
 emit_call_restore(&e);
                            mips_or(&e, arm_reg_map[i], R_A3, R_ZERO);
                        } else {
                            mips_addiu(&e, R_A1, rb_m, off);
                            mips_or(&e, R_A2, arm_reg_map[i], R_ZERO);
                            emit_call_save(&e); mips_jal_addr(&e, helper_addr_w32); mips_nop(&e); emit_call_restore(&e);
                        }
                        off += 4;
                    }
                }
                // v6.38: the interpreter skips the writeback when the base
                // register is in the list of a LOAD (the loaded value wins);
                // the old unconditional addiu corrupted Rb (and the ARM7's SP).
                // v6.42: the interpreter ALSO aligns the base before the walk
                // (`a = c->r[rn] & ~3u`) and writes back aligned_base + 4n —
                // with an unaligned base the old raw `rb + 4n` diverged.
                if (!(L && ((reglist >> rb) & 1))) {
                    mips_andi(&e, R_V1, rb_m, 3);
                    mips_subu(&e, R_V1, rb_m, R_V1);       // aligned base
                    mips_addiu(&e, R_V1, R_V1, off);
                    mips_or(&e, rb_m, R_V1, R_ZERO);
                }
                ret = 0;
                break;
            }
            case 26: case 27: {
                // Format 16: conditional branch (0xD000-0xDFFF)
                {
                    int cond = (ins >> 8) & 0xF;
                    if (cond == 15 || cond == 14) { ret = -1; break; }  // SWI/UND — interpreter
                    int slot = emit_cond_check(&e, (uint32_t)cond);
                    if (slot == -2) { ret = -1; break; }
                    int32_t off = (int8_t)(ins & 0xFF) * 2;
                    uint32_t target = cur_pc + 4 + off;
                    mips_addiu(&e, R_T9, R_T9, 3);                          // taken: interpreter charges 3
                    emit_epilogue_ex(&e, target, -1, -1);                   // taken (accumulator)
                    patch_cond_skip(&e, slot);
                    mips_addiu(&e, R_T9, R_T9, 1);                          // not taken: 1
                    emit_epilogue_ex(&e, cur_pc + 2, -1, -1);               // not taken (accumulator)
                    ended = 1;
                    ret = 0;
                }
                break;
            }
            case 28: {
                // Format 18: unconditional branch B (0xE000-0xE7FF)
                {
                    int32_t off = (int16_t)((ins & 0x7FF) << 5) >> 5;
                    uint32_t target = cur_pc + 4 + off * 2;
                    mips_addiu(&e, R_T9, R_T9, 3);                      // interpreter charges 3
                    emit_epilogue_ex(&e, target, -1, -1);
                    ended = 1;
                    ret = 0;
                }
                break;
            }
            case 29: case 30: case 31: {
                // 0xE800-0xEFFF (second BL half alone = UND) and 0xF000-0xFFFF:
                // BL pairs. The interpreter handles BL (interworking flags).
                if (fmt == 30 && (ins & 0xF800) == 0xF000) {
                    uint16_t suffix = j->cpu->bus.r16(j->cpu->bus.ctx, cur_pc + 2);
                    if ((suffix & 0xF800) == 0xF800) {
                        int32_t off_hi = (int16_t)((ins & 0x7FF) << 5) >> 5;
                        int32_t off_lo = suffix & 0x7FF;
                        int32_t offset = (off_hi << 12) + (off_lo << 1);
                        uint32_t target = (cur_pc + 4) + offset;
                        mips_load32(&e, R_T6, (cur_pc + 4) | 1);
                        mips_addiu(&e, R_T9, R_T9, 6);                      // prefix + suffix = 3+3
                        emit_epilogue_ex(&e, target, -1, -1);
                        cur_pc += 4;
                        count++;
                        e.blk_ins = count;
                        ended = 1;
                        ret = 0;
                        break;
                    }
                }
                ret = -1;
                break;
            }
            default:
                ret = -1;
                break;
            }


            if (ret == -1) {
                e.ptr = e.ins_start;
                emit_epilogue(&e, cur_pc);
                ended = 1;
                break;
            }
            // v6.38: charge interpreter-parity cycles (block-ending branch
            // sites already included their own cycles in the epilogue).
            // Thumb has no per-instruction condition check: est-1 here plus
            // the boundary +1 = est, exactly thumb_step(). Block-ending sites
            // break out of the switch with ended=1 and skip both.
            if (!ended) {
                int est = jit_thumb_cycles(ins);
                if (est > 1) mips_addiu(&e, R_T9, R_T9, est - 1);
                mips_addiu(&e, R_T9, R_T9, 1);
            }
            cur_pc += 2;
            count++;
            e.blk_ins = count;
            // v6.42: slice-boundary parity check (see emit_limit_check) — the
            // exit PC is the NEXT Thumb instruction.
            if (!ended) emit_limit_check(&e, cur_pc);
            // v6.38: never span the HLE hook PCs (see the ARM path).
            if (cur_pc == j->hle_pcs[0] || cur_pc == j->hle_pcs[1] || cur_pc == j->hle_pcs[2]) {
                emit_epilogue(&e, cur_pc);
                ended = 1;
                break;
            }
        } else {
            uint32_t ins = j->cpu->bus.r32(j->cpu->bus.ctx, cur_pc);

            // Infinite loop: b . — end the block
            if (ins == 0xEAFFFFFE) {
                emit_epilogue(&e, cur_pc);
                ended = 1;
                break;
            }

            uint32_t cond = ins >> 28;
            uint32_t type = (ins >> 25) & 7;

            // Unconditional space (BLX, etc.) — end block, let interpreter handle.
            // v6.37: exit with PC = cur_pc so the interpreter executes the
            // instruction (BLX interworking must not be skipped).
            if (cond == 0xF) {
                emit_epilogue(&e, cur_pc);
                ended = 1;
                break;
            }

            // Emit conditional check (skip instruction if condition fails)
            e.ins_start = e.ptr;
            int cond_slot = emit_cond_check(&e, cond);
            if (cond_slot == -2) {
                // Can't handle this condition — end block, fall back to interpreter
                emit_epilogue(&e, cur_pc);
                ended = 1;
                break;
            }
            // v6.38: charge (est - 1) inside the body — executed only when the
            // condition passes. The boundary +1 after patch_cond_skip completes
            // est for passed conditions and gives the interpreter's 1-cycle
            // charge for failed ones. Branch (type 5) and BX/BLX sites charge
            // their own cycles; untranslated instructions are rolled back with
            // ins_start, discarding this addiu as well.
            if (type != 5 &&
                !((ins & 0x0FFFFFF0) == 0x012FFF10 ||
                  ((ins & 0x0FFFFFF0) == 0x012FFF30 && j->cpu->arch >= 5))) {
                int est = jit_arm_cycles(ins);
                if (est > 1) mips_addiu(&e, R_T9, R_T9, est - 1);
            }

            int ret = -1;

            if (type == 5) {
                // Branch (B/BL). v6.37: the not-taken exit is emitted AFTER the
                // taken epilogue so patch_cond_skip lands past it (the old order
                // made a failed condition branch to the target anyway).
                int32_t off = (int32_t)(ins << 8) >> 6;
                uint32_t target = cur_pc + 8 + off;
                mips_addiu(&e, R_T9, R_T9, 3);                          // taken: interpreter charges 3
                if (ins & (1u << 24)) {
                    // BL: LR = cur_pc + 4
                    mips_load32(&e, R_T6, cur_pc + 4);
                }
                emit_epilogue_ex(&e, target, -1, -1);                   // taken (accumulator)
                patch_cond_skip(&e, cond_slot);
                mips_addiu(&e, R_T9, R_T9, 1);                          // cond failed: 1
                emit_epilogue_ex(&e, cur_pc + 4, -1, -1);               // cond failed (accumulator)
                ended = 1;
                ret = 0;
                break;
            } else if (type == 0 || type == 1) {
                // Data processing
                // Check for special encodings (MUL, SWP, halfword transfers)
                uint32_t special = (ins & 0x0FC000F0);
                if (special == 0x00000090 || special == 0x00200090) {
                    // MUL/MLA
                    uint32_t rd = (ins >> 16) & 0xF;
                    uint32_t rm = ins & 0xF;
                    uint32_t rs = (ins >> 8) & 0xF;
                    uint32_t rn = (ins >> 12) & 0xF;
                    // v6.42: MLA reads Rn BEFORE writing Rd (interpreter:
                    // r = rm*rs + rn). With Rn==Rd the old sequence added the
                    // product to itself (2*Rm*Rs); with Rn==R15 the
                    // interpreter adds pc+8. Both fall back now.
                    if (rd < 15 && rm < 15 && rs < 15 && (!(ins & (1u << 21)) || (rn < 15 && rn != rd))) {
                        mips_mult(&e, arm_reg_map[rm], arm_reg_map[rs]);
                        mips_mflo(&e, arm_reg_map[rd]);
                        if (ins & (1u << 21)) // MLA: Rd = Rm*Rs + Rn
                            mips_addu(&e, arm_reg_map[rd], arm_reg_map[rd], arm_reg_map[rn]);
                        // v6.42 FIX: MULS/MLAS set N/Z (the interpreter calls
                        // set_nz; the JIT kept the stale flags -> wrong
                        // conditional branch later). C/V untouched, as arm.c.
                        if (ins & (1u << 20)) emit_set_nz(&e, arm_reg_map[rd]);
                        ret = 0;
                    } else ret = -1;
                } else if ((ins & 0x0F8000F0) == 0x00800090 || (ins & 0x0F8000F0) == 0x00C00090) {
                    // v6.38: long multiply (UMULL/SMULL/UMLAL/SMLAL/UMAAL) —
                    // send to the interpreter. The DP translator silently
                    // mis-executed this family and corrupted RdHi/RdLo
                    // (caught by the 0x90-family differential test).
                    ret = -1;
                } else if ((ins & 0x0FB00FF0) == 0x01000090) {
                    // SWP/SWPB — fall back (rare)
                    ret = -1;
                } else if ((ins & 0x0E000090) == 0x00000090 && (ins & 0x60)) {
                    // Halfword/signed transfer (LDRH/STRH/LDRSB/LDRSH)
                    // v6.38 fixes found by the differential test:
                    //  * immediate offset nibbles were swapped
                    //    (offH | offL<<4 instead of offH<<4 | offL)
                    //  * writeback for P=1,W=1 (pre-indexed with writeback)
                    //    was never emitted — only post-indexed wrote back
                    //  * STRD (L=0, sh&2) now falls back like the interpreter
                    uint32_t P = (ins >> 24) & 1, U = (ins >> 23) & 1;
                    uint32_t sh = (ins >> 5) & 3;  // 1=LDRH/STRH, 2=LDRSB, 3=LDRSH
                    uint32_t L = (ins >> 20) & 1;
                    uint32_t W = (ins >> 21) & 1;
                    uint32_t rn = (ins >> 16) & 0xF, rd = (ins >> 12) & 0xF;
                    uint32_t imm_flag = (ins >> 22) & 1;
                    uint32_t off = 0;
                    // v6.42 CRITICAL FIX: the fallback checks used
                    // `{ ret = -1; break; }` — but on the ARM side there is
                    // no enclosing switch, so the break left the WHOLE
                    // while-loop, skipping the `ret == -1` rollback. The
                    // block then ended WITHOUT the instruction yet WITH its
                    // cycle charge (est-1) — every ARM LDM {..,pc} function
                    // return and STRD leaked cycles and the scheduler's
                    // slice interleave drifted from the interpreter.
                    if (!L && (sh & 2)) ret = -1;                       // STRD — interpreter
                    else if (!imm_flag) ret = -1;                       // register offset — fall back
                    else if (rn == 15 || rd == 15) ret = -1;
                    if (ret != -1) {
                    off = ((ins >> 4) & 0xF0) | (ins & 0xF);
                    init_helpers();
                    int rn_m = arm_reg_map[rn], rd_m = arm_reg_map[rd];
                    if (U) mips_addiu(&e, R_A1, rn_m, (int16_t)off);
                    else   mips_addiu(&e, R_A1, rn_m, -(int16_t)off);
                    if (!P) mips_or(&e, R_A1, rn_m, R_ZERO);
                    if (L) {
                        emit_call_save(&e);
                        if (sh == 1) mips_jal_addr(&e, helper_addr_r16);
                        else if (sh == 2) mips_jal_addr(&e, helper_addr_r8s);
                        else mips_jal_addr(&e, helper_addr_r16s);
                        mips_nop(&e);
                        // v6.39: keep the helper result in $a3 ACROSS the register
                        // restore — emit_call_restore reloads $v0 from the spill
                        // stack, so reading $v0 afterwards returned the stale
                        // pre-call value (the ARM9/ARM7 DTCM/WRAM echo test in
                        // crt0 diverged here and the JIT boot hung).
                        mips_or(&e, R_A3, R_V0, R_ZERO);
                        emit_call_restore(&e);
                        // v6.38: writeback FIRST, then the loaded value — the
                        // interpreter orders it this way, and for Rd==Rn the
                        // loaded value must win (matches arm.c exactly).
                        if (!P || W) { if (U) mips_addiu(&e, rn_m, rn_m, (int16_t)off); else mips_addiu(&e, rn_m, rn_m, -(int16_t)off); }
                        mips_or(&e, rd_m, R_A3, R_ZERO);
                    } else {
                        mips_or(&e, R_A2, rd_m, R_ZERO);
                        emit_call_save(&e); mips_jal_addr(&e, helper_addr_w16); mips_nop(&e); emit_call_restore(&e);
                        if (!P || W) { if (U) mips_addiu(&e, rn_m, rn_m, (int16_t)off); else mips_addiu(&e, rn_m, rn_m, -(int16_t)off); }
                    }
                    ret = 0;
                    }
                } else if ((ins & 0x0FFFFFF0) == 0x012FFF10 ||
                           ((ins & 0x0FFFFFF0) == 0x012FFF30 && j->cpu->arch >= 5)) {
                    // BX/BLX reg — end block. v6.38: the exit now uses the
                    // REGISTER as the PC with ARM/Thumb interworking. The old
                    // code exited to a STATIC address (cur_pc+4 / cur_pc) and
                    // ignored the register target entirely — the game hung on
                    // the first indirect call/vtable dispatch.
                    // v6.38: BLX reg exists only on ARMv5+; on the ARM7 the
                    // interpreter treats the encoding as an unallocated NOP —
                    // mirror that (the ARM7 diverged to the UND vector here).
                    int t = arm_reg_map[ins & 15];
                    if ((ins & 0x0FFFFFF0) == 0x012FFF30)
                        mips_load32(&e, R_T6, cur_pc + 4);          // BLX: LR = cur_pc+4
                    mips_addiu(&e, R_T9, R_T9, 3);                  // taken: interpreter charges 3
                    emit_epilogue_ex(&e, 0, t, -1);                 // taken (accumulator)
                    patch_cond_skip(&e, cond_slot);
                    mips_addiu(&e, R_T9, R_T9, 1);                  // cond failed: 1
                    emit_epilogue_ex(&e, cur_pc + 4, -1, -1);       // cond failed (accumulator)
                    ended = 1;
                    ret = 0;
                    break;
                } else if (j->cpu->arch >= 5 && (ins & 0x0FFF0FF0) == 0x016F0F10) {
                    // CLZ: count leading zeros
                    uint32_t rd = (ins >> 12) & 0xF, rm = ins & 0xF;
                    if (rd < 15 && rm < 15) {
                        // Simple loop: for each bit from 31 down, count zeros
                        // Use a helper instead for simplicity
                        // $at = rm, $v0 = 0
                        mips_or(&e, R_AT, arm_reg_map[rm], R_ZERO);
                        mips_xor(&e, R_V0, R_ZERO, R_ZERO);  // count = 0
                        // Check bit 31, 30, ... using shifts
                        for (int b = 31; b >= 0; b--) {
                            // if ($at >> b) == 0, count++
                            // This is too many instructions. Fall back instead.
                        }
                        ret = -1;  // CLZ too complex for inline, fall back
                    } else ret = -1;
                } else if (j->cpu->arch >= 5 && (ins & 0x0F9000F0) == 0x01000050) {
                    // QADD/QSUB/QDADD/QDSUB — saturating, interpreter handles
                    // (the old inline version corrupted Rn on QDADD/QDSUB)
                    ret = -1;
                } else if (j->cpu->arch >= 5 && (ins & 0x0F900090) == 0x01000080) {   // same mask as the interpreter
                    // SMLA/SMUL — fall back (rare)
                    ret = -1;
                } else if ((ins & 0x0FBF0FFF) == 0x010F0000) {
                    // MRS Rd, CPSR — read CPSR from $t8
                    uint32_t rd = (ins >> 12) & 0xF;
                    if (rd < 15) {
                        mips_or(&e, arm_reg_map[rd], R_T8, R_ZERO);
                        ret = 0;
                    } else ret = -1;
                } else if ((ins & 0x0FB0FFF0) == 0x0120F000 || (ins & 0x0FB0F000) == 0x0320F000) {
                    // MSR — must go through the interpreter: it can change the
                    // CPU mode (register banking) and interrupt masks via
                    // arm_set_cpsr(). The old inline copy broke mode switches.
                    ret = -1;
                } else {
                    // Normal data processing
                    ret = translate_arm_dp(&e, ins, cur_pc);
                }
            } else if (type == 2 || type == 3) {
                // Load/store (LDR/STR)
                ret = translate_arm_ls(&e, ins, cur_pc);
            } else if (type == 4) {
                // LDM/STM — handle simple cases (no PC in list, no user-bank
                // transfer, no load-over-base writeback)
                uint32_t rn = (ins >> 16) & 0xF;
                uint32_t L = (ins >> 20) & 1;
                uint32_t reglist = ins & 0xFFFF;
                uint32_t Sbit = (ins >> 22) & 1;
                uint32_t Wb = (ins >> 21) & 1;
                // v6.42: `{ ret = -1; break; }` here left the WHOLE while-loop
                // (no enclosing switch on the ARM side), skipping the rollback
                // and leaking the est-1 cycle charge on every LDM {..,pc}
                // function return. Fall through to the shared rollback now.
                // v6.42 FIX 2: ANY load with the base register in the list now
                // falls back. The JIT re-derives every access address from the
                // BASE REGISTER, but a load-overwrites-base sequence (the
                // context switcher's `LDM r0, {r0-r14}`) replaces the base with
                // the first loaded word — every following load then reads from
                // garbage. The interpreter walks a local address; only it can
                // handle this (the STM side is safe: the base is written back
                // only after all stores).
                if (rn == 15 || (reglist & 0x8000) || Sbit ||
                    (reglist == 0) || (L && (reglist & (1u << rn)))) {
                    ret = -1;
                } else {
                init_helpers();
                // Count registers
                int n = 0;
                for (int i = 0; i < 16; i++) if (reglist & (1 << i)) n++;
                int rn_mips = arm_reg_map[rn];
                // v6.38: address each register with the real P/U addressing.
                // start-base: IA 0, IB +4, DA -4n+4, DB -4n (mirrors arm.c).
                // The old code used ascending offsets for every mode, so all
                // DB/DA forms (STMDB sp!, {..} = every ARM prologue) hit the
                // wrong stack slots.
                uint32_t P = (ins >> 24) & 1;
                uint32_t U = (ins >> 23) & 1;
                uint32_t W = (ins >> 21) & 1;
                int32_t start_off = U ? (P ? 4 : 0) : (P ? -(int32_t)(4 * n) : -(int32_t)(4 * n) + 4);
                int off = start_off;
                for (int i = 0; i < 8; i++) {
                    if (reglist & (1 << i)) {
                        if (L) {
                            mips_addiu(&e, R_A1, rn_mips, off);
                            emit_call_save(&e); mips_jal_addr(&e, helper_addr_r32); mips_nop(&e); mips_or(&e, R_A3, R_V0, R_ZERO);   // v6.38: keep the helper result across the restore
 emit_call_restore(&e);
                            mips_or(&e, arm_reg_map[i], R_A3, R_ZERO);
                        } else {
                            mips_addiu(&e, R_A1, rn_mips, off);
                            mips_or(&e, R_A2, arm_reg_map[i], R_ZERO);
                            emit_call_save(&e); mips_jal_addr(&e, helper_addr_w32); mips_nop(&e); emit_call_restore(&e);
                        }
                        off += 4;
                    }
                }
                // r8-r14 (need special mapping for SP/LR)
                for (int i = 8; i < 15; i++) {
                    if (reglist & (1 << i)) {
                        int reg_m = (i == 13) ? R_T5 : (i == 14) ? R_T6 : arm_reg_map[i];
                        if (L) {
                            mips_addiu(&e, R_A1, rn_mips, off);
                            emit_call_save(&e); mips_jal_addr(&e, helper_addr_r32); mips_nop(&e); mips_or(&e, R_A3, R_V0, R_ZERO);   // v6.38: keep the helper result across the restore
 emit_call_restore(&e);
                            mips_or(&e, reg_m, R_A3, R_ZERO);
                        } else {
                            mips_addiu(&e, R_A1, rn_mips, off);
                            mips_or(&e, R_A2, reg_m, R_ZERO);
                            emit_call_save(&e); mips_jal_addr(&e, helper_addr_w32); mips_nop(&e); emit_call_restore(&e);
                        }
                        off += 4;
                    }
                }
                // Writeback: Rn = start + 4n = base ± 4n (matches arm.c end)
                if (W) {
                    if (U) mips_addiu(&e, rn_mips, rn_mips, n * 4);
                    else   mips_addiu(&e, rn_mips, rn_mips, -(n * 4));
                }
                ret = 0;
                }
            } else if (type == 6) {
                // Coprocessor (CP15 MRC/MCR)
                // CP15 opcodes: (ins & 0x0F000010) == 0x0E000010 && cp == 15
                if ((ins & 0x0F000010) == 0x0E000010 && ((ins >> 8) & 0xF) == 15) {
                    ret = -1;   // v6.37: always via interpreter (TCM/CP15 side effects)
                } else {
                    // Other coprocessor — fall back
                    ret = -1;
                }
            } else if (type == 7) {
                // SWI — v6.37: fall back so the interpreter raises the SWI
                // exception and the HLE BIOS layer handles it. The old code
                // skipped straight past the instruction and dropped the call.
                ret = -1;
            }

            if (ret == -1) {
                // Can't translate this instruction — end the block here.
                // The interpreter will handle it. v6.37: roll back any partially
                // emitted sequence (register-shift operand2 can emit branches)
                // so the epilogue starts from a clean instruction boundary.
                e.ptr = e.ins_start;
                emit_epilogue(&e, cur_pc);
                ended = 1;
                break;
            }

            // Patch the conditional skip to land after the instruction.
            // v6.38: boundary charge — +1 on BOTH paths: cond-pass total = est
            // (interpreter parity), cond-fail total = 1 (arm_step returns 1).
            patch_cond_skip(&e, cond_slot);
            mips_addiu(&e, R_T9, R_T9, 1);
            cur_pc += 4;
            count++;
            e.blk_ins = count;
            // v6.42: slice-boundary parity check — the block must stop at the
            // same guest instruction where the interpreter's quota/idle-window
            // bookkeeping would stop the slice. Exit PC = cur_pc (post-inc).
            emit_limit_check(&e, cur_pc);
            // v6.38: the interpreter intercepts swi/irq/ret HLE hook PCs on
            // every arm_step call. A compiled block would run straight past
            // them, so end the block before reaching a hook.
            if (cur_pc == j->hle_pcs[0] || cur_pc == j->hle_pcs[1] || cur_pc == j->hle_pcs[2]) {
                emit_epilogue(&e, cur_pc);
                ended = 1;
                break;
            }
        }
    }

    if (!ended) {
        // Block didn't end with a branch — emit epilogue at current PC.
        emit_epilogue(&e, cur_pc);
    }

    // v6.42: the shared slice-limit exit — all per-instruction check branches
    // land at its START (captured before emitting it, not after!).
    if (e.n_checks) {
        uint32_t *exit_pos = e.ptr;
        emit_epilogue_ex(&e, 0, -2, -1);        // PC from $t7, cycles from $t9
        patch_limit_checks(&e, exit_pos);
    }

    // Finalize
    blk->arm_end = cur_pc + (thumb ? 2 : 4);
    blk->mips_size = (uint8_t *)e.ptr - (uint8_t *)e.start;
    j->code_used += blk->mips_size;
    j->code_used = (j->code_used + 3) & ~3u;  // align to 4
    // v6.37: mark every 1 KB page this block spans so writes into it flush
    // the cache (self-modifying / decompressed code). v6.39: use the
    // window-aware mapping so WRAM/ITCM/DTCM blocks are protected too.
    for (uint32_t pa = blk->arm_pc; pa < blk->arm_end + 4; pa = (pa & ~1023u) + 1024) {
        uint32_t pg = jit_code_page(pa);
        if (pg != 0xFFFFFFFFu) j->page_marked[pg >> 3] |= (uint8_t)(1u << (pg & 7));
        if (pa > 0xFFFFFF00u) break;
    }

    // v6: If the block has 0 translated instructions (only prologue+epilogue),
    // DON'T cache it and return NULL. This makes jit_execute return 0,
    // which makes arm_step fall through to the interpreter. Without this,
    // untranslated instructions create an infinite loop: JIT sets PC=cur_pc,
    // returns 8 cycles, arm_step skips interpreter, PC never advances.
    if (count == 0) {
        // Don't cache this block. Roll back the code cache usage.
        j->code_used = blk->mips_code_off;
        j->block_count--;
        // Don't insert into hash table.
        return NULL;
    }

    // Insert into hash table
    uint32_t h = jit_hash(pc);
    blk->next = j->hash[h];
    j->hash[h] = blk;

    j->blocks_compiled++;
    g_jit_compiles++;
    return blk;
}

// =============== v6.44: compile-decline forensics ===============
// The v6.43 real-hardware log showed ~15k compile-fallbacks per frame (the
// JIT declines to translate an instruction, so that one guest instruction
// runs in the interpreter) — but nothing identified WHICH instructions.
// This ring keeps per-pc counts of every declined first-instruction, so the
// periodic log / mipsval can name the offenders. Keyed by pc, capped at 32
// distinct pcs; overflow increments a total instead of thrashing.
#define JIT_DECLINED_RING 32
static JitDeclinedInfo g_declined[JIT_DECLINED_RING];
static int g_declined_n = 0;
static uint64_t g_declined_over = 0;
int jit_declined_n(void) { return g_declined_n; }
const JitDeclinedInfo *jit_declined_get(int i) { return &g_declined[i]; }
uint64_t jit_declined_over(void) { return g_declined_over; }
static void jit_decline_note(uint32_t pc, uint32_t word) {
    for (int i = 0; i < g_declined_n; i++) {
        if (g_declined[i].pc == pc) { g_declined[i].n++; return; }
    }
    if (g_declined_n < JIT_DECLINED_RING) {
        g_declined[g_declined_n].pc = pc; g_declined[g_declined_n].word = word;
        g_declined[g_declined_n].n = 1; g_declined_n++;
    } else g_declined_over++;
}

// v6.42: the current slice-boundary limit (min(quota remaining, cycles to the
// next idle-window crossing)). Set by the scheduler (run_core) before every
// arm_step(); jit_execute passes it to the compiled block in $a1, the block
// copies it to $fp and stops after the instruction that reaches it — exactly
// where the interpreter's slice would stop. 0xFFFFFFFF = unlimited (tests).
uint32_t jit_limit_current = 0xFFFFFFFFu;

// =============== Execution ===============

int jit_execute(JitCtx *j, uint32_t pc, int thumb) {
#if JIT_ENABLED
    JitBlock *blk = jit_lookup(j, pc, thumb);
    int was_new = 0;
    if (!blk) {
        // v6.44: skip the compile attempt entirely for pcs we already know
        // will decline (their first instruction is unsupported). The old
        // path re-ran the full prologue/epilogue emission + rollback EVERY
        // step — the v6.43 PSP log burned ~15k attempts per frame on it.
        // The verdict is per (pc, ISA): the same address can hold an ARM and
        // a Thumb block (interworked code compiles differently).
        uint32_t dkey = pc | (uint32_t)(thumb ? 1 : 0);
        uint32_t dh = jit_hash(pc);
        if (j->declined_used[dh] && j->declined_pc[dh] == dkey) {
            j->interpreter_fallbacks++;
            jit_decline_note(pc, j->cpu->bus.r32(j->cpu->bus.ctx, pc & ~1u));
            return 0;
        }
        blk = jit_compile(j, pc, thumb);
        if (!blk) {
            // v6.43: count it — this arm_step falls through to the
            // interpreter, and a high fallback rate means the JIT is
            // declining most of the game's code (visible in the log).
            j->interpreter_fallbacks++;
            // v6.44: remember the verdict and record WHICH pc+instruction
            // declines, so the log names the offender instead of showing a
            // bare counter.
            j->declined_pc[dh] = dkey;
            j->declined_page[dh] = jit_code_page(pc);
            j->declined_count += j->declined_used[dh] ? 0 : 1;
            j->declined_used[dh] = 1;
            jit_decline_note(pc, j->cpu->bus.r32(j->cpu->bus.ctx, pc & ~3u));
            return 0;
        }
        was_new = 1;
    }

    // v6.37: cache coherency. After writing generated code we must write back
    // the data cache AND invalidate the instruction cache for that range —
    // recompiled blocks land at the same addresses after a flush, so without
    // the I-cache invalidate the PSP executes stale instructions (the old hang).
    // v6.42 PERF: flush ONLY the new block's range — the old code flushed the
    // whole used cache per compile, O(n^2) across thousands of blocks (on the
    // PSP that alone burned megabytes of cache ops per emulated frame).
    if (was_new) {
#ifdef __PSP__
        sceKernelDcacheWritebackRange(j->code_cache + blk->mips_code_off, blk->mips_size);
        sceKernelIcacheInvalidateRange(j->code_cache + blk->mips_code_off, blk->mips_size);
#else
        (void)j;
#endif
    }

    // Call the compiled code: pass ArmCpu pointer in $a0, the slice-boundary
    // limit in $a1 (v6.42).
    typedef int (*jit_fn_t)(void *cpu, uint32_t limit);
    jit_fn_t fn = (jit_fn_t)(j->code_cache + blk->mips_code_off);
    int cycles = fn(j->cpu, jit_limit_current);

    j->blocks_executed++;
    return cycles;
#else
    (void)j; (void)pc; (void)thumb;
    return 0;  // JIT disabled on host
#endif
}

// =============== Invalidation ===============

void jit_invalidate_range(JitCtx *j, uint32_t start, uint32_t end) {
    for (int i = 0; i < j->block_count; i++) {
        JitBlock *b = &j->blocks[i];
        if (b->valid && b->arm_pc < end && b->arm_end > start) {
            b->valid = 0;
        }
    }
}

void jit_flush_all(JitCtx *j, int remap) {
    g_jit_flushes++;
    j->flushes++;          // v6.43: per-context stat for the periodic log
    if (remap) j->flushes_remap++; else j->flushes_full++;   // v6.44: split sources
    j->block_count = 0;
    j->code_used = 0;
    memset(j->hash, 0, sizeof j->hash);
    memset(j->page_marked, 0, sizeof j->page_marked);
    // v6.44: after a full wipe every compile verdict is void as well.
    memset(j->declined_used, 0, sizeof j->declined_used);
    j->declined_count = 0;
}

// v6.39: window-aware page number for every EXECUTABLE RAM window.
//   0..4095    main RAM (0x00000000-0x023FFFFF, 4 MB mirrored)
//   4096..4159 ARM7 private WRAM (0x03800000-0x0380FFFF, 64 KB)
//   4160..4191 ARM7 shared-WRAM window (0x037F8000-0x03800000, 32 KB);
//              ARM9 writes to 0x03000000-0x037FFFFF hit the same physical
//              RAM, so they conservatively flush this whole range too
//   4192..4223 ITCM (0x01000000-0x01007FFF, 32 KB)
//   4224..4239 DTCM (0x027E0000-0x027FFFFF, 16 KB)
// Returns 0xFFFFFFFF for non-executable addresses (never marked, never checked).
// v6.38 bug this replaces: jit_notify_write ignored everything above
// 0x02FFFFFF, but the ARM7 EXECUTES from its WRAM windows — the game copies
// fresh code into 0x037F8000+ at boot and the JIT kept running stale blocks
// (garbage -> UND -> boot hang).
static uint32_t jit_code_page(uint32_t addr) {
    uint32_t hi = addr >> 24;
    if (hi < 3) return (addr & 0x3FFFFF) >> 10;
    // v6.39: ALL ARM7 WRAM windows (private 0x03800000-0x0380FFFF AND the
    // shared-WRAM view 0x037F8000-0x037FFFFF, which the platform glue mirrors
    // onto the same 64 KB storage) collapse onto one 64-page space keyed by
    // the low 16 bits. Different virtual aliases of the same cell therefore
    // mark/check the SAME page; collisions between windows only cause a
    // harmless extra flush.
    if (hi == 3) {
        if (addr >= 0x037F8000u) return 4096u + ((addr & 0xFFFFu) >> 10);
        return 0xFFFFFFFFu;
    }
    if ((addr & 0xFF000000u) == 0x01000000u && addr < 0x01008000u) return 4160u + ((addr >> 10) & 31u);
    if (addr >= 0x027E0000u && addr < 0x02800000u) return 4192u + ((addr - 0x027E0000u) >> 10);
    return 0xFFFFFFFFu;
}

// v6.43: drop only the live blocks that OVERLAP one 1 KB page. The old
// jit_notify_write flushed the WHOLE cache on any write into a marked page:
// the game's heap / stack / stream buffers often sit in the same 1 KB page
// as compiled code, so a single data write discarded hundreds of good blocks
// and forced a full recompile of everything (on the PSP the recompile cost
// exceeded what the interpreter would have spent). Invalidating just the
// overlapping blocks is exactly as safe: a block can only be stale if the
// write landed inside the range it covers. Blocks are contiguous within one
// RAM window, so a numeric page range check over (code_page(pc) ..
// code_page(end-1)) is exact; different windows never alias each other
// because jit_code_page keys every window separately (v6.39 mapping).
static void jit_invalidate_page(JitCtx *j, uint32_t page) {
    int dropped = 0;
    for (int i = 0; i < j->block_count; i++) {
        JitBlock *b = &j->blocks[i];
        if (!b->valid) continue;
        uint32_t p0 = jit_code_page(b->arm_pc);
        if (p0 == 0xFFFFFFFFu) continue;
        uint32_t p1 = jit_code_page(b->arm_end - 1);
        if (p1 == 0xFFFFFFFFu) p1 = p0;
        if (page >= p0 && page <= p1) { b->valid = 0; dropped++; }
    }
    j->page_blocks += dropped;
    // v6.44: a page write may have replaced code the JIT refused to compile —
    // the new bytes may compile fine, so forget the declined verdicts there.
    for (int k = 0; k < JIT_DECLINED_TABLE; k++) {
        if (j->declined_used[k] && j->declined_page[k] == page) {
            j->declined_used[k] = 0;
            j->declined_count--;
        }
    }
}

void jit_notify_write(JitCtx *j, uint32_t addr) {
    if (!j->block_count && !j->declined_count) return;
    uint32_t page = jit_code_page(addr);
    if (page == 0xFFFFFFFFu) return;
#ifdef JIT_WR_DEBUG
    { static int n = 0; if (n++ < 400000) fprintf(stderr, "NOTIFY j=%s addr=%08x page=%u marked=%d\n", j->cpu->arch == 4 ? "7" : "9", addr, page, (j->page_marked[page >> 3] >> (page & 7)) & 1); }
#endif
    if (j->page_marked[page >> 3] & (1u << (page & 7))) {
        j->page_writes++;
        jit_invalidate_page(j, page);
    }
}
