#include "dsext.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#ifdef PSP
#include <pspiofilemgr.h>
#else
#include <dirent.h>
#endif

static char g_base[96] = "ms0:/PSP/GAME/DSRun";
void dsext_set_base(const char *b) { snprintf(g_base, sizeof g_base, "%s", b); }
const char *dsext_base(void) { return g_base; }

// ---------------- CRC32 / files ----------------
uint32_t dsext_crc32(uint32_t crc, const void *buf, size_t n) {
    static uint32_t T[256]; static int init;
    if (!init) { for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1; T[i] = c; } init = 1; }
    const uint8_t *p = (const uint8_t *)buf; crc = ~crc;
    while (n--) crc = T[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
int dsext_file_crc(const char *path, uint32_t *crc, uint32_t *size) {
    FILE *f = fopen(path, "rb"); if (!f) return -1;
    static uint8_t buf[8192]; uint32_t c = 0, tot = 0; size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) { c = dsext_crc32(c, buf, n); tot += (uint32_t)n; }
    int err = ferror(f); fclose(f);
    if (err) return -2;
    *crc = c; *size = tot; return 0;
}
int dsext_copy_file(const char *src, const char *dst) {
    FILE *a = fopen(src, "rb"); if (!a) return -1;
    FILE *b = fopen(dst, "wb"); if (!b) { fclose(a); return -2; }
    static uint8_t buf[4096]; size_t n; int bad = 0;
    while ((n = fread(buf, 1, sizeof buf, a)) > 0) if (fwrite(buf, 1, n, b) != n) { bad = 1; break; }
    fclose(a); if (fclose(b) != 0) bad = 1;
    return bad ? -3 : 0;
}

// ---------------- tiny ini reader ----------------
// Returns 1 and fills key/val for the next "key=value" line (comments / blank lines skipped, whitespace trimmed).
static int ini_next(FILE *f, char *key, size_t kc, char *val, size_t vc) {
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *p = line; while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '[' || *p == '\n' || *p == '\r' || *p == 0) continue;
        char *eq = strchr(p, '='); if (!eq) continue;
        *eq = 0; char *e = p + strlen(p); while (e > p && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        char *v = eq + 1; while (*v == ' ' || *v == '\t') v++;
        e = v + strlen(v); while (e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        snprintf(key, kc, "%s", p); snprintf(val, vc, "%s", v);
        return 1;
    }
    return 0;
}
static void copy_str(char *d, size_t cap, const char *s) { snprintf(d, cap, "%s", s); }

// ---------------- save slots ----------------
void dsext_slot_paths(int n, char *sav, char *meta, char *tmp, char *bak, size_t cap) {
    char stem[40];
    if (n == 0) snprintf(stem, sizeof stem, "quick"); else snprintf(stem, sizeof stem, "slot%d", n);
    if (sav) snprintf(sav, cap, "%s/slots/%s.sav", g_base, stem);
    if (meta) snprintf(meta, cap, "%s/slots/%s.ini", g_base, stem);
    if (tmp) snprintf(tmp, cap, "%s/slots/%s.tmp", g_base, stem);
    if (bak) snprintf(bak, cap, "%s/slots/%s.bak", g_base, stem);
}
static long file_size(const char *p) {
    FILE *f = fopen(p, "rb"); if (!f) return -1;
    fseek(f, 0, SEEK_END); long s = ftell(f); fclose(f); return s;
}
int dsext_slot_info(int n, DsSlotInfo *o) {
    memset(o, 0, sizeof *o);
    char sav[160], meta[160]; dsext_slot_paths(n, sav, meta, NULL, NULL, sizeof sav);
    FILE *f = fopen(meta, "r"); if (!f) return 0;
    char k[32], v[96];
    while (ini_next(f, k, sizeof k, v, sizeof v)) {
        if (!strcmp(k, "name")) copy_str(o->name, sizeof o->name, v);
        else if (!strcmp(k, "when")) copy_str(o->when, sizeof o->when, v);
        else if (!strcmp(k, "size")) o->size = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "crc")) o->crc = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "frame")) o->frame = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "playsec")) o->playsec = (uint32_t)strtoul(v, NULL, 0);
    }
    fclose(f);
    long s = file_size(sav);
    o->used = s >= 0; o->size_ok = (s >= 0 && (uint32_t)s == o->size && o->size > 0);
    return o->used;
}
int dsext_slot_commit(int n, const char *name, const char *when, uint32_t expect_size, uint32_t frame, uint32_t playsec) {
    char sav[160], meta[160], tmp[160], bak[160], mbak[170];
    dsext_slot_paths(n, sav, meta, tmp, bak, sizeof sav);
    uint32_t crc, size;
    if (dsext_file_crc(tmp, &crc, &size) != 0) return -1;
    if (size != expect_size) { remove(tmp); return -2; }            // short write (card full?): keep the old slot
    snprintf(mbak, sizeof mbak, "%s.bak", meta);
    // keep the previous slot as .bak (protection against an unwanted overwrite)
    remove(bak); remove(mbak);
    if (file_size(sav) >= 0) { rename(sav, bak); rename(meta, mbak); }
    if (rename(tmp, sav) != 0) {                                     // could not move into place: put the old one back
        if (file_size(bak) >= 0) { rename(bak, sav); rename(mbak, meta); }
        remove(tmp); return -3;
    }
    char mt[170]; snprintf(mt, sizeof mt, "%s.tmp", meta);
    FILE *f = fopen(mt, "w");
    if (!f) return -4;
    fprintf(f, "name=%s\nwhen=%s\nsize=%u\ncrc=0x%08X\nframe=%u\nplaysec=%u\n", name, when, (unsigned)size, (unsigned)crc, (unsigned)frame, (unsigned)playsec);
    if (fclose(f) != 0) { remove(mt); return -4; }
    remove(meta);
    if (rename(mt, meta) != 0) return -5;
    return 0;
}
int dsext_slot_verify(int n, uint32_t expect_size) {
    DsSlotInfo i; if (!dsext_slot_info(n, &i) || !i.used) return -1;
    char sav[160]; dsext_slot_paths(n, sav, NULL, NULL, NULL, sizeof sav);
    uint32_t crc, size;
    if (dsext_file_crc(sav, &crc, &size) != 0) return -1;
    if (size != i.size || size != expect_size) return -2;
    if (crc != i.crc) return -3;
    return 0;
}
int dsext_slot_delete(int n) {
    char sav[160], meta[160], tmp[160], bak[160]; dsext_slot_paths(n, sav, meta, tmp, bak, sizeof sav);
    int a = remove(sav), b = remove(meta); remove(tmp); remove(bak);
    char mb[170]; snprintf(mb, sizeof mb, "%s.bak", meta); remove(mb);
    return (a == 0 || b == 0) ? 0 : -1;
}

// ---------------- NitroFS ----------------
static uint32_t le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint32_t le16(const uint8_t *p) { return p[0] | (p[1] << 8); }
typedef struct { const uint8_t *fnt, *fat; uint32_t fnt_size, nfat, rom_size; DsRomFile *out; int cap, n, budget; } NitroCtx;
static int nitro_walk(NitroCtx *c, uint32_t dirid, const char *prefix, int depth) {
    if (depth > 10 || --c->budget < 0) return -1;
    uint32_t idx = dirid & 0xFFF;
    if ((idx + 1) * 8 > c->fnt_size) return -1;
    uint32_t sub = le32(c->fnt + idx * 8), fid = le16(c->fnt + idx * 8 + 4);
    if (sub >= c->fnt_size) return -1;
    const uint8_t *p = c->fnt + sub, *end = c->fnt + c->fnt_size;
    while (p < end) {
        uint8_t t = *p++; if (!t) break;
        int len = t & 0x7F, isdir = (t & 0x80) != 0;
        if (p + len + (isdir ? 2 : 0) > end) return -1;
        char name[64]; int nl = len < 63 ? len : 63; memcpy(name, p, nl); name[nl] = 0;
        char full[160]; snprintf(full, sizeof full, "%s%s", prefix, name);
        if (isdir) {
            uint32_t sid = le16(p + len);
            char pre[160]; snprintf(pre, sizeof pre, "%s/", full);
            if (nitro_walk(c, sid, pre, depth + 1) < 0) return -1;
        } else {
            if (fid < c->nfat && c->n < c->cap) {
                uint32_t s = le32(c->fat + fid * 8), e = le32(c->fat + fid * 8 + 4);
                if (e >= s && e <= c->rom_size) {
                    DsRomFile *f = &c->out[c->n++]; snprintf(f->path, sizeof f->path, "%s", full); f->start = s; f->size = e - s;
                }
            }
            fid++;
        }
        p += len + (isdir ? 2 : 0);
    }
    return 0;
}
int dsext_nitro_scan(DsReadFn rd, void *ctx, uint32_t rom_size, DsRomFile *out, int cap) {
    uint8_t h[0x50];
    if (rd(ctx, 0, h, sizeof h)) return -1;
    uint32_t fnt_off = le32(h + 0x40), fnt_size = le32(h + 0x44), fat_off = le32(h + 0x48), fat_size = le32(h + 0x4C);
    if (fnt_size < 8 || fnt_size > 0x200000 || fat_size > 0x200000 || (uint64_t)fnt_off + fnt_size > rom_size || (uint64_t)fat_off + fat_size > rom_size) return -2;
    uint8_t *fnt = (uint8_t *)malloc(fnt_size), *fat = (uint8_t *)malloc(fat_size ? fat_size : 8);
    if (!fnt || !fat) { free(fnt); free(fat); return -3; }
    int r = -4;
    if (rd(ctx, fnt_off, fnt, fnt_size) == 0 && (fat_size == 0 || rd(ctx, fat_off, fat, fat_size) == 0)) {
        NitroCtx c = { fnt, fat, fnt_size, fat_size / 8, rom_size, out, cap, 0, 20000 };
        r = nitro_walk(&c, 0xF000, "", 0) == 0 ? c.n : -5;
    }
    free(fnt); free(fat);
    return r;
}

// ---------------- directory listing (PSP: sceIo, host: dirent) ----------------
static int list_dirs(const char *dir, char names[][40], int cap) {
    int n = 0;
#ifdef PSP
    SceUID d = sceIoDopen(dir); if (d < 0) return 0;
    SceIoDirent e; memset(&e, 0, sizeof e);
    while (n < cap && sceIoDread(d, &e) > 0) {
        if (FIO_S_ISDIR(e.d_stat.st_mode) && e.d_name[0] != '.' && strlen(e.d_name) < 40) { snprintf(names[n++], 40, "%s", e.d_name); }
        memset(&e, 0, sizeof e);
    }
    sceIoDclose(d);
#else
    DIR *d = opendir(dir); if (!d) return 0;
    struct dirent *e;
    while (n < cap && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= 40) continue;
        char p[300]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        DIR *t = opendir(p); if (!t) continue; closedir(t);
        snprintf(names[n++], 40, "%s", e->d_name);
    }
    closedir(d);
#endif
    // stable order (sceIoDread order is arbitrary)
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) { char t[40]; memcpy(t, names[j], 40); memcpy(names[j], names[j - 1], 40); memcpy(names[j - 1], t, 40); }
    return n;
}
static int in_enabled_list(const char *listfile, const char *dir) {
    FILE *f = fopen(listfile, "r"); if (!f) return 0;
    char k[16], v[64]; int found = 0;
    while (ini_next(f, k, sizeof k, v, sizeof v)) if (!strcmp(k, "enable") && !strcmp(v, dir)) found = 1;
    fclose(f); return found;
}
static int save_enabled_list(const char *listfile, char dirs[][40], int *en, int n) {
    char tmp[200]; snprintf(tmp, sizeof tmp, "%s.tmp", listfile);
    FILE *f = fopen(tmp, "w"); if (!f) return -1;
    fprintf(f, "# DS Runner v6.48: enabled entries\n");
    for (int i = 0; i < n; i++) if (en[i]) fprintf(f, "enable=%s\n", dirs[i]);
    if (fclose(f) != 0) { remove(tmp); return -1; }
    remove(listfile);
    return rename(tmp, listfile) == 0 ? 0 : -1;
}
static int ci_equal(const char *a, const char *b) {
    while (*a == '/') a++;
    while (*b == '/') b++;
    for (; *a && *b; a++, b++) if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return *a == *b;
}

// ---------------- mods ----------------
int dsext_mods_scan(DsMod *m, int cap) {
    char names[DSEXT_MAX_MODS][40]; char root[160], list[160];
    snprintf(root, sizeof root, "%s/mods", g_base); snprintf(list, sizeof list, "%s/mods.ini", g_base);
    int n = list_dirs(root, names, cap < DSEXT_MAX_MODS ? cap : DSEXT_MAX_MODS), out = 0;
    for (int i = 0; i < n; i++) {
        DsMod *d = &m[out]; memset(d, 0, sizeof *d);
        copy_str(d->dir, sizeof d->dir, names[i]); copy_str(d->name, sizeof d->name, names[i]); copy_str(d->game, sizeof d->game, "*");
        char ini[220]; snprintf(ini, sizeof ini, "%s/%s/mod.ini", root, names[i]);
        FILE *f = fopen(ini, "r");
        if (!f) { d->status = DSEXT_BROKEN; copy_str(d->why, sizeof d->why, "no mod.ini"); out++; continue; }
        char k[32], v[160];
        while (ini_next(f, k, sizeof k, v, sizeof v)) {
            if (!strcmp(k, "name")) copy_str(d->name, sizeof d->name, v);
            else if (!strcmp(k, "version")) copy_str(d->version, sizeof d->version, v);
            else if (!strcmp(k, "game")) copy_str(d->game, sizeof d->game, v);
            else if (!strcmp(k, "theme_accent") || !strcmp(k, "theme_panel")) {
                int a, b, c; if (sscanf(v, "%d,%d,%d", &a, &b, &c) == 3 && a >= 0 && a < 256 && b >= 0 && b < 256 && c >= 0 && c < 256) {
                    int o = !strcmp(k, "theme_accent") ? 0 : 3; d->theme[o] = a; d->theme[o + 1] = b; d->theme[o + 2] = c; d->has_theme |= (o ? 2 : 1);
                }
            } else if (!strcmp(k, "replace") && d->nrep < DSEXT_MAX_REPL) {
                char *bar = strchr(v, '|'); if (!bar) continue;
                *bar = 0; DsModRepl *r = &d->rep[d->nrep++];
                copy_str(r->rompath, sizeof r->rompath, v);
                char *s = bar + 1; while (*s == ' ') s++;
                if (strstr(s, "..") || s[0] == '/') { d->status = DSEXT_BROKEN; copy_str(d->why, sizeof d->why, "unsafe path in replace="); continue; }
                snprintf(r->src, sizeof r->src, "%s/%s/%s", root, names[i], s);
            }
        }
        fclose(f);
        d->enabled = in_enabled_list(list, names[i]);
        out++;
    }
    return out;
}
int dsext_mods_save_enabled(const DsMod *m, int n) {
    char dirs[DSEXT_MAX_MODS][40]; int en[DSEXT_MAX_MODS]; char list[160];
    snprintf(list, sizeof list, "%s/mods.ini", g_base);
    for (int i = 0; i < n && i < DSEXT_MAX_MODS; i++) { copy_str(dirs[i], 40, m[i].dir); en[i] = m[i].enabled; }
    return save_enabled_list(list, dirs, en, n < DSEXT_MAX_MODS ? n : DSEXT_MAX_MODS);
}
void dsext_mods_build(DsMod *m, int n, const DsRomFile *files, int nfiles, const char *gamecode, DsReplTable *t) {
    t->n = 0;
    int owner[4096]; int cap = nfiles < 4096 ? nfiles : 4096;
    for (int i = 0; i < cap; i++) owner[i] = -1;
    for (int i = 0; i < n; i++) {
        DsMod *d = &m[i];
        if (d->status == DSEXT_BROKEN) continue;
        d->status = DSEXT_OK; d->why[0] = 0;
        if (strcmp(d->game, "*") && gamecode && strncmp(d->game, gamecode, 4)) { d->status = DSEXT_INCOMPAT; snprintf(d->why, sizeof d->why, "for game %.4s, this is %.4s", d->game, gamecode); continue; }
        if (d->nrep == 0 && !d->has_theme) { d->status = DSEXT_BROKEN; copy_str(d->why, sizeof d->why, "nothing to replace"); continue; }
        for (int k = 0; k < d->nrep && d->status == DSEXT_OK; k++) {
            DsModRepl *r = &d->rep[k]; r->file = -1;
            for (int j = 0; j < cap; j++) if (ci_equal(files[j].path, r->rompath)) { r->file = j; break; }
            if (r->file < 0) { d->status = DSEXT_INCOMPAT; snprintf(d->why, sizeof d->why, "not in ROM: %.30s", r->rompath); break; }
            uint32_t c, sz;
            if (dsext_file_crc(r->src, &c, &sz) != 0) { d->status = DSEXT_BROKEN; snprintf(d->why, sizeof d->why, "missing file %.28s", r->src + strlen(r->src) - (strlen(r->src) > 28 ? 28 : strlen(r->src))); break; }
            r->srcsize = sz;
            if (sz > files[r->file].size) { d->status = DSEXT_INCOMPAT; snprintf(d->why, sizeof d->why, "larger than original (%u>%u)", (unsigned)sz, (unsigned)files[r->file].size); break; }
        }
        if (d->status != DSEXT_OK || !d->enabled) continue;
        for (int k = 0; k < d->nrep && d->status == DSEXT_OK; k++)
            if (owner[d->rep[k].file] >= 0) { d->status = DSEXT_CONFLICT; snprintf(d->why, sizeof d->why, "conflicts with %.28s", m[owner[d->rep[k].file]].name); }
        if (d->status != DSEXT_OK) continue;
        for (int k = 0; k < d->nrep; k++) {
            if (t->n >= 256) { d->status = DSEXT_BROKEN; copy_str(d->why, sizeof d->why, "too many replacements"); break; }
            owner[d->rep[k].file] = i;
            DsRepl *e = &t->e[t->n++]; e->start = files[d->rep[k].file].start; e->size = files[d->rep[k].file].size;
            copy_str(e->src, sizeof e->src, d->rep[k].src); e->srcsize = d->rep[k].srcsize;
        }
    }
}
static FILE *rc_f; static char rc_path[120]; static uint32_t rc_hits;
void dsext_repl_close(void) { if (rc_f) { fclose(rc_f); rc_f = NULL; } rc_path[0] = 0; }
uint32_t dsext_repl_hits(void) { return rc_hits; }
void dsext_repl_read(const DsReplTable *t, uint32_t off, void *dst, uint32_t len) {
    for (int i = 0; i < t->n; i++) {
        const DsRepl *e = &t->e[i];
        uint32_t s = off > e->start ? off : e->start;
        uint64_t te = (uint64_t)off + len, ee = (uint64_t)e->start + e->srcsize;
        uint32_t tt = (uint32_t)(te < ee ? te : ee);
        if (s >= tt) continue;
        if (!rc_f || strcmp(rc_path, e->src)) {
            dsext_repl_close(); rc_f = fopen(e->src, "rb"); if (!rc_f) continue; copy_str(rc_path, sizeof rc_path, e->src);
        }
        if (fseek(rc_f, (long)(s - e->start), SEEK_SET) == 0) {
            size_t want = tt - s;
            if (fread((uint8_t *)dst + (s - off), 1, want, rc_f) == want) rc_hits++;
        }
    }
}

// ---------------- plugins ----------------
int dsext_plugins_scan(DsPlugin *p, int cap) {
    char names[DSEXT_MAX_PLUGS][40]; char root[160], list[160];
    snprintf(root, sizeof root, "%s/plugins", g_base); snprintf(list, sizeof list, "%s/plugins.ini", g_base);
    int n = list_dirs(root, names, cap < DSEXT_MAX_PLUGS ? cap : DSEXT_MAX_PLUGS), out = 0;
    for (int i = 0; i < n; i++) {
        DsPlugin *d = &p[out]; memset(d, 0, sizeof *d);
        copy_str(d->dir, sizeof d->dir, names[i]); copy_str(d->name, sizeof d->name, names[i]); copy_str(d->game, sizeof d->game, "*");
        char ini[220]; snprintf(ini, sizeof ini, "%s/%s/plugin.ini", root, names[i]);
        FILE *f = fopen(ini, "r");
        if (!f) { d->status = DSEXT_BROKEN; copy_str(d->why, sizeof d->why, "no plugin.ini"); out++; continue; }
        char k[32], v[160], compat[16] = "*";
        while (ini_next(f, k, sizeof k, v, sizeof v)) {
            if (!strcmp(k, "name")) copy_str(d->name, sizeof d->name, v);
            else if (!strcmp(k, "version")) copy_str(d->version, sizeof d->version, v);
            else if (!strcmp(k, "game")) copy_str(d->game, sizeof d->game, v);
            else if (!strcmp(k, "compat")) copy_str(compat, sizeof compat, v);
            else if (!strcmp(k, "conflicts")) copy_str(d->conflicts, sizeof d->conflicts, v);
            else if (!strcmp(k, "poke")) {
                if (d->npoke >= DSEXT_MAX_POKES) { d->status = DSEXT_BROKEN; copy_str(d->why, sizeof d->why, "too many pokes"); continue; }
                unsigned a, s, val; char tail[16] = "";
                if (sscanf(v, "%i , %u , %i , %15s", &a, &s, &val, tail) >= 3 || sscanf(v, "%i,%u,%i,%15s", &a, &s, &val, tail) >= 3) {
                    DsPoke *pk = &d->pk[d->npoke++]; pk->addr = a; pk->size = (int)s; pk->val = val; pk->once = !strcmp(tail, "once");
                } else { d->status = DSEXT_BROKEN; copy_str(d->why, sizeof d->why, "bad poke line"); }
            }
        }
        fclose(f);
        if (strcmp(compat, "*") && strncmp(compat, DSEXT_VERSION, 4)) { d->status = DSEXT_INCOMPAT; snprintf(d->why, sizeof d->why, "needs DS Runner %.8s", compat); }
        d->enabled = in_enabled_list(list, names[i]);
        out++;
    }
    return out;
}
int dsext_plugins_save_enabled(const DsPlugin *p, int n) {
    char dirs[DSEXT_MAX_PLUGS][40]; int en[DSEXT_MAX_PLUGS]; char list[160];
    snprintf(list, sizeof list, "%s/plugins.ini", g_base);
    for (int i = 0; i < n && i < DSEXT_MAX_PLUGS; i++) { copy_str(dirs[i], 40, p[i].dir); en[i] = p[i].enabled; }
    return save_enabled_list(list, dirs, en, n < DSEXT_MAX_PLUGS ? n : DSEXT_MAX_PLUGS);
}
static int overlap(const DsPoke *a, const DsPoke *b) { return a->addr < b->addr + (uint32_t)b->size && b->addr < a->addr + (uint32_t)a->size; }
void dsext_plugins_resolve(DsPlugin *p, int n, const char *gamecode) {
    for (int i = 0; i < n; i++) {
        DsPlugin *d = &p[i];
        if (d->status == DSEXT_BROKEN) continue;
        if (d->status == DSEXT_INCOMPAT) continue;
        d->status = DSEXT_OK; d->why[0] = 0;
        if (strcmp(d->game, "*") && gamecode && strncmp(d->game, gamecode, 4)) { d->status = DSEXT_INCOMPAT; snprintf(d->why, sizeof d->why, "for game %.4s", d->game); continue; }
        if (d->npoke == 0) { d->status = DSEXT_BROKEN; copy_str(d->why, sizeof d->why, "no poke= lines"); continue; }
        for (int k = 0; k < d->npoke; k++) {                                // the safe interface: main RAM only, aligned, 1/2/4 bytes
            const DsPoke *pk = &d->pk[k];
            if ((pk->size != 1 && pk->size != 2 && pk->size != 4) || (pk->addr % (uint32_t)pk->size) ||
                pk->addr < 0x02000000u || (uint64_t)pk->addr + pk->size > 0x02400000u) {
                d->status = DSEXT_BROKEN; snprintf(d->why, sizeof d->why, "poke %08X not allowed (main RAM only)", (unsigned)pk->addr); break;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        DsPlugin *d = &p[i]; if (d->status != DSEXT_OK || !d->enabled) continue;
        for (int j = 0; j < i && d->status == DSEXT_OK; j++) {
            DsPlugin *o = &p[j]; if (o->status != DSEXT_OK || !o->enabled) continue;
            int bad = 0;
            char list[80]; snprintf(list, sizeof list, ",%s,", d->conflicts); char me[48]; snprintf(me, sizeof me, ",%s,", o->dir);
            if (strstr(list, me)) bad = 1;
            snprintf(list, sizeof list, ",%s,", o->conflicts); snprintf(me, sizeof me, ",%s,", d->dir);
            if (strstr(list, me)) bad = 1;
            for (int a = 0; a < d->npoke && !bad; a++) for (int b = 0; b < o->npoke; b++) if (overlap(&d->pk[a], &o->pk[b])) { bad = 1; break; }
            if (bad) { d->status = DSEXT_CONFLICT; snprintf(d->why, sizeof d->why, "conflicts with %.28s", o->name); }
        }
    }
}
void dsext_plugins_rearm(DsPlugin *p, int n) { for (int i = 0; i < n; i++) for (int k = 0; k < p[i].npoke; k++) p[i].pk[k].done = 0; }
void dsext_plugins_apply(DsPlugin *p, int n, void (*wr)(void *, uint32_t, int, uint32_t), void *ctx) {
    for (int i = 0; i < n; i++) {
        DsPlugin *d = &p[i]; if (!d->enabled || d->status != DSEXT_OK) continue;
        for (int k = 0; k < d->npoke; k++) {
            DsPoke *pk = &d->pk[k]; if (pk->once && pk->done) continue;
            wr(ctx, pk->addr, pk->size, pk->val); pk->done = 1;
        }
    }
}

// ---------------- screenshots / stats ----------------
int dsext_write_bmp5551(const char *path, const uint16_t *a, const uint16_t *b, int w, int h) {
    int th = b ? h * 2 : h, rowb = (w * 3 + 3) & ~3; uint32_t img = (uint32_t)rowb * th, tot = 54 + img;
    FILE *f = fopen(path, "wb"); if (!f) return -1;
    uint8_t hd[54] = { 'B', 'M' };
    hd[2] = tot; hd[3] = tot >> 8; hd[4] = tot >> 16; hd[5] = tot >> 24; hd[10] = 54; hd[14] = 40;
    hd[18] = w; hd[19] = w >> 8; hd[22] = th; hd[23] = th >> 8; hd[26] = 1; hd[28] = 24;
    hd[34] = img; hd[35] = img >> 8; hd[36] = img >> 16; hd[37] = img >> 24;
    int bad = fwrite(hd, 1, 54, f) != 54;
    uint8_t *row = (uint8_t *)malloc(rowb); if (!row) { fclose(f); return -2; }
    for (int y = th - 1; y >= 0 && !bad; y--) {
        const uint16_t *src = y < h ? a + y * w : b + (y - h) * w;
        memset(row, 0, rowb);
        for (int x = 0; x < w; x++) {
            uint16_t c = src[x]; int r = c & 31, g = (c >> 5) & 31, bl = (c >> 10) & 31;
            row[x * 3] = (uint8_t)(bl * 255 / 31); row[x * 3 + 1] = (uint8_t)(g * 255 / 31); row[x * 3 + 2] = (uint8_t)(r * 255 / 31);
        }
        if (fwrite(row, 1, rowb, f) != (size_t)rowb) bad = 1;
    }
    free(row);
    if (fclose(f) != 0) bad = 1;
    return bad ? -3 : 0;
}
uint32_t dsext_stats_load(void) {
    char p[160]; snprintf(p, sizeof p, "%s/stats.ini", g_base);
    FILE *f = fopen(p, "r"); if (!f) return 0;
    char k[24], v[24]; uint32_t s = 0;
    while (ini_next(f, k, sizeof k, v, sizeof v)) if (!strcmp(k, "playtime")) s = (uint32_t)strtoul(v, NULL, 10);
    fclose(f); return s;
}
int dsext_stats_save(uint32_t secs) {
    char p[160], t[170]; snprintf(p, sizeof p, "%s/stats.ini", g_base); snprintf(t, sizeof t, "%s.tmp", p);
    FILE *f = fopen(t, "w"); if (!f) return -1;
    fprintf(f, "playtime=%u\n", (unsigned)secs);
    if (fclose(f) != 0) { remove(t); return -1; }
    remove(p); return rename(t, p) == 0 ? 0 : -1;
}
