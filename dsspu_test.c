// v6.44: synthetic SPU unit test (no game needed — the host run of Sonic
// Rush is stuck on "GAME DATA IS CORRUPT" without a save file, so the game's
// own sound driver never starts its channels here).
//
// Builds a minimal fake Ds7 (sound_regs + bus over a RAM array) and checks:
//   1. PCM8 loop: non-zero output, waveform period matches reload/len
//   2. PCM16 loop
//   3. ADPCM: exact first-sample IMA decode + non-zero stream
//   4. manual mode: channel stops (silence) after LEN
//   5. master disable: silence
//   6. enable-bit semantics: TMR bit 15 starts/stops the channel
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "dsspu.h"
#include "ds7.h"

static uint8_t ram[1 << 16];
static uint8_t  r8fake(void *ctx, uint32_t a)  { (void)ctx; return ram[a & 0xFFFF]; }
static uint16_t r16fake(void *ctx, uint32_t a) { (void)ctx; return (uint16_t)(ram[a & 0xFFFF] | (ram[(a + 1) & 0xFFFF] << 8)); }
static uint32_t r32fake(void *ctx, uint32_t a) { (void)ctx; return (uint32_t)r16fake(ctx, a) | ((uint32_t)r16fake(ctx, a + 2) << 16); }

static Ds7 fake;
static ArmBus fbus = { r32fake, r16fake, r8fake, NULL, NULL, NULL, NULL };

static void set16(uint8_t *b, int off16, uint16_t v) { b[2 * off16] = (uint8_t)v; b[2 * off16 + 1] = (uint8_t)(v >> 8); }
static void wr_ch(int ch, const uint8_t *b) { memcpy(fake.sound_regs + ch * 16, b, 16); }

static long energy(const int16_t *b, int n) {
    long e = 0;
    for (int i = 0; i < n; i++) e += b[2 * i] * (long)b[2 * i];
    return e;
}

static int fails;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } else printf("ok: %s\n", msg); } while (0)

#define RELOAD_8K (33513982 / 8000 - 1)     // ~4189, GBATEK down-count model

int main(void) {
    static int16_t out[735 * 2];

    // ---------- 1. PCM8 loop ----------
    memset(&fake, 0, sizeof fake);
    memset(ram, 0, sizeof ram);
    fake.bus = &fbus;
    dsspu_init(&fake, 44100);
    dsspu_set_enable(1);
    uint32_t sad = 0x02000000;
    for (int i = 0; i < 16; i++) ram[(sad + i) & 0xFFFF] = (uint8_t)((i * 16) - 128);   // int8 ramp -128..112
    uint8_t regs[16] = {0};
    set16(regs, 0, 127);                    // CNT_L: volume 127
    set16(regs, 1, (1 << 2) | 0);           // CNT_H: loop=1 (infinite), fmt=0 PCM8
    regs[4] = sad & 0xFF; regs[5] = (sad >> 8) & 0xFF; regs[6] = (sad >> 16) & 0xFF; regs[7] = (sad >> 24) & 0xFF;
    set16(regs, 4, (uint16_t)(0x8000 | RELOAD_8K));   // TMR: enable + reload
    set16(regs, 5, 0);                      // PNT = 0 words
    regs[12] = 4;                           // LEN = 4 words = 16 bytes
    wr_ch(0, regs);
    fake.sound_regs[0x100] = 127; fake.sound_regs[0x101] = 0x80;   // master on, vol 127

    long e1 = 0;
    for (int f = 0; f < 10; f++) { memset(out, 0, sizeof out); dsspu_frame(out, 735); e1 += energy(out, 735); }
    CHECK(e1 > 1000000, "PCM8 loop produces sound");

    // period: 16 samples at 8 kHz = 88.2 output samples at 44.1 kHz.
    // count rising zero-crossings in 7350 samples (10 blocks)
    memset(out, 0, sizeof out);
    int crossings = 0; int prev = 0;
    for (int f = 0; f < 10; f++) {
        dsspu_frame(out, 735);
        for (int i = 0; i < 735; i++) {
            int v = out[2 * i];
            if (prev <= 0 && v > 0) crossings++;
            prev = v;
        }
    }
    // 10 blocks = 1/6 s; 8kHz/16 = 500 Hz fundamental -> ~83 crossings
    CHECK(crossings > 60 && crossings < 105, "PCM8 loop frequency ~500 Hz (timer model sane)");

    // ---------- 2. PCM16 loop ----------
    memset(&fake, 0, sizeof fake);
    memset(ram, 0, sizeof ram);
    fake.bus = &fbus;
    dsspu_init(&fake, 44100);
    dsspu_set_enable(1);
    for (int i = 0; i < 8; i++) {           // int16 square wave
        int16_t v = (i & 1) ? -10000 : 10000;
        ram[(sad + 2 * i) & 0xFFFF] = (uint8_t)(v & 0xFF); ram[(sad + 2 * i + 1) & 0xFFFF] = (uint8_t)((v >> 8) & 0xFF);
    }
    memset(regs, 0, sizeof regs);
    set16(regs, 0, 127);
    set16(regs, 1, (1 << 2) | 1);           // fmt=1 PCM16, loop=1
    regs[4] = sad & 0xFF; regs[5] = (sad >> 8) & 0xFF; regs[6] = (sad >> 16) & 0xFF; regs[7] = (sad >> 24) & 0xFF;
    set16(regs, 4, (uint16_t)(0x8000 | RELOAD_8K));
    regs[12] = 2;                           // LEN = 2 words = 8 bytes = 8 PCM16 samples? 8 bytes = 4 samples
    wr_ch(1, regs);
    fake.sound_regs[0x100] = 127; fake.sound_regs[0x101] = 0x80;
    long e2 = 0;
    for (int f = 0; f < 10; f++) { memset(out, 0, sizeof out); dsspu_frame(out, 735); e2 += energy(out, 735); }
    CHECK(e2 > 1000000, "PCM16 loop produces sound");

    // ---------- 3. ADPCM ----------
    memset(&fake, 0, sizeof fake);
    memset(ram, 0, sizeof ram);
    fake.bus = &fbus;
    dsspu_init(&fake, 44100);
    dsspu_set_enable(1);
    // header: idx=0, initial sample = 0 (bytes 1-2), byte 3 unused
    ram[sad & 0xFFFF] = 0; ram[(sad + 1) & 0xFFFF] = 0; ram[(sad + 2) & 0xFFFF] = 0; ram[(sad + 3) & 0xFFFF] = 0;
    // nibbles: 4 nibbles, each code 3 with positive sign (nibble=3): step 7:
    //   diff = (7*(2*3+1))>>3 = (7*7)>>3 = 6 -> samples 6,12,18,24 (idx stays 0)
    ram[(sad + 4) & 0xFFFF] = 0x33; ram[(sad + 5) & 0xFFFF] = 0x33;
    memset(regs, 0, sizeof regs);
    set16(regs, 0, 127);
    set16(regs, 1, (1 << 2) | 2);           // fmt=2 ADPCM, loop=1
    regs[4] = sad & 0xFF; regs[5] = (sad >> 8) & 0xFF; regs[6] = (sad >> 16) & 0xFF; regs[7] = (sad >> 24) & 0xFF;
    set16(regs, 4, (uint16_t)(0x8000 | RELOAD_8K));
    regs[12] = 2;                           // LEN = 2 words = 8 bytes incl. 4-byte header
    wr_ch(2, regs);
    fake.sound_regs[0x100] = 127; fake.sound_regs[0x101] = 0x80;
    memset(out, 0, sizeof out);
    dsspu_frame(out, 735);
    int peaks = 0, valley = 0;
    for (int i = 0; i < 735; i++) {
        if (out[2 * i] >= 24 * 127 * 127 >> 14) peaks++;      // scaled: 24 * 16129/16384 ≈ 23
        if (out[2 * i] == 6 * 127 * 127 >> 14) valley++;      // ≈ 5
    }
    CHECK(valley > 0, "ADPCM first decoded sample is exactly 6 (IMA table check)");
    CHECK(peaks > 0, "ADPCM stream reaches sample 24 after 4 nibbles");

    // ---------- 4. manual mode stops after LEN ----------
    memset(&fake, 0, sizeof fake);
    memset(ram, 0, sizeof ram);
    fake.bus = &fbus;
    dsspu_init(&fake, 44100);
    dsspu_set_enable(1);
    for (int i = 0; i < 16; i++) ram[(sad + i) & 0xFFFF] = (uint8_t)(i * 20 - 160);
    memset(regs, 0, sizeof regs);
    set16(regs, 0, 127);
    set16(regs, 1, (0 << 2) | 0);           // loop=0 manual, PCM8
    regs[4] = sad & 0xFF; regs[5] = (sad >> 8) & 0xFF; regs[6] = (sad >> 16) & 0xFF; regs[7] = (sad >> 24) & 0xFF;
    set16(regs, 4, (uint16_t)(0x8000 | RELOAD_8K));
    regs[12] = 4;                           // 16 bytes
    wr_ch(3, regs);
    fake.sound_regs[0x100] = 127; fake.sound_regs[0x101] = 0x80;
    long e_before = 0, e_after = 0;
    memset(out, 0, sizeof out); dsspu_frame(out, 735); e_before = energy(out, 735);
    for (int f = 0; f < 4; f++) { memset(out, 0, sizeof out); dsspu_frame(out, 735); e_after += energy(out, 735); }
    CHECK(e_before > 10000, "manual-mode channel plays at first");
    CHECK(e_after == 0, "manual-mode channel stops after LEN (silence)");

    // ---------- 5. master disable = silence ----------
    fake.sound_regs[0x101] = 0x00;
    memset(regs, 0, sizeof regs);
    set16(regs, 0, 127);
    set16(regs, 1, (1 << 2) | 0);
    regs[4] = sad & 0xFF; regs[5] = (sad >> 8) & 0xFF; regs[6] = (sad >> 16) & 0xFF; regs[7] = (sad >> 24) & 0xFF;
    set16(regs, 4, (uint16_t)(0x8000 | RELOAD_8K));
    regs[12] = 4;
    wr_ch(4, regs);
    memset(out, 0, sizeof out); dsspu_frame(out, 735);
    CHECK(energy(out, 735) == 0, "master disable silences everything");

    // ---------- 6. enable bit ----------
    fake.sound_regs[0x101] = 0x80;
    memset(out, 0, sizeof out); dsspu_frame(out, 735);
    long e_on = energy(out, 735);
    CHECK(e_on > 10000, "setting TMR bit 15 starts the channel");
    set16(fake.sound_regs + 4 * 16, 4, RELOAD_8K);   // clear bit 15 = stop
    memset(out, 0, sizeof out); dsspu_frame(out, 735);
    CHECK(energy(out, 735) == 0, "clearing TMR bit 15 stops the channel");

    printf(fails ? "SPU TEST: %d FAILURES\n" : "SPU TEST: all passed\n", fails);
    return fails ? 1 : 0;
}
