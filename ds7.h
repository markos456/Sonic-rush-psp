// ARM7-side hardware: interrupts, timers, DMA, SPI (power / firmware / touch), RTC, sound registers,
// and the IPC (sync + FIFO) shared with the ARM9. v5 adds: real-time RTC (host wall clock),
//   basic sound register storage, touch input from PSP analog nub, and a non-blocking IPC
//   flush path that drains the FIFO on every frame so games don't hang waiting for replies.
#pragma once
#include <stdint.h>
#include "dsmem.h"
#include "arm.h"

typedef struct DsIpc {
    uint8_t sync_out[2], sync_irq_en[2];       // [0] = ARM9's, [1] = ARM7's
    uint32_t fifo[2][16]; int head[2], count[2];   // [0]: ARM9 -> ARM7 queue, [1]: ARM7 -> ARM9 queue
    uint16_t cnt[2]; uint32_t last[2]; int err[2];
} DsIpc;

typedef struct Ds7 {
    uint8_t io[0x1000];
    DsTimer timer[4]; DsDma dma[4];
    uint32_t ime, ie, ifl;
    uint16_t dispstat, spicnt, rtc_reg;
    uint8_t spi_active, spi_dev, spi_pos, spi_cmd, spi_reply; uint32_t spi_addr;
    uint8_t pm_regs[8];
    uint8_t fw[0x40000];
    uint16_t extkeys, touch_x, touch_y; int pen_down;
    // RTC bit-bang state
    uint8_t rtc_cs, rtc_sck, rtc_state, rtc_cmd, rtc_regsel, rtc_read, rtc_bit, rtc_in, rtc_idx, rtc_len, rtc_out;
    uint8_t rtc_status1, rtc_status2, rtc_buf[8];
    int halt_req;
    ArmBus *bus;                 // ARM7 view of memory (for DMA)
    DsMem *video;                // master clock, keys, WRAMCNT, ARM9 interrupt controller
    DsIpc ipc;
    uint32_t io_seen[64]; int io_seen_n;
    // v5: sound register storage (16 channels). Just enough to round-trip writes.
    uint8_t sound_regs[0x120];   // v6.45: was 0x100 — the range 0x400..0x520 is 0x120 bytes, master regs (0x500+) wrote past the end
    // v5: real-time RTC — when set, the date/time registers come from the host.
    int rtc_realtime;
} Ds7;

void ds7_init(Ds7 *d, DsMem *video, ArmBus *bus, const char *gamecode);
uint32_t ds7_io_read(Ds7 *d, uint32_t off, int size);          // off = address & 0xFFFFFF
void ds7_io_write(Ds7 *d, uint32_t off, int size, uint32_t v);
void ds7_run(Ds7 *d, uint32_t hw_cycles);
void ds7_event(Ds7 *d, int ev, uint32_t line);
void ds7_raise(Ds7 *d, uint32_t bits);
int  ds7_irq_pending(const Ds7 *d);
int  ds7_irq_wake(const Ds7 *d);
void ds7_set_pen(Ds7 *d, int down, int x, int y);              // DS screen coordinates 0..255 x 0..191

uint32_t ds_ipc_read(Ds7 *d, int cpu, uint32_t reg, int size);
void ds_ipc_write(Ds7 *d, int cpu, uint32_t reg, int size, uint32_t v);
