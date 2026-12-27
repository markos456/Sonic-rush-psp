// Host test for dsext.c: CRC, save slots, NitroFS scan, Mod Manager replacement, plugins, BMP, stats.
#include "dsext.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)
static void wfile(const char *p, const void *d, size_t n) { FILE *f = fopen(p, "wb"); fwrite(d, 1, n, f); fclose(f); }
static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint8_t rom[0x20000]; static uint32_t rom_sz = sizeof rom;
static int rd(void *c, uint32_t off, void *dst, uint32_t len) { (void)c; if ((uint64_t)off + len > rom_sz) return -1; memcpy(dst, rom + off, len); return 0; }
static uint8_t ram[0x400000];
static void wr(void *c, uint32_t a, int sz, uint32_t v) { (void)c; for (int i = 0; i < sz; i++) ram[(a & 0x3FFFFF) + i] = (uint8_t)(v >> (8 * i)); }

int main(void) {
    system("rm -rf /tmp/dsx && mkdir -p /tmp/dsx/slots /tmp/dsx/mods/GoodMod /tmp/dsx/mods/BigMod /tmp/dsx/mods/ZClash /tmp/dsx/mods/WrongGame /tmp/dsx/plugins/Rings /tmp/dsx/plugins/Bad /tmp/dsx/plugins/ZOverlap /tmp/dsx/plugins/Old");
    dsext_set_base("/tmp/dsx");
    // ---- CRC ----
    CHECK(dsext_crc32(0, "123456789", 9) == 0xCBF43926u, "crc32 check value");
    { uint32_t a = dsext_crc32(0, "1234", 4); CHECK(dsext_crc32(a, "56789", 5) == 0xCBF43926u, "crc32 chaining"); }

    // ---- slots ----
    uint8_t state[5000]; for (int i = 0; i < 5000; i++) state[i] = (uint8_t)(i * 7);
    char sav[160], meta[160], tmp[160], bak[160];
    dsext_slot_paths(3, sav, meta, tmp, bak, sizeof sav);
    wfile(tmp, state, 5000);
    CHECK(dsext_slot_commit(3, "Sonic f100", "2026-12-25 10:44", 5000, 100, 42) == 0, "commit");
    DsSlotInfo si; CHECK(dsext_slot_info(3, &si) && si.used && si.size_ok && si.size == 5000 && si.frame == 100 && si.playsec == 42 && !strcmp(si.when, "2026-12-25 10:44"), "info");
    CHECK(dsext_slot_verify(3, 5000) == 0, "verify ok");
    CHECK(dsext_slot_verify(3, 4999) == -2, "verify wrong expected size");
    // overwrite keeps the previous one as .bak
    state[0] ^= 0xFF; wfile(tmp, state, 5000);
    CHECK(dsext_slot_commit(3, "second", "2026-12-25 11:00", 5000, 200, 50) == 0, "overwrite commit");
    { FILE *f = fopen(bak, "rb"); CHECK(f != NULL, ".bak exists"); if (f) { uint8_t b0; fread(&b0, 1, 1, f); CHECK(b0 == 0, "bak holds the OLD data"); fclose(f); } }
    // short write (wrong size) must not destroy the slot
    wfile(tmp, state, 100);
    CHECK(dsext_slot_commit(3, "bad", "x", 5000, 1, 1) == -2, "short write rejected");
    CHECK(dsext_slot_verify(3, 5000) == 0, "old slot intact after rejected commit");
    // bit flip in the slot file is detected
    { FILE *f = fopen(sav, "r+b"); fseek(f, 1234, SEEK_SET); fputc(0x55 ^ 1, f); fclose(f); }
    CHECK(dsext_slot_verify(3, 5000) == -3, "CRC mismatch detected");
    CHECK(dsext_slot_info(4, &si) == 0 && !si.used, "empty slot");
    CHECK(dsext_slot_verify(4, 5000) == -1, "missing slot");
    CHECK(dsext_slot_delete(3) == 0 && !dsext_slot_info(3, &si), "delete");

    // ---- synthetic NitroFS: root{ a.bin, sub/{ b.bin, c.tex } } ----
    memset(rom, 0xEE, sizeof rom); memcpy(rom + 0x0C, "ASCP", 4);
    uint32_t fnt = 0x200, fat = 0x400;
    // FNT: dir0 (root) sub-table at 0x18 ; dir1 (sub) sub-table at 0x30
    uint8_t *F = rom + fnt; memset(F, 0, 0x100);
    put32(F + 0, 0x18); F[4] = 0; F[5] = 0; F[6] = 2; F[7] = 0;       // root: first file id 0, total dirs 2
    put32(F + 8, 0x30); F[12] = 1; F[13] = 0; F[14] = 0; F[15] = 0xF0; // sub: first file id 2, parent 0xF000
    uint8_t *r = F + 0x18; *r++ = 5; memcpy(r, "a.bin", 5); r += 5; *r++ = 0x83; memcpy(r, "sub", 3); r += 3; *r++ = 0x01; *r++ = 0xF0; *r++ = 0;
    r = F + 0x30; *r++ = 5; memcpy(r, "b.bin", 5); r += 5; *r++ = 5; memcpy(r, "c.tex", 5); r += 5; *r++ = 0;
    uint8_t *A = rom + fat; put32(A + 0, 0x1000); put32(A + 4, 0x1100); put32(A + 8, 0x2000); put32(A + 12, 0x2400); put32(A + 16, 0x3000); put32(A + 20, 0x3040);
    put32(rom + 0x40, fnt); put32(rom + 0x44, 0x100); put32(rom + 0x48, fat); put32(rom + 0x4C, 24);
    for (uint32_t i = 0x1000; i < 0x1100; i++) rom[i] = 0xA1; for (uint32_t i = 0x2000; i < 0x2400; i++) rom[i] = 0xB2; for (uint32_t i = 0x3000; i < 0x3040; i++) rom[i] = 0xC3;
    DsRomFile files[16]; int nf = dsext_nitro_scan(rd, NULL, rom_sz, files, 16);
    CHECK(nf == 3, "nitro scan found %d files", nf);
    CHECK(nf == 3 && !strcmp(files[0].path, "a.bin") && files[0].start == 0x1000 && files[0].size == 0x100, "a.bin");
    CHECK(nf == 3 && !strcmp(files[1].path, "sub/b.bin") && files[1].start == 0x2000 && files[1].size == 0x400, "sub/b.bin");
    CHECK(nf == 3 && !strcmp(files[2].path, "sub/c.tex") && files[2].start == 0x3000 && files[2].size == 0x40, "sub/c.tex");
    { uint8_t save = rom[0x44]; put32(rom + 0x44, 0xFFFFFFF); CHECK(dsext_nitro_scan(rd, NULL, rom_sz, files, 16) < 0, "corrupt FNT size rejected"); rom[0x44] = save; put32(rom + 0x44, 0x100); }
    { uint8_t sv = F[0]; put32(F, 0xFFFFFF); CHECK(dsext_nitro_scan(rd, NULL, rom_sz, files, 16) < 0, "corrupt FNT offset rejected"); put32(F, 0x18); (void)sv; }

    // ---- mods ----
    uint8_t m1[0x80]; memset(m1, 0x77, sizeof m1); wfile("/tmp/dsx/mods/GoodMod/new_b.bin", m1, 0x80);
    wfile("/tmp/dsx/mods/GoodMod/mod.ini", "name=Good Mod\nversion=1.2\ngame=ASCP\nreplace=/sub/b.bin|new_b.bin\ntheme_accent=255,100,0\n", 0);
    { FILE *f = fopen("/tmp/dsx/mods/GoodMod/mod.ini", "w"); fputs("name=Good Mod\nversion=1.2\ngame=ASCP\nreplace=/sub/b.bin|new_b.bin\ntheme_accent=255,100,0\n", f); fclose(f); }
    { uint8_t big[0x500] = {0}; wfile("/tmp/dsx/mods/BigMod/big.bin", big, sizeof big); FILE *f = fopen("/tmp/dsx/mods/BigMod/mod.ini", "w"); fputs("name=Big\nreplace=sub/b.bin|big.bin\n", f); fclose(f); }
    { FILE *f = fopen("/tmp/dsx/mods/ZClash/mod.ini", "w"); fputs("name=Clash\nreplace=SUB/B.BIN|x.bin\n", f); fclose(f); wfile("/tmp/dsx/mods/ZClash/x.bin", m1, 16); }
    { FILE *f = fopen("/tmp/dsx/mods/WrongGame/mod.ini", "w"); fputs("name=Wrong\ngame=ABCD\nreplace=a.bin|a.bin\n", f); fclose(f); wfile("/tmp/dsx/mods/WrongGame/a.bin", m1, 16); }
    { FILE *f = fopen("/tmp/dsx/mods.ini", "w"); fputs("enable=GoodMod\nenable=BigMod\nenable=ZClash\nenable=WrongGame\n", f); fclose(f); }
    DsMod mods[DSEXT_MAX_MODS]; int nm = dsext_mods_scan(mods, DSEXT_MAX_MODS);
    CHECK(nm == 4, "found %d mods", nm);
    static DsReplTable tab; dsext_mods_build(mods, nm, files, nf, "ASCP", &tab);
    int gi = -1, bi = -1, ci = -1, wi = -1; for (int i = 0; i < nm; i++) { if (!strcmp(mods[i].dir, "GoodMod")) gi = i; if (!strcmp(mods[i].dir, "BigMod")) bi = i; if (!strcmp(mods[i].dir, "ZClash")) ci = i; if (!strcmp(mods[i].dir, "WrongGame")) wi = i; }
    CHECK(mods[bi].status == DSEXT_INCOMPAT, "oversized replacement refused: %s", mods[bi].why);
    CHECK(mods[wi].status == DSEXT_INCOMPAT, "wrong game refused: %s", mods[wi].why);
    CHECK(mods[gi].status == DSEXT_OK && mods[gi].has_theme == 1 && mods[gi].theme[0] == 255, "good mod ok + theme");
    CHECK(mods[ci].status == DSEXT_OK || mods[ci].status == DSEXT_CONFLICT, "clash evaluated");
    CHECK(mods[gi].status == DSEXT_OK && mods[ci].status == DSEXT_CONFLICT, "clashing mods: first in order wins, the other is flagged (gi=%d ci=%d)", mods[gi].status, mods[ci].status);
    // replacement read: whole file, partial overlap on both ends, outside range untouched
    uint8_t buf[0x500]; memcpy(buf, rom + 0x1F00, 0x500);        // covers 0x1F00..0x23FF around b.bin (0x2000..0x2400)
    dsext_repl_read(&tab, 0x1F00, buf, 0x500);
    CHECK(buf[0x0FF] == 0xEE, "before the file untouched");
    CHECK(buf[0x100] == 0x77, "file start replaced");
    CHECK(buf[0x100 + 0x7F] == 0x77, "last replaced byte");
    CHECK(buf[0x100 + 0x80] == 0xB2, "bytes past the (smaller) replacement keep the ROM data");
    CHECK(buf[0x4FF] == 0xB2, "tail of the original file untouched");
    uint8_t small[8]; memcpy(small, rom + 0x2040, 8); dsext_repl_read(&tab, 0x2040, small, 8);
    { int all = 1; for (int i = 0; i < 8; i++) all &= small[i] == 0x77; CHECK(all, "range fully inside the replacement"); }
    { uint8_t after[8]; memcpy(after, rom + 0x2080, 8); dsext_repl_read(&tab, 0x2080, after, 8); int none = 1; for (int i = 0; i < 8; i++) none &= after[i] == 0xB2; CHECK(none, "range right after the replacement untouched"); }
    // disable all -> nothing replaced
    for (int i = 0; i < nm; i++) mods[i].enabled = 0;
    dsext_mods_build(mods, nm, files, nf, "ASCP", &tab); CHECK(tab.n == 0, "disabled mods produce an empty table (originals restored)");
    mods[gi].enabled = 1; CHECK(dsext_mods_save_enabled(mods, nm) == 0, "save enabled");
    { DsMod again[DSEXT_MAX_MODS]; int n2 = dsext_mods_scan(again, DSEXT_MAX_MODS); int on = 0; for (int i = 0; i < n2; i++) on += again[i].enabled; CHECK(on == 1, "enabled state persisted"); }
    dsext_repl_close();

    // ---- plugins ----
    { FILE *f = fopen("/tmp/dsx/plugins/Rings/plugin.ini", "w"); fputs("name=Rings 999\nversion=1.0\ncompat=6.48\ngame=ASCP\npoke=0x02100000,4,0x3E7\npoke=0x02100010,1,0x05,once\n", f); fclose(f); }
    { FILE *f = fopen("/tmp/dsx/plugins/Bad/plugin.ini", "w"); fputs("name=Bad\ncompat=6.48\npoke=0x04000000,4,1\n", f); fclose(f); }      // IO space: must be refused
    { FILE *f = fopen("/tmp/dsx/plugins/ZOverlap/plugin.ini", "w"); fputs("name=Overlap\ncompat=*\npoke=0x02100002,2,0x1234\n", f); fclose(f); }
    { FILE *f = fopen("/tmp/dsx/plugins/Old/plugin.ini", "w"); fputs("name=Old\ncompat=5.00\npoke=0x02100100,4,1\n", f); fclose(f); }
    { FILE *f = fopen("/tmp/dsx/plugins.ini", "w"); fputs("enable=Rings\nenable=Bad\nenable=ZOverlap\nenable=Old\n", f); fclose(f); }
    DsPlugin pl[DSEXT_MAX_PLUGS]; int np = dsext_plugins_scan(pl, DSEXT_MAX_PLUGS);
    CHECK(np == 4, "found %d plugins", np);
    dsext_plugins_resolve(pl, np, "ASCP");
    DsPlugin *P[4]; for (int i = 0; i < np; i++) { if (!strcmp(pl[i].dir, "Rings")) P[0] = &pl[i]; if (!strcmp(pl[i].dir, "Bad")) P[1] = &pl[i]; if (!strcmp(pl[i].dir, "ZOverlap")) P[2] = &pl[i]; if (!strcmp(pl[i].dir, "Old")) P[3] = &pl[i]; }
    CHECK(P[0]->status == DSEXT_OK && P[0]->npoke == 2, "good plugin ok");
    CHECK(P[1]->status == DSEXT_BROKEN, "poke into IO space refused: %s", P[1]->why);
    CHECK(P[2]->status == DSEXT_CONFLICT, "overlapping plugin (later in order) refused: %s", P[2]->why);
    CHECK(P[3]->status == DSEXT_INCOMPAT, "incompatible version refused: %s", P[3]->why);
    memset(ram, 0, sizeof ram);
    dsext_plugins_apply(pl, np, wr, NULL);
    CHECK(P[0]->status == DSEXT_OK && ram[0x100000] == 0xE7 && ram[0x100001] == 0x03 && ram[0x100010] == 0x05, "pokes applied");
    CHECK(ram[0x400000 - 1] == 0, "nothing else written");
    ram[0x100010] = 0; dsext_plugins_apply(pl, np, wr, NULL); CHECK(ram[0x100010] == 0, "'once' poke not repeated");
    dsext_plugins_rearm(pl, np); dsext_plugins_apply(pl, np, wr, NULL); CHECK(ram[0x100010] == 0x05, "'once' poke re-armed");
    CHECK(ram[0x100002] == 0x00 && ram[0x100003] == 0x00, "conflicting plugin was NOT applied");

    // ---- BMP + stats ----
    static uint16_t px[256 * 192]; for (int i = 0; i < 256 * 192; i++) px[i] = (uint16_t)(0x7C00);   // blue
    CHECK(dsext_write_bmp5551("/tmp/dsx/s.bmp", px, px, 256, 192) == 0, "bmp");
    { FILE *f = fopen("/tmp/dsx/s.bmp", "rb"); fseek(f, 0, SEEK_END); long s = ftell(f); fseek(f, 54, SEEK_SET); uint8_t c[3]; fread(c, 1, 3, f); fclose(f); CHECK(s == 54 + 768 * 384, "bmp size %ld", s); CHECK(c[0] == 255 && c[1] == 0 && c[2] == 0, "bmp pixel BGR"); }
    CHECK(dsext_stats_load() == 0, "no stats yet"); CHECK(dsext_stats_save(12345) == 0 && dsext_stats_load() == 12345, "stats round trip");
    CHECK(dsext_copy_file("/tmp/dsx/stats.ini", "/tmp/dsx/stats.bak") == 0, "copy file");
    printf(fails ? "dsext_test: %d FAILED\n" : "dsext_test: PASS\n", fails);
    return fails != 0;
}
