// v6.44: NDS sound (SPU) synthesis. Until now the emulator only stored the
// sound registers (0x04000400..0x520) round-trip and emitted NO audio at all
// — the user report "ну и звук" was literally about silence / broken audio.
//
// What we implement (GBATEK NDS sound section):
//   * 16 PCM channels: PCM8, PCM16, ADPCM (IMA, 4-byte header), PSG = silent
//   * per-channel: volume (CNT_L 0..127), format/repeat (CNT_H), SAD, timer
//     reload (15-bit, bit 15 = channel enable), PNT (loop start, words),
//     LEN (total length, words)
//   * master: volume (0x500 bits 0-6), enable (0x501 bit 15)
//   * channel timers count DOWN at 33513982 Hz; sample rate = clock/(reload+1)
//
// The renderer is tied to EMULATED time: dsspu_frame() is called once per
// emulated DS frame and advances each channel timer by 1/60 s of clocks, so
// pitch is always correct regardless of how slow the emulation runs.
// main_psp.c feeds the generated blocks into a ring buffer and an audio
// thread pushes them to the PSP at 44100 Hz.
#pragma once
#include <stdint.h>

typedef struct Ds7 Ds7;

typedef void (*DsSpuSink)(const int16_t *stereo, int n);   // one block of output

void dsspu_init(Ds7 *d7, int out_rate);        // attach to the ARM7 view
void dsspu_set_enable(int en);                 // 0 = off (default), 1 = mix audio
int  dsspu_is_enabled(void);
void dsspu_set_sink(DsSpuSink fn);             // PSP host: ring-buffer writer
void dsspu_frame(int16_t *out, int n);         // n STEREO samples (L,R interleaved)
void dsspu_run_frame(void);                    // call once per EMULATED frame:
                                               // renders out_rate/60 samples and
                                               // hands them to the sink
