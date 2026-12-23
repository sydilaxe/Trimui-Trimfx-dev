/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The routing page (part of brickio): see uaroute.h */
#include "uaroute.h"
#include "safefile.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- the choices */
static int in_is_pair(int in) { return in >= UAR_IN_PAIR && in < UAR_IN_CH; }
static int in_is_ch(int in) { return in >= UAR_IN_CH && in < UAR_NIN; }
static int out_is_own(int out) { return out >= UAR_OUT_PAIR && out < UAR_NOUT; }

const char *uar_in_name(int in)
{
    static const char *const pairs[] = {"IN 1-2", "IN 3-4", "IN 5-6", "IN 7-8"};
    static const char *const chs[] = {"IN 1", "IN 2", "IN 3", "IN 4", "IN 5", "IN 6", "IN 7", "IN 8"};
    if (in == UAR_IN_OFF) return "OFF";
    if (in == UAR_IN_PREV) return "FROM BEFORE";
    if (in == UAR_IN_MAIN) return "MAIN IN";
    if (in_is_pair(in)) return pairs[in - UAR_IN_PAIR];
    if (in_is_ch(in)) return chs[in - UAR_IN_CH];
    return "?";
}
const char *uar_out_name(int out)
{
    static const char *const pairs[] = {"OUT 1-2", "OUT 3-4", "OUT 5-6", "OUT 7-8"};
    static const char *const chs[] = {"OUT 1", "OUT 2", "OUT 3", "OUT 4", "OUT 5", "OUT 6", "OUT 7", "OUT 8"};
    if (out == UAR_OUT_NEXT) return "ON TO NEXT";
    if (out == UAR_OUT_MAIN) return "MAIN OUT";
    if (out >= UAR_OUT_PAIR && out < UAR_OUT_CH) return pairs[out - UAR_OUT_PAIR];
    if (out >= UAR_OUT_CH && out < UAR_NOUT) return chs[out - UAR_OUT_CH];
    return "?";
}

static int chans(int first, int pair, int ch, int *c0)
{
    if (first < 0 || first >= ch) return 0;
    if (c0) *c0 = first;
    return pair && first + 1 < ch ? 2 : 1;
}
int uar_in_chans(int in, int ch, int *c0)
{
    if (in_is_pair(in)) return chans(2 * (in - UAR_IN_PAIR), 1, ch, c0);
    if (in_is_ch(in)) return chans(in - UAR_IN_CH, 0, ch, c0);
    return 0;
}
int uar_out_chans(int out, int ch, int *c0)
{
    if (out >= UAR_OUT_PAIR && out < UAR_OUT_CH) return chans(2 * (out - UAR_OUT_PAIR), 1, ch, c0);
    if (out >= UAR_OUT_CH && out < UAR_NOUT) return chans(out - UAR_OUT_CH, 0, ch, c0);
    return 0;
}

/* ---------------------------------------------------------------- presets */
static int clampn(int n) { return n < 0 ? 0 : n > UAR_MAX_LANES ? UAR_MAX_LANES : n; }
void uar_fill_chain(UarRouting *r, int n)
{
    for (int m = 0; m < clampn(n); m++) r->l[m] = (UarLane){UAR_IN_PREV, UAR_OUT_NEXT, 0, 0};
}
void uar_fill_parallel(UarRouting *r, int n)
{
    for (int m = 0; m < clampn(n); m++) r->l[m] = (UarLane){UAR_IN_MAIN, UAR_OUT_MAIN, 0, 0};
}
void uar_fill_mix(UarRouting *r, int n)
{
    for (int m = 0; m < clampn(n); m++) r->l[m].out = UAR_OUT_MAIN;
}
void uar_fill_pairs(UarRouting *r, int n)
{
    for (int m = 0; m < clampn(n); m++) {
        int k = m < UAR_MAXCH / 2 ? m : UAR_MAXCH / 2 - 1;
        r->l[m] = (UarLane){(unsigned char)(UAR_IN_PAIR + k), (unsigned char)(UAR_OUT_PAIR + k), 0, 0};
    }
}
void uar_fill_stems(UarRouting *r, int n)
{
    for (int m = 0; m < clampn(n); m++) {
        int c = 2 + m < UAR_MAXCH ? 2 + m : UAR_MAXCH - 1;
        r->l[m].out = (unsigned char)(UAR_OUT_CH + c), r->l[m].keep = 1;
    }
}

/* ---------------------------------------------------------------- the plan */
static void order_of(int *o, const int *order, int n)
{
    int seen[UAR_MAX_LANES] = {0}, ok = order != NULL;
    for (int j = 0; ok && j < n; j++) {
        if (order[j] < 0 || order[j] >= n || seen[order[j]]) ok = 0;
        else seen[order[j]] = 1;
    }
    for (int j = 0; j < n; j++) o[j] = ok ? order[j] : j;
}

void uar_resolve(UarPlan *p, const UarRouting *r, int n, const int *order, int in_ch, int out_ch, int in_pair,
                 int out_pair)
{
    int o[UAR_MAX_LANES];
    memset(p, 0, sizeof *p);
    n = clampn(n);
    if (in_ch < 0) in_ch = 0;
    if (out_ch < 0) out_ch = 0;
    p->n = n;
    order_of(o, order, n);
    int ip = 2 * in_pair, op = 2 * out_pair;
    if (ip < 0 || ip >= in_ch) ip = 0;      /* (brickio keeps the pairs to what the interface has, but a swap */
    if (op < 0 || op + 1 >= out_ch) op = 0; /*  can come between its reading and ours) */
    p->main_in_c = (signed char)ip, p->main_in_n = (signed char)chans(ip, 1, in_ch, NULL);
    p->main_out_c = (signed char)op, p->main_out_n = (signed char)chans(op, 1, out_ch, NULL);
    for (int j = 0; j < n; j++) {
        int m = o[j];
        const UarLane *L = &r->l[m];
        UarLanePlan *P = &p->l[m];
        p->order[j] = (signed char)m;
        int in = L->in;
        if (in == UAR_IN_PREV && j == 0) in = UAR_IN_MAIN; /* the first hears the main input */
        if (in == UAR_IN_PREV) P->src = UAR_SRC_PREV;
        else if (in == UAR_IN_MAIN) {
            if (p->main_in_n) P->src = UAR_SRC_CH, P->in_c = p->main_in_c, P->in_n = p->main_in_n;
        } else if (in_is_pair(in) || in_is_ch(in)) {
            int c = 0, k = uar_in_chans(in, in_ch, &c);
            if (k) P->src = UAR_SRC_CH, P->in_c = (signed char)c, P->in_n = (signed char)k, p->any_input = 1;
            else P->in_missing = 1;
        }
        P->mono = L->mono && in_is_ch(L->in);
        if (L->out == UAR_OUT_NEXT) {
            if (j + 1 < n && r->l[o[j + 1]].in == UAR_IN_PREV) P->to_next = 1;
            else P->to_mix = 1;
        } else if (out_is_own(L->out)) {
            int c = 0, k = uar_out_chans(L->out, out_ch, &c);
            if (k) P->own_c = (signed char)c, P->own_n = (signed char)k, P->to_mix = L->keep != 0, p->any_own = 1;
            else P->out_missing = 1, P->to_mix = 1;
        } else
            P->to_mix = 1;
    }
}

int uar_is_chain(const UarRouting *r, int n)
{
    for (int m = 0; m < clampn(n); m++)
        if (r->l[m].in != UAR_IN_PREV || r->l[m].out != UAR_OUT_NEXT) return 0;
    return 1;
}

int uar_take(const float *in, int in_ch, int c0, int nch, float *st, int frames)
{
    if (!in || nch <= 0 || c0 < 0 || c0 >= in_ch) return 0;
    if (nch >= 2 && c0 + 1 < in_ch)
        for (int i = 0; i < frames; i++) st[2 * i] = in[i * in_ch + c0], st[2 * i + 1] = in[i * in_ch + c0 + 1];
    else
        for (int i = 0; i < frames; i++) st[2 * i] = st[2 * i + 1] = in[i * in_ch + c0];
    return 1;
}
void uar_put(float *out, int out_ch, int c0, int nch, const float *st, int frames)
{
    if (!out || nch <= 0 || c0 < 0 || c0 >= out_ch) return;
    if (nch >= 2 && c0 + 1 < out_ch)
        for (int i = 0; i < frames; i++) out[i * out_ch + c0] += st[2 * i], out[i * out_ch + c0 + 1] += st[2 * i + 1];
    else
        for (int i = 0; i < frames; i++) out[i * out_ch + c0] += 0.5f * (st[2 * i] + st[2 * i + 1]);
}
int uar_take_lane(const UarPlan *p, int lane, const float *in, int in_ch, float *st, int frames)
{
    if (lane < 0 || lane >= p->n || p->l[lane].src != UAR_SRC_CH) return 0;
    return uar_take(in, in_ch, p->l[lane].in_c, p->l[lane].in_n, st, frames);
}
int uar_take_main(const UarPlan *p, const float *in, int in_ch, float *st, int frames)
{
    return uar_take(in, in_ch, p->main_in_c, p->main_in_n, st, frames);
}
void uar_put_lane(const UarPlan *p, int lane, float *out, int out_ch, const float *st, int frames)
{
    if (lane < 0 || lane >= p->n) return;
    uar_put(out, out_ch, p->l[lane].own_c, p->l[lane].own_n, st, frames);
}
void uar_put_main(const UarPlan *p, float *out, int out_ch, const float *st, int frames)
{
    uar_put(out, out_ch, p->main_out_c, p->main_out_n, st, frames);
}

/* ---------------------------------------------------------------- the hand-over */
static unsigned pack(const UarLane *l)
{
    return (unsigned)l->in | (unsigned)l->out << 8 | (unsigned)(l->mono != 0) << 16 | (unsigned)(l->keep != 0) << 24;
}
void uar_box_publish(UarBox *b, const UarRouting *r)
{
    atomic_fetch_add_explicit(&b->seq, 1, memory_order_relaxed); /* odd: being written */
    atomic_thread_fence(memory_order_release);
    for (int m = 0; m < UAR_MAX_LANES; m++) atomic_store_explicit(&b->w[m], pack(&r->l[m]), memory_order_relaxed);
    atomic_fetch_add_explicit(&b->seq, 1, memory_order_release);
}
int uar_box_take(UarBox *b, UarRouting *into)
{
    unsigned a = atomic_load_explicit(&b->seq, memory_order_acquire);
    if (a == 0 || (a & 1)) return 0;
    UarRouting t;
    for (int m = 0; m < UAR_MAX_LANES; m++) {
        unsigned w = atomic_load_explicit(&b->w[m], memory_order_relaxed);
        t.l[m] = (UarLane){(unsigned char)(w & 255), (unsigned char)(w >> 8 & 255), (unsigned char)(w >> 16 & 1),
                           (unsigned char)(w >> 24 & 1)};
    }
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&b->seq, memory_order_relaxed) != a) return 0;
    *into = t;
    return 1;
}

void uar_follow(UarFollow *f, UarBox *b, int frames, int rate, float *g0, float *g1)
{
    UarRouting t;
    if (uar_box_take(b, &t)) {
        f->want = t;
        if (!f->have) f->cur = t, f->have = 1, f->gain = 1.f;
    }
    if (!f->have) { *g0 = *g1 = 0.f; return; }
    float step = (float)frames / (0.01f * (float)(rate > 0 ? rate : 48000));
    float g = f->gain;
    *g0 = g;
    if (memcmp(&f->want, &f->cur, sizeof f->cur)) {
        if (g <= 0.f) f->cur = f->want, f->gain = 0.f; /* silent now: changed, and back in from the next block */
        else f->gain = g - step > 0.f ? g - step : 0.f;
    } else
        f->gain = g + step < 1.f ? g + step : 1.f;
    *g1 = f->gain;
}

/* ---------------------------------------------------------------- the page: keeping lanes to what they can do */
static int allowed_in(unsigned fl, int *list)
{
    int k = 0;
    if (fl & UAR_LANE_IN_OFF) list[k++] = UAR_IN_OFF;
    if (fl & UAR_LANE_CHAIN) list[k++] = UAR_IN_PREV;
    if (fl & UAR_LANE_INPUT)
        for (int c = UAR_IN_MAIN; c < UAR_NIN; c++) list[k++] = c;
    if (!k) list[k++] = UAR_IN_OFF;
    return k;
}
static int allowed_out(unsigned fl, int *list)
{
    int k = 0;
    if (fl & UAR_LANE_CHAIN) list[k++] = UAR_OUT_NEXT;
    for (int c = UAR_OUT_MAIN; c < UAR_NOUT; c++) list[k++] = c;
    return k;
}
static int in_list(const int *list, int n, int v)
{
    for (int i = 0; i < n; i++)
        if (list[i] == v) return i;
    return -1;
}
static void fix_lanes(const UarPage *p, UarRouting *r)
{
    int list[UAR_NIN + UAR_NOUT];
    for (int m = 0; m < clampn(p->n); m++) {
        UarLane *L = &r->l[m];
        unsigned fl = p->lanes[m].flags;
        int k = allowed_in(fl, list);
        if (in_list(list, k, L->in) < 0) {
            int alt = L->in == UAR_IN_PREV ? UAR_IN_MAIN : L->in == UAR_IN_OFF ? UAR_IN_MAIN : UAR_IN_OFF;
            L->in = (unsigned char)(in_list(list, k, alt) >= 0 ? alt : list[0]);
        }
        k = allowed_out(fl, list);
        if (in_list(list, k, L->out) < 0) L->out = UAR_OUT_MAIN;
        L->mono = L->mono != 0, L->keep = (fl & UAR_LANE_MIXED) || L->keep != 0;
    }
}
void uar_page_fix(UarPage *p)
{
    if (p && p->r) fix_lanes(p, p->r);
}
/* the routing with what doesn't apply taken out, to compare */
static void norm(const UarPage *p, const UarRouting *r, UarRouting *t)
{
    memset(t, 0, sizeof *t);
    for (int m = 0; m < clampn(p->n); m++) {
        t->l[m] = r->l[m];
        if (!in_is_ch(t->l[m].in)) t->l[m].mono = 0;
        if (!out_is_own(t->l[m].out)) t->l[m].keep = 0;
    }
}
int uar_page_which(const UarPage *p)
{
    if (!p || !p->r) return -1;
    UarRouting a, b, t;
    norm(p, p->r, &a);
    for (int k = 0; k < p->npresets; k++) {
        t = *p->r;
        if (p->presets[k].fill) p->presets[k].fill(&t, p->n);
        fix_lanes(p, &t);
        norm(p, &t, &b);
        if (!memcmp(&a, &b, sizeof a)) return k;
    }
    return -1;
}
static void changed(UarPage *p)
{
    if (p->changed) p->changed(p->ud);
}
void uar_page_apply(UarPage *p, int k)
{
    if (!p || !p->r || k < 0 || k >= p->npresets) return;
    if (p->presets[k].fill) p->presets[k].fill(p->r, p->n);
    fix_lanes(p, p->r);
    changed(p);
}
const char *uar_page_preset_name(const UarPage *p)
{
    int k = uar_page_which(p);
    return k >= 0 ? p->presets[k].name : "CUSTOM";
}
static void preset_step(UarPage *p, int dir)
{
    if (p->npresets <= 0) return;
    int k = uar_page_which(p);
    if (k < 0) k = dir > 0 ? 0 : p->npresets - 1;
    else k = ((k + (dir > 0 ? 1 : -1)) % p->npresets + p->npresets) % p->npresets;
    uar_page_apply(p, k);
}

/* ---------------------------------------------------------------- the page: its rows */
enum { F_IN, F_MONO, F_OUT, F_KEEP, NF };
#define ROW_PRESET (-1)
#define MAXROWS (1 + UAR_MAX_LANES * NF)

static void order_now(const UarPage *p, int *o)
{
    int want[UAR_MAX_LANES];
    if (p->order) {
        for (int j = 0; j < UAR_MAX_LANES; j++) want[j] = j;
        p->order(want, p->ud);
        order_of(o, want, clampn(p->n));
    } else
        order_of(o, NULL, clampn(p->n));
}
static void channels_now(const UarPage *p, UarChannels *c)
{
    c->in_ch = c->out_ch = UAR_MAXCH, c->in_pair = c->out_pair = 0;
    if (p->channels) p->channels(c, p->ud);
}
static int shows(const UarPage *p, int lane, int f)
{
    unsigned fl = p->lanes[lane].flags;
    const UarLane *L = &p->r->l[lane];
    switch (f) {
    case F_IN: return (fl & (UAR_LANE_INPUT | UAR_LANE_CHAIN)) != 0;
    case F_MONO: return (fl & (UAR_LANE_INPUT | UAR_LANE_CHAIN)) && in_is_ch(L->in);
    case F_OUT: return 1;
    default: return out_is_own(L->out) && !(fl & UAR_LANE_MIXED);
    }
}
/* the rows shown now, in signal order: ROW_PRESET, then lane * NF + field */
static int rows_now(const UarPage *p, int *ids)
{
    int n = 0, o[UAR_MAX_LANES];
    if (p->npresets > 0) ids[n++] = ROW_PRESET;
    order_now(p, o);
    for (int j = 0; j < clampn(p->n); j++)
        for (int f = 0; f < NF; f++)
            if (shows(p, o[j], f)) ids[n++] = o[j] * NF + f;
    return n;
}
static int lane_rows(const UarPage *p, int lane)
{
    int k = 0;
    for (int f = 0; f < NF; f++) k += shows(p, lane, f);
    return k;
}

static void adjust(UarPage *p, int id, int dir)
{
    if (id == ROW_PRESET) { preset_step(p, dir); return; }
    int m = id / NF, f = id % NF, list[UAR_NIN + UAR_NOUT];
    UarLane *L = &p->r->l[m];
    unsigned fl = p->lanes[m].flags;
    if (f == F_IN || f == F_OUT) {
        int k = f == F_IN ? allowed_in(fl, list) : allowed_out(fl, list);
        int i = in_list(list, k, f == F_IN ? L->in : L->out);
        i = i < 0 ? 0 : ((i + (dir > 0 ? 1 : -1)) % k + k) % k;
        if (f == F_IN) L->in = (unsigned char)list[i];
        else L->out = (unsigned char)list[i];
    } else if (f == F_MONO) L->mono = !L->mono;
    else L->keep = !L->keep;
    changed(p);
}

void uar_page_open(UarPage *p, int on)
{
    if (!p) return;
    p->open_ = on != 0, p->sel = 0;
    if (on) uar_page_fix(p);
}
int uar_page_is_open(const UarPage *p) { return p && p->open_; }

int uar_page_button(UarPage *p, int b)
{
    if (!p || !p->open_ || !p->r) return 0;
    int ids[MAXROWS], n = rows_now(p, ids);
    if (n <= 0) { p->open_ = b != UAP_B; return 1; }
    if (p->sel >= n) p->sel = n - 1;
    if (p->sel < 0) p->sel = 0;
    switch (b) {
    case UAP_UP: p->sel = (p->sel + n - 1) % n; break;
    case UAP_DOWN: p->sel = (p->sel + 1) % n; break;
    case UAP_LEFT:
    case UAP_Y: adjust(p, ids[p->sel], -1); break;
    case UAP_RIGHT:
    case UAP_X:
    case UAP_A: adjust(p, ids[p->sel], 1); break;
    case UAP_B: p->open_ = 0; break;
    case UAP_MENU: return 0; /* the app's: the audio pop-up over the page */
    }
    return 1;
}

/* a row's label and value */
static void row_text(const UarPage *p, int id, int solo, const int *o, const UarChannels *c, char *lab, int nl,
                     char *v, int nv)
{
    if (id == ROW_PRESET) {
        snprintf(lab, (size_t)nl, "PRESET");
        snprintf(v, (size_t)nv, "%s", uar_page_preset_name(p));
        return;
    }
    int m = id / NF, f = id % NF, pos = 0, n = clampn(p->n);
    while (pos < n && o[pos] != m) pos++;
    const UarLane *L = &p->r->l[m];
    char note[32] = "";
    if (p->note) p->note(m, note, sizeof note, p->ud);
    if (solo) snprintf(lab, (size_t)nl, "%s%s%s", p->lanes[m].name, *note ? " " : "", note);
    else snprintf(lab, (size_t)nl, "  %s", f == F_IN ? "IN" : f == F_MONO ? "MONO IN" : f == F_OUT ? "OUT" : "IN MAIN MIX");
    int c0 = 0;
    switch (f) {
    case F_IN:
        if (L->in == UAR_IN_PREV && pos > 0) snprintf(v, (size_t)nv, "FROM %s", p->lanes[o[pos - 1]].name);
        else if (L->in == UAR_IN_PREV || L->in == UAR_IN_MAIN) {
            int ip = 2 * c->in_pair < c->in_ch ? 2 * c->in_pair : 0;
            if (c->in_ch <= 0) snprintf(v, (size_t)nv, "MAIN IN  (NO INPUT)");
            else snprintf(v, (size_t)nv, "MAIN IN  (%d-%d)", ip + 1, ip + 2);
        } else if (L->in == UAR_IN_OFF) snprintf(v, (size_t)nv, "OFF");
        else
            snprintf(v, (size_t)nv, "%s%s%s", uar_in_name(L->in), in_is_ch(L->in) ? " (MONO)" : "",
                     uar_in_chans(L->in, c->in_ch, &c0) ? "" : "  NOT ON THIS INTERFACE");
        break;
    case F_MONO: snprintf(v, (size_t)nv, "%s", L->mono ? "MONO OUT" : "STEREO OUT (MISO)"); break;
    case F_OUT:
        if (L->out == UAR_OUT_NEXT && pos + 1 < n && p->r->l[o[pos + 1]].in == UAR_IN_PREV)
            snprintf(v, (size_t)nv, "ON TO %s", p->lanes[o[pos + 1]].name);
        else if (L->out == UAR_OUT_NEXT && pos + 1 < n)
            snprintf(v, (size_t)nv, "MAIN OUT  (%s HAS ITS OWN IN)", p->lanes[o[pos + 1]].name);
        else if (L->out == UAR_OUT_NEXT || L->out == UAR_OUT_MAIN) {
            int op = 2 * c->out_pair + 1 < c->out_ch ? 2 * c->out_pair : 0;
            snprintf(v, (size_t)nv, "MAIN OUT  (%d-%d)", op + 1, op + 2);
        } else
            snprintf(v, (size_t)nv, "%s%s", uar_out_name(L->out), uar_out_chans(L->out, c->out_ch, &c0) ? "" : "  NOT HERE: INTO MAIN");
        break;
    default: snprintf(v, (size_t)nv, "%s", L->keep ? "YES" : "NO (LEAVES IT)"); break;
    }
}

/* ---------------------------------------------------------------- the page: drawing */
static void put(const UapDraw *d, int x, int y, const char *s, int maxc, unsigned rgb)
{
    char b[160];
    if (maxc <= 0) return;
    if (maxc > (int)sizeof b - 1) maxc = (int)sizeof b - 1;
    snprintf(b, (size_t)maxc + 1, "%s", s);
    d->text(x, y, b, rgb, d->ud);
}

void uar_page_draw(UarPage *p, const UapDraw *d, int x, int y, int w, int h)
{
    if (!p || !p->open_ || !p->r || !d || !d->fill || !d->text || d->cw <= 0 || d->lh <= 0) return;
    int ids[MAXROWS], n = rows_now(p, ids), o[UAR_MAX_LANES];
    if (p->sel >= n) p->sel = n - 1;
    if (p->sel < 0) p->sel = 0;
    order_now(p, o);
    UarChannels c;
    channels_now(p, &c);
    /* the lines: a lane with more than one row gets its name on a line of its own over them */
    int line_row[2 * MAXROWS], line_head[2 * MAXROWS], nl = 0, sel_line = 0;
    for (int i = 0; i < n; i++) {
        int id = ids[i];
        if (id != ROW_PRESET && lane_rows(p, id / NF) > 1 && (i == 0 || ids[i - 1] == ROW_PRESET || ids[i - 1] / NF != id / NF))
            line_row[nl] = id / NF, line_head[nl++] = 1;
        if (i == p->sel) sel_line = nl;
        line_row[nl] = i, line_head[nl++] = 0;
    }
    int cw = d->cw, lh = d->lh, pad = cw, foot = p->footer && *p->footer ? 3 : 2;
    int bw = 64 * cw + 2 * pad, bh = (nl + 1 + foot) * lh + lh / 2 + 2 * pad, vis = nl;
    if (bw > w - 2 * cw) bw = w - 2 * cw;
    if (bh > h - 2 * lh) {
        bh = h - 2 * lh;
        vis = (bh - 2 * pad - lh / 2) / lh - 1 - foot;
        if (vis < 1) vis = 1;
    }
    int top = 0;
    if (sel_line >= vis) top = sel_line - vis + 1;
    if (top > 0 && top == sel_line && line_head[top - 1]) top--; /* the lane's name with its first row */
    int bx = x + (w - bw) / 2, by = y + (h - bh) / 2;
    if (d->shade) d->fill(x, y, w, h, d->shade, d->ud);
    d->fill(bx - 2, by - 2, bw + 4, bh + 4, d->frame, d->ud);
    d->fill(bx, by, bw, bh, d->box, d->ud);
    int cols = (bw - 2 * pad) / cw, lc = cols * 2 / 5, vc = cols - lc - 1;
    int tx = bx + pad, ty = by + pad;
    char t[160], lab[64], v[96];
    snprintf(t, sizeof t, "%s%s%s", p->title ? p->title : "ROUTING", p->app_name && *p->app_name ? "  -  " : "",
             p->app_name ? p->app_name : "");
    put(d, tx, ty, t, cols, d->title);
    ty += lh;
    d->fill(tx, ty - lh / 4, bw - 2 * pad, 1, d->frame, d->ud);
    for (int k = top; k < nl && k < top + vis; k++, ty += lh) {
        if (line_head[k]) {
            int m = line_row[k];
            char note[32] = "";
            if (p->note) p->note(m, note, sizeof note, p->ud);
            snprintf(t, sizeof t, "%s%s%s", p->lanes[m].name, *note ? " " : "", note);
            put(d, tx, ty, t, cols, d->accent);
            continue;
        }
        int i = line_row[k], id = ids[i];
        row_text(p, id, id != ROW_PRESET && lane_rows(p, id / NF) == 1, o, &c, lab, sizeof lab, v, sizeof v);
        if (i == p->sel) d->fill(bx + 2, ty - 1, bw - 4, lh, d->sel, d->ud);
        int warn = strstr(v, "NOT ") != NULL;
        put(d, tx, ty, lab, lc, i == p->sel ? d->fg : id == ROW_PRESET ? d->accent : d->dim);
        put(d, tx + (lc + 1) * cw, ty, v, vc, warn ? d->warn : i == p->sel ? d->fg : d->dim);
    }
    if (top + vis < nl) put(d, bx + bw - pad - cw, ty - lh, "v", 1, d->dim);
    if (top > 0) put(d, bx + bw - pad - cw, by + pad + lh, "^", 1, d->dim);
    ty = by + bh - pad - foot * lh + 2;
    int ip = 2 * c.in_pair < c.in_ch ? 2 * c.in_pair : 0, op = 2 * c.out_pair + 1 < c.out_ch ? 2 * c.out_pair : 0;
    snprintf(t, sizeof t, "INTERFACE: %d IN, %d OUT   MAIN: IN %d-%d, OUT %d-%d (hold MENU)", c.in_ch,
             c.out_ch, ip + 1, ip + 2, op + 1, op + 2);
    put(d, tx, ty, t, cols, d->dim);
    ty += lh;
    if (foot == 3) put(d, tx, ty, p->footer, cols, d->dim), ty += lh;
    put(d, tx, ty, "up/down choose  left/right change  A next  B close", cols, d->dim);
}

/* ---------------------------------------------------------------- the audio pop-up's row */
void uar_row_value(char *buf, int n, void *page)
{
    snprintf(buf, (size_t)n, "%s  (A: open)", uar_page_preset_name(page));
}
void uar_row_adjust(int dir, void *page)
{
    if (page) preset_step(page, dir);
}
void uar_row_press(void *page)
{
    if (!page) return;
    uap_open(0);
    uar_page_open(page, 1);
}

/* ---------------------------------------------------------------- the file */
static const char *in_tok(int in, char *b, int n)
{
    if (in == UAR_IN_OFF) return "off";
    if (in == UAR_IN_PREV) return "prev";
    if (in == UAR_IN_MAIN) return "main";
    if (in_is_pair(in)) snprintf(b, (size_t)n, "%d-%d", 2 * (in - UAR_IN_PAIR) + 1, 2 * (in - UAR_IN_PAIR) + 2);
    else snprintf(b, (size_t)n, "%d", in - UAR_IN_CH + 1);
    return b;
}
static const char *out_tok(int out, char *b, int n)
{
    if (out == UAR_OUT_NEXT) return "next";
    if (out == UAR_OUT_MAIN) return "main";
    if (out < UAR_OUT_CH) snprintf(b, (size_t)n, "%d-%d", 2 * (out - UAR_OUT_PAIR) + 1, 2 * (out - UAR_OUT_PAIR) + 2);
    else snprintf(b, (size_t)n, "%d", out - UAR_OUT_CH + 1);
    return b;
}
/* "1-2" .. "7-8": the pair (0 ..); "1" .. "8": the channel (0 ..), as 100 + c; else -1 */
static int chan_tok(const char *s)
{
    char *e;
    long a = strtol(s, &e, 10);
    if (e == s) return -1;
    if (*e == '-') {
        long b = strtol(e + 1, &e, 10);
        if (a >= 1 && a < UAR_MAXCH && a % 2 == 1 && b == a + 1) return (int)(a - 1) / 2;
        return -1;
    }
    return a >= 1 && a <= UAR_MAXCH ? 100 + (int)(a - 1) : -1;
}

int uar_save(const UarPage *p, const char *path)
{
    if (!p || !p->r || !path) return 0;
    SafeFile sf;
    FILE *f = safe_open(&sf, path);
    if (!f) return 0;
    for (int m = 0; m < clampn(p->n); m++) {
        const UarLane *L = &p->r->l[m];
        char a[8], b[8];
        fprintf(f, "%s=in:%s out:%s%s%s\n", p->lanes[m].name, in_tok(L->in, a, sizeof a), out_tok(L->out, b, sizeof b),
                L->mono ? " mono" : "", L->keep ? " keep" : "");
    }
    return safe_close(&sf, 0); /* (no flush: this runs on every step of a held button) */
}

static void parse_lane(UarLane *L, char *v)
{
    int a, b, c;
    if (!strchr(v, ':') && sscanf(v, "%d,%d,%d", &a, &b, &c) == 3) { /* TrimFX's first routing.txt */
        if (a >= 0 && a + 1 < UAR_NIN && b >= 0 && b < UAR_NOUT)
            L->in = (unsigned char)(a + 1), L->out = (unsigned char)b, L->mono = c != 0, L->keep = 0;
        return;
    }
    int mono = 0, keep = 0;
    char *save = NULL;
    for (char *w = strtok_r(v, " \t", &save); w; w = strtok_r(NULL, " \t", &save)) {
        if (!strncmp(w, "in:", 3)) {
            const char *s = w + 3;
            int k = chan_tok(s);
            if (!strcmp(s, "off")) L->in = UAR_IN_OFF;
            else if (!strcmp(s, "prev")) L->in = UAR_IN_PREV;
            else if (!strcmp(s, "main")) L->in = UAR_IN_MAIN;
            else if (k >= 100) L->in = (unsigned char)(UAR_IN_CH + k - 100);
            else if (k >= 0) L->in = (unsigned char)(UAR_IN_PAIR + k);
        } else if (!strncmp(w, "out:", 4)) {
            const char *s = w + 4;
            int k = chan_tok(s);
            if (!strcmp(s, "next")) L->out = UAR_OUT_NEXT;
            else if (!strcmp(s, "main")) L->out = UAR_OUT_MAIN;
            else if (k >= 100) L->out = (unsigned char)(UAR_OUT_CH + k - 100);
            else if (k >= 0) L->out = (unsigned char)(UAR_OUT_PAIR + k);
        } else if (!strcmp(w, "mono")) mono = 1;
        else if (!strcmp(w, "keep")) keep = 1;
    }
    L->mono = (unsigned char)mono, L->keep = (unsigned char)keep;
}

int uar_load(UarPage *p, const char *path)
{
    if (!p || !p->r || !path) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[160];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        for (int m = 0; m < clampn(p->n); m++)
            if (!strcmp(line, p->lanes[m].name)) parse_lane(&p->r->l[m], eq + 1);
    }
    fclose(f);
    uar_page_fix(p);
    return 1;
}
