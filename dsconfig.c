#include "dsconfig.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *const dscfg_key[CFG_COUNT] = {
#define X(id, key, mn, mx, df) key,
    DSCFG_LIST(X)
#undef X
};
const int dscfg_min[CFG_COUNT] = {
#define X(id, key, mn, mx, df) mn,
    DSCFG_LIST(X)
#undef X
};
const int dscfg_max[CFG_COUNT] = {
#define X(id, key, mn, mx, df) mx,
    DSCFG_LIST(X)
#undef X
};
const int dscfg_def[CFG_COUNT] = {
#define X(id, key, mn, mx, df) df,
    DSCFG_LIST(X)
#undef X
};

// PSP_CTRL_* masks that may be assigned in the remap table (kept literal so this file has no PSP deps)
static const int pad_buttons[12] = { 0x4000, 0x2000, 0x1000, 0x8000, 0x0100, 0x0200,
                                     0x0008, 0x0001, 0x0010, 0x0020, 0x0040, 0x0080 };

int dscfg_is_pad_button(int mask) {
    for (int i = 0; i < 12; i++) if (pad_buttons[i] == mask) return 1;
    return 0;
}

void dscfg_defaults(DsConfig *c) { for (int i = 0; i < CFG_COUNT; i++) c->v[i] = dscfg_def[i]; }

void dscfg_default_map(DsConfig *c) { for (int i = CFG_MAP_A; i <= CFG_MAP_LEFT; i++) c->v[i] = dscfg_def[i]; }

void dscfg_apply_preset(DsConfig *c, int p) {
    static const int keys[] = { CFG_SCREEN_MODE, CFG_SWAP, CFG_SCALE_MODE, CFG_SCALE_ALL, CFG_QUALITY, CFG_FILTER, CFG_EXTRAS, CFG_FRAMESKIP,
                                CFG_FPS_LIMIT, CFG_PERF_PROFILE, CFG_BRIGHTNESS, CFG_DIAG_RATE, CFG_HUD_ON };
    for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++) c->v[keys[i]] = dscfg_def[keys[i]];   // "Sonic Rush Default"
    if (p == 1) { c->v[CFG_PERF_PROFILE] = 0; c->v[CFG_QUALITY] = 0; c->v[CFG_FILTER] = 0; c->v[CFG_EXTRAS] = 0; c->v[CFG_DIAG_RATE] = 0; }
    else if (p == 2) { c->v[CFG_PERF_PROFILE] = 2; c->v[CFG_QUALITY] = 3; c->v[CFG_FILTER] = 1; c->v[CFG_EXTRAS] = 1; c->v[CFG_DIAG_RATE] = 2; }
}

static int map_valid(const DsConfig *c) {
    int seen = 0;
    for (int i = CFG_MAP_A; i <= CFG_MAP_LEFT; i++) {
        int m = c->v[i];
        if (!dscfg_is_pad_button(m)) return 0;
        if (seen & m) return 0;          // two DS buttons on one PSP button
        seen |= m;
    }
    return 1;
}

void dscfg_clamp(DsConfig *c) {
    for (int i = 0; i < CFG_COUNT; i++) {
        if (c->v[i] < dscfg_min[i]) c->v[i] = dscfg_min[i];
        if (c->v[i] > dscfg_max[i]) c->v[i] = dscfg_max[i];
    }
    if (!map_valid(c)) dscfg_default_map(c);
    // a crop that would leave less than 64x48 DS pixels is nonsense: reset it
    if (c->v[CFG_CROP_L] + c->v[CFG_CROP_R] > 192 || c->v[CFG_CROP_T] + c->v[CFG_CROP_B] > 144)
        c->v[CFG_CROP_L] = c->v[CFG_CROP_R] = c->v[CFG_CROP_T] = c->v[CFG_CROP_B] = 0;
}

int dscfg_load(DsConfig *c, const char *path) {
    dscfg_defaults(c);
    FILE *f = fopen(path, "r");
    if (!f) return 1;
    int bad = 0;
    char line[160];
    int lines = 0;
    while (fgets(line, sizeof line, f) && lines++ < 400) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '[' || *p == '\n' || *p == '\r' || *p == 0) continue;
        char *eq = strchr(p, '=');
        if (!eq) { bad = 1; continue; }
        *eq = 0;
        char *k = p; char *e = k + strlen(k);
        while (e > k && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        char *val = eq + 1;
        char *endp = NULL;
        long n = strtol(val, &endp, 0);
        if (endp == val) { bad = 1; continue; }
        int found = 0;
        for (int i = 0; i < CFG_COUNT; i++) {
            if (strcmp(k, dscfg_key[i]) == 0) {
                found = 1;
                if (n < dscfg_min[i] || n > dscfg_max[i]) { bad = 1; break; }   // out of range: keep default
                c->v[i] = (int)n;
                break;
            }
        }
        if (!found) bad = 1;
    }
    fclose(f);
    dscfg_clamp(c);
    return bad ? 2 : 0;
}

int dscfg_save(const DsConfig *c, const char *path) {
    char tmp[200];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "# DS Runner v6.48 settings (edit with care; bad lines are ignored)\n");
    for (int i = 0; i < CFG_COUNT; i++) {
        if (i >= CFG_MAP_A && i <= CFG_MAP_LEFT) fprintf(f, "%s=0x%04X\n", dscfg_key[i], c->v[i]);
        else fprintf(f, "%s=%d\n", dscfg_key[i], c->v[i]);
    }
    if (fclose(f) != 0) { remove(tmp); return -1; }
    remove(path);                       // rename() over an existing file is not portable on PSP/FAT
    if (rename(tmp, path) != 0) { remove(tmp); return -1; }
    return 0;
}
