// DS system glue (v5). See dssys.h for the public surface.
//
// Improvements over v3:
//   * IPC flush: each frame, after the regular run loop, we run a short
//     "drain" pass that lets the ARM9 and ARM7 consume any FIFO data the
//     other one queued. This is the fix for the Sonic Rush "display off"
//     hang: both CPUs were blocked in VBlankIntrWait, waiting on IPC.
//   * Save state: dump/load the entire DsSys + DsMem + Ds7 to a binary file.
//   * Frame-skip: the host can set s->frame_skip = N to skip N frames of
//     rendering (the CPU still runs, just no texture upload). Useful at
//     333 MHz when a game can't sustain 60 FPS.
//   * Fast-forward: run N extra emulation frames per host frame.
#include "dssys.h"
#include "ds_pitch_table.h"
#include "jit.h"
#include "dsspu.h"
#include <string.h>
#include <stdio.h>
#ifdef DS_TRACE
#include <stdio.h>
typedef struct { uint32_t pc, addr, val, lr; uint8_t cpu, w, size; } TraceEnt;
static TraceEnt tr_ring[2][256]; static unsigned tr_n[2];
static TraceEnt ipc_ring[2][64]; static unsigned ipc_n[2];
static void tr_add(DsSys *s, int cpu, int w, int size, uint32_t addr, uint32_t val) {
    if ((addr >> 24) != 4) return;
    uint32_t o = addr & 0xFFFFFF;
    if (o == 0x214 || o == 0x006 || o == 0x004) { }   /* keep: interesting */
    int ci = cpu == 7;
    if (o >= 0x180 && o < 0x18C) { TraceEnt *q = &ipc_ring[ci][ipc_n[ci]++ & 63]; q->pc = (cpu == 9 ? s->c9.cpu.r[15] : s->c7.cpu.r[15]); q->lr = (cpu == 9 ? s->c9.cpu.r[14] : s->c7.cpu.r[14]); q->addr = addr; q->val = val; q->cpu = (uint8_t)cpu; q->w = (uint8_t)w; q->size = (uint8_t)size; }
    TraceEnt *e = &tr_ring[ci][tr_n[ci]++ & 255];
    e->pc = (cpu == 9 ? s->c9.cpu.r[15] : s->c7.cpu.r[15]); e->addr = addr; e->val = val; e->cpu = (uint8_t)cpu; e->w = (uint8_t)w; e->size = (uint8_t)size;
}
void ds_trace_ipc_dump(int cpu, int last) {
    int ci = cpu == 7; unsigned shown = 0;
    for (unsigned i = ipc_n[ci]; i > 0 && shown < (unsigned)last && ipc_n[ci] - i < 64; i--) {
        TraceEnt *e = &ipc_ring[ci][(i - 1) & 63];
        printf("  ARM%d pc=%08x lr=%08x %c%d %08x = %08x\n", e->cpu, e->pc, e->lr, e->w ? 'W' : 'R', e->size * 8, e->addr, e->val); shown++;
    }
    printf("  (total IPC-register accesses by ARM%d: %u)\n", cpu, ipc_n[ci]);
}
void ds_trace_dump(int cpu, int last) {
    int ci = cpu == 7; unsigned shown = 0;
    for (unsigned i = tr_n[ci]; i > 0 && shown < (unsigned)last && tr_n[ci] - i < 256; i--) {
        TraceEnt *e = &tr_ring[ci][(i - 1) & 255];
        printf("  ARM%d pc=%08x %c%d %08x = %08x\n", e->cpu, e->pc, e->w ? 'W' : 'R', e->size * 8, e->addr, e->val); shown++;
    }
}
#define TRACE(s,cpu,w,size,a,v) tr_add((s),(cpu),(w),(size),(a),(v))
#else
#define TRACE(s,cpu,w,size,a,v) ((void)0)
#endif

// ======================= ARM9 memory map =======================
// The DS ARM9 mirrors main RAM (4 MB at 0x02000000) at several addresses:
//   0x00000000-0x003FFFFF = cached mirror (instruction cache area)
//   0x02000000-0x023FFFFF = main RAM (data, uncached)
//   0x02400000-0x027FFFFF = mirror (sometimes used for uncached access)
//   0x02800000-0x02FFFFFF = mirror
// Addresses 0x00000000-0x01FFFFFF all alias to main RAM with a 4 MB mask.
// Without this mirror, game code that places its IRQ handler at e.g. 0x01FF8000
// (a cached address) would read as zero and never execute.
static void ioh_add(DsSys *s, int cpu7, uint32_t a);

static uint8_t *fast9(DsSys *s, uint32_t a) {
    if (s->itcm_on && a < s->itcm_size) return &s->itcm[a & 0x7FFF];
    if (s->dtcm_on && a - s->dtcm_base < s->dtcm_size) return &s->dtcm[(a - s->dtcm_base) & 0x3FFF];
    switch (a >> 24) {
    case 0: case 1: return &s->mem.main_ram[a & 0x3FFFFF];  // cached mirror
    case 2: return &s->mem.main_ram[a & 0x3FFFFF];
    case 3: switch (s->mem.io[0x247] & 3) {                       // WRAMCNT: who owns the shared 32 KB
            case 0: return &s->swram[a & 0x7FFF];
            case 1: return &s->swram[0x4000 + (a & 0x3FFF)];
            case 2: return &s->swram[a & 0x3FFF];
            default: return &s->junk[0]; }
    }
    return 0;
}
static uint32_t rd32(void *x, uint32_t a) {
    DsSys *s = x; uint8_t *p = fast9(s, a);
    if (p) { uint32_t v; memcpy(&v, p, 4); return v; }
    switch (a >> 24) {
    case 4: case 5: case 6: case 7: { uint32_t v = dsmem_r32(&s->mem, a); ioh_add(s, 0, a); TRACE(s, 9, 0, 4, a, v); return v; }
    case 0x08: case 0x09: case 0x0A: return 0xFFFFFFFFu;
    case 0xFF: return a >= 0xFFFF0000u ? 0xEAFFFFFEu : 0;
    }
    return 0;
}
static uint16_t rd16(void *x, uint32_t a) {
    DsSys *s = x; uint8_t *p = fast9(s, a);
    if (p) { uint16_t v; memcpy(&v, p, 2); return v; }
    switch (a >> 24) {
    case 4: case 5: case 6: case 7: { uint16_t v = dsmem_r16(&s->mem, a); ioh_add(s, 0, a); TRACE(s, 9, 0, 2, a, v); return v; }
    case 0x08: case 0x09: case 0x0A: return 0xFFFF;
    }
    return (uint16_t)(rd32(x, a & ~3u) >> ((a & 2) * 8));
}
static uint8_t rd8(void *x, uint32_t a) {
    DsSys *s = x; uint8_t *p = fast9(s, a);
    if (p) return *p;
    switch (a >> 24) {
    case 4: case 5: case 6: case 7: { uint8_t v = dsmem_r8(&s->mem, a); ioh_add(s, 0, a); TRACE(s, 9, 0, 1, a, v); return v; }
    case 0x08: case 0x09: case 0x0A: return 0xFF;
    }
    return (uint8_t)(rd32(x, a & ~3u) >> ((a & 3) * 8));
}
static void jit_wr_notify(DsSys *s, uint32_t a) {
    // v6.37: RAM writes can modify code the JIT has already compiled
    // (Sonic Rush decompresses code into main RAM). Flush stale blocks.
    if (s->c9.cpu.jit) jit_notify_write(s->c9.cpu.jit, a);
    if (s->c7.cpu.jit) jit_notify_write(s->c7.cpu.jit, a);
}

// v6.39: dsmem-level SMC hook (slow-path writes: shared WRAM, TCM, DMA).
// v6.44 CRITICAL PERF FIX. The v6.43 real-hardware log showed the JIT9 line
// with fl=328..773 FULL-CACHE FLUSHES PER 120 FRAMES (~6 per frame) and
// comp=~1100 recompiles per frame — the JIT spent more time recompiling than
// the interpreter spent running. The source: this hook flushed BOTH JITs on
// EVERY write to 0x04000240-0x04000249 — but that range is VRAMCNT_A..I plus
// WRAMCNT (0x247), and Sonic Rush rewrites VRAM bank mappings ~6x per frame
// for its texture streaming. VRAM bank remaps cannot invalidate any compiled
// block: the JIT only ever compiles code from main RAM / WRAM / ITCM / DTCM
// (jit_code_page maps nothing in VRAM), so the ARM9's and ARM7's code pages
// are unaffected. Now:
//   * 0x04000240-0x04000246, 0x04000248-0x04000249 (VRAMCNT): NO flush;
//   * 0x04000247 (WRAMCNT — shared-WRAM ownership, both cores' 0x03xxxxx
//     windows) and 0x04000204/0x04000206 (EXMEMCNT, ARM7 windows): flush
//     ONLY when the register VALUE actually changed (the hook runs before
//     the write lands, so comparing io[] against a shadow detects real
//     changes; identical rewrites — the usual case — are free).
static void dsmem_jit_wr_hook(void *ctx, uint32_t a, uint32_t val, int size) {
    DsSys *s = (DsSys *)ctx;
    uint32_t o = a & 0x0FFFFFFFu;
    if (o == 0x04000204u || o == 0x04000206u) {
        // EXMEMCNT: affects the ARM7's slot/shared-window decode only.
        // Flush ONLY when the value actually changes (the usual pattern is
        // the same value rewritten over and over).
        static uint32_t sh204 = 0xFFFFFFFFu, sh206 = 0xFFFFFFFFu;
        uint32_t *sh = (o == 0x04000204u) ? &sh204 : &sh206;
        if ((val & 0xFFFF) != *sh) {
            *sh = val & 0xFFFF;
            if (s->c7.cpu.jit) jit_flush_all(s->c7.cpu.jit, 1);
        }
        return;
    }
    if (o == 0x04000247u) {
        static uint32_t sh247 = 0xFFFFFFFFu;
        if ((val & 0xFF) != sh247) {
            sh247 = val & 0xFF;
            if (s->c9.cpu.jit) jit_flush_all(s->c9.cpu.jit, 1);
            if (s->c7.cpu.jit) jit_flush_all(s->c7.cpu.jit, 1);
        }
        return;
    }
    // 0x04000240-0x04000246 / 0x04000248-0x04000249 = VRAMCNT A..I: falls
    // through to the normal write notify (no flush — see the comment above).
    jit_wr_notify(s, a);
}
#ifdef DBG_WATCH
#include <stdio.h>
void dbg_watch_hit(int cpu, uint32_t a, uint32_t v, int size);
int dbg_watch_enabled(void);
uint32_t dbg_watch_lo(void);
uint32_t dbg_watch_hi(void);
#endif
static void wr32(void *x, uint32_t a, uint32_t v) {
#ifdef DBG_WATCH
    if (dbg_watch_enabled() && a >= dbg_watch_lo() && a < dbg_watch_hi())
        dbg_watch_hit(9, a, (uint32_t)v, 32);
#endif
#ifdef DBG_WATCH
    if (dbg_watch_enabled() && a >= dbg_watch_lo() && a < dbg_watch_hi())
        dbg_watch_hit(9, a, v, 32);
#endif
    DsSys *s = x; s->wr9++; uint8_t *p = fast9(s, a);
    if (p) { memcpy(p, &v, 4); jit_wr_notify(s, a); return; }
    switch (a >> 24) { case 4: case 5: case 6: case 7: TRACE(s, 9, 1, 4, a, v); dsmem_w32(&s->mem, a, v); }
}
static void wr16(void *x, uint32_t a, uint16_t v) {
#ifdef DBG_WATCH
    if (dbg_watch_enabled() && a >= dbg_watch_lo() && a < dbg_watch_hi())
        dbg_watch_hit(9, a, (uint32_t)v, 16);
#endif
    DsSys *s = x; s->wr9++; uint8_t *p = fast9(s, a);
    if (p) { memcpy(p, &v, 2); jit_wr_notify(s, a); return; }
    switch (a >> 24) { case 4: case 5: case 6: case 7: TRACE(s, 9, 1, 2, a, v); dsmem_w16(&s->mem, a, v); }
}
static void wr8(void *x, uint32_t a, uint8_t v) {
#ifdef DBG_WATCH
    if (dbg_watch_enabled() && a >= dbg_watch_lo() && a < dbg_watch_hi())
        dbg_watch_hit(9, a, (uint32_t)v, 8);
#endif
    DsSys *s = x; s->wr9++; uint8_t *p = fast9(s, a);
    if (p) { *p = v; jit_wr_notify(s, a); return; }
    switch (a >> 24) { case 4: case 5: case 6: case 7: TRACE(s, 9, 1, 1, a, v); dsmem_w8(&s->mem, a, v); }
}

// ======================= ARM7 memory map =======================
static uint8_t *fast7(DsSys *s, uint32_t a) {
    if (!s) return 0;
    switch (a >> 24) {
    case 0: case 1: return &s->mem.main_ram[a & 0x3FFFFF];  // cached mirror
    case 2: return &s->mem.main_ram[a & 0x3FFFFF];
    case 3:
        if (a >= 0x03800000u) return &s->arm7wram[a & 0xFFFF];
        switch (s->mem.io[0x247] & 3) {
        case 0: return &s->arm7wram[a & 0xFFFF];                  // ARM9 owns the shared RAM: ARM7 sees its own WRAM mirrored
        case 1: return &s->swram[a & 0x3FFF];
        case 2: return &s->swram[0x4000 + (a & 0x3FFF)];
        default: return &s->swram[a & 0x7FFF]; }
    }
    return 0;
}
static uint32_t rd32_7(void *x, uint32_t a) {
    DsSys *s = x; uint8_t *p = fast7(s, a);
    if (p) { uint32_t v; memcpy(&v, p, 4); return v; }
    if ((a >> 24) == 4) { uint32_t v = ds7_io_read(&s->io7, a, 4); ioh_add(s, 1, a); TRACE(s, 7, 0, 4, a, v); return v; }
    if (a < 0x4000) return 0xEAFFFFFEu;
    if ((a >> 24) >= 8 && (a >> 24) <= 0x0A) return 0xFFFFFFFFu;
    return 0;
}
static uint16_t rd16_7(void *x, uint32_t a) {
    DsSys *s = x; uint8_t *p = fast7(s, a);
    if (p) { uint16_t v; memcpy(&v, p, 2); return v; }
    if ((a >> 24) == 4) { uint16_t v = (uint16_t)ds7_io_read(&s->io7, a, 2); ioh_add(s, 1, a); TRACE(s, 7, 0, 2, a, v); return v; }
    return (uint16_t)(rd32_7(x, a & ~3u) >> ((a & 2) * 8));
}
static uint8_t rd8_7(void *x, uint32_t a) {
    DsSys *s = x; uint8_t *p = fast7(s, a);
    if (p) return *p;
    if ((a >> 24) == 4) return (uint8_t)ds7_io_read(&s->io7, a, 1);
    return (uint8_t)(rd32_7(x, a & ~3u) >> ((a & 3) * 8));
}
static void wr32_7(void *x, uint32_t a, uint32_t v) {
#ifdef DBG_WATCH
    if (dbg_watch_enabled() && a >= dbg_watch_lo() && a < dbg_watch_hi())
        dbg_watch_hit(9, a, (uint32_t)v, 32);
#endif
#ifdef DBG_WATCH
    if (dbg_watch_enabled() && a >= dbg_watch_lo() && a < dbg_watch_hi())
        dbg_watch_hit(7, a, v, 32);
#endif
    DsSys *s = x; s->wr7++; uint8_t *p = fast7(s, a);
    if (p) { memcpy(p, &v, 4); jit_wr_notify(s, a); return; }   // v6.39: WRAM writes can hit code
    if ((a >> 24) == 4) { jit_wr_notify(s, a); TRACE(s, 7, 1, 4, a, v); ds7_io_write(&s->io7, a, 4, v); }
}
static void wr16_7(void *x, uint32_t a, uint16_t v) {
#ifdef DBG_WATCH
    if (dbg_watch_enabled() && a >= dbg_watch_lo() && a < dbg_watch_hi())
        dbg_watch_hit(9, a, (uint32_t)v, 16);
#endif
    DsSys *s = x; s->wr7++; uint8_t *p = fast7(s, a);
    if (p) { memcpy(p, &v, 2); jit_wr_notify(s, a); return; }   // v6.39
    if ((a >> 24) == 4) { jit_wr_notify(s, a); TRACE(s, 7, 1, 2, a, v); ds7_io_write(&s->io7, a, 2, v); }
}
static void wr8_7(void *x, uint32_t a, uint8_t v) {
#ifdef DBG_WATCH
    if (dbg_watch_enabled() && a >= dbg_watch_lo() && a < dbg_watch_hi())
        dbg_watch_hit(9, a, (uint32_t)v, 8);
#endif
    DsSys *s = x; s->wr7++; uint8_t *p = fast7(s, a);
    if (p) { *p = v; jit_wr_notify(s, a); return; }             // v6.39
    if ((a >> 24) == 4) { jit_wr_notify(s, a); ds7_io_write(&s->io7, a, 1, v); }
}

// ======================= IPC / video event glue =======================
static uint32_t ipc9_read(void *x, uint32_t reg, int size) { return ds_ipc_read(&((DsSys *)x)->io7, 0, reg, size); }
static void ipc9_write(void *x, uint32_t reg, int size, uint32_t v) { ds_ipc_write(&((DsSys *)x)->io7, 0, reg, size, v); }
static void video_ev(void *x, int ev, uint32_t line) { ds7_event(&((DsSys *)x)->io7, ev, line); }

// ======================= CP15 (ARM9) =======================
static void tcm_update(DsSys *s) {
    uint32_t n = (s->dtcm_reg >> 1) & 0x1F; if (n > 22) n = 22;
    s->dtcm_base = s->dtcm_reg & 0xFFFFF000u; s->dtcm_size = 512u << n;
    n = (s->itcm_reg >> 1) & 0x1F; if (n > 22) n = 22;
    s->itcm_size = 512u << n;
    // v6.37: mirror the overlay windows into the interpreter fast path
    s->c9.cpu.fast_dtcm_base = s->dtcm_base;
    s->c9.cpu.fast_dtcm_size = s->dtcm_on ? s->dtcm_size : 0;
    s->c9.cpu.fast_itcm_size = s->itcm_on ? (s->itcm_reg == 0 ? 0 : s->itcm_size) : 0;
}
static uint32_t cp15_read(ArmCpu *c, uint32_t ins) {
    DsSys *s = c->bus.ctx;
    uint32_t crn = (ins >> 16) & 15, crm = ins & 15, op2 = (ins >> 5) & 7;
    if (crn == 0) return op2 == 0 ? 0x41059461u : op2 == 1 ? 0x0F0D2112u : 0x00140180u;
    if (crn == 1 && crm == 0) return s->cp15_ctrl;
    if (crn == 9 && crm == 1) return op2 == 0 ? s->dtcm_reg : s->itcm_reg;
    return 0;
}
static void cp15_write(ArmCpu *c, uint32_t ins, uint32_t v) {
    DsSys *s = c->bus.ctx;
    uint32_t crn = (ins >> 16) & 15, crm = ins & 15, op2 = (ins >> 5) & 7;
    if (crn == 1 && crm == 0) {
        s->cp15_ctrl = v; s->dtcm_on = (v >> 16) & 1; s->itcm_on = (v >> 18) & 1;
        c->vector_base = (v & (1u << 13)) ? 0xFFFF0000u : 0;
        tcm_update(s);   // v6.37: refresh the fast-path TCM mirrors too
    } else if (crn == 9 && crm == 1) {
        if (op2 == 0) s->dtcm_reg = v; else s->itcm_reg = v;
        tcm_update(s);
    } else if (crn == 7 && ((crm == 0 && op2 == 4) || (crm == 8 && op2 == 2))) s->c9.halted = 1;
}

// ======================= HLE BIOS (both CPUs) =======================
#define CRD8(k,a)   ((k)->cpu.bus.r8((k)->cpu.bus.ctx, (a)))
#define CRD16(k,a)  ((k)->cpu.bus.r16((k)->cpu.bus.ctx, (a)))
#define CRD32(k,a)  ((k)->cpu.bus.r32((k)->cpu.bus.ctx, (a)))
#define CWR8(k,a,v)  ((k)->cpu.bus.w8((k)->cpu.bus.ctx, (a), (v)))
#define CWR16(k,a,v) ((k)->cpu.bus.w16((k)->cpu.bus.ctx, (a), (v)))
#define CWR32(k,a,v) ((k)->cpu.bus.w32((k)->cpu.bus.ctx, (a), (v)))

static uint32_t flags_addr(DsSys *s, DsCore *k) { return k->is7 ? 0x0380FFF8u : s->dtcm_base + 0x3FF8; }
static uint32_t handler_addr(DsSys *s, DsCore *k) { return k->is7 ? 0x0380FFFCu : s->dtcm_base + 0x3FFC; }
static int core_irq_pending(DsSys *s, DsCore *k) { return k->is7 ? ds7_irq_pending(&s->io7) : dsio_irq_pending(&s->mem); }
static int core_irq_wake(DsSys *s, DsCore *k) {
    if (k->is7) return ds7_irq_wake(&s->io7);
    return (dsmem_r32(&s->mem, 0x04000210) & dsmem_r32(&s->mem, 0x04000214)) != 0;
}

static void swi_return(DsCore *k) {
    ArmCpu *c = &k->cpu;
    uint32_t sp = c->spsr[arm_mode_index(c->cpsr)], lr = c->r[14];
    arm_set_cpsr(c, sp);
    c->r[15] = lr & ((sp & PSR_T) ? ~1u : ~3u);
}
static void unpack_put(DsCore *k, uint32_t dst, uint32_t *out, int vram, uint16_t *pend, int *have, uint8_t b) {
    if (vram) { if (!*have) { *pend = b; *have = 1; } else { CWR16(k, dst + *out - 1, (uint16_t)(*pend | (b << 8))); *have = 0; } }
    else CWR8(k, dst + *out, b);
    (*out)++;
}
static void lz77(DsCore *k, uint32_t src, uint32_t dst, int vram) {
    uint32_t hdr = CRD32(k, src); src += 4;
    uint32_t size = hdr >> 8, out = 0; uint16_t pend = 0; int have = 0;
    while (out < size) {
        uint8_t flags = CRD8(k, src++);
        for (int i = 0; i < 8 && out < size; i++, flags <<= 1) {
            if (flags & 0x80) {
                uint8_t b0 = CRD8(k, src++), b1 = CRD8(k, src++);
                uint32_t len = (uint32_t)(b0 >> 4) + 3, disp = (((uint32_t)(b0 & 15) << 8) | b1) + 1;
                while (len-- && out < size) {
                    uint8_t b = (vram && have && disp == 1) ? (uint8_t)pend : CRD8(k, dst + out - disp);
                    unpack_put(k, dst, &out, vram, &pend, &have, b);
                }
            } else unpack_put(k, dst, &out, vram, &pend, &have, CRD8(k, src++));
        }
    }
}
static void rlunc(DsCore *k, uint32_t src, uint32_t dst, int vram) {
    uint32_t hdr = CRD32(k, src); src += 4;
    uint32_t size = hdr >> 8, out = 0; uint16_t pend = 0; int have = 0;
    while (out < size) {
        uint8_t f = CRD8(k, src++);
        if (f & 0x80) { uint32_t n = (f & 0x7F) + 3; uint8_t v = CRD8(k, src++); while (n-- && out < size) unpack_put(k, dst, &out, vram, &pend, &have, v); }
        else { uint32_t n = (f & 0x7F) + 1; while (n-- && out < size) unpack_put(k, dst, &out, vram, &pend, &have, CRD8(k, src++)); }
    }
}

static int hle_swi(DsSys *s, DsCore *k) {
    ArmCpu *c = &k->cpu;

    // CRITICAL: If we're re-entering this SWI after an IRQ interrupted an
    // IntrWait, swi_wait is already set. In that case LR points to irq_ret
    // (not the game code), so reading the SWI number from LR-4 would give
    // garbage. Skip the decode entirely and go straight to the flag check.
    // Without this, the CPU loops forever: swi_pc -> garbage SWI -> swi_return
    // -> irq_ret -> hle_irq_exit -> swi_pc -> ...
    if (k->swi_wait) {
        // SWI 0x06 (HALT): wake on ANY pending IRQ, regardless of I flag.
        // The CPU wakes when IE & IF != 0. If I=0, the IRQ handler runs
        // first (via arm_irq in run_core), then we return to the game.
        // If I=1, we skip the handler and return directly.
        if (k->swi_wait == 2) {
            // HALT: just return to the game code. The IRQ (if any) has
            // already been handled by run_core's arm_irq call.
            k->swi_wait = 0;
            k->halted = 0;
            c->r[14] = k->swi_saved_lr;
            return 1;   // call swi_return -> back to game
        }
        // IntrWait (swi_wait == 1): check the flag
        uint32_t fa = flags_addr(s, k);
        uint32_t f = CRD32(k, fa);
        if (f & k->wait_mask) {
            CWR32(k, fa, f & ~k->wait_mask);
            k->swi_wait = 0;
            k->wait_mask = 0;
            k->halted = 0;
            c->r[14] = k->swi_saved_lr;
            return 1;
        }
        k->halted = 1;
        return 0;
    }

    uint32_t sp = c->spsr[arm_mode_index(c->cpsr)], lr = c->r[14];
    uint32_t num = (sp & PSR_T) ? (CRD16(k, (lr - 2) & ~1u) & 0xFF) : ((CRD32(k, (lr - 4) & ~3u) >> 16) & 0xFF);
    uint32_t r0 = c->r[0], r1 = c->r[1], r2 = c->r[2];
    switch (num) {
    case 0x03: break;
    case 0x04: case 0x05: {
        uint32_t mask = (num == 5) ? 1u : r1, discard = (num == 5) ? 1u : r0;
        uint32_t fa = flags_addr(s, k);
        // First call: save the game's LR so we can return after the wait.
        k->swi_saved_lr = c->r[14];
        if (discard) CWR32(k, fa, CRD32(k, fa) & ~mask);
        if (k->is7) s->io7.ime = 1; else dsmem_w32(&s->mem, 0x04000208, 1);
        k->swi_wait = 1; k->wait_mask = mask;
        c->cpsr &= ~PSR_I;
        // Check immediately — the flag might already be set.
        uint32_t f = CRD32(k, fa);
        if (f & k->wait_mask) {
            CWR32(k, fa, f & ~k->wait_mask);
            k->swi_wait = 0;
            c->r[14] = k->swi_saved_lr;
            return 1;
        }
        k->halted = 1; return 0; }
    case 0x06: /* HALT — pause CPU until an IRQ fires */
        // Save the game's return address so we can return after wake.
        // Without this, the CPU stays at the SWI vector (0x08/0xFFFF0008)
        // and re-executes HALT in an infinite loop when IRQs are masked (I=1).
        k->swi_saved_lr = c->r[14];
        k->swi_wait = 2;   // 2 = HALT (distinct from IntrWait's 1)
        k->halted = 1;
        break;
    case 0x09: {
        int32_t n = (int32_t)r0, d = (int32_t)r1, q, r;
        if (d == 0) { q = n < 0 ? -1 : 1; r = n; }
        else if (n == INT32_MIN && d == -1) { q = INT32_MIN; r = 0; }
        else { q = n / d; r = n % d; }
        c->r[0] = (uint32_t)q; c->r[1] = (uint32_t)r; c->r[3] = (uint32_t)(q < 0 ? -(int64_t)q : q);
        break; }
    case 0x0B: {
        uint32_t cnt = r2 & 0x1FFFFF, fill = (r2 >> 24) & 1, w32 = (r2 >> 26) & 1;
        if (w32) { uint32_t v = fill ? CRD32(k, r0) : 0; for (uint32_t i = 0; i < cnt; i++) CWR32(k, r1 + 4 * i, fill ? v : CRD32(k, r0 + 4 * i)); }
        else { uint16_t v = fill ? CRD16(k, r0) : 0; for (uint32_t i = 0; i < cnt; i++) CWR16(k, r1 + 2 * i, fill ? v : CRD16(k, r0 + 2 * i)); }
        break; }
    case 0x0C: {
        uint32_t cnt = (r2 & 0x1FFFFF), fill = (r2 >> 24) & 1; cnt = (cnt + 7) & ~7u;
        uint32_t v = fill ? CRD32(k, r0) : 0;
        for (uint32_t i = 0; i < cnt; i++) CWR32(k, r1 + 4 * i, fill ? v : CRD32(k, r0 + 4 * i));
        break; }
    case 0x0D: { uint32_t v = r0, root = 0; for (int b = 15; b >= 0; b--) { uint32_t t = root | (1u << b); if ((uint64_t)t * t <= v) root = t; } c->r[0] = root; break; }
    case 0x0E: {                                                    // GetCRC16(initial, ptr, length)
        uint16_t crc = (uint16_t)r0;
        for (uint32_t i = 0; i < r2; i++) { crc ^= CRD8(k, r1 + i); for (int b = 0; b < 8; b++) crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0xA001) : (uint16_t)(crc >> 1); }
        c->r[0] = crc; break; }
    case 0x0F: c->r[0] = 0; break;
    case 0x1B: /* ARM7 BIOS GetPitchTable (old SDK) */
        if (k->is7 && r0 < 768u) c->r[0] = ds_arm7_pitch_table[r0];
        break;
    case 0x1C: /* ARM7 BIOS GetPitchTable (newer SDK — same function, different SWI number) */
        if (k->is7 && r0 < 768u) c->r[0] = ds_arm7_pitch_table[r0];
        break;
    case 0x11: lz77(k, r0, r1, 0); break;
    case 0x12: lz77(k, r0, r1, 1); break;
    case 0x14: rlunc(k, r0, r1, 0); break;
    case 0x15: rlunc(k, r0, r1, 1); break;
    case 0x07: k->halted = 1; break;                                // Sleep: treated as Halt
    case 0x08: break;                                               // SoundBias
    default: k->unknown_swi_count++; k->last_unknown_swi = num; break;
    }
    return 1;
}
static void hle_irq_entry(DsSys *s, DsCore *k) {
    ArmCpu *c = &k->cpu;
    k->irq_count++;

    // v6: When an IRQ fires, set the corresponding bit in the BIOS IRQ
    // flag word so IntrWait can detect it. The game's IRQ handler is
    // supposed to do this, but some games have handlers that don't
    // set the flag correctly (or at all). By setting it here we ensure
    // IntrWait always wakes up when the requested IRQ fires.
    if (!k->is7) {
        uint32_t ie = dsmem_r32(&s->mem, 0x04000210);
        uint32_t ifl = dsmem_r32(&s->mem, 0x04000214);
        uint32_t fired = ie & ifl;
        if (fired) {
            uint32_t fa = flags_addr(s, k);
            CWR32(k, fa, CRD32(k, fa) | fired);
        }
    } else {
        uint32_t fired = s->io7.ie & s->io7.ifl;
        if (fired) {
            uint32_t fa = flags_addr(s, k);
            CWR32(k, fa, CRD32(k, fa) | fired);
        }
    }

    uint32_t sp = c->r[13] - 24;
    uint32_t regs[6] = {c->r[0], c->r[1], c->r[2], c->r[3], c->r[12], c->r[14]};
    for (int i = 0; i < 6; i++) CWR32(k, sp + 4 * i, regs[i]);
    c->r[13] = sp;
    uint32_t h = CRD32(k, handler_addr(s, k));
    c->r[14] = k->irq_ret;
    if (h & 1) { c->cpsr |= PSR_T; c->r[15] = h & ~1u; } else c->r[15] = h & ~3u;
}
static void hle_irq_exit(DsCore *k) {
    ArmCpu *c = &k->cpu;
    uint32_t sp = c->r[13];
    for (int i = 0; i < 4; i++) c->r[i] = CRD32(k, sp + 4 * i);
    c->r[12] = CRD32(k, sp + 16); uint32_t lr = CRD32(k, sp + 20);
    c->r[13] = sp + 24;
    uint32_t spsr = c->spsr[arm_mode_index(c->cpsr)];
    arm_set_cpsr(c, spsr);
    // If we were in the middle of an IntrWait SWI when the IRQ fired,
    // the saved LR is the IRQ return address (0xFFFF0040), not the game's
    // return address. Returning to lr-4 = 0xFFFF003C would read a garbage
    // SWI number. Instead, return to the SWI vector (swi_pc) so IntrWait
    // re-checks the flag. swi_wait is still 1, so hle_swi will skip the
    // first-call block and just check the flag.
    if (k->swi_wait) {
        c->r[15] = k->swi_pc;
    } else {
        c->r[15] = (lr - 4) & ((spsr & PSR_T) ? ~1u : ~3u);
    }
}

// ======================= ROM loading =======================
static uint32_t le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

int dssys_load_rom(DsSys *s, DsRomSource src) {
    uint8_t h[0x200];
    memset(s, 0, sizeof *s);
    dsmem_init(&s->mem);
    s->rom = src;
    s->mem.cart_read = src.read; s->mem.cart_ctx = src.ctx; s->mem.cart_size = src.size;
    if (src.read(src.ctx, 0, h, sizeof h)) return -1;
    memcpy(s->title, h, 12); memcpy(s->gamecode, h + 0x0C, 4);
    uint32_t a9off = le32(h + 0x20), a9ent = le32(h + 0x24), a9ram = le32(h + 0x28), a9sz = le32(h + 0x2C);
    uint32_t a7off = le32(h + 0x30), a7ent = le32(h + 0x34), a7ram = le32(h + 0x38), a7sz = le32(h + 0x3C);
    if (a9sz == 0 || a9sz > 0x400000 || a9ram < 0x02000000 || a9ram + a9sz > 0x02400000) return -2;
    if ((uint64_t)a9off + a9sz > src.size) return -3;
    if (src.read(src.ctx, a9off, s->mem.main_ram + (a9ram & 0x3FFFFF), a9sz)) return -4;
    if (a7ram >= 0x02000000 && a7ram + a7sz <= 0x02400000 && a7sz) src.read(src.ctx, a7off, s->mem.main_ram + (a7ram & 0x3FFFFF), a7sz);
    else if (a7ram >= 0x037F8000 && a7ram + a7sz <= 0x03810000 && a7sz) src.read(src.ctx, a7off, s->arm7wram + (a7ram - 0x037F8000), a7sz);
    uint8_t *sa = s->mem.main_ram + (a9ram & 0x3FFFFF);
    if (a9off == 0x4000 && a9sz >= 8 && memcmp(sa, "encryObj", 8) == 0) { uint32_t v = 0xE7FFDEFFu; memcpy(sa, &v, 4); memcpy(sa + 4, &v, 4); }
    memcpy(s->mem.main_ram + 0x3FFE00, h, 0x170);
    {   // boot information the firmware leaves in main RAM (SDK startup code reads these)
        uint32_t chip = 0x00003FC2u;                                  // chip id: Macronix, 64 MB
        if (src.size <= 0x04000000u) chip = 0x00003FC2u;
        if (src.size <= 0x02000000u) chip = 0x00001FC2u;
        if (src.size <= 0x01000000u) chip = 0x00000FC2u;
        uint8_t *r = s->mem.main_ram;
        memcpy(r + 0x3FF800, &chip, 4); memcpy(r + 0x3FF804, &chip, 4);  // 0x027FF800 / 0x027FF804
        memcpy(r + 0x3FFC00, &chip, 4);                                  // 0x027FFC00
        r[0x3FFC40] = 1; r[0x3FFC41] = 0;                                // 0x027FFC40: boot indicator = normal boot from cartridge
        memcpy(r + 0x3FFE00 + 0x170, h + 0x170, 0x30);
    }
    s->arm9_entry = a9ent; s->arm7_entry = a7ent; s->arm7_ram = a7ram; s->arm7_size = a7sz;

    s->mem.io[0x247] = 3;                                           // shared WRAM belongs to the ARM7 after boot
    s->mem.sys_ctx = s; s->mem.ipc_read = ipc9_read; s->mem.ipc_write = ipc9_write; s->mem.video_event = video_ev;

    ArmBus b9 = {rd32, rd16, rd8, wr32, wr16, wr8, s};
    arm_reset(&s->c9.cpu, 5, b9);
    s->c9.cpu.cp_read = cp15_read; s->c9.cpu.cp_write = cp15_write;
    // v6.37: interpreter fast path (flat main-RAM window + write counter)
    s->c9.cpu.fast_ram = s->mem.main_ram;
    s->c9.cpu.fast_wram7 = 0;
    s->c9.cpu.fast_wr_count = &s->wr9;
    s->c9.swi_pc = 0xFFFF0008u; s->c9.irq_pc = 0xFFFF0018u; s->c9.irq_ret = 0xFFFF0040u;
    s->cp15_ctrl = 0x00052078u; s->dtcm_on = 1; s->itcm_on = 1;
    s->dtcm_reg = 0x00800000u | (5u << 1); s->itcm_reg = 6u << 1;
    tcm_update(s);
    s->c9.cpu.vector_base = 0xFFFF0000u;
    arm_set_cpsr(&s->c9.cpu, MODE_SYS | PSR_I | PSR_F);
    s->c9.cpu.r[13] = s->dtcm_base + 0x3EC0;
    s->c9.cpu.b_hi[arm_mode_index(MODE_IRQ)][0] = s->dtcm_base + 0x3FA0;
    s->c9.cpu.b_hi[arm_mode_index(MODE_SVC)][0] = s->dtcm_base + 0x3FC0;
    s->c9.cpu.r[15] = a9ent;

    ArmBus b7 = {rd32_7, rd16_7, rd8_7, wr32_7, wr16_7, wr8_7, s};
    arm_reset(&s->c7.cpu, 4, b7);
    // v6.37: interpreter fast path (main RAM + private WRAM window)
    s->c7.cpu.fast_ram = s->mem.main_ram;
    s->c7.cpu.fast_wram7 = s->arm7wram;
    s->c7.cpu.fast_wr_count = &s->wr7;
    s->c7.is7 = 1; s->c7.swi_pc = 0x08; s->c7.irq_pc = 0x18; s->c7.irq_ret = 0x40;
    s->c7.cpu.vector_base = 0;
    arm_set_cpsr(&s->c7.cpu, MODE_SYS | PSR_I | PSR_F);
    s->c7.cpu.r[13] = 0x0380FF00u;
    s->c7.cpu.b_hi[arm_mode_index(MODE_IRQ)][0] = 0x0380FFB0u;
    s->c7.cpu.b_hi[arm_mode_index(MODE_SVC)][0] = 0x0380FFC0u;
    s->c7.cpu.r[15] = a7ent;
    s->mem.jit_wr_hook = dsmem_jit_wr_hook;
    s->mem.sys_ctx = s;
    ds7_init(&s->io7, &s->mem, &s->c7.cpu.bus, s->gamecode);
    memcpy(s->mem.main_ram + 0x3FFC80, s->io7.fw + 0x3FE00, 0x70);        // user settings copy at 0x027FFC80
    dsmem_sram_detect(&s->mem, h);
    return 0;
}

// ======================= running =======================
#define WRT(s) ((s)->wr9 + (s)->wr7)   // combined bus-write counter used by the cycle-window detector
int ds_idle_skip = 1;
int ds_idle_anchor7 = 0, ds_idle_anchor9 = 0;   // v6.44: set by the host (main_psp.c)
#define IDLE_ANCHOR_SKIP 15       // after an anchored spin is recognised: run 1 slice out of 16
#define IDLE_ANCHOR_MAX_AGE 4096

static void ioh_add(DsSys *s, int cpu7, uint32_t a) {
    unsigned i = (a >> 2) & 31;
    if (s->ioh_addr[cpu7][i] == a) s->ioh_cnt[cpu7][i]++;
    else if (s->ioh_cnt[cpu7][i] <= 1) { s->ioh_addr[cpu7][i] = a; s->ioh_cnt[cpu7][i] = 1; }
    else s->ioh_cnt[cpu7][i]--;
}

static inline void hot_add(DsCore *k, uint32_t pc) {
    unsigned i = (pc >> 2) & 63;
    for (int n = 0; n < 4; n++, i = (i + 1) & 63) {
        if (k->hot_pc[i] == pc) { k->hot_cnt[i]++; return; }
        if (k->hot_cnt[i] == 0) { k->hot_pc[i] = pc; k->hot_cnt[i] = 1; return; }
    }
    unsigned j = (pc >> 2) & 63;                  // table full here: age the first slot
    if (k->hot_cnt[j] > 1) k->hot_cnt[j]--; else { k->hot_pc[j] = pc; k->hot_cnt[j] = 1; }
}

// v6.44 anchor detector (ported from the FPS variant), called after every interpreted step.
// Returns 1 when the core is provably spinning: back at the anchor PC with identical
// registers/CPSR and no bus write by this core since the anchor.
static int idle_anchor_step(DsCore *k, const ArmCpu *c, uint32_t own_wr) {
    uint32_t pc = c->r[15];
    if (k->idle_avalid && pc == k->idle_apc) {
        k->dg_revisit++;
        uint32_t cur[17]; memcpy(cur, c->r, 16 * sizeof(uint32_t)); cur[16] = c->cpsr;
        uint32_t diff = 0;
        for (int i = 0; i < 17; i++) if (cur[i] != k->idle_aregs[i]) diff |= 1u << i;
        if (own_wr != k->idle_awr) k->dg_wblock++;
        else if (diff == 0) { k->dg_equal++; return 1; }
        else k->dg_diffmask |= diff;
        memcpy(k->idle_aregs, cur, sizeof cur); k->idle_awr = own_wr; k->idle_aage = 0;   // re-anchor here
    } else if (!k->idle_avalid || ++k->idle_aage > IDLE_ANCHOR_MAX_AGE) {
        k->idle_apc = pc; memcpy(k->idle_aregs, c->r, 16 * sizeof(uint32_t)); k->idle_aregs[16] = c->cpsr;
        k->idle_awr = own_wr; k->idle_aage = 0; k->idle_avalid = 1;
    }
    return 0;
}

#define IDLE_SKIP_SLICES 7      // after an idle spin is recognised: run 1 slice out of 8
#define IDLE_WINDOW_CYC 48      // v6.38: in-call check interval, in cycles (~the old 32 steps)

static inline void idle_snap(const ArmCpu *c, uint32_t *d) {
    memcpy(d, c->r, 16 * sizeof(uint32_t));
    d[16] = c->cpsr;
}

// v6.41: wall-clock frame guard, wired by the host (main_psp.c). The v6.38/
// v6.39 JIT watchdogs only ran BETWEEN frames — a JIT hang INSIDE one frame
// (exactly what usejit.txt did on real hardware: "emu frame 1: begin" with
// no "done") froze the whole PSP with zero diagnostics. Now: if an emulated
// frame takes longer than ~4 s of wall time (normal worst case ~0.3 s), the
// JIT is detached MID-FRAME and the interpreter continues from the exact CPU
// state; if even the interpreter cannot finish within another ~4 s, the
// frame is cut short so the emulator stays alive and logs. dssys_overrun:
// 0 = ok, 1 = JIT detached mid-frame, 2 = frame aborted.
uint64_t (*dssys_time_us)(void) = 0;
int dssys_overrun = 0;
// v6.42 debug: per-step (pc, cycles) trace for one core — cycle-parity hunting
int ds_cyc_trace = 0;
int ds_cyc_frame = 0;   // v6.42 debug: current frame number for the trace gate
static unsigned ds_cyc_slice = 0;   // v6.42 debug: current slice id
static uint64_t dssys_frame_deadline = 0;
unsigned long long g_quota9 = 0, g_quota7 = 0;   // v6.41 debug: cumulative quota charges
void (*dssys_slice_hook)(DsSys *s, unsigned slice_idx) = 0;   // v6.41 debug: per-slice state probe
static unsigned g_slice_idx = 0;

static void run_core(DsSys *s, DsCore *k, int32_t add) {
    ArmCpu *c = &k->cpu;
    k->quota += add;
    uint32_t *own_wrp = k->is7 ? &s->wr7 : &s->wr9;
    // v6.44 anchor detector: interpreter-run cores only (the JIT keeps its
    // cycle-window parity logic — a compiled block must never be cut early).
    int use_anchor = ds_idle_skip && !c->jit && (k->is7 ? ds_idle_anchor7 : ds_idle_anchor9);
    uint32_t wr0 = WRT(s);
    uint64_t steps0 = k->steps;
    int32_t quota0 = k->quota;   // v6.38: cycle-based idle detection (JIT blocks
                                 // make step counts meaningless — one call can
                                 // be a whole 256-instruction block)
    k->idle_win_ok = 0;
    if (k->halted) {
        if (core_irq_wake(s, k)) {
            k->halted = 0;
            // v6: DON'T zero the quota! If we clear it here, the CPU wakes
            // but never gets to execute (while loop sees quota=0). Leave
            // the quota as-is so the woken CPU can run immediately.
            k->idle_avalid = 0;
        }
        else { if (k->quota > 0) k->quota = 0; return; }
    }
    if (core_irq_pending(s, k) && !(c->cpsr & PSR_I)) { k->idle_skip = 0; k->idle_hn = 0; k->idle_askip = 0; k->idle_avalid = 0; arm_irq(c); }
    else if (use_anchor && k->idle_askip) {
        // anchored spin recognised earlier and no interrupt is deliverable: let most slices pass
        k->idle_askip--; k->idle_askipped++;
        if (k->quota > 0) k->quota = 0;
        return;
    }
    else if (ds_idle_skip && k->idle_skip) {
        // idle spin recognised earlier and no interrupt is deliverable: let most slices pass
        k->idle_skip--; k->idle_skipped++;
        if (k->quota > 0) k->quota = 0;
        return;
    }
    const int dbg_trace = ds_cyc_trace;      // v6.48 perf: read once per call, not once per instruction
    uint64_t qsum = 0;                       // v6.48 perf: debug quota counters kept in a register, added after the loop
    while (k->quota > 0 && !k->halted) {
        uint32_t pc = c->r[15];
        int cyc;
        if (pc == k->swi_pc) { if (hle_swi(s, k)) swi_return(k); cyc = 8; }
        else if (pc == k->irq_pc) { hle_irq_entry(s, k); cyc = 12; }
        else if (pc == k->irq_ret) { hle_irq_exit(k); cyc = 12; }
        else {
            // v6.42 SLICE-BOUNDARY PARITY: the interpreter stops the slice
            // after the instruction that exhausts the quota (quota <= 0) or
            // crosses the 48-cycle idle-window (snapshot -> maybe cut). A
            // compiled block used to run to its END, overshooting the boundary
            // by up to a whole block — the slice-end state drifted, IRQs landed
            // on different guest instructions and the ARM7's task switcher
            // saved/restored garbage contexts (the v6.41 real-hardware UND).
            // Now the block receives min(quota, idle-window remainder) in $a1
            // and stops after the SAME instruction the interpreter would.
            extern uint32_t jit_limit_current;
            if (c->jit) {            // v6.48 perf: the limit is only read by compiled blocks - skip the maths for the interpreter
                uint32_t lim = (uint32_t)k->quota;
                int idle_rem = IDLE_WINDOW_CYC - (int)k->idle_tick;
                if (idle_rem < 1) idle_rem = 1;
                if (ds_idle_skip && (uint32_t)idle_rem < lim) lim = (uint32_t)idle_rem;
                jit_limit_current = lim;
            }
            cyc = arm_step(c);
        }
        k->steps++;
        k->quota -= cyc;
        qsum += (uint32_t)cyc;
        if ((k->steps & 15) == 0) hot_add(k, pc);
        if (use_anchor && idle_anchor_step(k, c, *own_wrp)) {
            // closed cycle: devices only advance between calls, so the rest of this call would repeat it
            // exactly. End the call and let the next slices pass.
            k->idle_acut++;
            k->idle_askip = IDLE_ANCHOR_SKIP;
            k->quota = 0;
            break;
        }
        if (__builtin_expect(dbg_trace, 0) && ds_cyc_frame >= 1198 && k->is7) fprintf(stderr, "F%04d C%07u S7 pc=%08x cyc=%d q=%d cpsr=%08x\n", ds_cyc_frame, ds_cyc_slice, pc, cyc, k->quota, c->cpsr);
        // v6.41: mid-frame JIT hang guard (see dssys_time_us above). Checked
        // every 8192 steps so the cost is negligible. If the frame is over
        // budget while a JIT is attached, detach it — the interpreter
        // resumes from the exact CPU state and the frame completes.
        if ((k->steps & 8191) == 0 && dssys_time_us && !dssys_overrun
            && (s->c9.cpu.jit || s->c7.cpu.jit) && dssys_time_us() > dssys_frame_deadline) {
            s->c9.cpu.jit = NULL;
            s->c7.cpu.jit = NULL;
            dssys_overrun = 1;
        }
        if (k->is7 && s->io7.halt_req) { s->io7.halt_req = 0; k->halted = 1; static int hr=0; if (hr<3) { printf("ARM7 halt_req set! pc=%08x\n", (unsigned)c->r[15]); hr++; } }
        // v6.38: the window is measured in CONSUMED CYCLES, not steps — JIT
        // blocks charge interpreter-parity cycles, so this works for both.
        k->idle_tick += cyc;
        if (ds_idle_skip && k->idle_tick >= IDLE_WINDOW_CYC) {
            k->idle_tick -= IDLE_WINDOW_CYC;
            // Same registers + CPSR as IDLE_WINDOW_STEPS steps ago and no bus write in between:
            // the core is in a closed cycle, and devices only advance between calls, so the rest
            // of this call would repeat it exactly. End the call.
            uint32_t cur[17]; idle_snap(c, cur);
            if (k->idle_win_ok && WRT(s) == k->idle_win_wr && memcmp(cur, k->idle_win, sizeof cur) == 0) {
                k->idle_cut++;
                k->quota = 0;
                break;
            }
            memcpy(k->idle_win, cur, sizeof cur); k->idle_win_wr = WRT(s); k->idle_win_ok = 1;
        }
    }
    if (k->is7) g_quota7 += qsum; else g_quota9 += qsum;   // v6.41 debug counters (moved out of the per-step loop)
    if (ds_idle_skip && !k->halted) {
        // Slice-level detection: write-free slices whose end state repeats are an idle spin.
        // v6.38: "did some work" = consumed at least a few cycles, not steps.
        if (WRT(s) == wr0 && quota0 - k->quota >= 4) {
            uint32_t cur[17]; idle_snap(c, cur);
            int hit = 0;
            for (int i = 0; i < k->idle_hn; i++) if (memcmp(k->idle_hist[i], cur, sizeof cur) == 0) { hit = 1; break; }
            if (hit) { k->idle_skip = IDLE_SKIP_SLICES; k->idle_hn = 0; }
            else { memcpy(k->idle_hist[k->idle_hi], cur, sizeof cur); k->idle_hi = (k->idle_hi + 1) & 7; if (k->idle_hn < 8) k->idle_hn++; }
        } else k->idle_hn = 0;
    }
}

// v6.4: ARM7 time share per 64-cycle ARM9 slice. Real hardware: ARM7 33 MHz vs ARM9 67 MHz = 32.
// The old value (64) made the ARM7 idle loop eat ~480k interpreted steps per frame.
int ds_arm7_slice = 32;

// v6.38 host-test hook: one scheduler slice pair (lockstep divergence finder).
void dssys_run_slice_pair(DsSys *s) {
    run_core(s, &s->c9, 64);
    run_core(s, &s->c7, ds_arm7_slice);
    dsio_run(&s->mem, 64);
    ds7_run(&s->io7, 64);
}

// v6.43: WHERE does the frame's wall time go, per core? The old PROF only
// measured dssys_run_frame as one number (cpu=...), which hid the answer to
// "the ARM9 sleeps — what is eating 140 ms?". sceKernelGetSystemTimeWide is
// a syscall (~1 us on the PSP), so timing EVERY slice (8753 per frame) is
// out of the question; instead every 64th slice pair is timed and the sums
// are extrapolated by the host (x64, ~0.2% of the frame). The counters are
// printed and cleared by main_psp.c with each periodic log.
//   g_prof9_us   ARM9 slices (run_core of c9)
//   g_prof7_us   ARM7 slices (run_core of c7)
//   g_profdev_us device passes (dsio_run + ds7_run)
//   g_profdrain_us  the 3-round IPC drain at frame end (measured in full)
uint64_t g_prof9_us = 0, g_prof7_us = 0, g_profdev_us = 0, g_profdrain_us = 0;

void dssys_run_frame(DsSys *s) {
    int32_t budget = (int32_t)DS_CYC_PER_FRAME;
    const int32_t SLICE = 64;
    unsigned slice_n = 0;
    dssys_overrun = 0;
    if (dssys_time_us) dssys_frame_deadline = dssys_time_us() + 4000000ull;   // ~4 s wall budget
    while (budget > 0) {
        // v6: give ARM7 EQUAL time to ARM9. The ARM7 handles IPC commands
        // (sound, filesystem, etc.) that the ARM9 needs responses to.
        // If ARM7 gets less time, it falls behind and the ARM9 stalls.
        // v6.43: on sampled slices, time the three sections separately.
        uint64_t t9 = 0, t7 = 0, td = 0;
        int sample = ((slice_n & 63) == 0) && dssys_time_us;
        if (sample) t9 = dssys_time_us();
        run_core(s, &s->c9, SLICE);
        if (sample) { g_prof9_us += dssys_time_us() - t9; t7 = dssys_time_us(); }
        run_core(s, &s->c7, ds_arm7_slice);
        if (sample) { g_prof7_us += dssys_time_us() - t7; td = dssys_time_us(); }
        dsio_run(&s->mem, SLICE);
        ds7_run(&s->io7, SLICE);
        if (sample) g_profdev_us += dssys_time_us() - td;
        budget -= SLICE;
        slice_n++;
        unsigned slice_id = g_slice_idx++;
        ds_cyc_slice = slice_id;   // v6.42 debug
        if (dssys_slice_hook) dssys_slice_hook(s, slice_id);
        // v6.41: even with the JIT detached, an ARM-side livelock would spin
        // here forever; cut the frame short and let the shell keep running.
        if (dssys_time_us && dssys_time_us() > dssys_frame_deadline + 4000000ull) {
            dssys_overrun = 2;
            break;
        }
    }
    // v5: drain the IPC FIFOs so neither CPU stalls waiting for the other.
    // v6.43: measure the drain separately — it is up to 49k ARM9 + 32k ARM7
    // extra cycles per frame and the v6.42 log gives no way to see its share.
    if (dssys_time_us) {
        uint64_t tdr = dssys_time_us();
        dssys_ipc_flush(s);
        g_profdrain_us += dssys_time_us() - tdr;
    } else {
        dssys_ipc_flush(s);
    }
    // v6.45: one emulated frame = 1/60 s of sound. The SPU is tied to
    // emulated time, so pitch stays correct at any emulation speed; the PSP
    // host delivers the blocks to the hardware via a ring buffer + thread.
    dsspu_run_frame();
}

// v5: extra IPC drain pass. Runs a short CPU burst on both cores so any
// queued FIFO data gets consumed. This is what keeps Sonic Rush moving
// past its boot screen.
void dssys_ipc_flush(DsSys *s) {
    // v6: much longer IPC drain. The ARM9 sends commands to the ARM7 via
    // IPC FIFO, and the ARM7 needs time to process them and reply.
    // 16384 cycles per pass = ~8 scanlines of processing time.
    const int32_t DRAIN = 16384;
    // Round 1: ARM9 sends, ARM7 processes
    run_core(s, &s->c9, DRAIN);
    run_core(s, &s->c7, DRAIN);
    dsio_run(&s->mem, DRAIN);
    ds7_run(&s->io7, DRAIN);
    // Round 2: ARM7 replies, ARM9 consumes
    run_core(s, &s->c9, DRAIN);
    run_core(s, &s->c7, DRAIN);
    dsio_run(&s->mem, DRAIN);
    ds7_run(&s->io7, DRAIN);
    // Round 3: ARM9 continues with the reply
    run_core(s, &s->c9, DRAIN);
}

// ======================= save state (v5) =======================
#define SS_MAGIC 0x44535234u   // "DSR4"
#define SS_VERSION 4u   // v6.44: DsSys/DsCore layout changed (anchor detector, per-core write counters)

static uint32_t ss_stamp(void) { return (uint32_t)(uintptr_t)&dssys_save_state ^ ((uint32_t)sizeof(DsSys) * 2654435761u); }   // differs per build: pointers inside the state are build-specific
int dssys_save_state(DsSys *s, const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint32_t hdr[4] = { SS_MAGIC, SS_VERSION, ss_stamp(), (uint32_t)(sizeof(DsSys) + sizeof(DsMem) + sizeof(Ds7)) };
    fwrite(hdr, sizeof hdr, 1, f);
    // save the parts of DsSys that aren't transient (skip rom.read pointer etc — we patch it back on load)
    fwrite(s, sizeof *s, 1, f);
    fwrite(&s->mem, sizeof s->mem, 1, f);
    fwrite(&s->io7, sizeof s->io7, 1, f);
    fclose(f);
    return 0;
}

int dssys_load_state(DsSys *s, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    uint32_t hdr[4];
    if (fread(hdr, sizeof hdr, 1, f) != 1) { fclose(f); return -2; }
    if (hdr[0] != SS_MAGIC || hdr[1] != SS_VERSION || hdr[2] != ss_stamp()) { fclose(f); return -3; }   // wrong format or saved by another build: refuse before touching the running state
    DsRomSource saved_rom = s->rom;          // preserve the live ROM source
    if (fread(s, sizeof *s, 1, f) != 1) { fclose(f); return -4; }
    if (fread(&s->mem, sizeof s->mem, 1, f) != 1) { fclose(f); return -5; }
    if (fread(&s->io7, sizeof s->io7, 1, f) != 1) { fclose(f); return -6; }
    fclose(f);
    // patch back the live ROM source and the bus pointers
    s->rom = saved_rom;
    s->mem.cart_read = saved_rom.read; s->mem.cart_ctx = saved_rom.ctx; s->mem.cart_size = saved_rom.size;
    s->mem.sys_ctx = s; s->mem.ipc_read = ipc9_read; s->mem.ipc_write = ipc9_write; s->mem.video_event = video_ev;
    s->c9.cpu.bus.ctx = s; s->c7.cpu.bus.ctx = s;
    s->io7.video = &s->mem; s->io7.bus = &s->c7.cpu.bus;
    return 0;
}
