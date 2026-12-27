// ARM7TDMI (ARMv5T) / ARM946E-S (ARMv5TE) interpreter, portable C, no dependencies.
// One call to arm_step() executes one instruction (ARM or Thumb state).
// Memory goes through the bus callbacks. Coprocessor 15 and exceptions: see below.
#pragma once
#include <stdint.h>

// v6.42: UND-forensics ring — the last 16 JIT block entries per core.
// jit_ring_get(is7, slot, &pc, &cpsr): slot 0 = the most recent block entry.
void jit_ring_note(int is7, uint32_t pc, uint32_t cpsr);
int  jit_ring_get(int is7, int slot, uint32_t *pc, uint32_t *cpsr);

typedef struct ArmBus {
    uint32_t (*r32)(void *ctx, uint32_t addr);
    uint16_t (*r16)(void *ctx, uint32_t addr);
    uint8_t  (*r8)(void *ctx, uint32_t addr);
    void (*w32)(void *ctx, uint32_t addr, uint32_t v);
    void (*w16)(void *ctx, uint32_t addr, uint16_t v);
    void (*w8)(void *ctx, uint32_t addr, uint8_t v);
    void *ctx;
} ArmBus;

#define PSR_N (1u << 31)
#define PSR_Z (1u << 30)
#define PSR_C (1u << 29)
#define PSR_V (1u << 28)
#define PSR_Q (1u << 27)
#define PSR_I (1u << 7)
#define PSR_F (1u << 6)
#define PSR_T (1u << 5)
#define MODE_USR 0x10
#define MODE_FIQ 0x11
#define MODE_IRQ 0x12
#define MODE_SVC 0x13
#define MODE_ABT 0x17
#define MODE_UND 0x1B
#define MODE_SYS 0x1F

typedef struct ArmCpu ArmCpu;
struct ArmCpu {
    uint32_t r[16];            // r[15] = address of the instruction about to execute
    uint32_t cpsr;
    uint32_t spsr[6];          // banked, index by mode group (see mode_index)
    uint32_t b_lo[2][5];       // r8-r12: [0] normal, [1] FIQ
    uint32_t b_hi[6][2];       // r13,r14 per mode group
    ArmBus bus;
    int arch;                  // 4 = ARMv5T (ARM7), 5 = ARMv5TE (ARM9)
    uint32_t vector_base;      // 0x00000000, or 0xFFFF0000 for high vectors
    // Coprocessor hooks (CP15 on the ARM9). Return/accept the value of Rd for MRC/MCR.
    uint32_t (*cp_read)(ArmCpu *c, uint32_t ins);
    void     (*cp_write)(ArmCpu *c, uint32_t ins, uint32_t value);
    uint64_t cycles;
    // v6.37: fast flat-RAM access. Platform glue fills these in; the accessors
    // in arm.c use them for the hot main-RAM / ARM7-WRAM windows and fall back
    // to the bus callbacks for everything else (IO, VRAM, TCM overlays).
    uint8_t *fast_ram;         // main RAM base, 4 MB
    uint8_t *fast_wram7;       // ARM7 private WRAM base, 64 KB (ARM7 only)
    uint32_t fast_itcm_size;   // ITCM overlay size (0 = off) — region 0x00000000+
    uint32_t fast_dtcm_base;   // DTCM overlay base
    uint32_t fast_dtcm_size;   // DTCM overlay size (0 = off)
    uint32_t *fast_wr_count;   // bus write counter (idle detection), NULL = none
    // v6: JIT context pointer (NULL if JIT not initialized).
    // When non-NULL, arm_step() calls jit_execute() instead of interpreting.
    struct JitCtx *jit;
};

void arm_reset(ArmCpu *c, int arch, ArmBus bus);   // SVC mode, IRQ/FIQ masked, pc = vector_base
int  arm_step(ArmCpu *c);                          // returns cycles used (approximate: 1 + memory ops)
void arm_irq(ArmCpu *c);                           // take an IRQ if the I flag allows it
void arm_set_cpsr(ArmCpu *c, uint32_t v);          // handles register banking
int  arm_mode_index(uint32_t mode);
