#include "dsdiag.h"
#include <stdio.h>
#include <string.h>

const char *const dsdiag_name[DG_COUNT] = {
    "INPUT", "EMU(ARM9+ARM7+devices)", "3D-DRAIN", "VIDEO-SYNC", "2D-RENDER", "GU-BLIT", "VBLANK-WAIT",
    "SRAM-SAVE", "LOG-IO", "MENU", "CONFIG-IO", "ROM-READ", "WHOLE-LOOP"
};

#define EV_N 64
static DgEvent ev[EV_N];
static uint32_t ev_head, ev_tail, ev_lost, lvl_total[4], crit_pending;
static DgStat st[DG_COUNT];
static uint32_t ema[DG_COUNT];
static int is_relative(int sec) { return sec == DG_EMU || sec == DG_LOOP; }
static uint64_t (*clk)(void);
static void (*snap)(DgState *);

void dsdiag_init(uint64_t (*clock_us)(void), void (*snapshot)(DgState *)) {
    clk = clock_us; snap = snapshot;
    ev_head = ev_tail = ev_lost = crit_pending = 0;
    memset(lvl_total, 0, sizeof lvl_total);
    memset(ema, 0, sizeof ema);
    dsdiag_reset_stats();
}
uint64_t dsdiag_now(void) { return clk ? clk() : 0; }

uint32_t dsdiag_end(int sec, uint64_t t0, uint32_t frame) {
    if (!clk || sec < 0 || sec >= DG_COUNT) return 0;
    uint64_t d64 = clk() - t0;
    uint32_t d = d64 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)d64;
    DgStat *s = &st[sec];
    s->count++; s->total_us += d; if (d > s->max_us) s->max_us = d;
    int spike = !is_relative(sec) || (d >= ema[sec] + ema[sec] / 2 * 3);   // d >= 2.5x average
    ema[sec] = ema[sec] ? ema[sec] - ema[sec] / 16 + d / 16 : d;
    if (d >= DG_WARN_US && spike) {
        int level = d >= DG_CRIT_US ? 3 : d >= DG_SERIOUS_US ? 2 : 1;
        lvl_total[level]++;
        if (level == 3) crit_pending++;
        if (ev_head - ev_tail >= EV_N) { ev_tail++; ev_lost++; }      // ring full: drop the oldest
        DgEvent *e = &ev[ev_head % EV_N];
        memset(e, 0, sizeof *e);
        e->frame = frame; e->sec = sec; e->level = level; e->dur_us = d;
        if (snap) snap(&e->st);
        ev_head++;
    }
    return d;
}

const DgStat *dsdiag_stat(int sec) { return &st[sec]; }
void dsdiag_reset_stats(void) { memset(st, 0, sizeof st); }
uint32_t dsdiag_events_pending(void) { return ev_head - ev_tail; }
uint32_t dsdiag_events_lost(void) { return ev_lost; }
uint32_t dsdiag_count_level(int level) { return (level >= 1 && level <= 3) ? lvl_total[level] : 0; }
uint32_t dsdiag_critical_pending(void) { return crit_pending; }

size_t dsdiag_drain(char *buf, size_t cap) {
    size_t n = 0;
    static const char *const lvn[4] = { "", "WARN(>=100ms)", "SERIOUS(>=500ms)", "CRITICAL(>=1000ms)" };
    while (ev_tail != ev_head) {
        const DgEvent *e = &ev[ev_tail % EV_N];
        int w = snprintf(buf + n, cap - n,
            "FREEZE %s frame=%u section=%s dur=%u.%03u ms | ARM9 pc=%08X cpsr=%08X halted=%d wait=%d jit=%d | "
            "ARM7 pc=%08X cpsr=%08X halted=%d wait=%d jit=%d | audio fill=%d dropped=%d | 3D fifo=%d swaps=%u | sram_dirty=%d\n",
            lvn[e->level], (unsigned)e->frame, dsdiag_name[e->sec], (unsigned)(e->dur_us / 1000u), (unsigned)(e->dur_us % 1000u),
            (unsigned)e->st.pc9, (unsigned)e->st.cpsr9, e->st.halted9, e->st.wait9, e->st.jit9,
            (unsigned)e->st.pc7, (unsigned)e->st.cpsr7, e->st.halted7, e->st.wait7, e->st.jit7,
            e->st.au_fill, e->st.au_dropped, e->st.fifo3d, (unsigned)e->st.swaps, e->st.sram_dirty);
        if (w < 0 || (size_t)w >= cap - n) break;      // out of room: keep the rest for the next drain
        n += (size_t)w; ev_tail++;
    }
    crit_pending = 0;
    return n;
}

size_t dsdiag_format_stats(char *buf, size_t cap) {
    size_t n = 0;
    int w = snprintf(buf, cap, "  SECTIONS max/avg ms:");
    if (w < 0 || (size_t)w >= cap) return 0;
    n = (size_t)w;
    for (int i = 0; i < DG_COUNT; i++) {
        if (!st[i].count) continue;
        unsigned mx = st[i].max_us, av = (unsigned)(st[i].total_us / st[i].count);
        w = snprintf(buf + n, cap - n, " %s=%u.%u/%u.%u", dsdiag_name[i], mx / 1000, (mx % 1000) / 100, av / 1000, (av % 1000) / 100);
        if (w < 0 || (size_t)w >= cap - n) break;
        n += (size_t)w;
    }
    if (n + 2 < cap) { buf[n++] = '\n'; buf[n] = 0; }
    return n;
}
