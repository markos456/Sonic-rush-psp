// v6.44: NDS SPU synthesis. See dsspu.h.
//
// Register reference (GBATEK, NDS Sound):
//   per channel (0x400 + ch*0x10), 16 bytes each:
//     +0 CNT_L : bits 0-6 volume (0..127)
//     +2 CNT_H : bits 0-1 format (0=PCM8, 1=PCM16, 2=ADPCM, 3=PSG),
//                bits 2-3 repeat mode (0=manual, 1=loop infinite, 2/3=one-shot)
//     +4 SAD   : 32-bit sample data address (ARM7 view)
//     +8 TMR   : bits 0-14 timer reload, bit 15 = channel enable
//     +A PNT   : loop start position (in words = 4 bytes)
//     +C LEN   : total length (in words = 4 bytes)
//   master:
//     0x500    : bits 0-6 master volume
//     0x501    : bit 15 master enable
#include "dsspu.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "ds7.h"

#define SPU_CLOCK   33513982.0
#define SPU_NCH     16

typedef struct SpuChan {
    int active;
    int en_seen;           // v6.44: enable-bit latch. A channel that ended in
                           // manual/one-shot mode must NOT be re-started by
                           // polling (the regs still have bit 15 set); the game
                           // has to clear-then-set the bit (NitroSDK always
                           // stops before starting again).
    int32_t timer;         // down-counter, clocks at SPU_CLOCK (signed: may go negative before reload)
    uint32_t pos;          // byte offset into the data AFTER the ADPCM header
    uint16_t cur, prev;    // last decoded sample (held between fetches)
    // ADPCM state
    int16_t ad_val;  int ad_idx;
    int16_t l_val;   int l_idx;    // state saved at the loop point
    uint32_t l_pos;
    int l_saved;
    // snapshot of the register bits that must not change mid-note
    uint8_t fmt, loop;
    uint16_t vol;
    uint32_t sad, len_b, pnt_b;
    uint16_t reload;
} SpuChan;

typedef struct DsSpu {
    Ds7 *d7;
    int enabled;
    int out_rate;
    uint32_t cp;           // clocks per output sample, 16.16 fixed
    uint32_t acc;
    uint64_t frames;
    SpuChan ch[SPU_NCH];
} DsSpu;

static DsSpu G;
static int16_t g_fbuf[735 * 2];          // one emulated frame of stereo output
static void (*g_sink)(const int16_t *, int);

// standard IMA-ADPCM tables
static const int ad_step[89] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,
    88,97,107,118,130,143,157,173,190,209,229,253,279,307,337,371,408,449,494,
    544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,
    2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,
    10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767
};
static const int ad_idxmap[8] = { -1,-1,-1,-1,2,4,6,8 };

static inline int clamp16(int v) { return v < -32768 ? -32768 : (v > 32767 ? 32767 : v); }

static int g_diag;

void dsspu_init(Ds7 *d7, int out_rate) {
    memset(&G, 0, sizeof G);
    G.d7 = d7;
    G.out_rate = out_rate > 0 ? out_rate : 44100;
    G.cp = (uint32_t)(SPU_CLOCK * 65536.0 / G.out_rate);
    g_diag = getenv("DS_SPU") ? 1 : 0;
    if (g_diag) { printf("SPU: init rate=%d cp=%u\n", G.out_rate, G.cp); G.enabled = 1; }   // host diag: mix even without a sink
}

void dsspu_set_enable(int en) { G.enabled = en; }
int  dsspu_is_enabled(void) { return G.enabled; }
void dsspu_set_sink(DsSpuSink fn) { g_sink = fn; }

void dsspu_run_frame(void) {
    if (!G.enabled) return;
    int n = G.out_rate / 60;             // one emulated frame = 1/60 s
    dsspu_frame(g_fbuf, n);
    if (g_sink) g_sink(g_fbuf, n);
}

// decode one 4-bit ADPCM nibble into the channel state, return the new sample
static int16_t adpcm_step(SpuChan *c, int nib) {
    int step = ad_step[c->ad_idx];
    int code = nib & 7;
    int diff = (step * (2 * code + 1)) >> 3;
    if (nib & 8) diff = -diff;
    c->ad_val = (int16_t)clamp16(c->ad_val + diff);
    c->ad_idx += ad_idxmap[code];
    if (c->ad_idx < 0) c->ad_idx = 0;
    if (c->ad_idx > 88) c->ad_idx = 88;
    return c->ad_val;
}

// fetch the next sample of a channel and advance its position
static void spu_fetch(DsSpu *s, SpuChan *c, int chn) {
    Ds7 *d = s->d7;
    switch (c->fmt) {
    case 0:                                     // PCM8
        c->prev = c->cur;
        c->cur = (uint16_t)((int16_t)((int8_t)d->bus->r8(d->bus->ctx, c->sad + c->pos) << 8));
        c->pos += 1;
        break;
    case 1: {                                   // PCM16
        uint16_t w = d->bus->r16(d->bus->ctx, c->sad + c->pos);
        c->prev = c->cur;
        c->cur = w;
        c->pos += 2;
        break;
    }
    case 2: {                                   // ADPCM (4-byte header, then nibbles)
        if (c->pos == 0) {
            // (re)initialise from the header: byte0 = table index, bytes 1-2 = initial sample
            uint8_t idx = d->bus->r8(d->bus->ctx, c->sad);
            uint16_t v = d->bus->r16(d->bus->ctx, c->sad + 1);
            c->ad_idx = idx > 88 ? 88 : idx;
            c->ad_val = (int16_t)v;
            c->prev = c->cur = c->ad_val;
            c->l_saved = 0;
        }
        uint8_t b = d->bus->r8(d->bus->ctx, c->sad + 4 + (c->pos >> 1));
        c->prev = c->cur;
        c->cur = (uint16_t)adpcm_step(c, (c->pos & 1) ? (b >> 4) : (b & 15));
        // save the decoder state when we first reach the loop point, so
        // subsequent loops restart with the exact mid-stream state
        if (!c->l_saved && c->pnt_b >= 4 && c->pos + 1 >= c->pnt_b - 4) {
            c->l_val = c->cur; c->l_idx = c->ad_idx; c->l_pos = c->pos + 1; c->l_saved = 1;
        }
        c->pos += 1;
        break;
    }
    default:                                    // PSG / noise: not implemented
        c->prev = c->cur = 0;
        c->pos += 4;
        break;
    }

    uint32_t data_len = (c->fmt == 2 && c->len_b >= 4) ? c->len_b - 4 : c->len_b;
    if (c->pos >= data_len) {
        if (c->loop == 1) {                     // loop infinite
            uint32_t off = (c->fmt == 2) ? (c->pnt_b >= 4 ? c->pnt_b - 4 : 0) : c->pnt_b;
            if (c->fmt == 2 && c->l_saved) {
                c->ad_val = c->l_val; c->ad_idx = c->l_idx; c->pos = c->l_pos;
            } else {
                c->pos = off;
                if (c->fmt == 2) c->pos = off;  // header re-init happens on pos==0
            }
            if (c->fmt != 2 && off >= data_len) { c->active = 0; }
            if (c->fmt == 2 && c->pos >= data_len) c->pos = 0;
        } else {
            c->active = 0;                      // manual / one-shot: stop
            c->cur = c->prev = 0;
        }
    }
}

void dsspu_frame(int16_t *out, int n) {
    if (!G.enabled || !G.d7) return;
    Ds7 *d = G.d7;
    uint8_t *rg = d->sound_regs;
    int mv = rg[0x100] & 0x7F;
    int men = rg[0x101] & 0x80;

    // register polling: detect channel start/stop. The en_seen latch stops
    // ended manual/one-shot channels from being re-started forever (the game
    // must clear bit 15 — NitroSDK does that on every SND_StopSound — before
    // the next start is accepted). Start/stop latency is at most one frame.
    for (int ch = 0; ch < SPU_NCH; ch++) {
        const uint8_t *r = rg + ch * 16;
        uint16_t tmr = (uint16_t)(r[8] | (r[9] << 8));
        int en = (tmr & 0x8000) != 0;
        SpuChan *c = &G.ch[ch];
        if (en && !c->active && !c->en_seen) {
            c->active = 1;
            c->en_seen = 1;
            c->fmt = (uint8_t)(r[2] & 3);
            c->loop = (uint8_t)((r[2] >> 2) & 3);
            c->vol = (uint16_t)(r[0] & 0x7F);
            c->sad = (uint32_t)r[4] | ((uint32_t)r[5] << 8) | ((uint32_t)r[6] << 16) | ((uint32_t)r[7] << 24);
            c->reload = (uint16_t)(tmr & 0x7FFF);
            uint16_t pnt = (uint16_t)(r[10] | (r[11] << 8));
            c->pnt_b = (uint32_t)pnt * 4;
            uint32_t len = (uint32_t)r[12] | ((uint32_t)r[13] << 8) | ((uint32_t)r[14] << 16) | ((uint32_t)r[15] << 24);
            c->len_b = len * 4;
            c->timer = c->reload + 1;
            c->pos = 0; c->cur = c->prev = 0;
            c->ad_val = 0; c->ad_idx = 0; c->l_saved = 0;
            if (g_diag)
                printf("SPU start ch=%d fmt=%d loop=%d reload=%u rate=%.1fkHz sad=%08x len=%u(%uB) pnt=%u vol=%d\n",
                       ch, c->fmt, c->loop, c->reload, SPU_CLOCK / (c->reload + 1.0) / 1000.0,
                       c->sad, len, c->len_b, pnt, c->vol);
        } else if (!en && c->active) {
            c->active = 0;
            c->en_seen = 0;                     // enable cleared -> re-arm
            if (g_diag) printf("SPU stop  ch=%d\n", ch);
        }
    }

    G.frames++;
    if (g_diag && (G.frames % 60) == 0) {
        int mask = 0;
        for (int ch = 0; ch < SPU_NCH; ch++) if (G.ch[ch].active) mask |= 1 << ch;
        printf("SPU f%llu: master=%d mv=%d active=%04x\n", (unsigned long long)G.frames, men, mv, mask);
        // v6.44 host forensics: which channel register blocks are non-zero at all
        for (int ch = 0; ch < SPU_NCH; ch++) {
            const uint8_t *r = rg + ch * 16;
            int nz = 0;
            for (int k = 0; k < 16; k++) if (r[k]) nz |= 1 << k;
            if (nz) printf("SPU regs ch=%d nz=%04x tmr=%04x fmt=%d loop=%d sad=%08x len=%u pnt=%u vol=%d\n",
                           ch, nz, (uint16_t)(r[8] | (r[9] << 8)), r[2] & 3, (r[2] >> 2) & 3,
                           (uint32_t)r[4] | ((uint32_t)r[5] << 8) | ((uint32_t)r[6] << 16) | ((uint32_t)r[7] << 24),
                           (uint32_t)r[12] | ((uint32_t)r[13] << 8) | ((uint32_t)r[14] << 16) | ((uint32_t)r[15] << 24),
                           (uint16_t)(r[10] | (r[11] << 8)), r[0] & 0x7F);
        }
    }

    uint32_t cp = G.cp, acc = G.acc;
    for (int i = 0; i < n; i++) {
        acc += cp;
        uint32_t clocks = acc >> 16;
        acc &= 0xFFFF;
        int32_t mix = 0;
        if (men) {
            for (int ch = 0; ch < SPU_NCH; ch++) {
                SpuChan *c = &G.ch[ch];
                if (!c->active) continue;
                c->timer -= clocks;
                while (c->timer <= 0) {
                    c->timer += c->reload + 1;
                    spu_fetch(&G, c, ch);
                    if (!c->active) break;
                }
                if (c->active)
                    mix += ((int32_t)(int16_t)c->cur * (int32_t)c->vol * mv) >> 14;
            }
        }
        mix = clamp16(mix);
        out[2 * i] = (int16_t)mix;
        out[2 * i + 1] = (int16_t)mix;
    }
    G.acc = acc;
}
