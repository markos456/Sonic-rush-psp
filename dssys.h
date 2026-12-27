// DS system: ARM9 + ARM7, memory maps, CP15, HLE BIOS for both, ROM loader.
// v5 adds: save-state (snapshot) save/load, frame-skip support, IPC flush on
//   every frame so games never stall waiting on the other CPU's FIFO, and a
//   fast-forward toggle that runs extra frames per host frame.
#pragma once
#include "dsmem.h"
#include "arm.h"
#include "ds7.h"

typedef struct DsRomSource {
    int (*read)(void *ctx, uint32_t off, void *dst, uint32_t len);   // 0 = ok
    void *ctx;
    uint32_t size;
} DsRomSource;

typedef struct DsCore {
    ArmCpu cpu;
    int halted, swi_wait, is7;
    uint32_t wait_mask, swi_pc, irq_pc, irq_ret;
    uint32_t swi_saved_lr;   // v5: LR at the moment the SWI was entered — used to return to the game after an IRQ interrupts the SWI handler
    int32_t quota;
    uint64_t steps;
    uint32_t irq_count;
    uint32_t unknown_swi_count, last_unknown_swi;
    // v6.36: idle-loop skipping. A core whose registers/CPSR repeat exactly while it
    // performs no writes is spinning on unchanged inputs; running it further is wasted time.
    uint32_t idle_hist[8][17];   // CPU state (r0-r15, cpsr) at the end of recent write-free slices
    uint32_t idle_win[17];       // state snapshot inside the current run_core call
    uint32_t idle_win_wr;
    uint32_t idle_tick;
    uint8_t  idle_hn, idle_hi, idle_win_ok, idle_skip;
    uint64_t idle_skipped;       // slices not executed
    uint64_t idle_cut;           // run_core calls ended early
    // v6.44 (ported from the FPS variant): loop-anchor idle detection for
    // interpreter-run cores (the JIT path keeps the cycle-window logic above
    // so its slice-boundary parity is untouched). The core remembers its
    // registers at a PC; when it comes back to that PC with identical
    // registers/CPSR and no bus write by THIS core since, it is in a closed
    // cycle — for loops of ANY length (a fixed window cannot see a 3- or
    // 36-instruction loop).
    uint32_t idle_apc, idle_aregs[17], idle_awr;
    uint16_t idle_aage;
    uint8_t  idle_avalid, idle_askip;
    uint64_t idle_askipped, idle_acut;
    // diagnostics: why a loop is (not) recognised, and where the steps go
    uint64_t dg_revisit, dg_equal, dg_wblock;
    uint32_t dg_diffmask;        // registers that differed at anchor revisits (bit 16 = CPSR)
    uint32_t hot_pc[64], hot_cnt[64];
} DsCore;

typedef struct DsSys {
    DsMem mem;
    Ds7 io7;
    DsCore c9, c7;
    uint8_t itcm[0x8000], dtcm[0x4000], swram[0x8000], arm7wram[0x10000], junk[8];
    uint32_t cp15_ctrl, dtcm_reg, itcm_reg, dtcm_base, dtcm_size, itcm_size;
    int dtcm_on, itcm_on;
    DsRomSource rom;
    char title[13], gamecode[5];
    uint32_t arm9_entry, arm7_entry, arm7_ram, arm7_size;
    // v5: frame-skip counter — incremented each frame, when it reaches the
    //     skip target we don't render. Set skip = 0 to render every frame.
    int frame_skip;
    int frame_counter;
    // v5: fast-forward — when set, run N extra emulation frames per host frame.
    int fast_forward;
    // v5: stats for the host UI
    uint32_t last_fps;
    uint64_t last_fps_time;
    uint32_t fps_frame_count;
    uint32_t wr9, wr7;           // v6.44: bus writes per core; the combined counter is wr9 + wr7
                                 // (per-core split lets the anchor detector ignore the OTHER core's
                                 //  traffic — the reason the ARM7's idle loop was never cut before)
    uint32_t ioh_addr[2][32], ioh_cnt[2][32];   // v6.44: most-read IO addresses per core (diagnostics)
} DsSys;

int  dssys_load_rom(DsSys *s, DsRomSource src);   // 0 = ok
void dssys_run_frame(DsSys *s);
void dssys_run_slice_pair(DsSys *s);   // v6.38 host-test hook
extern int ds_idle_anchor7, ds_idle_anchor9;   // v6.44: anchor detector for interpreter-run ARM7/ARM9 (host tests leave 0)
extern int ds_idle_skip;     // v6.36: 1 = skip idle spin loops (noidle.txt turns it off)
extern int ds_arm7_slice;   // ARM7 cycles per 64 ARM9 cycles (32 = real ratio, 64 = old v6 behaviour)

// v6.41: wall-clock frame guard (see dssys.c). The host sets dssys_time_us
// (wall clock, microseconds; NULL = guard off) before the main loop.
extern uint64_t (*dssys_time_us)(void);
extern int dssys_overrun;   // after dssys_run_frame: 0 ok, 1 JIT detached mid-frame, 2 frame aborted
extern void (*dssys_slice_hook)(DsSys *s, unsigned slice_idx);   // v6.41 debug probe

// v6.43: per-section wall-time accounting (microseconds, accumulated across
// the frames of the current log window; main_psp.c prints and clears them).
// ARM9/ARM7/device sums are sampled every 64th slice pair — multiply by 64
// for the per-frame estimate. The drain sum is measured in full.
extern uint64_t g_prof9_us, g_prof7_us, g_profdev_us, g_profdrain_us;

// v5: save-state. Format: magic + version + raw struct dump of DsSys (minus
// the rom callback) + DsMem + Ds7. Returns 0 = ok.
int  dssys_save_state(DsSys *s, const char *path);
int  dssys_load_state(DsSys *s, const char *path);

// v5: drain the IPC FIFOs at the end of each frame so the ARM9/ARM7 stay in
// sync. This is what was hanging Sonic Rush: both CPUs were waiting for each
// other's FIFO replies inside their VBlank handlers, but each only ran one
// slice per frame, so the replies were never delivered.
void dssys_ipc_flush(DsSys *s);
