extern int s_mips_trace;
#include <stdio.h>
#include <stdlib.h>
// ---------------- mini MIPS interpreter ----------------
typedef struct {
    uint32_t r[32];
    uint32_t hi, lo;
    uint64_t icount;
} MipsCpu;

static uint32_t helper_addrs[8];
static void init_helper_addrs(void) {
    helper_addrs[0] = (uint32_t)(uintptr_t)jit_helper_r32;
    helper_addrs[1] = (uint32_t)(uintptr_t)jit_helper_r8;
    helper_addrs[2] = (uint32_t)(uintptr_t)jit_helper_w32;
    helper_addrs[3] = (uint32_t)(uintptr_t)jit_helper_w8;
    helper_addrs[4] = (uint32_t)(uintptr_t)jit_helper_r16;
    helper_addrs[5] = (uint32_t)(uintptr_t)jit_helper_w16;
    helper_addrs[6] = (uint32_t)(uintptr_t)jit_helper_r8s;
    helper_addrs[7] = (uint32_t)(uintptr_t)jit_helper_r16s;
}
// call a C helper: r2 = a0, r5 = a1, r6 = a2 (matches the emitted convention:
// $a0 = cpu, $a1 = addr, $a2 = value)
static uint32_t call_helper(uint32_t addr, MipsCpu *m) {
    uint32_t a0 = m->r[4], a1 = m->r[5], a2 = m->r[6];
    if (addr == helper_addrs[0]) return jit_helper_r32((ArmCpu *)a0, a1);
    if (addr == helper_addrs[1]) return jit_helper_r8((ArmCpu *)a0, a1);
    if (addr == helper_addrs[2]) { jit_helper_w32((ArmCpu *)a0, a1, a2); return 0; }
    if (addr == helper_addrs[3]) { jit_helper_w8((ArmCpu *)a0, a1, (uint8_t)a2); return 0; }
    if (addr == helper_addrs[4]) return jit_helper_r16((ArmCpu *)a0, a1);
    if (addr == helper_addrs[5]) { jit_helper_w16((ArmCpu *)a0, a1, (uint16_t)a2); return 0; }
    if (addr == helper_addrs[6]) return jit_helper_r8s((ArmCpu *)a0, a1);
    if (addr == helper_addrs[7]) return jit_helper_r16s((ArmCpu *)a0, a1);
    fprintf(stderr, "mipsval: call to unknown helper %08x\n", addr);
    exit(3);
}

// v6.41: ABI-honest validation mode. A REAL MIPS callee clobbers the
// caller-saved registers ($at, $v0-$v1, $a0-$a3, $t0-$t9) and $ra (jal
// writes the return address into it). The old validator kept every modeled
// register pristine across helper calls, so any ABI violation in the
// generated code was invisible on the host and only froze the real PSP.
// With ABI mode on, helper calls trash those registers, $s0-$s7/$gp/$fp/
// $sp must survive the block (callee-saved), and a block that clobbers
// them or loops forever is reported instead of silently passing.
// Set DS_MIPS_ABI=0 to restore the old permissive behaviour.
static uint8_t s_abi_poison[4096];
// modeled stack for the emit_call_save/restore frames (used by abi_stack_check)
static uint32_t s_val_stack[8192];
static int s_abi_on = -1;
static int abi_on(void) {
    if (s_abi_on < 0) { const char *e = getenv("DS_MIPS_ABI"); s_abi_on = (e && e[0] == '0') ? 0 : 1; }
    return s_abi_on;
}
static uint32_t s_abi_ctr;
// v6.42: $a1 passed to every block = the slice-boundary limit. The unit tests
// leave the sentinel (never fires, matches the $fp ABI sentinel); the
// validator's jit_execute overwrites it with the scheduler's real limit so
// the A/B run exercises the same mid-block exits the PSP will take.
uint32_t mips_val_limit = 0xC0DE0030u;
// v6.41: bound the modeled stack. The classic ABI bug (helper jal trashing
// $ra, epilogue re-entering the restore sequence) makes the emulated $sp
// march up 64 bytes per iteration until it leaves the scratch stack — on
// the real PSP that same loop walks the caller's stack and freezes the
// system. Catch it here with a readable diagnostic instead of a segfault.
static void *abi_stack_check(uint32_t a, uint32_t size, uint32_t blkpc) {
    uintptr_t lo = (uintptr_t)s_val_stack, hi = lo + sizeof s_val_stack;
    uintptr_t ua = a;
    if (ua >= lo && ua + size <= hi) return (void *)ua;
    if (ua + size > hi && ua < hi + 0x100000) {
        fprintf(stderr, "mipsval: ABI VIOLATION: $sp runaway ABOVE the scratch stack (block pc=%08x) — this is the native-PSP freeze\n", blkpc);
        exit(4);
    }
    if (ua < lo && ua > lo - 0x100000) {
        fprintf(stderr, "mipsval: ABI VIOLATION: $sp runaway BELOW the scratch stack (block pc=%08x)\n", blkpc);
        exit(4);
    }
    return (void *)ua;
}
static void abi_clobber_caller_saved(MipsCpu *m) {
    uint32_t p = 0x5A000000u + (s_abi_ctr++ * 0x111111u);
    m->r[1] = p;                                   // $at
    m->r[3] = p + 1;                               // $v1 ($v0 keeps the result)
    m->r[4] = (uint32_t)(uintptr_t)(s_abi_poison + (s_abi_ctr & 255) * 8); // $a0: valid memory
    m->r[5] = p + 2; m->r[6] = p + 3; m->r[7] = p + 4;
    for (int i = 8; i <= 15; i++) m->r[i] = p + i; // $t0-$t7
    m->r[24] = p + 24; m->r[25] = p + 25;          // $t8-$t9
}
static void abi_set_callee_saved_sentinels(MipsCpu *m) {
    for (int i = 16; i <= 23; i++) m->r[i] = 0xC0DE0000u + (uint32_t)i;   // $s0-$s7
    m->r[28] = 0xC0DE0028u;                        // $gp
    m->r[30] = 0xC0DE0030u;                        // $fp
}
static void abi_check_callee_saved(const MipsCpu *m) {
    for (int i = 16; i <= 23; i++)
        if (m->r[i] != 0xC0DE0000u + (uint32_t)i) {
            fprintf(stderr, "mipsval: ABI VIOLATION: generated block clobbered callee-saved $s%d ($%d = %08x)\n", i - 16, i, m->r[i]);
            exit(5);
        }
    if (m->r[28] != 0xC0DE0028u) { fprintf(stderr, "mipsval: ABI VIOLATION: block clobbered $gp = %08x\n", m->r[28]); exit(5); }
    // v6.42: $fp now holds the slice limit the block was called with (the
    // block reads it, never writes it) — check against that instead.
    if (m->r[30] != mips_val_limit) { fprintf(stderr, "mipsval: ABI VIOLATION: block clobbered $fp = %08x (limit %08x)\n", m->r[30], mips_val_limit); exit(5); }
}

// Execute one compiled block. Returns the cycle count the block returns.
static int mips_run_block(JitCtx *j, JitBlock *blk, MipsCpu *m) {
    uint32_t *code = (uint32_t *)(j->code_cache + blk->mips_code_off);
    uint32_t nwords = blk->mips_size / 4;
    uint32_t pcw = 0;                       // word index
    m->r[4] = (uint32_t)(uintptr_t)j->cpu;  // $a0 = cpu
    // v6.42: $a1 = the slice-boundary limit. Default sentinel: the block
    // copies it into $fp, so it both matches the $fp callee-saved check
    // AND is huge enough that no per-instruction limit check ever fires here.
    m->r[5] = mips_val_limit;
    m->r[29] = (uint32_t)(uintptr_t)(s_val_stack + 4096); // scratch for emit_call_save/restore frames
    uint32_t sp0 = m->r[29];                // v6.41: $sp must be balanced at exit
    m->r[31] = 0xFFFFFFFC;                  // sentinel return address
    int abi = abi_on();
    if (abi) abi_set_callee_saved_sentinels(m);

    while (pcw < nwords) {
        if (m->icount > 5000000) {
            fprintf(stderr, "mipsval: ABI LOOP DETECTED: block pc=%08x (thumb=%d) executed >5M MIPS words without returning — this is the native-PSP freeze\n",
                    blk->arm_pc, blk->thumb);
            exit(4);
        }
        uint32_t ins = code[pcw];
        uint32_t op = ins >> 26;
        uint32_t rs = (ins >> 21) & 31, rt = (ins >> 16) & 31, rd = (ins >> 11) & 31;
        uint32_t sh = (ins >> 6) & 31, fn = ins & 63;
        int16_t imm = (int16_t)(ins & 0xFFFF);
        uint16_t uimm = (uint16_t)(ins & 0xFFFF);
        m->icount++;
        uint32_t npc = pcw + 1;             // default: next word
        static int wordtrace = -1;
    if (wordtrace == -1) wordtrace = s_mips_trace > 1 ? 1 : 0;
    if (wordtrace && pcw < 200 && pcw > 12) {
            const char *nm = "?";
            switch (op) {
            case 0: switch (fn) {
                case 0x00: nm = "sll"; break; case 0x02: nm="srl"; break; case 0x03: nm="sra"; break;
                case 0x04: nm="sllv"; break; case 0x06: nm="srlv"; break; case 0x07: nm="srav"; break;
                case 0x08: nm="jr"; break; case 0x10: nm="mfhi"; break; case 0x12: nm="mflo"; break;
                case 0x18: nm="mult"; break; case 0x21: nm="addu"; break; case 0x23: nm="subu"; break;
                case 0x24: nm="and"; break; case 0x25: nm="or"; break; case 0x26: nm="xor"; break;
                case 0x27: nm="nor"; break; case 0x2A: nm="slt"; break; case 0x2B: nm="sltu"; break; }
                break;
            case 0x02: nm="j"; break; case 0x03: nm="jal"; break;
            case 0x04: nm="beq"; break; case 0x05: nm="bne"; break;
            case 0x08: nm="addi"; break; case 0x09: nm="addiu"; break;
            case 0x0A: nm="slti"; break; case 0x0B: nm="sltiu"; break;
            case 0x0C: nm="andi"; break; case 0x0D: nm="ori"; break; case 0x0E: nm="xori"; break;
            case 0x0F: nm="lui"; break;
            case 0x23: nm="lw"; break; case 0x24: nm="lhu"; break; case 0x25: nm="lbu"; break;
            case 0x28: nm="sb"; break; case 0x29: nm="sh"; break; case 0x2B: nm="sw"; break; }
            fprintf(stderr, "  [%2u] %-5s %08x r%d=%08x r%d=%08x", pcw, nm, ins, rd, m->r[rd], rt, m->r[rt]);
            if (op==0x04||op==0x05) fprintf(stderr, " (rs=%d rt=%d)", m->r[rs], m->r[rt]);
            fprintf(stderr, "\n");
        }
        uint32_t dslot = 0; int has_dslot = 0;

        switch (op) {
        case 0: // SPECIAL
            switch (fn) {
            case 0x00: m->r[rd] = m->r[rt] << sh; break;               // sll
            case 0x02: m->r[rd] = m->r[rt] >> sh; break;               // srl
            case 0x03: m->r[rd] = (uint32_t)((int32_t)m->r[rt] >> sh); break; // sra
            case 0x04: m->r[rd] = m->r[rt] << (m->r[rs] & 31); break;  // sllv
            case 0x06: m->r[rd] = m->r[rt] >> (m->r[rs] & 31); break;  // srlv
            case 0x07: m->r[rd] = (uint32_t)((int32_t)m->r[rt] >> (m->r[rs] & 31)); break; // srav
            case 0x08: npc = m->r[rs] / 4; has_dslot = 1; break;       // jr
            case 0x09: fprintf(stderr, "mipsval: jalr not emitted\n"); exit(3);
            case 0x10: m->r[rd] = m->hi; break;                        // mfhi
            case 0x12: m->r[rd] = m->lo; break;                        // mflo
            case 0x18: { int64_t p = (int64_t)(int32_t)m->r[rs] * (int32_t)m->r[rt];
                         m->lo = (uint32_t)p; m->hi = (uint32_t)((uint64_t)p >> 32); break; } // mult
            case 0x19: { uint64_t p = (uint64_t)m->r[rs] * m->r[rt];
                         m->lo = (uint32_t)p; m->hi = (uint32_t)(p >> 32); break; } // multu
            case 0x20: m->r[rd] = m->r[rs] + m->r[rt]; break;          // add
            case 0x21: m->r[rd] = m->r[rs] + m->r[rt]; break;          // addu
            case 0x22: m->r[rd] = m->r[rs] - m->r[rt]; break;          // sub
            case 0x23: m->r[rd] = m->r[rs] - m->r[rt]; break;          // subu
            case 0x24: m->r[rd] = m->r[rs] & m->r[rt]; break;          // and
            case 0x25: m->r[rd] = m->r[rs] | m->r[rt]; break;          // or
            case 0x26: m->r[rd] = m->r[rs] ^ m->r[rt]; break;          // xor
            case 0x27: m->r[rd] = ~(m->r[rs] | m->r[rt]); break;       // nor
            case 0x2A: m->r[rd] = ((int32_t)m->r[rs] < (int32_t)m->r[rt]); break; // slt
            case 0x2B: m->r[rd] = (m->r[rs] < m->r[rt]); break;        // sltu
            default: fprintf(stderr, "mipsval: unknown SPECIAL fn=%02x at %s+%u\n", fn, "?", pcw); exit(3);
            }
            break;
        case 0x01: // REGIMM (bltz/bgez) — not emitted, but keep safe
            fprintf(stderr, "mipsval: REGIMM at +%u\n", pcw); exit(3);
        case 0x02: npc = ((ins & 0x3FFFFFF) * 4) / 4; has_dslot = 1; break;               // j
        case 0x03: {                                                                     // jal
            uint32_t t = ins & 0x3FFFFFF;
            uint32_t target = t * 4;
            int is_helper = (target == helper_addrs[0] || target == helper_addrs[1] ||
                             target == helper_addrs[2] || target == helper_addrs[3] ||
                             target == helper_addrs[4] || target == helper_addrs[5] ||
                             target == helper_addrs[6] || target == helper_addrs[7]);
            if (is_helper) {
                m->r[2] = call_helper(target, m);
                if (abi_on()) {
                    abi_clobber_caller_saved(m);      // real MIPS callee trashes caller-saved regs
                    // v6.42: hi/lo are caller-saved under the o32 ABI as well
                    // (GCC helpers that divide or multiply internally trash
                    // them). Poisoning them here keeps the generated code
                    // honest: mult+mflo pairs must stay adjacent.
                    m->hi = 0xDEAD0031u + s_abi_ctr;
                    m->lo = 0xDEAD0032u + s_abi_ctr;
                    m->r[31] = (pcw + 2) * 4;         // jal wrote the return address into $ra
                    m->r[2] = m->r[2];                // result survives in $v0
                }
                npc = pcw + 2; has_dslot = 0;   // helper returned; skip delay slot
            } else {
                has_dslot = 1;
                m->r[31] = (pcw + 2) * 4;
                npc = t;
            }
            break;
        }
        case 0x04: has_dslot = 1; if (m->r[rs] == m->r[rt]) npc = pcw + 1 + (uint32_t)(int16_t)(ins & 0xFFFF); break; // beq
        case 0x05: has_dslot = 1; if (m->r[rs] != m->r[rt]) npc = pcw + 1 + (uint32_t)(int16_t)(ins & 0xFFFF); break; // bne
        case 0x06: fprintf(stderr, "mipsval: blez\n"); exit(3);
        case 0x07: fprintf(stderr, "mipsval: bgtz\n"); exit(3);
        case 0x08: case 0x09: m->r[rt] = (uint32_t)((int32_t)m->r[rs] + imm); break;      // addi/addiu
        case 0x0A: m->r[rt] = ((int32_t)m->r[rs] < (int32_t)imm); break;                  // slti
        case 0x0B: m->r[rt] = (m->r[rs] < (uint32_t)imm); break;                          // sltiu
        case 0x0C: m->r[rt] = m->r[rs] & uimm; break;                                     // andi
        case 0x0D: m->r[rt] = m->r[rs] | uimm; break;                                     // ori
        case 0x0E: m->r[rt] = m->r[rs] ^ uimm; break;                                     // xori
        case 0x0F: m->r[rt] = (uint32_t)uimm << 16; break;                                // lui
        case 0x20: fprintf(stderr, "mipsval: lb\n"); exit(3);
        // v6.41: strict $sp bounds — the generated code touches the modeled
        // stack ONLY via $sp (prologue/call frames/epilogue). Any other base
        // register (cpu struct, poison buffer) passes straight through.
        case 0x23: { uint32_t a = m->r[rs] + (uint32_t)imm; int32_t v; if (abi && rs == 29) memcpy(&v, abi_stack_check(a, 4, blk->arm_pc), 4); else memcpy(&v, (void *)a, 4); m->r[rt] = (uint32_t)v; break; } // lw
        case 0x24: { uint32_t a = m->r[rs] + (uint32_t)imm; uint16_t v; if (abi && rs == 29) memcpy(&v, abi_stack_check(a, 2, blk->arm_pc), 2); else memcpy(&v, (void *)a, 2); m->r[rt] = v; break; }          // lhu
        case 0x25: { uint32_t a = m->r[rs] + (uint32_t)imm; uint8_t v; if (abi && rs == 29) memcpy(&v, abi_stack_check(a, 1, blk->arm_pc), 1); else memcpy(&v, (void *)a, 1); m->r[rt] = v; break; }           // lbu
        case 0x28: { uint32_t a = m->r[rs] + (uint32_t)imm; uint8_t v = (uint8_t)m->r[rt]; if (abi && rs == 29) memcpy(abi_stack_check(a, 1, blk->arm_pc), &v, 1); else memcpy((void *)a, &v, 1); break; }     // sb
        case 0x29: { uint32_t a = m->r[rs] + (uint32_t)imm; uint16_t v = (uint16_t)m->r[rt]; if (abi && rs == 29) memcpy(abi_stack_check(a, 2, blk->arm_pc), &v, 2); else memcpy((void *)a, &v, 2); break; }   // sh
        case 0x2B: { uint32_t a = m->r[rs] + (uint32_t)imm; uint32_t v = m->r[rt]; if (abi && rs == 29) memcpy(abi_stack_check(a, 4, blk->arm_pc), &v, 4); else memcpy((void *)a, &v, 4); break; }             // sw
        case 0x2C: fprintf(stderr, "mipsval: lwl\n"); exit(3);
        default: fprintf(stderr, "mipsval: unknown op %02x at +%u (ins=%08x)\n", op, pcw, ins); exit(3);
        }

        if (has_dslot) {
            // execute the delay slot (always a nop in generated code), then branch
            if (npc != 0xFFFFFFFC && pcw + 1 < nwords) {
                uint32_t d = code[pcw + 1];
                if (d != 0) { fprintf(stderr, "mipsval: non-nop delay slot %08x at +%u\n", d, pcw+1); exit(3); }
            }
            pcw = npc;
            if (m->r[31] == 0xFFFFFFFC && (op == 0 && fn == 0x08)) break;   // jr ra -> epilogue return
        } else {
            pcw = npc;
        }
        if (pcw == 0xFFFFFFFC / 4) break;                                   // sentinel: return
        if (pcw >= nwords) break;                                           // fell past block: return
    }
    if (abi) {
        if (m->r[16] != 0xC0DE0000u + 16u) {
            // v6.42 debug: dump the failing block's generated words
            fprintf(stderr, "mipsval: failing block words:\n");
            for (uint32_t w = 0; w < nwords; w++) fprintf(stderr, "  %02u: %08x\n", w, code[w]);
        }
        abi_check_callee_saved(m);
        if (m->r[29] != sp0) {
            fprintf(stderr, "mipsval: ABI VIOLATION: block pc=%08x left $sp unbalanced (%d bytes)\n",
                    blk->arm_pc, (int)((int64_t)m->r[29] - (int64_t)sp0));
            exit(5);
        }
    }
    // The epilogue returned via jr $ra with the cycle count in $v0.
    return (int)m->r[2];
}

// Replacement jit_execute used by arm_step: lookup/compile, then run the
// generated words through the mini MIPS interpreter.
typedef struct { uint32_t pc; unsigned n; } HotBlk;
HotBlk g_hot[4096];
int g_hot_n = 0;
int jit_execute(JitCtx *j, uint32_t pc, int thumb) {
    static int inited = 0;
    if (!inited) { init_helper_addrs(); inited = 1; }
    if (j->cpu->arch != 4) {
        for (int i = 0; i < g_hot_n; i++) if (g_hot[i].pc == pc) { g_hot[i].n++; goto found; }
        if (g_hot_n < 4096) { g_hot[g_hot_n].pc = pc; g_hot[g_hot_n].n = 1; g_hot_n++; }
        found:;
    }
    JitBlock *blk = jit_lookup(j, pc, thumb);
    if (!blk) {
        blk = jit_compile(j, pc, thumb);
        if (!blk) return 0;
    }
    MipsCpu m;
    memset(&m, 0, sizeof m);
    static int n = 0, armed = 0, n2 = 0;
    static uint32_t rb_pc[32], rb_next[32], rb_cpsr[32]; static int rb_i = 0;
    uint32_t next_pc_snap = j->cpu->r[15];
    if (s_mips_trace && !armed && pc < 0x01000000 && j->cpu->arch != 4) {
        armed = 1;
        fprintf(stderr, "=== ARM9 enters BIOS region: pc=%08x. Last 32 blocks:\n", pc);
        for (int k = 1; k <= 32; k++) {
            int idx = (rb_i + 32 - k) % 32;
            fprintf(stderr, "  blk pc=%08x -> next=%08x cpsr=%08x\n", rb_pc[idx], rb_next[idx], rb_cpsr[idx]);
        }
    }
    if (j->cpu->arch != 4) { rb_pc[rb_i] = pc; rb_next[rb_i] = next_pc_snap; rb_cpsr[rb_i] = j->cpu->cpsr; rb_i = (rb_i + 1) & 31; }
    else {
        static uint32_t r7b_pc[64], r7b_cpsr[64], r7b_lr[64], r7b_sp[64]; static int r7b_i = 0, r7b_armed = 0;
        if (s_mips_trace && !r7b_armed && pc < 0x4000) {
            r7b_armed = 1;
            fprintf(stderr, "=== ARM7 enters BIOS area pc=%08x. Prev 64 blocks:\n", pc);
            for (int k = 64; k >= 1; k--) {
                int idx = (r7b_i + 64 - k) & 63;
                fprintf(stderr, "  B7 blk pc=%08x lr=%08x sp=%08x cpsr=%08x\n", r7b_pc[idx], r7b_lr[idx], r7b_sp[idx], r7b_cpsr[idx]);
            }
        }
        // also catch: any ARM7 block at the WRAM-test return (02380150) with LR != 02380080
        if (s_mips_trace && (pc & ~1u) == 0x02380150 && j->cpu->r[14] != 0x02380080)
            fprintf(stderr, "!!! WRAM-test BX with LR=%08x (pc=%08x)\n", j->cpu->r[14], pc);
        r7b_pc[r7b_i] = pc; r7b_lr[r7b_i] = j->cpu->r[14]; r7b_sp[r7b_i] = j->cpu->r[13]; r7b_cpsr[r7b_i] = j->cpu->cpsr; r7b_i = (r7b_i + 1) & 63;
    }
    if (s_mips_trace && j->cpu->arch == 4 && n < 60) {
        n++;
        fprintf(stderr, "B7 pc=%08x end=%08x cpsr=%08x\n", pc, blk->arm_end, j->cpu->cpsr);
    }
    // v6.39: optional lockstep-differ hook — captures the ARM state at block
    // ENTRY (before the generated code runs). NULL when unused.
    {
        extern void (*g_blk_entry_hook)(uint32_t pc, const void *cpu);
        if (g_blk_entry_hook) g_blk_entry_hook(pc, j->cpu);
    }
    {   // v6.42: pass the REAL scheduler limit so the A/B exercises the same
        // mid-block exits as the PSP build
        extern uint32_t jit_limit_current;
        mips_val_limit = jit_limit_current;
    }
    int cycles = mips_run_block(j, blk, &m);
    static int n9x = 0;
    uint32_t p9 = j->cpu->r[15];
    int p9_ok = (p9 >= 0x01ff8000u && p9 < 0x01ff8400u) || (p9 >= 0x02000000u && p9 < 0x02400000u) ||
                (p9 >= 0xffff0000u && p9 < 0xffff0050u) || (p9 >= 0x01000000u && p9 < 0x01008000u) ||
                (p9 >= 0x027e0000u && p9 < 0x02800000u);
    if (s_mips_trace && j->cpu->arch == 5 && (!p9_ok || n9x < 3)) {
        n9x++;
        fprintf(stderr, "B9 exit: entry=%08x end=%08x -> r15=%08x cpsr=%08x cyc=%d ins=[", pc, blk->arm_end, j->cpu->r[15], j->cpu->cpsr, cycles);
        for (uint32_t a = pc; a < blk->arm_end && a < pc + 16; a += 4)
            fprintf(stderr, "%08x ", j->cpu->bus.r32(j->cpu->bus.ctx, a));
        fprintf(stderr, "] mips=[");
        { uint32_t *w = (uint32_t *)(j->code_cache + blk->mips_code_off);
          for (uint32_t wi = 0; wi < blk->mips_size / 4 && wi < 60; wi++) fprintf(stderr, "%08x ", w[wi]); }
        fprintf(stderr, "]\n");
    }
    if (s_mips_trace && j->cpu->arch == 4 && n < 200 && n > 0) {
        fprintf(stderr, "B7 exit: entry=%08x end=%08x -> r15=%08x cpsr=%08x lr=%08x sp=%08x cyc=%d ins=[",
                pc, blk->arm_end, j->cpu->r[15], j->cpu->cpsr, j->cpu->r[14], j->cpu->r[13], cycles);
        for (uint32_t a = pc; a < blk->arm_end && a < pc + 24; a += 4)
            fprintf(stderr, "%08x ", j->cpu->bus.r32(j->cpu->bus.ctx, a));
        fprintf(stderr, "]\n");
    }
    if (s_mips_trace && armed && n2 < 40) {
        n2++;
        fprintf(stderr, "  -> pc=%08x cpsr=%08x r0=%08x r1=%08x r2=%08x r12=%08x\n", j->cpu->r[15], j->cpu->cpsr, j->cpu->r[0], j->cpu->r[1], j->cpu->r[2], j->cpu->r[12]);
    }
    // v6.38 debug: first ARM7 jump outside its valid code windows
    if (s_mips_trace && j->cpu->arch == 4) {
        static int sp_zero = 0;
        if (!sp_zero && j->cpu->r[13] == 0) {
            sp_zero = 1;
            fprintf(stderr, "=== ARM7 SP==0 at block pc=%08x cpsr=%08x r14=%08x\n", pc, j->cpu->cpsr, j->cpu->r[14]);
        }
        uint32_t p = j->cpu->r[15];
        int ok = (p < 0x4000) || (p >= 0x037F0000 && p < 0x03810000) || (p >= 0x02000000 && p < 0x02400000);
        static int bad_logged = 0;
        if (!ok && !bad_logged) {
            bad_logged = 1;
            fprintf(stderr, "=== BAD ARM7 jump: now pc=%08x, prev pc=%08x, cpsr=%08x r14=%08x r13=%08x\n",
                    p, pc, j->cpu->cpsr, j->cpu->r[14], j->cpu->r[13]);
        }
        // log every ARM7 re-entry into the boot region (interpreter never
        // returns there after boot) and every SP collapse
        if (pc >= 0x02380000 && pc < 0x02381000) {
            static int boot_reentry = 0;
            static uint32_t re_pc[16], re_lr[16], re_sp[16], re_cpsr[16]; static int re_i = 0;
            re_pc[re_i] = pc; re_lr[re_i] = j->cpu->r[14]; re_sp[re_i] = j->cpu->r[13]; re_cpsr[re_i] = j->cpu->cpsr; re_i = (re_i + 1) & 15;
            if (!boot_reentry && j->cpu->r[13] != 0x0380fb7c) {
                boot_reentry = 1;
                fprintf(stderr, "=== ARM7 re-enters boot region pc=%08x sp=%08x lr=%08x. Prev 16:\n", pc, j->cpu->r[13], j->cpu->r[14]);
                for (int k = 16; k >= 1; k--) {
                    int idx = (re_i + 16 - k) & 15;
                    fprintf(stderr, "  re pc=%08x lr=%08x sp=%08x cpsr=%08x\n", re_pc[idx], re_lr[idx], re_sp[idx], re_cpsr[idx]);
                }
            }
        }
        int in_code = (p >= 0x02380000 && p < 0x02381000) || (p >= 0x037F0000 && p < 0x03800000) || (p >= 0x03800000 && p < 0x03806000);
        static int weird_logged = 0;
        if (!in_code && !weird_logged && p >= 0x4000) {
            weird_logged = 1;
            fprintf(stderr, "=== ARM7 left code regions: exit pc=%08x (prev block pc=%08x lr=%08x sp=%08x)\n", p, pc, j->cpu->r[14], j->cpu->r[13]);
        }
    }
    // v6.38: per-block trace hook for the lockstep differ
    {
        extern void (*g_ds7_blk_hook)(uint32_t pc, uint32_t end, int thumb);
        if (g_ds7_blk_hook && j->cpu->arch == 4) g_ds7_blk_hook(pc, blk->arm_end, blk->thumb);
    }
    j->blocks_executed++;
    return cycles;
}

