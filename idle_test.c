// v6.36 test: idle-loop skipping must (a) cut steps for pure spin loops, (b) never change
// the outcome or timing of loops that make progress, (c) still observe external changes.
#include "dssys.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static uint8_t rom[0x4000];
static int rom_read(void *ctx, uint32_t off, void *dst, uint32_t len) {
    (void)ctx; if ((uint64_t)off + len > sizeof rom) return -1; memcpy(dst, rom + off, len); return 0;
}
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

// ARM code assembled by hand
#define LDR_PC(rd, off)   (0xE59F0000u | ((rd) << 12) | (off))    // ldr rd,[pc,#off]
#define LDR(rd, rn)       (0xE5900000u | ((rn) << 16) | ((rd) << 12))
#define STR(rd, rn)       (0xE5800000u | ((rn) << 16) | ((rd) << 12))
#define CMP_I(rn, imm)    (0xE3500000u | ((rn) << 16) | (imm))
#define MOV_I(rd, imm)    (0xE3A00000u | ((rd) << 12) | (imm))
#define SUBS_I(rd, rn, i) (0xE2500000u | ((rn) << 16) | ((rd) << 12) | (i))
#define LDRH(rd, rn)      (0xE1D000B0u | ((rn) << 16) | ((rd) << 12))
#define B(cond, off)      (((uint32_t)(cond) << 28) | 0x0A000000u | ((uint32_t)(off) & 0xFFFFFF))

typedef struct { uint64_t steps9, steps7; int flag_frame; uint32_t result, r4; uint64_t cut9, skip9; } Out;

// scenario 0: ARM9 spins on a flag that the ARM7 sets after a counted delay.
// scenario 1: ARM9 counts down a large loop (progress every iteration), then sets a result.
static Out run(int scenario, int idle) {
    memset(rom, 0, sizeof rom);
    uint8_t *h = rom;
    memcpy(h, "IDLETEST", 8); memcpy(h + 0x0C, "TEST", 4);
    put32(h + 0x20, 0x1000); put32(h + 0x24, 0x02000000); put32(h + 0x28, 0x02000000); put32(h + 0x2C, 0x100);
    put32(h + 0x30, 0x2000); put32(h + 0x34, 0x02380000); put32(h + 0x38, 0x02380000); put32(h + 0x3C, 0x100);
    uint32_t *a9 = (uint32_t *)(rom + 0x1000), *a7 = (uint32_t *)(rom + 0x2000);
    if (scenario == 0) {
        a9[0] = LDR_PC(1, 0x28 - 8);   // r1 = flag addr  (literal at +0x28)
        a9[1] = LDR_PC(2, 0x2C - 12);  // r2 = result addr
        a9[2] = LDR(0, 1);             // loop: ldr r0,[r1]
        a9[3] = CMP_I(0, 0);           // cmp r0,#0
        a9[4] = B(0x0, -4);            // beq loop (pc+8 = idx6; target idx2 -> offset -4)
        a9[5] = MOV_I(3, 1);
        a9[6] = STR(3, 2);
        a9[7] = B(0xE, -2);            // spin: b spin
        a9[10] = 0x02100000; a9[11] = 0x02100004;
        a7[0] = LDR_PC(1, 0x20 - 8);   // r1 = flag addr
        a7[1] = MOV_I(0, 200);
        a7[2] = SUBS_I(0, 0, 1);       // d: subs r0,r0,#1
        a7[3] = B(0x1, -3);            // bne d
        a7[4] = MOV_I(3, 1);
        a7[5] = STR(3, 1);
        a7[6] = B(0xE, -2);
        a7[8] = 0x02100000;
    } else if (scenario == 3 || scenario == 4) {
        // 3: ARM9 spins on a flag with a long (36-instruction) loop body, like the ARM7 idle loop in the game
        // 4: ARM9 waits on a flag but also bumps a counter each iteration (progress: must NOT be skipped)
        a9[0] = LDR_PC(1, 0x0 + 0);    // patched below
        int lit = (scenario == 3) ? 42 : 10;
        a9[0] = LDR_PC(1, lit * 4 - 8);
        a9[1] = LDR_PC(2, (lit + 1) * 4 - 12);
        a9[2] = LDR(0, 1);             // loop: ldr r0,[r1]
        a9[3] = CMP_I(0, 0);
        if (scenario == 3) {
            a9[4] = B(0x1, 39 - (4 + 2));          // bne done
            for (int i = 5; i <= 37; i++) a9[i] = 0xE1A05005u;   // mov r5,r5 (nop)
            a9[38] = B(0xE, 2 - (38 + 2));         // b loop
            a9[39] = MOV_I(3, 1); a9[40] = STR(3, 2); a9[41] = B(0xE, -2);
            a9[42] = 0x02100000; a9[43] = 0x02100004;
        } else {
            a9[4] = B(0x1, 7 - (4 + 2));           // bne done
            a9[5] = 0xE2844001u;                   // add r4,r4,#1
            a9[6] = B(0xE, 2 - (6 + 2));           // b loop
            a9[7] = MOV_I(3, 1); a9[8] = STR(3, 2); a9[9] = B(0xE, -2);
            a9[10] = 0x02100000; a9[11] = 0x02100010;
        }
        a7[0] = LDR_PC(1, 0x20 - 8);
        a7[1] = MOV_I(0, 200);
        a7[2] = SUBS_I(0, 0, 1);
        a7[3] = B(0x1, -3);
        a7[4] = MOV_I(3, 1);
        a7[5] = STR(3, 1);
        a7[6] = B(0xE, -2);
        a7[8] = 0x02100000;
    } else if (scenario == 2) {
        // ARM9 polls VCOUNT (changes only as devices advance, between slices) until line >= 100
        a9[0] = LDR_PC(1, 0x20 - 8);   // r1 = 0x04000006
        a9[1] = LDR_PC(2, 0x24 - 12);  // r2 = result addr
        a9[2] = LDRH(0, 1);            // loop: ldrh r0,[r1]
        a9[3] = CMP_I(0, 100);
        a9[4] = B(0xB, -4);            // blt loop
        a9[5] = STR(0, 2);
        a9[6] = B(0xE, -2);
        a9[8] = 0x04000006; a9[9] = 0x0210000C;
        a7[0] = B(0xE, -2);
    } else {
        a9[0] = LDR_PC(0, 0x20 - 8);   // r0 = count
        a9[1] = LDR_PC(2, 0x24 - 12);  // r2 = result addr
        a9[2] = SUBS_I(0, 0, 1);       // d: subs r0,r0,#1
        a9[3] = B(0x1, -3);            // bne d
        a9[4] = MOV_I(3, 1);
        a9[5] = STR(3, 2);
        a9[6] = B(0xE, -2);
        a9[8] = 3000000; a9[9] = 0x02100008;
        a7[0] = B(0xE, -2);
    }
    static DsSys S;
    DsRomSource src = { rom_read, 0, sizeof rom };
    int rc = dssys_load_rom(&S, src);
    CHECK(rc == 0, "load_rom rc=%d", rc);
    ds_idle_skip = idle ? 1 : 0;
    ds_idle_anchor7 = ds_idle_anchor9 = (idle == 1);   // idle==2: legacy cycle-window detector only
    Out o = {0, 0, -1, 0};
    uint32_t raddr = (scenario == 0 || scenario == 3) ? 0x100004 : scenario == 2 ? 0x10000C : scenario == 4 ? 0x100010 : 0x100008;
    for (int f = 0; f < 60 && o.flag_frame < 0; f++) {
        dssys_run_frame(&S);
        uint32_t v; memcpy(&v, S.mem.main_ram + raddr, 4);
        if (scenario == 2 ? v != 0 : v == 1) { o.flag_frame = f; o.result = v; o.r4 = S.c9.cpu.r[4]; }
    }
    o.steps9 = S.c9.steps; o.steps7 = S.c7.steps; o.cut9 = S.c9.idle_cut; o.skip9 = S.c9.idle_skipped;
    return o;
}

int main(void) {
    Out off0 = run(0, 0), on0 = run(0, 1);
    printf("spin/flag : off frame=%d steps9=%llu steps7=%llu | on frame=%d steps9=%llu steps7=%llu\n",
           off0.flag_frame, (unsigned long long)off0.steps9, (unsigned long long)off0.steps7,
           on0.flag_frame, (unsigned long long)on0.steps9, (unsigned long long)on0.steps7);
    CHECK(off0.result == 1, "baseline: ARM9 never saw the flag");
    CHECK(on0.result == 1, "idle skip: ARM9 never saw the flag set by ARM7");
    CHECK(on0.flag_frame <= off0.flag_frame + 1, "idle skip delays flag observation by %d frames", on0.flag_frame - off0.flag_frame);
    CHECK(on0.steps9 * 3 < off0.steps9, "ARM9 spin steps not reduced enough (%llu vs %llu)", (unsigned long long)on0.steps9, (unsigned long long)off0.steps9);

    Out win0 = run(0, 2);
    printf("legacy window detector only: steps9=%llu (anchors off, JIT-parity path)\n", (unsigned long long)win0.steps9);
    CHECK(win0.result == 1, "legacy window detector: flag never observed");
    CHECK(win0.steps9 < off0.steps9, "legacy window detector no longer reduces steps");

    Out off1 = run(1, 0), on1 = run(1, 1);
    printf("count loop: off frame=%d steps9=%llu | on frame=%d steps9=%llu\n",
           off1.flag_frame, (unsigned long long)off1.steps9, on1.flag_frame, (unsigned long long)on1.steps9);
    CHECK(off1.result == 1 && on1.result == 1, "counting loop never finished");
    CHECK(on1.flag_frame == off1.flag_frame, "progress loop finished at frame %d instead of %d", on1.flag_frame, off1.flag_frame);

    Out off2 = run(2, 0), on2 = run(2, 1);
    printf("VCOUNT poll: off frame=%d vcount=%u | on frame=%d vcount=%u\n", off2.flag_frame, off2.result, on2.flag_frame, on2.result);
    CHECK(off2.result >= 100 && on2.result >= 100, "VCOUNT poll did not finish");
    CHECK(on2.result <= off2.result + 2, "idle skip overshoots the awaited scanline by %d lines", (int)on2.result - (int)off2.result);
    CHECK(on2.flag_frame == off2.flag_frame, "VCOUNT poll finished in a different frame");

    Out off3 = run(3, 0), on3 = run(3, 1);
    printf("long loop : off frame=%d steps9=%llu | on frame=%d steps9=%llu cut=%llu skipped=%llu\n", off3.flag_frame,
           (unsigned long long)off3.steps9, on3.flag_frame, (unsigned long long)on3.steps9,
           (unsigned long long)on3.cut9, (unsigned long long)on3.skip9);
    CHECK(off3.result == 1 && on3.result == 1, "36-instruction spin: flag never observed");
    CHECK(on3.flag_frame <= off3.flag_frame + 1, "36-instruction spin: flag delayed");
    CHECK(on3.steps9 * 3 < off3.steps9, "36-instruction spin loop not recognised (%llu vs %llu steps)", (unsigned long long)on3.steps9, (unsigned long long)off3.steps9);

    Out off4 = run(4, 0), on4 = run(4, 1);
    printf("counter loop: off frame=%d r4=%u | on frame=%d r4=%u cut=%llu\n", off4.flag_frame, off4.r4, on4.flag_frame, on4.r4, (unsigned long long)on4.cut9);
    CHECK(off4.result == 1 && on4.result == 1, "counter loop: flag never observed");
    CHECK(on4.flag_frame == off4.flag_frame, "counter loop finished in another frame (%d vs %d)", on4.flag_frame, off4.flag_frame);
    CHECK(on4.r4 == off4.r4, "counter loop made different progress (r4 %u vs %u): idle skip fired on a loop that makes progress", on4.r4, off4.r4);

    if (fails) { printf("%d idle-skip check(s) FAILED\n", fails); return 1; }
    printf("Idle-skip regression tests passed.\n");
    return 0;
}
