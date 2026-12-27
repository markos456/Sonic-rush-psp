// DS Runner v6.48 — freeze diagnostics (stage 1). Measures the wall time of every important
// section of the main loop and records any section that exceeds 100/500/1000 ms together with a
// snapshot of the emulator state. No PSP dependencies: the clock and the state snapshot are
// injected, so the logic is unit-tested on the host.
#ifndef DSDIAG_H
#define DSDIAG_H
#include <stdint.h>
#include <stddef.h>

// DG_EMU and DG_LOOP are 'relative' sections: while the emulator runs at 3-5 FPS a whole frame is
// legitimately >100 ms, so they only raise an event when the duration is ALSO >= 2.5x their running average
// (a spike, i.e. a freeze), not for steady slowness.
enum { DG_INPUT, DG_EMU, DG_3D, DG_SYNC, DG_2D, DG_GU, DG_VBLANK, DG_SRAM, DG_LOGIO, DG_MENU, DG_CONFIG, DG_ROM, DG_LOOP, DG_COUNT };
extern const char *const dsdiag_name[DG_COUNT];

#define DG_WARN_US   100000u     // 100 ms  - warning
#define DG_SERIOUS_US 500000u    // 500 ms  - serious warning
#define DG_CRIT_US  1000000u     // 1000 ms - critical event

typedef struct {                 // subsystem state captured at the moment of a slow section
    uint32_t pc9, pc7, cpsr9, cpsr7;
    int      halted9, halted7;
    int      wait9, wait7;       // swi_wait (waiting for an interrupt)
    int      au_fill, au_dropped; // audio ring fill (stereo pairs) and total dropped samples
    int      fifo3d, sram_dirty;
    uint32_t swaps;              // 3D swap-buffers counter
    int      jit9, jit7;
} DgState;

typedef struct { uint32_t frame; int sec, level; uint32_t dur_us; DgState st; } DgEvent;

typedef struct { uint32_t count, max_us; uint64_t total_us; } DgStat;

void dsdiag_init(uint64_t (*clock_us)(void), void (*snapshot)(DgState *));
uint64_t dsdiag_now(void);
// Ends a measurement started with t0 = dsdiag_now(). Returns the duration in microseconds.
uint32_t dsdiag_end(int sec, uint64_t t0, uint32_t frame);
const DgStat *dsdiag_stat(int sec);          // since the last dsdiag_reset_stats()
void dsdiag_reset_stats(void);
uint32_t dsdiag_events_pending(void);
uint32_t dsdiag_events_lost(void);
uint32_t dsdiag_count_level(int level);      // total events ever recorded per level (1..3)
uint32_t dsdiag_critical_pending(void);      // critical events not yet written to the log
// Writes all pending events as text lines into buf (drains them). Returns bytes written.
size_t dsdiag_drain(char *buf, size_t cap);
// One compact line with max/avg per section since the last reset (for the periodic log).
size_t dsdiag_format_stats(char *buf, size_t cap);
#endif
