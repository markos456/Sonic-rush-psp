// DS Runner v6.48 - extension layer: 8 save slots (CRC-checked), Mod Manager (NitroFS file replacement),
// declarative plugins (range-checked memory pokes), screenshots, play-time stats.
// Pure C + stdio so every piece is unit-tested on the host (dsext_test.c).
#ifndef DSEXT_H
#define DSEXT_H
#include <stdint.h>
#include <stddef.h>

#define DSEXT_VERSION "6.48"
void dsext_set_base(const char *base);          // default "ms0:/PSP/GAME/DSRun" (tests use /tmp)
const char *dsext_base(void);

uint32_t dsext_crc32(uint32_t crc, const void *buf, size_t n);   // start with 0; chain for streaming
int  dsext_file_crc(const char *path, uint32_t *crc, uint32_t *size);   // 0 = ok
int  dsext_copy_file(const char *src, const char *dst);          // 0 = ok (used for config.bak)

// ---------------- save slots: n = 0 is the "quick" slot, 1..8 are the numbered slots ----------------
typedef struct { int used; int size_ok; char name[32]; char when[20]; uint32_t size, crc, frame, playsec; } DsSlotInfo;
void dsext_slot_paths(int n, char *sav, char *meta, char *tmp, char *bak, size_t cap);
int  dsext_slot_info(int n, DsSlotInfo *out);                    // cheap: reads the meta file and the file size only
// After the state was written to the tmp path: verifies its size, keeps the previous slot as .bak, moves the tmp
// file into place and writes the meta file. 0 = ok. On any failure the old slot stays untouched.
int  dsext_slot_commit(int n, const char *name, const char *when, uint32_t expect_size, uint32_t frame, uint32_t playsec);
// Full integrity check before loading: 0 ok, -1 missing, -2 size mismatch, -3 CRC mismatch.
int  dsext_slot_verify(int n, uint32_t expect_size);
int  dsext_slot_delete(int n);

// ---------------- NitroFS (the DS cartridge file system) ----------------
typedef int (*DsReadFn)(void *ctx, uint32_t off, void *dst, uint32_t len);   // 0 = ok
typedef struct { char path[80]; uint32_t start, size; } DsRomFile;
int  dsext_nitro_scan(DsReadFn rd, void *ctx, uint32_t rom_size, DsRomFile *out, int cap);   // number of files, <0 = error

// ---------------- Mod Manager ----------------
#define DSEXT_MAX_MODS 8
#define DSEXT_MAX_REPL 32
enum { DSEXT_OK = 0, DSEXT_INCOMPAT = 1, DSEXT_CONFLICT = 2, DSEXT_BROKEN = 3 };
typedef struct { int file; char rompath[80]; char src[120]; uint32_t srcsize; } DsModRepl;
typedef struct {
    char dir[40], name[32], version[12], game[8];
    int enabled, status; char why[48];
    int nrep; DsModRepl rep[DSEXT_MAX_REPL];
    int has_theme; int theme[6];                  // accent r,g,b + panel r,g,b for the Quick Menu
} DsMod;
typedef struct { uint32_t start, size; char src[120]; uint32_t srcsize; } DsRepl;
typedef struct { DsRepl e[256]; int n; } DsReplTable;
int  dsext_mods_scan(DsMod *m, int cap);                     // reads <base>/mods/*/mod.ini and mods.ini (enabled list)
int  dsext_mods_save_enabled(const DsMod *m, int n);
// Checks every mod against the ROM (paths exist, replacement not larger than the original, game code) and builds the
// replacement table from the enabled, healthy, non-conflicting ones.
void dsext_mods_build(DsMod *m, int n, const DsRomFile *files, int nfiles, const char *gamecode, DsReplTable *t);
void dsext_repl_read(const DsReplTable *t, uint32_t off, void *dst, uint32_t len);   // patches a just-read ROM range
void dsext_repl_close(void);
uint32_t dsext_repl_hits(void);

// ---------------- plugins (declarative: memory pokes through a range-checked interface) ----------------
#define DSEXT_MAX_PLUGS 8
#define DSEXT_MAX_POKES 48
typedef struct { uint32_t addr; int size; uint32_t val; int once, done; } DsPoke;
typedef struct {
    char dir[40], name[32], version[12], game[8], conflicts[64];
    int enabled, status; char why[48];
    int npoke; DsPoke pk[DSEXT_MAX_POKES];
} DsPlugin;
int  dsext_plugins_scan(DsPlugin *p, int cap);
int  dsext_plugins_save_enabled(const DsPlugin *p, int n);
void dsext_plugins_resolve(DsPlugin *p, int n, const char *gamecode);   // compat / validation / conflict check
void dsext_plugins_apply(DsPlugin *p, int n, void (*wr)(void *ctx, uint32_t addr, int size, uint32_t v), void *ctx);
void dsext_plugins_rearm(DsPlugin *p, int n);                            // run "once" pokes again (after a restart / state load)

// ---------------- misc ----------------
int  dsext_write_bmp5551(const char *path, const uint16_t *a, const uint16_t *b, int w, int h);   // b may be NULL; stacks a over b
uint32_t dsext_stats_load(void);               // total play time in seconds
int  dsext_stats_save(uint32_t secs);
#endif
