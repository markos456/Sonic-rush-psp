#include <stdio.h>
#include <stdlib.h>
#include "arm.h"
#include <string.h>
#include "jit.h"

// v6.37: memory access goes through the fast accessors below. arch 4 (ARM7)
// uses its own decode (private WRAM), arch 5 (ARM9) the main-RAM one.
#define RD8(c,a)  ((c)->arch == 4 ? f7ld8(c,a)  : fld8(c,a))
#define RD16(c,a) ((c)->arch == 4 ? f7ld16(c,a) : fld16(c,a))
#define RD32(c,a) ((c)->arch == 4 ? f7ld32(c,a) : fld32(c,a))
#define WR8(c,a,v)  ((void)((c)->arch == 4 ? f7st8(c,a,v)  : fst8(c,a,v)))
#define WR16(c,a,v) ((void)((c)->arch == 4 ? f7st16(c,a,v) : fst16(c,a,v)))
#define WR32(c,a,v) ((void)((c)->arch == 4 ? f7st32(c,a,v) : fst32(c,a,v)))

// ================= v6.37: fast flat-RAM accessors =================
// The interpreter used to pay an indirect-call + decode for EVERY memory
// access (fetch included). On the PSP that alone was ~40% of the frame time.
// These accessors handle the plain RAM windows inline and defer everything
// else (IO, VRAM, TCM overlays, exotic maps) to the bus callbacks. They
// replicate the platform glue's decode exactly:
//   ARM9: 0x00000000-0x02FFFFFF -> main_ram[a & 0x3FFFFF] (0x03 shared WRAM etc. -> bus)
//         minus the ITCM/DTCM overlays inside 0x00000000-0x01FFFFFF
//   ARM7: 0x00000000-0x02FFFFFF -> main_ram[a & 0x3FFFFF]
//         0x03800000-0x0380FFFF -> arm7wram[a & 0xFFFF]
// ARM7 never has TCM (its fast_itcm_size/fast_dtcm_size stay 0).
static inline int fast9_ok(const ArmCpu *c, uint32_t a) {
    if (!c->fast_ram || a >> 24 > 2) return 0;
    if (c->fast_itcm_size && a < c->fast_itcm_size) return 0;
    if (c->fast_dtcm_size && (uint32_t)(a - c->fast_dtcm_base) < c->fast_dtcm_size) return 0;
    return 1;
}
static inline uint32_t fld32(ArmCpu *c, uint32_t a) {
    if ((a & 3) == 0 && fast9_ok(c, a)) { uint32_t v; memcpy(&v, c->fast_ram + (a & 0x3FFFFF), 4); return v; }
    return c->bus.r32(c->bus.ctx, a);
}
static inline uint16_t fld16(ArmCpu *c, uint32_t a) {
    if ((a >> 24) < 3 && (a & 1) == 0 && fast9_ok(c, a)) { uint16_t v; memcpy(&v, c->fast_ram + (a & 0x3FFFFF), 2); return v; }
    return c->bus.r16(c->bus.ctx, a);
}
static inline uint8_t fld8(ArmCpu *c, uint32_t a) {
    if ((a >> 24) < 3 && fast9_ok(c, a)) return c->fast_ram[a & 0x3FFFFF];
    return c->bus.r8(c->bus.ctx, a);
}
static inline void fst_wr_notify(ArmCpu *c, uint32_t a) {
    if (c->fast_wr_count) (*c->fast_wr_count)++;
    if (c->jit) jit_notify_write(c->jit, a);
}
static inline void fst32(ArmCpu *c, uint32_t a, uint32_t v) {
    if ((a & 3) == 0 && fast9_ok(c, a)) { memcpy(c->fast_ram + (a & 0x3FFFFF), &v, 4); fst_wr_notify(c, a); return; }
    c->bus.w32(c->bus.ctx, a, v);
}
static inline void fst16(ArmCpu *c, uint32_t a, uint16_t v) {
    if ((a >> 24) < 3 && (a & 1) == 0 && fast9_ok(c, a)) { memcpy(c->fast_ram + (a & 0x3FFFFF), &v, 2); fst_wr_notify(c, a); return; }
    c->bus.w16(c->bus.ctx, a, v);
}
static inline void fst8(ArmCpu *c, uint32_t a, uint8_t v) {
    if ((a >> 24) < 3 && fast9_ok(c, a)) { c->fast_ram[a & 0x3FFFFF] = v; fst_wr_notify(c, a); return; }
    c->bus.w8(c->bus.ctx, a, v);
}
// ARM7 variant: additionally decode its private 64 KB WRAM window.
static inline int fast7_ok(ArmCpu *c, uint32_t a) {
    uint32_t hi = a >> 24;
    // 0x03800000-0x0380FFFF is the ARM7's private WRAM (never remapped).
    // 0x03000000-0x037FFFFF is the shared WRAM whose owner changes at runtime -> bus.
    if (hi == 3 && c->fast_wram7 && a >= 0x03800000u) return 1;
    return fast9_ok(c, a);
}
static inline uint8_t *f7_ptr(ArmCpu *c, uint32_t a) {
    if ((a >> 24) == 3 && c->fast_wram7 && a >= 0x03800000u) return c->fast_wram7 + (a & 0xFFFF);
    return c->fast_ram + (a & 0x3FFFFF);
}
static inline uint32_t f7ld32(ArmCpu *c, uint32_t a) {
    if ((a & 3) == 0 && fast7_ok(c, a)) { uint32_t v; memcpy(&v, f7_ptr(c, a), 4); return v; }
    return c->bus.r32(c->bus.ctx, a);
}
static inline uint16_t f7ld16(ArmCpu *c, uint32_t a) {
    if ((a & 1) == 0 && fast7_ok(c, a)) { uint16_t v; memcpy(&v, f7_ptr(c, a), 2); return v; }
    return c->bus.r16(c->bus.ctx, a);
}
static inline uint8_t f7ld8(ArmCpu *c, uint32_t a) {
    if (fast7_ok(c, a)) return *f7_ptr(c, a);
    return c->bus.r8(c->bus.ctx, a);
}
static inline void f7st32(ArmCpu *c, uint32_t a, uint32_t v) {
    if ((a & 3) == 0 && fast7_ok(c, a)) { memcpy(f7_ptr(c, a), &v, 4); fst_wr_notify(c, a); return; }
    c->bus.w32(c->bus.ctx, a, v);
}
static inline void f7st16(ArmCpu *c, uint32_t a, uint16_t v) {
    if ((a & 1) == 0 && fast7_ok(c, a)) { memcpy(f7_ptr(c, a), &v, 2); fst_wr_notify(c, a); return; }
    c->bus.w16(c->bus.ctx, a, v);
}
static inline void f7st8(ArmCpu *c, uint32_t a, uint8_t v) {
    if (fast7_ok(c, a)) { *f7_ptr(c, a) = v; fst_wr_notify(c, a); return; }
    c->bus.w8(c->bus.ctx, a, v);
}

int thumb_step(ArmCpu *c);   // arm_thumb.c

int arm_mode_index(uint32_t m) {
    switch (m & 0x1F) {
    case 0x11: return 1; case 0x12: return 2; case 0x13: return 3;
    case 0x17: return 4; case 0x1B: return 5; default: return 0;
    }
}
static void switch_mode(ArmCpu *c, uint32_t newm) {
    int o = arm_mode_index(c->cpsr), n = arm_mode_index(newm);
    if (o == n) return;
    c->b_hi[o][0] = c->r[13]; c->b_hi[o][1] = c->r[14];
    if (o == 1) for (int i = 0; i < 5; i++) { c->b_lo[1][i] = c->r[8 + i]; c->r[8 + i] = c->b_lo[0][i]; }
    if (n == 1) for (int i = 0; i < 5; i++) { c->b_lo[0][i] = c->r[8 + i]; c->r[8 + i] = c->b_lo[1][i]; }
    c->r[13] = c->b_hi[n][0]; c->r[14] = c->b_hi[n][1];
}
void arm_set_cpsr(ArmCpu *c, uint32_t v) {
    switch_mode(c, v);
    c->cpsr = v;
}
void arm_reset(ArmCpu *c, int arch, ArmBus bus) {
    memset(c, 0, sizeof *c);
    c->arch = arch; c->bus = bus;
    c->cpsr = MODE_SVC | PSR_I | PSR_F;
    c->r[15] = c->vector_base;
}

int g_dbg_und_count = 0;
static void exception(ArmCpu *c, uint32_t mode, uint32_t vec, uint32_t lr) {
#ifdef DBG_WATCH
    if (mode == MODE_UND) {
        g_dbg_und_count++;
        fprintf(stderr, "UND EXCEPTION: pc=%08x ins=%08x lr=%08x cpsr=%08x arch=%d\n",
                c->r[15], (c->cpsr & 0x20) ? c->bus.r16(c->bus.ctx, c->r[15] & ~1u) : c->bus.r32(c->bus.ctx, c->r[15] & ~3u),
                lr, c->cpsr, c->arch);
    }
#endif
    uint32_t old = c->cpsr;
    arm_set_cpsr(c, (old & ~0x3Fu & ~PSR_T) | mode | PSR_I);   // switches banks
    c->spsr[arm_mode_index(mode)] = old;
    c->r[14] = lr;
    c->r[15] = c->vector_base + vec;
}
void arm_irq(ArmCpu *c) {
    if (c->cpsr & PSR_I) return;
    exception(c, MODE_IRQ, 0x18, c->r[15] + 4);
}

static inline int cond_pass(uint32_t cpsr, uint32_t cond) {
    int n = (cpsr >> 31) & 1, z = (cpsr >> 30) & 1, cf = (cpsr >> 29) & 1, v = (cpsr >> 28) & 1;
    switch (cond) {
    case 0: return z;            case 1: return !z;
    case 2: return cf;           case 3: return !cf;
    case 4: return n;            case 5: return !n;
    case 6: return v;            case 7: return !v;
    case 8: return cf && !z;     case 9: return !cf || z;
    case 10: return n == v;      case 11: return n != v;
    case 12: return !z && n == v; case 13: return z || n != v;
    default: return 1;
    }
}

static inline uint32_t ror32(uint32_t v, unsigned s) { s &= 31; return s ? (v >> s) | (v << (32 - s)) : v; }
static inline void set_nz(ArmCpu *c, uint32_t r) {
    c->cpsr = (c->cpsr & ~(PSR_N | PSR_Z)) | (r & PSR_N) | (r == 0 ? PSR_Z : 0);
}
static inline uint32_t add_cv(ArmCpu *c, uint32_t a, uint32_t b, uint32_t cin, int setflags) {
    uint64_t s = (uint64_t)a + b + cin;
    uint32_t r = (uint32_t)s;
    if (setflags) {
        uint32_t cf = (uint32_t)(s >> 32) & 1, v = (~(a ^ b) & (a ^ r)) >> 31;
        c->cpsr = (c->cpsr & ~(PSR_C | PSR_V)) | (cf ? PSR_C : 0) | (v ? PSR_V : 0);
        set_nz(c, r);
    }
    return r;
}

// Write PC from an ALU / load. interwork = take bit0 as Thumb flag.
static void write_pc(ArmCpu *c, uint32_t v, int interwork) {
    if (interwork) {
        if (v & 1) { c->cpsr |= PSR_T; c->r[15] = v & ~1u; }
        else       { c->cpsr &= ~PSR_T; c->r[15] = v & ~3u; }
    } else c->r[15] = v & ~3u;
}

// Shifted register operand. Returns value, *cout = shifter carry.
static uint32_t shift_op(ArmCpu *c, uint32_t v, uint32_t type, uint32_t amt, int by_reg, uint32_t *cout) {
    uint32_t cf = (c->cpsr >> 29) & 1;
    *cout = cf;
    switch (type) {
    case 0:   // LSL
        if (amt == 0) return v;
        if (amt < 32) { *cout = (v >> (32 - amt)) & 1; return v << amt; }
        if (amt == 32) { *cout = v & 1; return 0; }
        *cout = 0; return 0;
    case 1:   // LSR
        if (!by_reg && amt == 0) amt = 32;
        if (amt == 0) return v;
        if (amt < 32) { *cout = (v >> (amt - 1)) & 1; return v >> amt; }
        if (amt == 32) { *cout = v >> 31; return 0; }
        *cout = 0; return 0;
    case 2:   // ASR
        if (!by_reg && amt == 0) amt = 32;
        if (amt == 0) return v;
        if (amt < 32) { *cout = ((int32_t)v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt); }
        *cout = v >> 31; return (uint32_t)((int32_t)v >> 31);
    default:  // ROR / RRX
        if (!by_reg && amt == 0) { *cout = v & 1; return (cf << 31) | (v >> 1); }
        if (amt == 0) return v;
        amt &= 31;
        if (amt == 0) { *cout = v >> 31; return v; }
        *cout = (v >> (amt - 1)) & 1; return ror32(v, amt);
    }
}

static uint32_t sat_add(ArmCpu *c, int32_t a, int32_t b) {
    int64_t s = (int64_t)a + b;
    if (s > INT32_MAX) { c->cpsr |= PSR_Q; return 0x7FFFFFFFu; }
    if (s < INT32_MIN) { c->cpsr |= PSR_Q; return 0x80000000u; }
    return (uint32_t)s;
}
static uint32_t sat_sub(ArmCpu *c, int32_t a, int32_t b) {
    int64_t s = (int64_t)a - b;
    if (s > INT32_MAX) { c->cpsr |= PSR_Q; return 0x7FFFFFFFu; }
    if (s < INT32_MIN) { c->cpsr |= PSR_Q; return 0x80000000u; }
    return (uint32_t)s;
}
static int32_t half(uint32_t v, int top) { return top ? (int16_t)(v >> 16) : (int16_t)v; }

static uint32_t rot_load32(ArmCpu *c, uint32_t a) { return ror32(RD32(c, a & ~3u), (a & 3) * 8); }

static uint32_t spsr_get(ArmCpu *c) { return c->spsr[arm_mode_index(c->cpsr)]; }

static void do_msr(ArmCpu *c, uint32_t ins, uint32_t val) {
    uint32_t mask = 0;
    if (ins & (1u << 19)) mask |= 0xFF000000u;
    if (ins & (1u << 18)) mask |= 0x00FF0000u;
    if (ins & (1u << 17)) mask |= 0x0000FF00u;
    if (ins & (1u << 16)) mask |= 0x000000FFu;
    if (ins & (1u << 22)) {
        int mi = arm_mode_index(c->cpsr);
        if (mi == 0) return;                          // no SPSR in user/system
        c->spsr[mi] = (c->spsr[mi] & ~mask) | (val & mask);
    } else {
        if ((c->cpsr & 0x1F) == MODE_USR) mask &= 0xFF000000u;   // user mode: flags only
        arm_set_cpsr(c, (c->cpsr & ~mask) | (val & mask));
    }
}

void *g_ds7_trace_cpu = 0;
unsigned g_ds7_trace_n = 0;
unsigned g_ds7_trace_cap = 0;
uint32_t *g_ds7_trace_buf = 0;

// v6.39: optional lockstep-differ hook (NULL when unused).
void (*g_arm_step_hook)(const ArmCpu *c) = 0;

// v6.42: ring of the last JIT block entries per core. The UND watchdog in
// main_psp.c dumps it when the game derails on real hardware, so the next
// log pins down the offending block without another blind iteration.
static uint32_t jit_ring[2][16][2];   // [core][slot][pc, cpsr]
static int jit_ring_n[2] = {0, 0};
void jit_ring_note(int is7, uint32_t pc, uint32_t cpsr) {
    int ci = is7 ? 1 : 0;
    jit_ring[ci][jit_ring_n[ci]][0] = pc;
    jit_ring[ci][jit_ring_n[ci]][1] = cpsr;
    jit_ring_n[ci] = (jit_ring_n[ci] + 1) & 15;
}
int jit_ring_get(int is7, int slot, uint32_t *pc, uint32_t *cpsr) {
    int ci = is7 ? 1 : 0;
    int n = jit_ring_n[ci];
    int s = (n + 16 - 1 - (slot & 15)) & 15;   // slot 0 = most recent
    *pc = jit_ring[ci][s][0]; *cpsr = jit_ring[ci][s][1];
    return 1;
}

int arm_step(ArmCpu *c) {
#ifndef DS_NO_DEBUG_HOOKS      // v6.48 perf: the PSP build compiles the host-test debug hooks out of the hot path
    if (g_arm_step_hook) g_arm_step_hook(c);
    if (g_ds7_trace_buf && (void *)c == g_ds7_trace_cpu && g_ds7_trace_n < g_ds7_trace_cap) {
        if (g_ds7_trace_n == 0) fprintf(stderr, "[trace: first ARM7 pc=%08x]\n", c->r[15]);
        g_ds7_trace_buf[g_ds7_trace_n++] = c->r[15];
    }
    // v6.38 debug: catch the ARM7's SP collapsing on the JIT run (fallback path)
    if (g_ds7_trace_buf && c->arch == 4 && (void *)c != g_ds7_trace_cpu) {
        static int sp_logged = 0;
        if (!sp_logged && c->r[13] < 0x03800000) {
            sp_logged = 1;
            uint32_t pc = c->r[15];
            uint32_t ins = (c->cpsr & 0x20) ? c->bus.r16(c->bus.ctx, pc & ~1u) : c->bus.r32(c->bus.ctx, pc & ~3u);
            fprintf(stderr, "=== ARM7 SP collapse: pc=%08x ins=%08x sp=%08x lr=%08x cpsr=%08x\n", pc, ins, c->r[13], c->r[14], c->cpsr);
        }
    }
#endif
    // v6: JIT fast path. If the JIT is initialized, try to execute a
    // compiled block. Falls back to the interpreter if compilation fails
    // or JIT is disabled (host builds).
    if (c->jit) {
        extern int jit_execute(struct JitCtx *j, uint32_t pc, int thumb);
        jit_ring_note(c->arch == 4, c->r[15], c->cpsr);   // v6.42: UND forensics ring
        int cyc = jit_execute(c->jit, c->r[15], (c->cpsr & PSR_T) ? 1 : 0);
        if (cyc > 0) {
            c->cycles += cyc;
            return cyc;
        }
        // JIT couldn't handle this block — fall through to interpreter.
    }

    if (c->cpsr & PSR_T) return thumb_step(c);
    uint32_t pc = c->r[15];
    uint32_t ins = RD32(c, pc);
    uint32_t cond = ins >> 28;
    c->cycles++;
#define REG(n) ((n) == 15 ? pc + 8 : c->r[(n)])
    if (cond == 0xF) {
        if (c->arch >= 5 && (ins & 0x0E000000) == 0x0A000000) {       // BLX imm
            int32_t off = ((int32_t)(ins << 8) >> 6) + ((ins >> 23) & 2);
            c->r[14] = pc + 4;
            c->cpsr |= PSR_T;
            c->r[15] = (pc + 8 + (uint32_t)off) & ~1u;
            return 1;
        }
        c->r[15] = pc + 4; return 1;                                   // other unconditional space: NOP
    }
    if (!cond_pass(c->cpsr, cond)) { c->r[15] = pc + 4; return 1; }   // cond!=0xF here; AL(0xE) passes by default
    uint32_t next = pc + 4;
    int cyc = 1;

    switch ((ins >> 25) & 7) {
    case 0: case 1: {
        if (((ins >> 25) & 7) == 0) {
            // ---- special encodings in the "000" space ----
            if ((ins & 0x0FFFFFF0) == 0x012FFF10) {                    // BX
                uint32_t t = REG(ins & 15);
                if (t & 1) { c->cpsr |= PSR_T; c->r[15] = t & ~1u; } else { c->cpsr &= ~PSR_T; c->r[15] = t & ~3u; }
                return 3;
            }
            if (c->arch >= 5 && (ins & 0x0FFFFFF0) == 0x012FFF30) {     // BLX reg
                uint32_t t = REG(ins & 15);
                c->r[14] = pc + 4;
                if (t & 1) { c->cpsr |= PSR_T; c->r[15] = t & ~1u; } else { c->cpsr &= ~PSR_T; c->r[15] = t & ~3u; }
                return 3;
            }
            if (c->arch >= 5 && (ins & 0x0FFF0FF0) == 0x016F0F10) {     // CLZ
                uint32_t v = REG(ins & 15), n = 0;
                if (!v) n = 32; else while (!(v & 0x80000000u)) { v <<= 1; n++; }
                c->r[(ins >> 12) & 15] = n; c->r[15] = next; return 1;
            }
            if (c->arch >= 5 && (ins & 0x0F900FF0) == 0x01000050) {     // QADD/QSUB/QDADD/QDSUB
                int32_t m = (int32_t)REG(ins & 15), n = (int32_t)REG((ins >> 16) & 15);
                uint32_t r;
                switch ((ins >> 21) & 3) {
                case 0: r = sat_add(c, m, n); break;
                case 1: r = sat_sub(c, m, n); break;
                case 2: r = sat_add(c, m, (int32_t)sat_add(c, n, n)); break;
                default: r = sat_sub(c, m, (int32_t)sat_add(c, n, n)); break;
                }
                c->r[(ins >> 12) & 15] = r; c->r[15] = next; return 1;
            }
            if (c->arch >= 5 && (ins & 0x0F900090) == 0x01000080) {     // SMLAxy / SMLAWy / SMLALxy / SMULxy
                uint32_t rm = REG(ins & 15), rs = REG((ins >> 8) & 15);
                int x = (ins >> 5) & 1, y = (ins >> 6) & 1;
                uint32_t rdi = (ins >> 16) & 15, rni = (ins >> 12) & 15;
                switch ((ins >> 21) & 3) {
                case 0: {
                    int32_t p = half(rm, x) * half(rs, y);
                    int64_t s = (int64_t)p + (int32_t)REG(rni);
                    if (s != (int32_t)s) c->cpsr |= PSR_Q;
                    c->r[rdi] = (uint32_t)s; break; }
                case 1: {
                    int32_t p = (int32_t)(((int64_t)(int32_t)rm * half(rs, y)) >> 16);
                    if (!x) {
                        int64_t s = (int64_t)p + (int32_t)REG(rni);
                        if (s != (int32_t)s) c->cpsr |= PSR_Q;
                        c->r[rdi] = (uint32_t)s;
                    } else c->r[rdi] = (uint32_t)p;
                    break; }
                case 2: {
                    int64_t p = (int64_t)(half(rm, x) * half(rs, y));
                    uint64_t acc = ((uint64_t)c->r[rdi] << 32) | c->r[rni];
                    acc += (uint64_t)p;
                    c->r[rni] = (uint32_t)acc; c->r[rdi] = (uint32_t)(acc >> 32); break; }
                default:
                    c->r[rdi] = (uint32_t)(half(rm, x) * half(rs, y)); break;
                }
                c->r[15] = next; return 1;
            }
            if ((ins & 0x0FC000F0) == 0x00000090) {                     // MUL / MLA
                uint32_t rm = REG(ins & 15), rs = REG((ins >> 8) & 15), rn = REG((ins >> 12) & 15);
                uint32_t r = rm * rs + ((ins & (1u << 21)) ? rn : 0);
                c->r[(ins >> 16) & 15] = r;
                if (ins & (1u << 20)) set_nz(c, r);
                c->r[15] = next; return 3;
            }
            if ((ins & 0x0F8000F0) == 0x00800090) {                     // long multiply
                uint32_t rm = REG(ins & 15), rs = REG((ins >> 8) & 15);
                uint32_t lo = (ins >> 12) & 15, hi = (ins >> 16) & 15;
                uint64_t r;
                if (ins & (1u << 22)) r = (uint64_t)((int64_t)(int32_t)rm * (int32_t)rs);
                else r = (uint64_t)rm * rs;
                if (ins & (1u << 21)) r += ((uint64_t)c->r[hi] << 32) | c->r[lo];
                c->r[lo] = (uint32_t)r; c->r[hi] = (uint32_t)(r >> 32);
                if (ins & (1u << 20)) c->cpsr = (c->cpsr & ~(PSR_N | PSR_Z)) | ((r >> 63) ? PSR_N : 0) | (r == 0 ? PSR_Z : 0);
                c->r[15] = next; return 4;
            }
            if ((ins & 0x0FB00FF0) == 0x01000090) {                     // SWP / SWPB
                uint32_t addr = REG((ins >> 16) & 15), rm = REG(ins & 15), t;
                if (ins & (1u << 22)) { t = RD8(c, addr); WR8(c, addr, (uint8_t)rm); }
                else { t = rot_load32(c, addr); WR32(c, addr, rm); }
                c->r[(ins >> 12) & 15] = t; c->r[15] = next; return 4;
            }
            if ((ins & 0x0E000090) == 0x00000090 && (ins & 0x60)) {    // halfword / signed / doubleword transfers
                uint32_t rn = (ins >> 16) & 15, rd = (ins >> 12) & 15;
                int P = (ins >> 24) & 1, U = (ins >> 23) & 1, W = (ins >> 21) & 1, L = (ins >> 20) & 1, sh = (ins >> 5) & 3;
                uint32_t off = (ins & (1u << 22)) ? (((ins >> 4) & 0xF0) | (ins & 15)) : REG(ins & 15);
                uint32_t base = REG(rn);
                uint32_t addr = P ? (U ? base + off : base - off) : base;
                uint32_t wb = U ? base + off : base - off;
                int dword = !L && (sh & 2);
                if (dword) {
                    if (c->arch < 5) { c->r[15] = next; return 1; }
                    if (sh == 2) { c->r[rd] = RD32(c, addr); c->r[rd + 1] = RD32(c, addr + 4); }          // LDRD
                    else { WR32(c, addr, REG(rd)); WR32(c, addr + 4, REG(rd + 1)); }                        // STRD
                    if (!P || W) c->r[rn] = wb;
                } else if (L) {
                    uint32_t v;
                    if (sh == 1) v = RD16(c, addr & ~1u);
                    else if (sh == 2) v = (uint32_t)(int32_t)(int8_t)RD8(c, addr);
                    else v = (uint32_t)(int32_t)(int16_t)RD16(c, addr & ~1u);
                    if (!P || W) c->r[rn] = wb;
                    c->r[rd] = v;
                    if (rd == 15) { c->r[15] = v & ~3u; return 5; }
                } else {
                    WR16(c, addr & ~1u, (uint16_t)REG(rd));
                    if (!P || W) c->r[rn] = wb;
                }
                c->r[15] = next; return 2;
            }
            if ((ins & 0x0FBF0FFF) == 0x010F0000) {                     // MRS
                c->r[(ins >> 12) & 15] = (ins & (1u << 22)) ? spsr_get(c) : c->cpsr;
                c->r[15] = next; return 1;
            }
            if ((ins & 0x0FB0FFF0) == 0x0120F000) { do_msr(c, ins, REG(ins & 15)); c->r[15] = next; return 1; }   // MSR reg
        } else if ((ins & 0x0FB0F000) == 0x0320F000) {                   // MSR imm
            do_msr(c, ins, ror32(ins & 0xFF, ((ins >> 8) & 15) * 2)); c->r[15] = next; return 1;
        }
        // ---- data processing ----
        uint32_t op = (ins >> 21) & 15, S = (ins >> 20) & 1, rn = (ins >> 16) & 15, rd = (ins >> 12) & 15;
        if (op >= 8 && op <= 11 && !S) { c->r[15] = next; return 1; }     // unallocated: NOP
        uint32_t op2, sc;
        if (ins & (1u << 25)) {
            uint32_t rot = ((ins >> 8) & 15) * 2;
            op2 = ror32(ins & 0xFF, rot);
            sc = rot ? (op2 >> 31) : ((c->cpsr >> 29) & 1);
        } else {
            uint32_t rm = ins & 15, type = (ins >> 5) & 3, amt, v;
            if (ins & 0x10) {
                amt = c->r[(ins >> 8) & 15] & 0xFF;
                v = rm == 15 ? pc + 12 : c->r[rm];
                op2 = shift_op(c, v, type, amt, 1, &sc); cyc++;
            } else {
                amt = (ins >> 7) & 31; v = REG(rm);
                op2 = shift_op(c, v, type, amt, 0, &sc);
            }
        }
        uint32_t a = (rn == 15) ? ((ins & 0x10) && !(ins & (1u << 25)) ? pc + 12 : pc + 8) : c->r[rn];
        uint32_t cin = (c->cpsr >> 29) & 1, res = 0;
        int logical = 0;
        switch (op) {
        case 0: res = a & op2; logical = 1; break;
        case 1: res = a ^ op2; logical = 1; break;
        case 2: res = add_cv(c, a, ~op2, 1, S); break;
        case 3: res = add_cv(c, op2, ~a, 1, S); break;
        case 4: res = add_cv(c, a, op2, 0, S); break;
        case 5: res = add_cv(c, a, op2, cin, S); break;
        case 6: res = add_cv(c, a, ~op2, cin, S); break;
        case 7: res = add_cv(c, op2, ~a, cin, S); break;
        case 8: res = a & op2; logical = 1; break;
        case 9: res = a ^ op2; logical = 1; break;
        case 10: res = add_cv(c, a, ~op2, 1, 1); break;
        case 11: res = add_cv(c, a, op2, 0, 1); break;
        case 12: res = a | op2; logical = 1; break;
        case 13: res = op2; logical = 1; break;
        case 14: res = a & ~op2; logical = 1; break;
        default: res = ~op2; logical = 1; break;
        }
        int test = (op >= 8 && op <= 11);
        if (logical && S && !(rd == 15 && !test)) {
            c->cpsr = (c->cpsr & ~PSR_C) | (sc ? PSR_C : 0);
            set_nz(c, res);
        }
        if (test) { c->r[15] = next; return cyc; }
        if (rd == 15) {
            if (S) {                                                        // exception return: CPSR = SPSR
                uint32_t sp = spsr_get(c);
                arm_set_cpsr(c, sp);
                c->r[15] = res & ((sp & PSR_T) ? ~1u : ~3u);
            } else c->r[15] = res & ~3u;
            return cyc + 2;
        }
        c->r[rd] = res; c->r[15] = next; return cyc;
    }
    case 2: case 3: {                                                        // LDR / STR
        if (((ins >> 25) & 7) == 3 && (ins & 0x10)) { exception(c, MODE_UND, 0x04, pc + 4); return 3; }
        uint32_t rn = (ins >> 16) & 15, rd = (ins >> 12) & 15;
        int P = (ins >> 24) & 1, U = (ins >> 23) & 1, B = (ins >> 22) & 1, W = (ins >> 21) & 1, L = (ins >> 20) & 1;
        uint32_t off;
        if (((ins >> 25) & 7) == 2) off = ins & 0xFFF;
        else { uint32_t cc; off = shift_op(c, REG(ins & 15), (ins >> 5) & 3, (ins >> 7) & 31, 0, &cc); }
        uint32_t base = REG(rn);
        uint32_t addr = P ? (U ? base + off : base - off) : base;
        uint32_t wb = U ? base + off : base - off;
        if (L) {
            uint32_t v = B ? RD8(c, addr) : rot_load32(c, addr);
            if (!P || W) c->r[rn] = wb;
            if (rd == 15) { write_pc(c, v, c->arch >= 5); return 5; }
            c->r[rd] = v; c->r[15] = next; return 3;
        } else {
            uint32_t v = (rd == 15) ? pc + 12 : c->r[rd];
            if (B) WR8(c, addr, (uint8_t)v); else WR32(c, addr & ~3u, v);
            if (!P || W) c->r[rn] = wb;
            c->r[15] = next; return 2;
        }
    }
    case 4: {                                                                // LDM / STM
        uint32_t rn = (ins >> 16) & 15, list = ins & 0xFFFF;
        int P = (ins >> 24) & 1, U = (ins >> 23) & 1, S = (ins >> 22) & 1, W = (ins >> 21) & 1, L = (ins >> 20) & 1;
        uint32_t n = 0; for (int i = 0; i < 16; i++) n += (list >> i) & 1;
        uint32_t base = REG(rn), start, end;
        if (U) { start = P ? base + 4 : base; end = base + 4 * n; }
        else   { start = P ? base - 4 * n : base - 4 * n + 4; end = base - 4 * n; }
        if (n == 0) { end = U ? base + 0x40 : base - 0x40; if (W) c->r[rn] = end; c->r[15] = next; return 1; }
        uint32_t a = start & ~3u;
        int user_bank = S && !(L && (list & 0x8000));
        uint32_t saved_cpsr = c->cpsr;
        if (user_bank && arm_mode_index(c->cpsr) != 0) arm_set_cpsr(c, (c->cpsr & ~0x1Fu) | MODE_USR);   // transfer user-bank registers
        uint32_t wbv = end;
        for (int i = 0; i < 16; i++) {
            if (!((list >> i) & 1)) continue;
            if (L) { uint32_t v = RD32(c, a); if (i == 15) { c->r[15] = v; } else c->r[i] = v; }
            else WR32(c, a, i == 15 ? pc + 12 : c->r[i]);
            a += 4;
        }
        if (user_bank && arm_mode_index(saved_cpsr) != 0) { uint32_t keep = c->cpsr; arm_set_cpsr(c, saved_cpsr); (void)keep; }
        if (W && !(L && ((list >> rn) & 1))) {
            if (rn == 15) { } else c->r[rn] = wbv;
        }
        if (L && (list & 0x8000)) {
            uint32_t v = c->r[15];
            if (S) { uint32_t sp = spsr_get(c); arm_set_cpsr(c, sp); c->r[15] = v & ((sp & PSR_T) ? ~1u : ~3u); }
            else write_pc(c, v, c->arch >= 5);
            return n + 4;
        }
        c->r[15] = next; return (int)n + 1;
    }
    case 5: {                                                                // B / BL
        int32_t off = (int32_t)(ins << 8) >> 6;
        if (ins & (1u << 24)) c->r[14] = pc + 4;
        c->r[15] = pc + 8 + (uint32_t)off;
        return 3;
    }
    case 6: c->r[15] = next; return 1;                                       // coprocessor load/store: ignored
    default:
        if ((ins & 0x0F000000) == 0x0F000000) { exception(c, MODE_SVC, 0x08, pc + 4); return 3; }
        if ((ins & 0x0F000010) == 0x0E000010 && ((ins >> 8) & 15) == 15 && c->arch >= 5) {   // CP15 MRC/MCR
            uint32_t rd = (ins >> 12) & 15;
            if (ins & (1u << 20)) { uint32_t v = c->cp_read ? c->cp_read(c, ins) : 0; if (rd == 15) c->cpsr = (c->cpsr & 0x0FFFFFFFu) | (v & 0xF0000000u); else c->r[rd] = v; }
            else if (c->cp_write) c->cp_write(c, ins, REG(rd));
            c->r[15] = next; return 2;
        }
        exception(c, MODE_UND, 0x04, pc + 4);
        return 3;
    }
}

// =====================================================================
// Thumb state
// =====================================================================
static inline int32_t sx(uint32_t v, int bits) { return (int32_t)(v << (32 - bits)) >> (32 - bits); }
static void thumb_bx(ArmCpu *c, uint32_t t) {
    if (t & 1) c->r[15] = t & ~1u;
    else { c->cpsr &= ~PSR_T; c->r[15] = t & ~3u; }
}

int thumb_step(ArmCpu *c) {
    uint32_t pc = c->r[15];
    uint32_t ins = RD16(c, pc);
    uint32_t next = pc + 2, cyc = 1;
    c->cycles++;
    uint32_t rd, rs, rn, v, cc;
    switch (ins >> 11) {
    case 0: case 1: case 2: {                                        // format 1: shift by immediate
        rd = ins & 7; rs = (ins >> 3) & 7;
        v = shift_op(c, c->r[rs], (ins >> 11) & 3, (ins >> 6) & 31, 0, &cc);
        c->cpsr = (c->cpsr & ~PSR_C) | (cc ? PSR_C : 0);
        set_nz(c, v); c->r[rd] = v; break; }
    case 3: {                                                        // format 2: add/subtract
        rd = ins & 7; rs = (ins >> 3) & 7;
        v = (ins & (1u << 10)) ? ((ins >> 6) & 7) : c->r[(ins >> 6) & 7];
        c->r[rd] = (ins & (1u << 9)) ? add_cv(c, c->r[rs], ~v, 1, 1) : add_cv(c, c->r[rs], v, 0, 1);
        break; }
    case 4: case 5: case 6: case 7: {                                // format 3: immediate ops
        rd = (ins >> 8) & 7; v = ins & 255;
        switch ((ins >> 11) & 3) {
        case 0: c->r[rd] = v; set_nz(c, v); break;
        case 1: add_cv(c, c->r[rd], ~v, 1, 1); break;
        case 2: c->r[rd] = add_cv(c, c->r[rd], v, 0, 1); break;
        default: c->r[rd] = add_cv(c, c->r[rd], ~v, 1, 1); break;
        }
        break; }
    case 8: {
        if ((ins & 0x0400) == 0) {                                   // format 4: ALU
            uint32_t op = (ins >> 6) & 15, a, b;
            rd = ins & 7; rs = (ins >> 3) & 7; a = c->r[rd]; b = c->r[rs];
            uint32_t res = 0; int store = 1, logic = 0, shifted = 0;
            switch (op) {
            case 0: res = a & b; logic = 1; break;
            case 1: res = a ^ b; logic = 1; break;
            case 2: res = shift_op(c, a, 0, b & 0xFF, 1, &cc); shifted = 1; cyc++; break;
            case 3: res = shift_op(c, a, 1, b & 0xFF, 1, &cc); shifted = 1; cyc++; break;
            case 4: res = shift_op(c, a, 2, b & 0xFF, 1, &cc); shifted = 1; cyc++; break;
            case 5: res = add_cv(c, a, b, (c->cpsr >> 29) & 1, 1); break;
            case 6: res = add_cv(c, a, ~b, (c->cpsr >> 29) & 1, 1); break;
            case 7: res = shift_op(c, a, 3, b & 0xFF, 1, &cc); shifted = 1; cyc++; break;
            case 8: res = a & b; logic = 1; store = 0; break;
            case 9: res = add_cv(c, 0, ~b, 1, 1); break;
            case 10: add_cv(c, a, ~b, 1, 1); store = 0; break;
            case 11: add_cv(c, a, b, 0, 1); store = 0; break;
            case 12: res = a | b; logic = 1; break;
            case 13: res = a * b; logic = 1; cyc += 2; break;
            case 14: res = a & ~b; logic = 1; break;
            default: res = ~b; logic = 1; break;
            }
            if (shifted) { c->cpsr = (c->cpsr & ~PSR_C) | (cc ? PSR_C : 0); set_nz(c, res); }
            else if (logic) set_nz(c, res);
            if (store) c->r[rd] = res;
        } else {                                                     // format 5: hi-register ops / BX
            uint32_t op = (ins >> 8) & 3;
            rd = (ins & 7) | ((ins >> 4) & 8); rs = ((ins >> 3) & 15);
            uint32_t b = rs == 15 ? pc + 4 : c->r[rs];
            uint32_t a = rd == 15 ? pc + 4 : c->r[rd];
            if (op == 3) {
                if (ins & 0x80) { if (c->arch < 5) break; c->r[14] = next | 1; }   // BLX reg
                thumb_bx(c, b); return 3;
            }
            if (op == 1) { add_cv(c, a, ~b, 1, 1); break; }
            v = op == 0 ? a + b : b;
            if (rd == 15) { c->r[15] = v & ~1u; return 3; }
            c->r[rd] = v;
        }
        break; }
    case 9:                                                          // format 6: PC-relative load
        c->r[(ins >> 8) & 7] = RD32(c, ((pc + 4) & ~3u) + (ins & 255) * 4); cyc = 3; break;
    case 10: case 11: {
        rd = ins & 7; rn = c->r[(ins >> 3) & 7] + c->r[(ins >> 6) & 7];
        if (!(ins & 0x200)) {                                        // format 7: register offset
            int L = (ins >> 11) & 1, B = (ins >> 10) & 1;
            if (L) c->r[rd] = B ? RD8(c, rn) : rot_load32(c, rn);
            else if (B) WR8(c, rn, (uint8_t)c->r[rd]);
            else WR32(c, rn & ~3u, c->r[rd]);
        } else {                                                     // format 8: halfword / sign-extended
            int H = (ins >> 11) & 1, S = (ins >> 10) & 1;
            if (!S && !H) WR16(c, rn & ~1u, (uint16_t)c->r[rd]);
            else if (!S && H) c->r[rd] = RD16(c, rn & ~1u);
            else if (S && !H) c->r[rd] = (uint32_t)(int32_t)(int8_t)RD8(c, rn);
            else c->r[rd] = (uint32_t)(int32_t)(int16_t)RD16(c, rn & ~1u);
        }
        cyc = 2; break; }
    case 12: case 13: case 14: case 15: {                            // format 9: load/store with immediate offset
        int B = (ins >> 12) & 1, L = (ins >> 11) & 1;
        rd = ins & 7; uint32_t off = (ins >> 6) & 31;
        uint32_t a = c->r[(ins >> 3) & 7] + (B ? off : off * 4);
        if (L) c->r[rd] = B ? RD8(c, a) : rot_load32(c, a);
        else if (B) WR8(c, a, (uint8_t)c->r[rd]);
        else WR32(c, a & ~3u, c->r[rd]);
        cyc = 2; break; }
    case 16: case 17: {                                              // format 10: halfword with immediate offset
        rd = ins & 7;
        uint32_t a = c->r[(ins >> 3) & 7] + ((ins >> 6) & 31) * 2;
        if (ins & (1u << 11)) c->r[rd] = RD16(c, a & ~1u); else WR16(c, a & ~1u, (uint16_t)c->r[rd]);
        cyc = 2; break; }
    case 18: case 19: {                                              // format 11: SP-relative load/store
        rd = (ins >> 8) & 7; uint32_t a = c->r[13] + (ins & 255) * 4;
        if (ins & (1u << 11)) c->r[rd] = rot_load32(c, a); else WR32(c, a & ~3u, c->r[rd]);
        cyc = 2; break; }
    case 20: case 21:                                                // format 12: load address
        c->r[(ins >> 8) & 7] = ((ins & (1u << 11)) ? c->r[13] : ((pc + 4) & ~3u)) + (ins & 255) * 4; break;
    case 22: case 23: {
        if ((ins & 0xFF00) == 0xB000) {                              // format 13: add offset to SP
            uint32_t o = (ins & 0x7F) * 4; c->r[13] = (ins & 0x80) ? c->r[13] - o : c->r[13] + o;
        } else if ((ins & 0x0600) == 0x0400) {                       // format 14: push / pop
            int L = (ins >> 11) & 1, R = (ins >> 8) & 1; uint32_t list = ins & 255, n = 0;
            for (int i = 0; i < 8; i++) n += (list >> i) & 1;
            if (!L) {
                uint32_t a = c->r[13] - 4 * (n + (uint32_t)R); c->r[13] = a;
                // v6.42: word accesses are 4-aligned everywhere else in this
                // interpreter (ARM LDM/STM walk from `start & ~3`); align
                // PUSH/POP too, so the JIT's aligned word helper matches
                // exactly even with a transiently unaligned SP.
                for (int i = 0; i < 8; i++) if ((list >> i) & 1) { WR32(c, a & ~3u, c->r[i]); a += 4; }
                if (R) WR32(c, a & ~3u, c->r[14]);
            } else {
                uint32_t a = c->r[13];
                for (int i = 0; i < 8; i++) if ((list >> i) & 1) { c->r[i] = RD32(c, a & ~3u); a += 4; }
                if (R) {
                    v = RD32(c, a & ~3u); a += 4; c->r[13] = a;
                    if (c->arch >= 5) thumb_bx(c, v); else c->r[15] = v & ~1u;
                    return (int)n + 5;
                }
                c->r[13] = a;
            }
            cyc = n + 2;
        } else if (c->arch >= 5 && (ins & 0xFF00) == 0xBE00) {       // BKPT: treated as NOP here
        } else { exception(c, MODE_UND, 0x04, pc + 2); return 3; }
        break; }
    case 24: case 25: {                                              // format 15: multiple load/store
        int L = (ins >> 11) & 1; rn = (ins >> 8) & 7; uint32_t list = ins & 255, n = 0;
        for (int i = 0; i < 8; i++) n += (list >> i) & 1;
        uint32_t a = c->r[rn] & ~3u;
        if (n == 0) { c->r[rn] += 0x40; break; }
        for (int i = 0; i < 8; i++) {
            if (!((list >> i) & 1)) continue;
            if (L) c->r[i] = RD32(c, a); else WR32(c, a, c->r[i]);
            a += 4;
        }
        if (!(L && ((list >> rn) & 1))) c->r[rn] = a;
        cyc = n + 1; break; }
    case 26: case 27: {
        uint32_t cond = (ins >> 8) & 15;
        if (cond == 15) { exception(c, MODE_SVC, 0x08, pc + 2); return 3; }          // format 17: SWI
        if (cond == 14) { exception(c, MODE_UND, 0x04, pc + 2); return 3; }
        if (cond_pass(c->cpsr, cond)) { c->r[15] = pc + 4 + (uint32_t)(sx(ins & 255, 8) * 2); return 3; }   // format 16
        break; }
    case 28:                                                         // format 18: unconditional branch
        c->r[15] = pc + 4 + (uint32_t)(sx(ins & 0x7FF, 11) * 2); return 3;
    case 29:                                                         // BLX suffix (ARMv5)
        if (c->arch < 5 || (ins & 1)) { exception(c, MODE_UND, 0x04, pc + 2); return 3; }
        v = (c->r[14] + ((ins & 0x7FF) << 1)) & ~3u;
        c->r[14] = next | 1; c->cpsr &= ~PSR_T; c->r[15] = v; return 3;
    case 30:                                                         // BL prefix
        c->r[14] = pc + 4 + (uint32_t)(sx(ins & 0x7FF, 11) << 12); break;
    default:                                                         // BL suffix
        v = c->r[14] + ((ins & 0x7FF) << 1);
        c->r[14] = next | 1; c->r[15] = v; return 3;
    }
    c->r[15] = next;
    return (int)cyc;
}
