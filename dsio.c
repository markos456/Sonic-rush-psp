#include "dsmem.h"
#include <string.h>
#include <stdint.h>

#define IO_IME   0x208
#define IO_IE    0x210
#define IO_IF    0x214
#define IO_DISPSTAT 0x004
#define IO_VCOUNT   0x006
#define IO_KEYINPUT 0x130
#define IO_IPCSYNC  0x180

static uint32_t g32(const DsMem *m, uint32_t o) {
    return (uint32_t)m->io[o] | ((uint32_t)m->io[o + 1] << 8) | ((uint32_t)m->io[o + 2] << 16) | ((uint32_t)m->io[o + 3] << 24);
}
static void p32(DsMem *m, uint32_t o, uint32_t v) { for (int i = 0; i < 4; i++) m->io[o + i] = (uint8_t)(v >> (8 * i)); }
static void p16(DsMem *m, uint32_t o, uint32_t v) { m->io[o] = (uint8_t)v; m->io[o + 1] = (uint8_t)(v >> 8); }

static void raise_irq(DsMem *m, uint32_t bits) { p32(m, IO_IF, g32(m, IO_IF) | bits); }
void dsio_raise_irq(DsMem *m, uint32_t bits) { raise_irq(m, bits); }

int dsio_irq_pending(const DsMem *m) {
    uint32_t ime = (uint32_t)m->io[IO_IME] & 1;
    uint32_t ie = (uint32_t)m->io[IO_IE] | ((uint32_t)m->io[IO_IE + 1] << 8) | ((uint32_t)m->io[IO_IE + 2] << 16) | ((uint32_t)m->io[IO_IE + 3] << 24);
    uint32_t fl = (uint32_t)m->io[IO_IF] | ((uint32_t)m->io[IO_IF + 1] << 8) | ((uint32_t)m->io[IO_IF + 2] << 16) | ((uint32_t)m->io[IO_IF + 3] << 24);
    return ime && (ie & fl) != 0;
}

void dsio_set_keys(DsMem *m, uint16_t pressed) { p16(m, IO_KEYINPUT, (uint16_t)(~pressed & 0x3FF)); }

void dsio_ipcsync_from_arm7(DsMem *m, uint8_t nibble) {
    m->ipc_remote_nibble = nibble & 15;
    m->io[IO_IPCSYNC] = (uint8_t)((m->io[IO_IPCSYNC] & 0xF0) | m->ipc_remote_nibble);
}

// ---------------- cartridge ----------------
#define IO_ROMCTRL 0x1A4
static void card_finish(DsMem *m) {
    uint32_t rc = g32(m, IO_ROMCTRL) & ~(0x80000000u | 0x00800000u);
    p32(m, IO_ROMCTRL, rc);
    m->cart_len = m->cart_pos = 0;
    if (rc & 0x40000000u) raise_irq(m, 1u << 19);
}
uint32_t dscart_data(DsMem *m) {
    if (m->cart_pos >= m->cart_len) return 0;
    uint32_t v = (uint32_t)m->cart_buf[m->cart_pos] | ((uint32_t)m->cart_buf[m->cart_pos + 1] << 8) |
                 ((uint32_t)m->cart_buf[m->cart_pos + 2] << 16) | ((uint32_t)m->cart_buf[m->cart_pos + 3] << 24);
    m->cart_pos += 4;
    if (m->cart_pos >= m->cart_len) card_finish(m);
    return v;
}
static void dma_trigger(DsMem *m, int timing);
static void card_start(DsMem *m) {
    uint32_t rc = g32(m, IO_ROMCTRL);
    uint32_t bs = (rc >> 24) & 7, len = bs == 0 ? 0 : bs == 7 ? 4 : (0x100u << bs);
    const uint8_t *cmd = m->io + 0x1A8;
    memset(m->cart_buf, 0, sizeof m->cart_buf);
    if (len > sizeof m->cart_buf) len = sizeof m->cart_buf;
    switch (cmd[0]) {
    case 0xB7: {                                                   // read data
        uint32_t off = ((uint32_t)cmd[1] << 24) | ((uint32_t)cmd[2] << 16) | ((uint32_t)cmd[3] << 8) | cmd[4];
        if (m->cart_read && off < m->cart_size) {
            uint32_t n = len; if (off + n > m->cart_size) n = m->cart_size - off;
            m->cart_read(m->cart_ctx, off, m->cart_buf, n);
        }
        break; }
    case 0x00: if (m->cart_read) m->cart_read(m->cart_ctx, 0, m->cart_buf, len < 0x200 ? len : 0x200); break;   // header
    case 0x90: case 0xB8:                                           // chip ID
        for (uint32_t i = 0; i + 4 <= len; i += 4) { m->cart_buf[i] = 0xC2; m->cart_buf[i + 1] = 0x1F; }
        break;
    case 0x9F: memset(m->cart_buf, 0xFF, len); break;               // dummy
    default: break;
    }
    m->cart_len = len; m->cart_pos = 0;
    if (!len) { card_finish(m); return; }
    p32(m, IO_ROMCTRL, rc | 0x00800000u);                           // word ready
    for (int guard = 0; guard < 8192 && m->cart_pos < m->cart_len; guard++) {   // card-timed DMA pulls the words
        int act = 0;
        for (int i = 0; i < 4; i++) act |= m->dma[i].active && (((g32(m, 0xB8 + 12 * (uint32_t)i) >> 27) & 7) == 5);
        if (!act) break;
        dma_trigger(m, 5);
    }
}

// ---------------- DMA ----------------
static void dma_run(DsMem *m, int i) {
    DsDma *d = &m->dma[i];
    uint32_t cnt = g32(m, 0xB8 + 12 * (uint32_t)i);
    int dctl = (cnt >> 21) & 3, sctl = (cnt >> 23) & 3, rep = (cnt >> 25) & 1, w32 = (cnt >> 26) & 1;
    int timing = (cnt >> 27) & 7, irq = (cnt >> 30) & 1;
    int step = w32 ? 4 : 2;
    uint32_t n = d->count;
    for (uint32_t k = 0; k < n; k++) {
        if (w32) dsmem_w32(m, d->dst, dsmem_r32(m, d->src));
        else     dsmem_w16(m, d->dst, dsmem_r16(m, d->src));
        d->src = sctl == 0 ? d->src + step : sctl == 1 ? d->src - step : d->src;
        d->dst = (dctl == 0 || dctl == 3) ? d->dst + step : dctl == 1 ? d->dst - step : d->dst;
    }
    if (irq) raise_irq(m, DS_IRQ_DMA(i));
    if (rep && timing != 0) {
        d->count = cnt & 0x1FFFFF; if (!d->count) d->count = 0x200000;
        if (dctl == 3) d->dst = g32(m, 0xB4 + 12 * (uint32_t)i) & 0x0FFFFFFF;
    } else {
        cnt &= 0x7FFFFFFFu; p32(m, 0xB8 + 12 * (uint32_t)i, cnt);
        d->ctrl_prev = cnt; d->active = 0;
    }
}
static void dma_trigger(DsMem *m, int timing) {
    for (int i = 0; i < 4; i++) {
        DsDma *d = &m->dma[i];
        if (!d->active) continue;
        if (((g32(m, 0xB8 + 12 * (uint32_t)i) >> 27) & 7) == (uint32_t)timing) dma_run(m, i);
    }
}

// ---------------- timers ----------------
static const uint32_t tdiv[4] = {1, 64, 256, 1024};
static void timer_add(DsMem *m, int i, uint32_t ticks) {
    DsTimer *t = &m->timer[i];
    uint32_t total = t->counter + ticks;
    if (total <= 0xFFFF) { t->counter = (uint16_t)total; return; }
    uint32_t period = 0x10000u - t->reload, over = total - 0x10000u;
    uint32_t n = 1 + over / period;
    t->counter = (uint16_t)(t->reload + over % period);
    if (t->ctrl & 0x40) raise_irq(m, DS_IRQ_TIMER(i));
    if (i < 3 && (m->timer[i + 1].ctrl & 0x84) == 0x84) timer_add(m, i + 1, n);
}
static void timers_tick(DsMem *m, uint32_t cycles) {
    for (int i = 0; i < 4; i++) {
        DsTimer *t = &m->timer[i];
        if (!(t->ctrl & 0x80) || (t->ctrl & 4)) continue;      // disabled or count-up (cascaded)
        t->accum += cycles;
        uint32_t d = tdiv[t->ctrl & 3], ticks = t->accum / d;
        t->accum -= ticks * d;
        if (ticks) timer_add(m, i, ticks);
    }
    for (int i = 0; i < 4; i++) p16(m, 0x100 + 4 * (uint32_t)i, m->timer[i].counter);
}

// ---------------- divider / square root (0x280..0x2BF) ----------------
static uint64_t g64(const DsMem *m, uint32_t o) { return (uint64_t)g32(m, o) | ((uint64_t)g32(m, o + 4) << 32); }
static void p64(DsMem *m, uint32_t o, uint64_t v) { p32(m, o, (uint32_t)v); p32(m, o + 4, (uint32_t)(v >> 32)); }
static void math_update(DsMem *m) {
    uint32_t dc = g32(m, 0x280) & 3;
    int64_t num = (int64_t)g64(m, 0x290), den = (int64_t)g64(m, 0x298), q, r;
    if (dc == 0) { num = (int32_t)num; den = (int32_t)den; }
    else if (dc == 1) den = (int32_t)den;
    int dz = den == 0;
    if (dz) { q = num < 0 ? 1 : -1; r = num; if (dc == 0) { q = (int32_t)q; } }
    else if (num == INT64_MIN && den == -1) { q = INT64_MIN; r = 0; }
    else { q = num / den; r = num % den; }
    if (dc == 0 && !dz && num == INT32_MIN && den == -1) { q = 0x80000000LL; r = 0; }
    p64(m, 0x2A0, (uint64_t)q); p64(m, 0x2A8, (uint64_t)r);
    p32(m, 0x280, (g32(m, 0x280) & 3) | (dz ? 0x4000u : 0));
    uint32_t sc = g32(m, 0x2B0) & 1;
    uint64_t v = sc ? g64(m, 0x2B8) : (uint64_t)g32(m, 0x2B8), root = 0;
    for (int b = 31; b >= 0; b--) { uint64_t t = root | (1ull << b); if (t * t <= v) root = t; }
    p32(m, 0x2B4, (uint32_t)root);
}

// ---------------- register writes ----------------
void dsio_write(DsMem *m, uint32_t off, int n, uint32_t val) {
    if (off + (uint32_t)n > 0x2000) return;
    if (off >= IO_IF && off < IO_IF + 4) {                       // IF: write 1 to clear
        for (int i = 0; i < n; i++) if (off + (uint32_t)i < IO_IF + 4) m->io[off + (uint32_t)i] &= (uint8_t)~(val >> (8 * i));
        return;
    }
    for (int i = 0; i < n; i++) {
        uint32_t o = off + (uint32_t)i;
        uint8_t b = (uint8_t)(val >> (8 * i));
        if (o == IO_VCOUNT || o == IO_VCOUNT + 1) continue;      // read-only
        if (o == IO_KEYINPUT || o == IO_KEYINPUT + 1) continue;  // read-only
        if (o >= 0x100 && o < 0x110 && ((o - 0x100) & 3) < 2) {  // timer data: writes set the reload value
            DsTimer *t = &m->timer[(o - 0x100) >> 2];
            if (((o - 0x100) & 3) == 0) t->reload = (uint16_t)((t->reload & 0xFF00) | b);
            else t->reload = (uint16_t)((t->reload & 0x00FF) | (b << 8));
            continue;
        }
        if (o == 0x300) b = (uint8_t)(m->io[o] | (b & 3));                 // POSTFLG: bit0 can only be set
        if (o == IO_DISPSTAT) b = (uint8_t)((m->io[o] & 7) | (b & ~7));
        if (o == IO_IPCSYNC) b = (uint8_t)((m->io[o] & 15) | (b & 0xF0));   // low nibble comes from the other CPU
        m->io[o] = b;
    }
    if (off < 0x2C0 && off + (uint32_t)n > 0x280) math_update(m);
    if (off <= 0x1A7 && off + (uint32_t)n > 0x1A4 && (g32(m, IO_ROMCTRL) >> 31) && m->cart_pos >= m->cart_len) card_start(m);
    for (int i = 0; i < 4; i++) {                                // timer control
        DsTimer *t = &m->timer[i];
        uint8_t c = m->io[0x102 + 4 * i];
        if (!(t->ctrl & 0x80) && (c & 0x80)) { t->counter = t->reload; t->accum = 0; p16(m, 0x100 + 4 * (uint32_t)i, t->counter); }
        t->ctrl = c;
    }
    for (int i = 0; i < 4; i++) {                                // DMA enable edge
        uint32_t cnt = g32(m, 0xB8 + 12 * (uint32_t)i);
        DsDma *d = &m->dma[i];
        if (!(d->ctrl_prev >> 31) && (cnt >> 31)) {
            d->src = g32(m, 0xB0 + 12 * (uint32_t)i) & 0x0FFFFFFF;
            d->dst = g32(m, 0xB4 + 12 * (uint32_t)i) & 0x0FFFFFFF;
            d->count = cnt & 0x1FFFFF; if (!d->count) d->count = 0x200000;
            d->active = 1;
            d->ctrl_prev = cnt;
            if (((cnt >> 27) & 7) == 0) dma_run(m, i);           // immediate
        } else if (!(cnt >> 31)) { d->active = 0; d->ctrl_prev = cnt; }
        else d->ctrl_prev = cnt;
    }
}

// ---------------- scheduler ----------------
static void line_start(DsMem *m) {
    uint32_t ds = (uint32_t)m->io[IO_DISPSTAT] | ((uint32_t)m->io[IO_DISPSTAT + 1] << 8);
    p16(m, IO_VCOUNT, m->line);
    uint32_t cmp = ((ds >> 8) & 0xFF) | ((ds & 0x80) << 1);
    if (m->line == cmp) {
        m->io[IO_DISPSTAT] |= 4;
        if (ds & 0x20) raise_irq(m, DS_IRQ_VCOUNT);
    } else m->io[IO_DISPSTAT] &= (uint8_t)~4;
    m->hblank_done = 0;
    // v6.5: geometry-FIFO DMA (start timing 7) was never triggered, so Sonic Rush's display-list
    // upload never finished and the game waited forever for its completion flag. The FIFO is
    // always writable in this model, so just run it every scanline.
    dma_trigger(m, 7);
    if (m->gx_irq_pending && --m->gx_irq_pending == 0) {
        if (m->gx_irq_mode == 1 || m->gx_irq_mode == 2) raise_irq(m, DS_IRQ_GXFIFO);
    }
    if (m->video_event) m->video_event(m->sys_ctx, 0, m->line);
    m->io[IO_DISPSTAT] &= (uint8_t)~2;
    if (m->line == DS_LINES - 1) m->io[IO_DISPSTAT] &= (uint8_t)~1;   // vblank flag clears on the last line
    if (m->line == 192) {
        m->io[IO_DISPSTAT] |= 1;
        if (m->io[IO_DISPSTAT] & 8) raise_irq(m, DS_IRQ_VBLANK);
        dma_trigger(m, 1);
        if (m->video_event) m->video_event(m->sys_ctx, 1, m->line);
    }
}

void dsio_run(DsMem *m, uint32_t cycles) {
    while (cycles) {
        uint32_t seg_end = m->hblank_done ? DS_CYC_PER_LINE : 1536u;
        uint32_t step = seg_end - m->line_cycle;
        if (step > cycles) step = cycles;
        timers_tick(m, step);
        m->line_cycle += step; cycles -= step;
        if (m->line_cycle == 1536u && !m->hblank_done) {
            m->hblank_done = 1;
            m->io[IO_DISPSTAT] |= 2;
            if (m->io[IO_DISPSTAT] & 0x10) raise_irq(m, DS_IRQ_HBLANK);
            if (m->line < 192) dma_trigger(m, 2);
            if (m->video_event) m->video_event(m->sys_ctx, 2, m->line);
        }
        if (m->line_cycle >= DS_CYC_PER_LINE) {
            m->line_cycle = 0;
            m->line = (m->line + 1) % DS_LINES;
            line_start(m);
        }
    }
}
