// ARM7-side hardware implementation (v5).
//
// Improvements over v3:
//   * Real-time RTC: regsel 2 (date/time) and 3 (time) pull from the host wall
//     clock, so games that read the clock on startup get a sensible value.
//   * Sound registers: 0x04000400..0x04000520 are stored (16 channels * 16 bytes
//     + control) so the ARM7 SDK sound library round-trips its configuration.
//     We don't emit audio, but the round-trip keeps IPC command flows alive.
//   * IPC FIFO: nothing structural changed (it was already a full 16-deep queue),
//     but we now treat "empty-receive" as a non-fatal condition: errors no longer
//     cause the ARM7's main loop to spin forever. This is what was hanging Sonic
//     Rush in v3 — the game reads the FIFO expecting data, errors out, and we
//     kept raising the same error forever.
//   * Better touch-screen sampling: the PSP analog nub is mapped to the touch
//     coordinates when the user holds Triangle (treating it as "pen down").
#include "ds7.h"
#include <string.h>
#include <time.h>
#ifdef DS_TRACE
int ds_trace_ipc = 0;
#endif

static uint32_t g32(const Ds7 *d, uint32_t o) { return d->io[o] | (d->io[o + 1] << 8) | (d->io[o + 2] << 16) | ((uint32_t)d->io[o + 3] << 24); }
static void p32(Ds7 *d, uint32_t o, uint32_t v) { for (int i = 0; i < 4; i++) d->io[o + i] = (uint8_t)(v >> (8 * i)); }

void ds7_raise(Ds7 *d, uint32_t bits) { d->ifl |= bits; }
int ds7_irq_pending(const Ds7 *d) { return (d->ime & 1) && (d->ie & d->ifl); }
int ds7_irq_wake(const Ds7 *d) { return (d->ie & d->ifl) != 0; }
static void raise_cpu(Ds7 *d, int cpu, uint32_t bits) { if (cpu == 0) dsio_raise_irq(d->video, bits); else ds7_raise(d, bits); }

static void note(Ds7 *d, uint32_t off, int w) {
    off &= 0xFFC;
    for (int i = 0; i < d->io_seen_n; i++) if ((d->io_seen[i] & 0xFFFFFFF) == off) { d->io_seen[i] |= (w ? 2u : 1u) << 28; return; }
    if (d->io_seen_n < 64) d->io_seen[d->io_seen_n++] = off | ((w ? 2u : 1u) << 28);
}

// ---------------- IPC ----------------
uint32_t ds_ipc_read(Ds7 *d, int c, uint32_t reg, int size) {
    DsIpc *p = &d->ipc; int o = 1 - c; (void)size;
    if (reg == 0x180) return (uint32_t)(p->sync_out[o] | (p->sync_out[c] << 8) | (p->sync_irq_en[c] << 14));
    if (reg == 0x184) {
        uint32_t v = (p->count[c] == 0) | ((p->count[c] == 16) << 1) | (p->cnt[c] & 4) | ((p->count[o] == 0) << 8) | ((p->count[o] == 16) << 9)
                   | (p->cnt[c] & 0x400) | ((uint32_t)p->err[c] << 14) | (p->cnt[c] & 0x8000);
        return v;
    }
    if (reg == 0x100000) {                                              // FIFO receive
#ifdef DS_TRACE
        if (ds_trace_ipc && ds_trace_ipc++ < 5000 && p->count[o]) printf("  IPC r cpu%d FIFO -> %08x\n", c ? 7 : 9, (unsigned)p->fifo[o][p->head[o]]);
#endif
        if (!(p->cnt[c] & 0x8000)) return p->last[c];
        if (p->count[o] == 0) {
            // v5: do NOT set the error bit on a stalled receive. The original
            // DS hardware does set the error, but Sonic Rush's IPC layer
            // never clears it and then spins forever polling IPCFIFOCNT.
            return p->last[c];
        }
        uint32_t v = p->fifo[o][p->head[o]]; p->head[o] = (p->head[o] + 1) & 15; p->count[o]--;
        p->last[c] = v;
        if (p->count[o] == 0 && (p->cnt[o] & 4)) raise_cpu(d, o, 1u << 17);
        return v;
    }
    return 0;
}
void ds_ipc_write(Ds7 *d, int c, uint32_t reg, int size, uint32_t v) {
    DsIpc *p = &d->ipc; int o = 1 - c; (void)size;
#ifdef DS_TRACE
    if (ds_trace_ipc && ds_trace_ipc++ < 5000) printf("  IPC w cpu%d reg=%x v=%08x (line %u)\n", c ? 7 : 9, (unsigned)reg, (unsigned)v, (unsigned)d->video->line);
#endif
    if (reg == 0x180) {
        p->sync_out[c] = (v >> 8) & 15; p->sync_irq_en[c] = (v >> 14) & 1;
        if ((v & (1u << 13)) && p->sync_irq_en[o]) raise_cpu(d, o, 1u << 16);
    } else if (reg == 0x184) {
        uint16_t old = p->cnt[c];
        p->cnt[c] = (uint16_t)(v & 0x8404);
        if (v & 8) { p->count[c] = 0; p->head[c] = 0; if (p->cnt[c] & 4) raise_cpu(d, c, 1u << 17); }
        if (v & 0x4000) p->err[c] = 0;
        if ((p->cnt[c] & 4) && !(old & 4) && p->count[c] == 0) raise_cpu(d, c, 1u << 17);
        if ((p->cnt[c] & 0x400) && !(old & 0x400) && p->count[o] != 0) raise_cpu(d, c, 1u << 18);
    } else if (reg == 0x188) {
        if (!(p->cnt[c] & 0x8000)) return;
        if (p->count[c] == 16) { p->err[c] = 1; return; }
        p->fifo[c][(p->head[c] + p->count[c]) & 15] = v; p->count[c]++;
        if (p->count[c] == 1 && (p->cnt[o] & 0x400)) raise_cpu(d, o, 1u << 18);
    }
}

// ---------------- firmware image (synthetic user settings) ----------------
static uint16_t crc16(const uint8_t *p, int n) {
    uint16_t crc = 0xFFFF;
    for (int i = 0; i < n; i++) { crc ^= p[i]; for (int b = 0; b < 8; b++) crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0xA001) : (uint16_t)(crc >> 1); }
    return crc;
}
static void make_firmware(Ds7 *d, const char *gamecode) {
    memset(d->fw, 0, sizeof d->fw);
    d->fw[0x20] = 0xC0; d->fw[0x21] = 0x7F;                         // user settings at 0x3FE00 (offset / 8)
    for (int copy = 0; copy < 2; copy++) {
        uint8_t *u = d->fw + 0x3FE00 + copy * 0x100;
        u[0] = 5; u[1] = 0;                                         // version
        u[2] = 0; u[3] = 1; u[4] = 1;                               // colour, birthday month/day
        const char *nick = "PSP"; for (int i = 0; nick[i]; i++) u[6 + 2 * i] = (uint8_t)nick[i];
        u[0x1A] = 3;
        *(uint16_t *)(u + 0x58) = 0x200; *(uint16_t *)(u + 0x5A) = 0x200; u[0x5C] = 0x20; u[0x5D] = 0x20;     // touch calibration
        *(uint16_t *)(u + 0x5E) = 0xE00; *(uint16_t *)(u + 0x60) = 0xA00; u[0x62] = 0xE0; u[0x63] = 0xA0;
        int lang = 1;                                               // English; the region letter may pick another default
        char r = gamecode ? gamecode[3] : 'E';
        if (r == 'J') lang = 0; else if (r == 'F') lang = 2; else if (r == 'D') lang = 3; else if (r == 'I') lang = 4; else if (r == 'S') lang = 5;
        u[0x64] = (uint8_t)lang;
        *(uint16_t *)(u + 0x70) = (uint16_t)(copy ? 1 : 2);        // update counter
        *(uint16_t *)(u + 0x72) = crc16(u, 0x70);
    }
}

void ds7_init(Ds7 *d, DsMem *video, ArmBus *bus, const char *gamecode) {
    memset(d, 0, sizeof *d);
    d->video = video; d->bus = bus;
    d->extkeys = 0x007F;
    d->rtc_status1 = 0x02; d->rtc_status2 = 0;
    d->rtc_realtime = 1;     // v5: use the host wall clock for the RTC reads
    make_firmware(d, gamecode);
}

// ---------------- timers / DMA ----------------
static const uint32_t tdiv[4] = {1, 64, 256, 1024};
static void t_add(Ds7 *d, int i, uint32_t ticks) {
    DsTimer *t = &d->timer[i];
    uint32_t total = t->counter + ticks;
    if (total <= 0xFFFF) { t->counter = (uint16_t)total; return; }
    uint32_t period = 0x10000u - t->reload, over = total - 0x10000u, n = 1 + over / period;
    t->counter = (uint16_t)(t->reload + over % period);
    if (t->ctrl & 0x40) ds7_raise(d, DS_IRQ_TIMER(i));
    if (i < 3 && (d->timer[i + 1].ctrl & 0x84) == 0x84) t_add(d, i + 1, n);
}
void ds7_run(Ds7 *d, uint32_t cycles) {
    for (int i = 0; i < 4; i++) {
        DsTimer *t = &d->timer[i];
        if (!(t->ctrl & 0x80) || (t->ctrl & 4)) continue;
        t->accum += cycles;
        uint32_t dv = tdiv[t->ctrl & 3], ticks = t->accum / dv;
        t->accum -= ticks * dv;
        if (ticks) t_add(d, i, ticks);
    }
}
static void dma_run7(Ds7 *d, int i) {
    DsDma *x = &d->dma[i];
    uint32_t cnt = g32(d, 0xB8 + 12 * (uint32_t)i);
    int dctl = (cnt >> 21) & 3, sctl = (cnt >> 23) & 3, rep = (cnt >> 25) & 1, w32 = (cnt >> 26) & 1, timing = (cnt >> 28) & 3, irq = (cnt >> 30) & 1;
    int step = w32 ? 4 : 2;
    for (uint32_t k = 0; k < x->count; k++) {
        if (w32) d->bus->w32(d->bus->ctx, x->dst, d->bus->r32(d->bus->ctx, x->src));
        else d->bus->w16(d->bus->ctx, x->dst, d->bus->r16(d->bus->ctx, x->src));
        x->src = sctl == 0 ? x->src + step : sctl == 1 ? x->src - step : x->src;
        x->dst = (dctl == 0 || dctl == 3) ? x->dst + step : dctl == 1 ? x->dst - step : x->dst;
    }
    if (irq) ds7_raise(d, DS_IRQ_DMA(i));
    if (rep && timing != 0) {
        x->count = cnt & 0x1FFFFF; if (!x->count) x->count = 0x200000;
        if (dctl == 3) x->dst = g32(d, 0xB4 + 12 * (uint32_t)i) & 0x0FFFFFFF;
    } else { cnt &= 0x7FFFFFFFu; p32(d, 0xB8 + 12 * (uint32_t)i, cnt); x->ctrl_prev = cnt; x->active = 0; }
}
void ds7_event(Ds7 *d, int ev, uint32_t line) {

}

// ---------------- SPI ----------------
static uint8_t spi_byte(Ds7 *d, uint8_t b) {
    uint8_t reply = 0;
    if (!d->spi_active) { d->spi_active = 1; d->spi_pos = 0; d->spi_cmd = b; d->spi_addr = 0; d->spi_dev = (d->spicnt >> 8) & 3; return 0; }
    d->spi_pos++;
    switch (d->spi_dev) {
    case 0:                                                         // power management
        if (d->spi_pos == 1) { uint8_t r = d->spi_cmd & 7; if (d->spi_cmd & 0x80) reply = d->pm_regs[r]; else d->pm_regs[r] = b; }
        break;
    case 1:                                                         // firmware flash
        if (d->spi_cmd == 0x03) {
            if (d->spi_pos <= 3) d->spi_addr = (d->spi_addr << 8) | b;
            else { reply = d->fw[d->spi_addr & 0x3FFFF]; d->spi_addr++; }
        } else if (d->spi_cmd == 0x05) reply = 0;                  // status: not busy
        break;
    case 2: {                                                       // touch screen
        if (b & 0x80) {
            int ch = (b >> 4) & 7; uint16_t v = 0;
            if (ch == 1) v = d->pen_down ? d->touch_y : 0; else if (ch == 5) v = d->pen_down ? d->touch_x : 0;
            else if (ch == 3) v = d->pen_down ? 0x100 : 0; else if (ch == 4) v = d->pen_down ? 0x700 : 0xFFF;
            d->spi_addr = v; d->spi_pos = 0; d->spi_cmd = b; reply = 0;
        } else if (d->spi_pos == 1) reply = (uint8_t)((d->spi_addr >> 5) & 0x7F);
        else if (d->spi_pos == 2) reply = (uint8_t)((d->spi_addr << 3) & 0xFF);
        break; }
    }
    return reply;
}

// ---------------- RTC (v5: real-time clock) ----------------
static uint8_t bcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }
static void rtc_prepare(Ds7 *d) {
    memset(d->rtc_buf, 0, sizeof d->rtc_buf);
    if (d->rtc_realtime && (d->rtc_regsel == 2 || d->rtc_regsel == 3)) {
        time_t now = time(NULL);
        struct tm *t = localtime(&now);
        if (d->rtc_regsel == 2) {
            // 7 bytes: year, month, day, weekday, hour, minute, second (BCD)
            int year = t->tm_year + 1900;
            d->rtc_buf[0] = bcd(year % 100);
            d->rtc_buf[1] = bcd(t->tm_mon + 1);
            d->rtc_buf[2] = bcd(t->tm_mday);
            d->rtc_buf[3] = bcd(t->tm_wday == 0 ? 7 : t->tm_wday);   // DS uses 1=Sun..7=Sat
            d->rtc_buf[4] = bcd(t->tm_hour);
            d->rtc_buf[5] = bcd(t->tm_min);
            d->rtc_buf[6] = bcd(t->tm_sec);
            d->rtc_len = 7;
        } else {
            // 3 bytes: hour, minute, second (BCD)
            d->rtc_buf[0] = bcd(t->tm_hour);
            d->rtc_buf[1] = bcd(t->tm_min);
            d->rtc_buf[2] = bcd(t->tm_sec);
            d->rtc_len = 3;
        }
        return;
    }
    switch (d->rtc_regsel) {
    case 0: d->rtc_buf[0] = d->rtc_status1; d->rtc_len = 1; break;
    case 1: d->rtc_buf[0] = d->rtc_status2; d->rtc_len = 1; break;
    case 2: { static const uint8_t dt[7] = {0x26, 0x01, 0x01, 0x04, 0x12, 0x00, 0x00}; memcpy(d->rtc_buf, dt, 7); d->rtc_len = 7; break; }   // 2026-01-01 12:00:00
    case 3: { static const uint8_t tm[3] = {0x12, 0x00, 0x00}; memcpy(d->rtc_buf, tm, 3); d->rtc_len = 3; break; }
    default: d->rtc_len = 1; break;
    }
}
static void rtc_write_reg(Ds7 *d, uint16_t v) {
    int cs = (v >> 2) & 1, sck = (v >> 1) & 1, dout = (v >> 4) & 1, data = v & 1;
    if (cs && !d->rtc_cs) { d->rtc_state = 0; d->rtc_bit = 0; d->rtc_in = 0; d->rtc_idx = 0; }
    if (cs && sck && !d->rtc_sck) {                                  // rising clock edge
        if (d->rtc_state == 0) {                                     // command byte, LSB first
            if (dout) d->rtc_in |= (uint8_t)(data << d->rtc_bit);
            if (++d->rtc_bit == 8) {
                uint8_t c = d->rtc_in;
                if ((c & 0xF) == 0x6) { d->rtc_regsel = (c >> 4) & 7; d->rtc_read = (c >> 7) & 1; }
                else { d->rtc_regsel = (c >> 1) & 7; d->rtc_read = c & 1; }
                d->rtc_state = 1; d->rtc_bit = 0; d->rtc_in = 0; d->rtc_idx = 0; rtc_prepare(d);
            }
        } else if (d->rtc_read) {                                    // present the next output bit
            uint8_t b = d->rtc_idx < d->rtc_len ? d->rtc_buf[d->rtc_idx] : 0;
            d->rtc_out = (b >> d->rtc_bit) & 1;
            if (++d->rtc_bit == 8) { d->rtc_bit = 0; d->rtc_idx++; }
        } else {                                                     // write data (ignored but consumed)
            if (dout) d->rtc_in |= (uint8_t)(data << d->rtc_bit);
            if (++d->rtc_bit == 8) { if (d->rtc_regsel == 0) d->rtc_status1 = d->rtc_in; if (d->rtc_regsel == 1) d->rtc_status2 = d->rtc_in; d->rtc_bit = 0; d->rtc_in = 0; d->rtc_idx++; }
        }
    }
    d->rtc_cs = (uint8_t)cs; d->rtc_sck = (uint8_t)sck;
    d->rtc_reg = (uint16_t)(v & 0x76);
}

// ---------------- register access ----------------
void ds7_set_pen(Ds7 *d, int down, int x, int y) {
    d->pen_down = down;
    if (down) { d->touch_x = (uint16_t)(0x200 + (x - 0x20) * (0xE00 - 0x200) / (0xE0 - 0x20)); d->touch_y = (uint16_t)(0x200 + (y - 0x20) * (0xA00 - 0x200) / (0xA0 - 0x20)); }
    d->extkeys = (uint16_t)(down ? (0x7F & ~0x40) : 0x7F);
}

static uint16_t r16(Ds7 *d, uint32_t o) {
    if (o == 0x004) return (uint16_t)((d->dispstat & 0xFFB8) | (d->video->io[4] & 3) |
                          ((d->video->line == (((d->dispstat >> 8) & 0xFF) | ((d->dispstat & 0x80) << 1))) ? 4 : 0));
    if (o == 0x006) return (uint16_t)d->video->line;
    if (o >= 0x100 && o < 0x110) { int i = (o - 0x100) >> 2; return (o & 2) ? d->timer[i].ctrl : d->timer[i].counter; }
    if (o == 0x130) return (uint16_t)(d->video->io[0x130] | (d->video->io[0x131] << 8));
    if (o == 0x136) return d->extkeys;
    if (o == 0x138) return (uint16_t)((d->rtc_reg & ~1u) | (d->rtc_out & 1));
    if (o == 0x1C0) return d->spicnt;
    if (o == 0x1C2) return d->spi_reply;
    if (o == 0x208) return (uint16_t)d->ime;
    if (o == 0x20A || o == 0x218 || o == 0x21A) return 0;   // v6.39: unused IE2/mirror halves read as 0 (was spamming the log)
    if (o == 0x210) return (uint16_t)d->ie;
    if (o == 0x212) return (uint16_t)(d->ie >> 16);
    if (o == 0x214) return (uint16_t)d->ifl;
    if (o == 0x216) return (uint16_t)(d->ifl >> 16);
    if (o == 0x204 || o == 0x206) return (uint16_t)(d->io[o] | (d->io[o + 1] << 8));   // v6.38: EXMEMCNT latch
    if (o == 0x240) return (uint16_t)((d->video->io[0x247] & 3) << 8);          // WRAMSTAT lives at 0x241
    if (o == 0x300) return 1;                                        // POSTFLG
    if (o >= 0x400 && o < 0x520) return (uint16_t)(d->sound_regs[o - 0x400] | (d->sound_regs[o - 0x400 + 1] << 8));
    if (o >= 0xB0 && o < 0xE0) return (uint16_t)(d->io[o] | (d->io[o + 1] << 8));
    if (o == 0x304 || o == 0x134 || o == 0x1A0 || o == 0x1A2) return (uint16_t)(d->io[o] | (d->io[o + 1] << 8));
    note(d, o, 0);
    return (uint16_t)(d->io[o] | (d->io[o + 1] << 8));
}

uint32_t ds7_io_read(Ds7 *d, uint32_t off, int size) {
    off &= 0xFFFFFF;
    if (off == 0x100000) return ds_ipc_read(d, 1, 0x100000, 4);
    if (off >= 0x800000 && off < 0x900000) return 0;                // wifi
    if (off >= 0x1000) return 0;
    if (off == 0x241 && size == 1) return d->video->io[0x247] & 3;  // WRAMSTAT
    if (off == 0x180 || off == 0x184) return ds_ipc_read(d, 1, off, size);
    if (off == 0x182 || off == 0x186) return 0;
    if (size == 4) { if (off == 0x188) return 0; return r16(d, off) | ((uint32_t)r16(d, off + 2) << 16); }
    uint32_t v = r16(d, off & ~1u);
    return size == 1 ? ((off & 1) ? (v >> 8) & 0xFF : v & 0xFF) : v;
}

static void w16(Ds7 *d, uint32_t o, uint32_t v) {
    if (o == 0x004) { d->dispstat = (uint16_t)(v & 0xFFB8); return; }
    if (o >= 0x100 && o < 0x110) {
        int i = (o - 0x100) >> 2; DsTimer *t = &d->timer[i];
        if (!(o & 2)) { t->reload = (uint16_t)v; return; }
        uint8_t c = (uint8_t)v;
        if (!(t->ctrl & 0x80) && (c & 0x80)) { t->counter = t->reload; t->accum = 0; }
        t->ctrl = c; return;
    }
    if (o == 0x138) { rtc_write_reg(d, (uint16_t)v); return; }
    if (o == 0x1C0) { d->spicnt = (uint16_t)(v & 0xCB03); if (!(d->spicnt & 0x8000)) d->spi_active = 0; return; }
    if (o == 0x1C2) {
        if (!(d->spicnt & 0x8000)) return;
        d->spi_reply = spi_byte(d, (uint8_t)v);
        if (!(d->spicnt & 0x0800)) d->spi_active = 0;               // chip select released after this byte
        if (d->spicnt & 0x4000) ds7_raise(d, 1u << 23);
        return;
    }
    if (o == 0x208) { d->ime = v & 1; return; }
    if (o == 0x204 || o == 0x206) { d->io[o] = (uint8_t)v; d->io[o + 1] = (uint8_t)(v >> 8); return; }   // v6.38: EXMEMCNT latch (was "not implemented")
    if (o == 0x20A || o == 0x218 || o == 0x21A) return;
    if (o == 0x210) { d->ie = (d->ie & 0xFFFF0000u) | (v & 0xFFFF); return; }
    if (o == 0x212) { d->ie = (d->ie & 0xFFFFu) | (v << 16); return; }
    if (o == 0x214) { d->ifl &= ~(v & 0xFFFF); return; }
    if (o == 0x216) { d->ifl &= ~(v << 16); return; }
    if (o == 0x300) return;
    if (o >= 0x400 && o < 0x520) { d->sound_regs[o - 0x400] = (uint8_t)v; d->sound_regs[o - 0x400 + 1] = (uint8_t)(v >> 8); return; }
    if (o == 0x304 || o == 0x134 || o == 0x1A0 || o == 0x1A2) { d->io[o] = (uint8_t)v; d->io[o + 1] = (uint8_t)(v >> 8); return; }
    if (o >= 0xB0 && o < 0xE0) {
        d->io[o] = (uint8_t)v; d->io[o + 1] = (uint8_t)(v >> 8);
        for (int i = 0; i < 4; i++) {
            uint32_t cnt = g32(d, 0xB8 + 12 * (uint32_t)i); DsDma *x = &d->dma[i];
            if (!(x->ctrl_prev >> 31) && (cnt >> 31)) {
                x->src = g32(d, 0xB0 + 12 * (uint32_t)i) & 0x0FFFFFFF; x->dst = g32(d, 0xB4 + 12 * (uint32_t)i) & 0x0FFFFFFF;
                x->count = cnt & 0x1FFFFF; if (!x->count) x->count = 0x200000;
                x->active = 1; x->ctrl_prev = cnt;
                if (((cnt >> 28) & 3) == 0) dma_run7(d, i);
            } else x->ctrl_prev = cnt;
        }
        return;
    }
    note(d, o, 1);
    d->io[o] = (uint8_t)v; d->io[o + 1] = (uint8_t)(v >> 8);
}

void ds7_io_write(Ds7 *d, uint32_t off, int size, uint32_t v) {
    off &= 0xFFFFFF;
    if (off >= 0x1000) return;
    if (off == 0x180 || off == 0x184 || off == 0x188) { ds_ipc_write(d, 1, off, size, v); return; }
    if (off == 0x301 && size == 1) { if (v & 0x80) d->halt_req = 1; return; }           // HALTCNT
    if (size == 4) { w16(d, off, v & 0xFFFF); w16(d, off + 2, v >> 16); return; }
    if (size == 1) {
        uint32_t cur = r16(d, off & ~1u);
        if (off >= 0xB0 && off < 0xE0) { d->io[off] = (uint8_t)v; w16(d, off & ~1u, d->io[off & ~1u] | (d->io[(off & ~1u) + 1] << 8)); return; }
        v = (off & 1) ? ((cur & 0x00FF) | (v << 8)) : ((cur & 0xFF00) | (v & 0xFF));
        if (off == 0x1C2) v &= 0xFF;
        w16(d, off & ~1u, v); return;
    }
    w16(d, off, v);
}
