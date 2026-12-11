/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The control scheme every app shares: see padnav.h */
#include "padnav.h"

#include <string.h>

#define DPAD (PN_BIT(PN_UP) | PN_BIT(PN_DOWN) | PN_BIT(PN_LEFT) | PN_BIT(PN_RIGHT))

void pn_init(PadNav *p)
{
    memset(p, 0, sizeof *p);
    p->delay = 320;
    p->move_every = 110;
    p->change_every = 70;
    p->fast_after = 1500;
    p->fast_every = 30;
    p->coarse_after = 12;
    p->tap_mods = PN_BIT(PN_L2) | PN_BIT(PN_START);
    p->mod_mask = PN_BIT(PN_L1) | PN_BIT(PN_R1) | PN_BIT(PN_L2) | PN_BIT(PN_R2) | PN_BIT(PN_SELECT) | PN_BIT(PN_START);
    p->repeats = DPAD | PN_BIT(PN_X) | PN_BIT(PN_B);
}

int pn_held(const PadNav *p, int b) { return b >= 0 && b < PN_COUNT && p->held[b]; }

static unsigned mods_held(const PadNav *p, int except)
{
    unsigned m = 0;
    for (int b = 0; b < PN_COUNT; b++)
        if (b != except && p->held[b] && (p->mod_mask & PN_BIT(b))) m |= PN_BIT(b);
    return m;
}

/* what button b means, pressed now (repeat: the nth repeat) */
static int meaning(PadNav *p, int b, int repeat, PnAction *a)
{
    memset(a, 0, sizeof *a);
    a->button = b, a->repeat = repeat, a->mods = mods_held(p, b);
    switch (b) {
    case PN_UP: a->kind = PN_MOVE, a->dy = -1; break;
    case PN_DOWN: a->kind = PN_MOVE, a->dy = 1; break;
    case PN_LEFT: a->kind = PN_MOVE, a->dx = -1; break;
    case PN_RIGHT: a->kind = PN_MOVE, a->dx = 1; break;
    case PN_X: case PN_B:
        a->kind = PN_CHANGE, a->dir = b == PN_X ? 1 : -1;
        if (p->held[PN_L2]) a->speed = PN_FINE, p->used[PN_L2] = 1;
        else a->speed = p->coarse_after > 0 && repeat > p->coarse_after ? PN_COARSE : PN_NORMAL;
        break;
    case PN_A: a->kind = PN_PRESS; break;
    case PN_Y: a->kind = PN_DICE; break;
    default: a->kind = PN_BUTTON; break;
    }
    return 1;
}

int pn_button(PadNav *p, int b, int down, unsigned now_ms, PnAction *a)
{
    if (b < 0 || b >= PN_COUNT) return 0;
    if (!down) {
        int was = p->held[b];
        p->held[b] = 0;
        if (was && (p->tap_mods & PN_BIT(b)) && !p->used[b]) {
            memset(a, 0, sizeof *a);
            a->kind = PN_TAP, a->button = b, a->mods = mods_held(p, b);
            return 1;
        }
        return 0;
    }
    if (p->held[b]) return 0; /* a second down without an up: the first one stands */
    /* another button while a modifier is held: that modifier is now a combo, not a tap */
    for (int m = 0; m < PN_COUNT; m++)
        if (m != b && p->held[m] && (p->mod_mask & PN_BIT(m))) p->used[m] = 1;
    p->held[b] = 1, p->down_at[b] = now_ms, p->next_at[b] = now_ms + p->delay, p->n[b] = 0, p->used[b] = 0;
    return meaning(p, b, 0, a);
}

int pn_tick(PadNav *p, unsigned now_ms, PnAction *a, int max)
{
    int k = 0;
    for (int b = 0; b < PN_COUNT && k < max; b++) {
        if (!p->held[b] || !(p->repeats & PN_BIT(b))) continue;
        if ((int)(now_ms - p->next_at[b]) < 0) continue;
        unsigned every = (DPAD & PN_BIT(b)) ? p->move_every
                         : !p->held[PN_L2] && now_ms - p->down_at[b] >= p->fast_after ? p->fast_every
                                                                                       : p->change_every;
        if (!every) every = 1;
        p->next_at[b] += every;
        if ((int)(now_ms - p->next_at[b]) >= 0) p->next_at[b] = now_ms + every; /* a slow frame: no burst after it */
        meaning(p, b, ++p->n[b], &a[k++]);
    }
    return k;
}

void pn_use(PadNav *p, int b)
{
    if (b >= 0 && b < PN_COUNT) p->used[b] = 1;
}

void pn_release_all(PadNav *p)
{
    memset(p->held, 0, sizeof p->held);
    memset(p->used, 0, sizeof p->used);
}

/* ---- values */
int pn_step_int(int v, const PnAction *a, int lo, int hi, int wrap)
{
    if (hi < lo) return v;
    int range = hi - lo, step = 1;
    if (a->speed == PN_COARSE && range > 30) step = (range + 1) / 32 > 2 ? (range + 1) / 32 : 2;
    int d = a->dir < 0 ? -1 : 1;
    long nv = (long)v + (long)d * step;
    if (wrap) {
        if (nv > hi) nv = v >= hi ? lo : hi; /* to the end first, then round */
        if (nv < lo) nv = v <= lo ? hi : lo;
    } else {
        if (nv > hi) nv = hi;
        if (nv < lo) nv = lo;
    }
    return (int)nv;
}

float pn_step_float(float v, const PnAction *a, float step, float lo, float hi)
{
    float s = a->speed == PN_FINE ? step / 5.f : a->speed == PN_COARSE ? step * 5.f : step;
    float nv = v + (a->dir < 0 ? -s : s);
    return nv < lo ? lo : nv > hi ? hi : nv;
}

int pn_list_move(int sel, int n, int d, int (*ok)(int row, void *ud), void *ud)
{
    if (n <= 0) return sel;
    d = d < 0 ? -1 : 1;
    int r = sel < 0 ? (d > 0 ? -1 : n) : sel >= n ? n - 1 : sel;
    for (int k = 0; k < n; k++) {
        r = ((r + d) % n + n) % n;
        if (!ok || ok(r, ud)) return r;
    }
    return sel;
}

/* ---- the place */
void pn_place_init(PnPlace *pl) { memset(pl, 0, sizeof *pl); }

void pn_place_write(const PnPlace *pl, FILE *f)
{
    if (pl->page) fprintf(f, "place.page=%d\n", pl->page);
    for (int i = 0; i < PN_PAGES; i++) {
        if (pl->row[i]) fprintf(f, "place.row.%d=%d\n", i, pl->row[i]);
        if (pl->col[i]) fprintf(f, "place.col.%d=%d\n", i, pl->col[i]);
    }
}

int pn_place_line(PnPlace *pl, const char *line)
{
    int i, v;
    if (strncmp(line, "place.", 6)) return 0;
    if (sscanf(line, "place.page=%d", &v) == 1) { pl->page = v; return 1; }
    if (sscanf(line, "place.row.%d=%d", &i, &v) == 2) { if (i >= 0 && i < PN_PAGES) pl->row[i] = v; return 1; }
    if (sscanf(line, "place.col.%d=%d", &i, &v) == 2) { if (i >= 0 && i < PN_PAGES) pl->col[i] = v; return 1; }
    return 1; /* a place line from a newer brickio: not the app's either */
}

int pn_place_save(const PnPlace *pl, const char *path)
{
    char tmp[512];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp) return -1;
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    pn_place_write(pl, f);
    if (fclose(f)) { remove(tmp); return -1; }
    if (rename(tmp, path)) { remove(tmp); return -1; }
    return 0;
}

int pn_place_load(PnPlace *pl, const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[128];
    while (fgets(line, sizeof line, f)) pn_place_line(pl, line);
    fclose(f);
    return 0;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

void pn_place_clamp(PnPlace *pl, int npages, int (*rows_on)(int page), int (*cols_on)(int page))
{
    if (npages > PN_PAGES) npages = PN_PAGES;
    pl->page = npages > 0 ? clampi(pl->page, 0, npages - 1) : 0;
    for (int i = 0; i < PN_PAGES; i++) {
        int nr = i < npages && rows_on ? rows_on(i) : 1, nc = i < npages && cols_on ? cols_on(i) : 1;
        pl->row[i] = clampi(pl->row[i], 0, nr > 0 ? nr - 1 : 0);
        pl->col[i] = clampi(pl->col[i], 0, nc > 0 ? nc - 1 : 0);
    }
}
