#include <stdio.h>
#include <string.h>
#include "dsdiag.h"
static uint64_t now_us;
static uint64_t clk(void) { return now_us; }
static void snap(DgState *s) { s->pc9 = 0x02001234; s->au_fill = 777; }
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)
int main(void) {
    static char buf[32768];
    dsdiag_init(clk, snap);
    uint64_t t = dsdiag_now(); now_us += 5000; CHECK(dsdiag_end(DG_EMU, t, 1) == 5000, "dur");
    CHECK(dsdiag_events_pending() == 0, "fast section records nothing");
    t = dsdiag_now(); now_us += 99999; dsdiag_end(DG_2D, t, 2); CHECK(dsdiag_events_pending() == 0, "99.999 ms is below the threshold");
    t = dsdiag_now(); now_us += 100000; dsdiag_end(DG_2D, t, 3); CHECK(dsdiag_events_pending() == 1, "100 ms warns");
    t = dsdiag_now(); now_us += 600000; dsdiag_end(DG_SRAM, t, 4);
    t = dsdiag_now(); now_us += 2500000; dsdiag_end(DG_LOGIO, t, 5);
    CHECK(dsdiag_count_level(1) == 1 && dsdiag_count_level(2) == 1 && dsdiag_count_level(3) == 1, "levels %u/%u/%u",
          dsdiag_count_level(1), dsdiag_count_level(2), dsdiag_count_level(3));
    CHECK(dsdiag_critical_pending() == 1, "critical flagged");
    size_t n = dsdiag_drain(buf, sizeof buf);
    CHECK(n > 0 && strstr(buf, "WARN(>=100ms) frame=3 section=2D-RENDER") && strstr(buf, "SERIOUS(>=500ms) frame=4 section=SRAM-SAVE")
          && strstr(buf, "CRITICAL(>=1000ms) frame=5 section=LOG-IO dur=2500.000") && strstr(buf, "audio fill=777"), "drain text:\n%s", buf);
    CHECK(dsdiag_events_pending() == 0 && dsdiag_critical_pending() == 0, "drained");
    // steady slowness of a relative section (emulating at ~4 FPS) is NOT a freeze, a spike is
    dsdiag_init(clk, snap);
    for (int i = 0; i < 40; i++) { t = dsdiag_now(); now_us += 250000; dsdiag_end(DG_EMU, t, 1000 + i); }
    CHECK(dsdiag_events_pending() == 1, "steady 250 ms frames raise only the very first sample (%u)", dsdiag_events_pending());
    dsdiag_drain(buf, sizeof buf);
    t = dsdiag_now(); now_us += 2800000; dsdiag_end(DG_EMU, t, 2000); CHECK(dsdiag_events_pending() == 1, "a 2.8 s frame IS a freeze");
    dsdiag_drain(buf, sizeof buf);
    t = dsdiag_now(); now_us += 300000; dsdiag_end(DG_GU, t, 2001); CHECK(dsdiag_events_pending() == 1, "absolute sections are never relative");
    dsdiag_init(clk, snap);
    // ring overflow keeps the newest and counts the lost ones
    for (int i = 0; i < 100; i++) { t = dsdiag_now(); now_us += 150000; dsdiag_end(DG_GU, t, 100 + i); }
    CHECK(dsdiag_events_pending() == 64 && dsdiag_events_lost() == 36, "ring %u lost %u", dsdiag_events_pending(), dsdiag_events_lost());
    n = dsdiag_drain(buf, sizeof buf); CHECK(strstr(buf, "frame=199") && !strstr(buf, "frame=100 "), "newest kept");
    // a drain into a tiny buffer never overruns and keeps the rest for later
    for (int i = 0; i < 5; i++) { t = dsdiag_now(); now_us += 150000; dsdiag_end(DG_GU, t, 300 + i); }
    char tiny[400]; n = dsdiag_drain(tiny, sizeof tiny); CHECK(n < sizeof tiny && dsdiag_events_pending() > 0, "tiny drain n=%zu pending=%u", n, dsdiag_events_pending());
    dsdiag_format_stats(buf, sizeof buf); CHECK(strstr(buf, "GU-BLIT="), "stats line: %s", buf);
    printf(fails ? "diag_test: %d FAILED\n" : "diag_test: PASS\n", fails);
    return fails != 0;
}
