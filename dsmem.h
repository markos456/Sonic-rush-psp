// DS memory bus (ARM9-side view of the parts the 2D engines need).
// Games write to real DS addresses; this module decodes them:
//   0x02000000 main RAM (4 MB, mirrored)     0x04000000/0x04001000 engine A/B registers
//   0x04000240.. VRAMCNT_A..I (bank mapping) 0x05000000 palettes (2 KB, mirrored)
//   0x06000000 BG-A  0x06200000 BG-B  0x06400000 OBJ-A  0x06600000 OBJ-B
//   0x06800000 LCDC (banks A-I)              0x07000000 OAM (2 KB, mirrored)
// VRAM banks A-I (656 KB) are mapped into the BG/OBJ windows by VRAMCNT.
// v5 adds: extended palette banks, BG/OBJ extended palettes, per-bank VRAM
//   dirty tracking (instead of one global flag), fast aligned read/write paths
//   that skip the function-pointer dispatch for the common main-RAM case,
//   and basic SRAM/save-type detection for the cartridge save area.
#pragma once
#include <stdint.h>
#include "ds2d.h"
#include "ds3d.h"

// ---- timing / interrupts / DMA / timers (dsio.c) ----
#define DS_CYC_PER_LINE   2130u            // 355 dots * 6 ARM9 cycles
#define DS_LINES          263u
#define DS_CYC_PER_FRAME  (DS_CYC_PER_LINE * DS_LINES)
#define DS_IRQ_VBLANK (1u << 0)
#define DS_IRQ_HBLANK (1u << 1)
#define DS_IRQ_VCOUNT (1u << 2)
#define DS_IRQ_TIMER(n) (1u << (3 + (n)))
#define DS_IRQ_DMA(n)   (1u << (8 + (n)))
#define DS_IRQ_IPCSYNC (1u << 16)
#define DS_IRQ_IPCRECV (1u << 17)   // IPC FIFO not empty
#define DS_IRQ_IPCSEND (1u << 18)   // IPC FIFO empty (TX)
#define DS_IRQ_GC      (1u << 19)   // gamecard data ready
#define DS_IRQ_GXFIFO  (1u << 21)   // geometry command FIFO (GXSTAT bits 30-31 select the condition)
#define DS_IRQ_LID     (1u << 22)

typedef struct { uint16_t reload, counter; uint8_t ctrl; uint32_t accum; } DsTimer;
typedef struct { uint32_t src, dst, count, ctrl_prev; int active; } DsDma;

// save-type: detected from the ROM's "save type" field at 0x1FC
typedef enum { SAVE_NONE = 0, SAVE_EEPROM_4K, SAVE_EEPROM_64K, SAVE_EEPROM_512K,
               SAVE_FLASH_256K, SAVE_FLASH_512K, SAVE_FLASH_1M, SAVE_FRAM_32K } DsSaveType;

typedef struct DsMem {
    uint8_t main_ram[4 * 1024 * 1024];
    uint8_t pal[2048] __attribute__((aligned(4)));
    uint8_t oam[2048] __attribute__((aligned(4)));
    uint8_t banks[656 * 1024] __attribute__((aligned(16)));   // v6.34: aligned, ext palettes are read as uint16_t
    // Logical 3D texture memory: four 128 KB image slots and six 16 KB
    // palette slots, populated from VRAM A-I according to VRAMCNT.
    uint8_t tex_vram[4 * 128 * 1024];
    uint8_t tex_palette[6 * 16 * 1024];
    uint8_t io[0x2000];
    uint8_t vramcnt[9];
    uint8_t *pg_bga[32], *pg_obja[16], *pg_bgb[8], *pg_objb[8];   // 16 KB pages
    uint8_t v_bga[512 * 1024], v_obja[256 * 1024], v_bgb[128 * 1024], v_objb[128 * 1024];
    // v5: per-bank dirty flags — when a bank's bytes change, mark its bit so the
    //     texture upload can skip frames where the bank is unchanged.
    uint32_t vram_dirty;          // global: any change since last gather
    uint32_t vram_bank_dirty;     // per-bank mask (bits 0..8 = banks A..I)
    uint32_t v_bga_dirty, v_obja_dirty, v_bgb_dirty, v_objb_dirty;  // sub-region dirty bits
    // v6.39: per-engine activity (16 KB VRAM pages dirtied since the last
    // sync) — used by the host's auto screen-focus detector.
    uint32_t act_pages_a, act_pages_b;
    uint32_t act_oam_a, act_oam_b;   // v6.39: OAM writes per engine (auto-focus signal)
    // v6.40: composite-cache support. Games rewrite the whole OAM (and often
    // the palettes) with IDENTICAL bytes every frame via DMA, so write events
    // alone must not invalidate the composited screen: the cache memcmps the
    // region against the snapshot of the last composited content.
    uint8_t oam_snap[2048];          // last composited OAM content
    uint8_t pal_snap[2048];          // last composited palette content
    uint8_t io_snap[2][0x70];        // last loaded engine register window
    uint8_t oam_wr[2], pal_wr[2];    // write events per engine since last check
    // v5: extended palette storage (engine A: BG 0..3 * 256 + OBJ 0..15 * 256; engine B: nothing)
    // v6.34: extended palettes are no longer copied; Ds2dEngine points live into banks[].
    int bg_ext_pal_dirty, obj_ext_pal_dirty;
    // hooks into the system: IPC registers (ARM9 side) and video events (for the ARM7)
    void *sys_ctx;
    // v6.39: JIT self-modifying-code hook — called for EVERY slow-path write
    // (shared WRAM, ITCM/DTCM, DMA copies). The host wires it to the JIT
    // flush; NULL when the JIT is off.
    // v6.44: JIT self-modifying-code hook — called for EVERY slow-path write
    // (shared WRAM, ITCM/DTCM, DMA copies) BEFORE the value lands, carrying
    // the new value so the remap registers (EXMEMCNT/WRAMCNT) can be
    // compared against their last written value (flush only on real change).
    void (*jit_wr_hook)(void *ctx, uint32_t addr, uint32_t val, int size);
    uint32_t (*ipc_read)(void *ctx, uint32_t reg, int size);          // reg: 0x180, 0x184, 0x4100000 (FIFO receive)
    void (*ipc_write)(void *ctx, uint32_t reg, int size, uint32_t v);  // reg: 0x180, 0x184, 0x188
    void (*video_event)(void *ctx, int ev, uint32_t line);            // ev: 0 = line start, 1 = VBlank start, 2 = HBlank start
    // cartridge (dsio.c): the ROM is read on demand through this callback
    int (*cart_read)(void *ctx, uint32_t off, void *dst, uint32_t len);
    void *cart_ctx; uint32_t cart_size;
    uint8_t cart_buf[0x4000]; uint32_t cart_len, cart_pos;
    // diagnostics: I/O registers touched that are not (fully) implemented
    uint32_t io_seen[256]; uint8_t io_seen_rw[256]; int io_seen_n;
    DsTimer timer[4];
    DsDma dma[4];
    uint32_t line, line_cycle;
    int hblank_done;
    uint8_t ipc_remote_nibble;
    Ds2dEngine ea, eb;
    // v5: 3D engine (only engine A has 3D). The framebuffer lives in the
    // main_psp.c-allocated buffer; we just hold a pointer + the 3D state.
    Ds3d gpu3d;
    uint16_t *gpu3d_fb;        // 256x192 ARGB-1555, allocated by the host
    int16_t  *gpu3d_depth;     // 256x192, signed 13.3
    uint8_t  *gpu3d_polyid;    // 256x192, polygon ID per pixel
    int gpu3d_wbuffer;         // which polygon list is active (0 or 1)
    int gpu3d_dirty;           // 1 if ds3d_render needs to be called this frame
    uint8_t gx_irq_mode, gx_irq_pending;   // GXSTAT bits 30-31 (1=less than half full, 2=empty) / request armed by a FIFO write
    int gpu3d_unpack_remaining; // GXFIFO params still expected for current command
    uint8_t gpu3d_unpack_cmd;
    uint8_t gpu3d_cmd_queue[4], gpu3d_cmd_count, gpu3d_cmd_index;
    uint8_t gpu3d_port_cmd, gpu3d_port_remaining;
    // v5: save RAM (battery-backed cartridge save). Most games use 512 KB or less.
    uint8_t sram[8 * 1024 * 1024];   // up to 8 MB (some games' FLASH is 8 MB)
    uint32_t sram_size;
    DsSaveType save_type;
    int sram_dirty;
    // v5: engine A/B register mirror for window/blend/brightness/mosaic.
    //     We capture them here so the 2D engine's struct can be updated on writes.
} DsMem;

void dsmem_init(DsMem *m);
uint8_t  dsmem_r8(DsMem *m, uint32_t a);
uint16_t dsmem_r16(DsMem *m, uint32_t a);
uint32_t dsmem_r32(DsMem *m, uint32_t a);
void dsmem_w8(DsMem *m, uint32_t a, uint8_t v);
void dsmem_w16(DsMem *m, uint32_t a, uint16_t v);
void dsmem_w32(DsMem *m, uint32_t a, uint32_t v);
// v6.40: 1 if the engine's OAM/palette CONTENT differs from the last
// composited snapshot (write events are only a hint). which: 0 = A, 1 = B.
int  dsmem_engine_content_changed(DsMem *m, int which);
// v6.40: call after compositing the engine — refreshes the snapshots.
void dsmem_engine_snap_refresh(DsMem *m, int which);
void dsmem_sync_video(DsMem *m);   // call before rendering
// v5: re-decode engine registers from the I/O array (called after writes and after sync).
void dsmem_engine_load_all(DsMem *m);

uint32_t dscart_data(DsMem *m);       // read of ROMDATA (0x04100010)
void dsmem_note_io(DsMem *m, uint32_t addr, int write);
void dsio_raise_irq(DsMem *m, uint32_t bits);

// I/O side effects (called by the bus on I/O writes)
void dsio_write(DsMem *m, uint32_t off, int nbytes, uint32_t val);
// Advance emulated time. Raises VBlank/HBlank/VCount/timer/DMA interrupts, runs
// DMA triggered by timing, ticks timers. One frame = DS_CYC_PER_FRAME cycles.
void dsio_run(DsMem *m, uint32_t cycles);
// 1 when IME is set and (IE & IF) != 0; the CPU side should then enter the IRQ handler.
int  dsio_irq_pending(const DsMem *m);
// Button state, bit n = button n pressed: A,B,Select,Start,Right,Left,Up,Down,R,L.
void dsio_set_keys(DsMem *m, uint16_t pressed);
// What the (not yet emulated) ARM7 side would write into IPCSYNC's low nibble.
void dsio_ipcsync_from_arm7(DsMem *m, uint8_t nibble);

// v5: SRAM helpers — load/save the persistent cartridge save.
int  dsmem_sram_load(DsMem *m, const char *path);
int  dsmem_sram_save(DsMem *m, const char *path);
// detect save type from the ROM header bytes 0x1FC..0x1FF (used by SDK5 libcart)
void dsmem_sram_detect(DsMem *m, const uint8_t *header);
extern void gather_region_pub(DsMem *m, int *dummy);
