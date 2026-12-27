// JIT compiler: ARM → MIPS (PSP).
//
// Translates basic blocks of ARM/Thumb code into native MIPS instructions,
// caches them, and executes the translated code directly. This gives a
// 5-15x speedup over the interpreter.
//
// Architecture:
//   1. arm_step() calls jit_lookup(pc). If a cached block exists, execute it.
//   2. If no cached block, jit_compile() translates a basic block (up to the
//      next branch) into MIPS code and stores it in the code cache.
//   3. The translated code uses MIPS registers to hold ARM state:
//      - $s0-$s7  = ARM r0-r7 (always mapped)
//      - $t0-$t7  = ARM r8-r15 (r15=PC is special)
//      - $a0      = pointer to ArmCpu struct (passed as the block's argument)
//      - $sp      = MIPS stack: the prologue saves the caller's $s0-$s7+$ra
//      (v6.41 ABI FIX: the block is a normal o32 CALLEE — it must preserve
//       $s0-$s7/$ra/$sp/$gp/$fp and may rely on emit_call_save/restore to
//       protect ARM state across jal's to the C memory helpers.)
//   4. At the end of a block, the code jumps back to the dispatch loop
//      (or directly to the next block if it's already compiled).
//
// The JIT runs on PSP (MIPS) only. On the host (x86), we fall back to the
// interpreter. This is controlled by the JIT_ENABLED macro.
#pragma once
#include <stdint.h>
#include "arm.h"

// Enable JIT on PSP (MIPS). On host (x86/x86_64), use interpreter unless
// JIT_FORCE is defined (used by the translator-validation harness).
#if defined(__PSP__) || defined(PSP) || defined(JIT_FORCE)
#define JIT_ENABLED 1
#else
#define JIT_ENABLED 0
#endif

// Code cache size per core. v6.42: 512 KB — the slice-limit checks made
// blocks ~40% bigger and 256 KB thrashed (761 flushes per 360 frames on the
// host). The ARM9-only default uses a single buffer, so the total BSS stays
// at the previous 512 KB budget.
#define JIT_CODE_SIZE   (512 * 1024)
#define JIT_HASH_SIZE   4096        // hash table entries (power of 2)
#define JIT_BLOCK_MAX   256         // max instructions per block
#define JIT_LOOKUP_BITS 12          // bits of PC used for hash

// A compiled basic block.
typedef struct JitBlock {
    uint32_t arm_pc;            // ARM address of the start of the block
    uint32_t arm_end;           // ARM address after the last instruction
    uint32_t mips_code_off;     // offset into code cache
    uint32_t mips_size;         // size in bytes of the MIPS code
    uint16_t thumb;             // 1 = compiled from Thumb state
    uint16_t valid;             // 1 = block is valid (not invalidated)
    struct JitBlock *next;      // chain for hash collisions
} JitBlock;

typedef struct JitCtx {
    // Executable code cache. On PSP, allocated with sceKernelAllocExecutableMemory.
    // On host, allocated with mmap(PROT_EXEC) or just regular malloc (for testing).
    uint8_t *code_cache;
    uint32_t code_used;         // bytes used in code_cache
    uint32_t code_size;

    // Hash table for fast block lookup.
    JitBlock *hash[JIT_HASH_SIZE];

    // Pool of JitBlock metadata (avoid malloc per block).
    JitBlock blocks[2048];
    int block_count;

    // Pointer to the ArmCpu being JIT-compiled for.
    ArmCpu *cpu;
    uint32_t hle_pcs[3];   // v6.38: swi/irq/ret HLE hook PCs — blocks must not span them

    // Statistics.
    uint64_t blocks_compiled;
    uint64_t blocks_executed;
    uint64_t interpreter_fallbacks;
    // v6.43: per-context invalidation stats for the periodic log.
    // flushes = full-cache flushes; flushes_remap/flushes_full split them
    // into remap-register flushes (EXMEMCNT/WRAMCNT — v6.44 flushes only on
    // real value change) and cache-full flushes (block pool / code cache
    // exhausted). Deltas per log window show whether the game keeps
    // killing its own code pages (JIT as a net loss).
    uint64_t flushes;
    uint64_t flushes_remap;
    uint64_t flushes_full;
    uint64_t page_writes;
    uint64_t page_blocks;

    // v6.37: 1 KB-page bitmap over flat RAM (4096 pages -> 512 bytes).
    // Marks pages holding compiled code so writes into them can flush.
    uint8_t page_marked[560];   // v6.39: 4240 pages (main RAM + WRAM/ITCM/DTCM windows)

    // v6.44: direct-mapped table of pcs whose compilation is KNOWN to fail
    // (their first instruction is one the JIT declines). Skipping the whole
    // jit_compile attempt on re-entry matters a lot: the v6.43 PSP log showed
    // ~15k failed attempts per frame, each paying the prologue/epilogue
    // emission + rollback for nothing. Entries are dropped when the page is
    // written (the code there may have changed) or on any full flush.
#define JIT_DECLINED_TABLE 2048
    uint32_t declined_pc[JIT_DECLINED_TABLE];    // pc | bit0 = ISA (0 ARM, 1 Thumb)
    uint32_t declined_page[JIT_DECLINED_TABLE];
    uint8_t  declined_used[JIT_DECLINED_TABLE];
    int      declined_count;                     // used entries (fast "any?" check)
} JitCtx;

// Initialize the JIT context. Allocates the code cache.
// Returns 0 on success, -1 on failure.
int  jit_init(JitCtx *j, ArmCpu *cpu);

// Free the JIT context and release the code cache.
void jit_shutdown(JitCtx *j);

// Look up a compiled block at ARM address pc.
// Returns the block, or NULL if not compiled (or invalidated).
JitBlock *jit_lookup(JitCtx *j, uint32_t pc, int thumb);

// Compile a basic block starting at ARM address pc.
// Translates ARM/Thumb instructions into MIPS until a branch is hit
// or JIT_BLOCK_MAX instructions are reached.
// Returns the compiled block, or NULL on failure.
JitBlock *jit_compile(JitCtx *j, uint32_t pc, int thumb);

// Invalidate any compiled block that overlaps the given ARM address range.
// Called when the game writes to code memory (self-modifying code).
void jit_invalidate_range(JitCtx *j, uint32_t start, uint32_t end);

// Invalidate all compiled blocks (full cache flush).
// remap: 1 = called because a remap register (EXMEMCNT/WRAMCNT) changed,
// 0 = the code cache filled up. Only used for the per-source stats.
void jit_flush_all(JitCtx *j, int remap);

// v6.37: called by the interpreter for every fast-path RAM write. If the
// written address falls in a page that has compiled code, the whole cache
// is flushed (Sonic Rush decompresses code into RAM at boot — without this
// the JIT executes stale blocks and hangs).
void jit_notify_write(JitCtx *j, uint32_t addr);

// Execute one compiled block. Returns the number of ARM cycles consumed.
// This is the main entry point called from arm_step() when JIT is enabled.
int  jit_execute(struct JitCtx *j, uint32_t pc, int thumb);

// v6.44: compile-decline forensics — per-pc ring of instructions the JIT
// refused to translate (the v6.43 log showed ~15k such fallbacks per frame
// on real hardware with no way to see WHICH instructions). For the log and
// the host validator.
typedef struct { uint32_t pc, word; uint64_t n; } JitDeclinedInfo;
int jit_declined_n(void);
const JitDeclinedInfo *jit_declined_get(int i);
uint64_t jit_declined_over(void);

// Check if JIT is available (PSP only).
static inline int jit_available(void) { return JIT_ENABLED; }
