/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The step editor: see stepedit.h */
#include "stepedit.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static int wrapi(int v, int n) { return (v % n + n) % n; }

static const char *down_name(const StepEdit *e) { return e->down ? e->down : "B"; }
static const char *hold_name(const StepEdit *e) { return e->hold ? e->hold : "L2"; }

static SqLane *lane_now(StepEdit *e)
{
    e->sel = clampi(e->sel, 0, e->n - 1);
    SqLane *l = &e->lane[e->sel];
    l->len = (uint8_t)clampi(l->len, 1, e->max_len < SQ_STEPS ? e->max_len : SQ_STEPS);
    e->step = clampi(e->step, 0, l->len - 1);
    return l;
}

static const SteLock *lock_now(const StepEdit *e)
{
    const SteLane *in = &e->info[e->sel];
    return in->nlocks > 0 ? &in->locks[clampi(e->lk, 0, in->nlocks - 1)] : NULL;
}

__attribute__((format(printf, 2, 3))) static void say(StepEdit *e, const char *fmt, ...)
{
    char t[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (e->say) e->say(t, e->ud);
}

static void changed(StepEdit *e, int what)
{
    if (e->changed) e->changed(e->sel, what, e->ud);
}

static void lock_text(const SteLock *k, int v, char *s, int n)
{
    s[0] = 0;
    if (v && k->text) k->text(v, s, n);
}

/* its steps are the player's from here on */
static void take(SqLane *l)
{
    if (!l->own) sq_clear_locks(l, -1);
    l->own = 1;
}

void ste_open(StepEdit *e, int lane)
{
    e->open_ = 1, e->sel = lane, e->erasing = 0, e->pasted = 0;
    lane_now(e);
}
void ste_close(StepEdit *e) { e->open_ = 0, e->erasing = 0; }
int ste_is_open(const StepEdit *e) { return e->open_; }

/* the lock of the step picked, one up or down; the step is set if it wasn't */
static void lock_turn(StepEdit *e, SqLane *l, int dir)
{
    const SteLock *k = lock_now(e);
    if (!k) return;
    char t[24];
    take(l);
    sq_set(l, e->step, 1);
    int8_t *v = &l->lock[e->step][k->slot];
    *v = (int8_t)clampi(*v + dir, k->lo, k->hi);
    lock_text(k, *v, t, sizeof t);
    changed(e, STE_STEP);
    say(e, "%s step %d  %s %s", e->info[e->sel].name, e->step + 1, k->name, t[0] ? t : "as set");
}

static void tap(StepEdit *e, SqLane *l)
{
    double at = e->now ? e->now(e->sel, e->ud) : -1;
    if (at < 0) {
        say(e, "R1 taps steps in while it plays");
        return;
    }
    int i = (int)((long)floor(at + 0.5) % l->len);
    e->step = i;
    if (l->off) l->off = 0, changed(e, STE_ON);
    if (!l->own || !sq_hit(l, i)) {
        take(l);
        sq_set(l, i, 1);
        changed(e, STE_STEP);
    }
    say(e, "%s step %d  %d/%d", e->info[e->sel].name, i + 1, sq_hits(l), l->len);
}

void ste_tick(StepEdit *e, int l1)
{
    if (!e->open_ || !l1) e->erasing = 0;
    if (!e->erasing) return;
    SqLane *l = lane_now(e);
    double at = e->now ? e->now(e->sel, e->ud) : -1;
    if (at < 0) return;
    int i = (int)((long)floor(at) % l->len);
    if (!sq_hit(l, i)) return;
    take(l);
    sq_set(l, i, 0);
    changed(e, STE_STEP);
}

static void with_l2(StepEdit *e, SqLane *l, int b, int repeat, int pasted)
{
    const char *name = e->info[e->sel].name;
    switch (b) {
    case PN_LEFT:
    case PN_RIGHT:
        take(l);
        sq_turn(l, b == PN_RIGHT ? 1 : -1);
        changed(e, STE_STEP);
        say(e, "%s turned %s", name, b == PN_RIGHT ? "right" : "left");
        return;
    case PN_UP:
    case PN_DOWN: {
        int max = e->max_len < SQ_STEPS ? e->max_len : SQ_STEPS, n = clampi(l->len + (b == PN_UP ? 1 : -1), 1, max);
        if (n != l->len) l->len = (uint8_t)n, changed(e, STE_LEN);
        e->step = clampi(e->step, 0, l->len - 1);
        say(e, "%s  %d steps", name, l->len);
        return;
    }
    case PN_A:
        if (repeat) return;
        if (l->own) l->own = 0, sq_clear_locks(l, -1), changed(e, STE_EVEN);
        else take(l), changed(e, STE_STEP);
        say(e, l->own ? "%s: steps, the same beat" : "%s: even again, %d of %d", name, sq_hits(l), l->len);
        return;
    case PN_Y:
        if (repeat || !sq_locked(l, e->step)) return;
        sq_clear_locks(l, e->step);
        changed(e, STE_STEP);
        say(e, "%s step %d: no locks", name, e->step + 1);
        return;
    case PN_L1:
        if (repeat) return;
        memcpy(e->clip, l->lock[e->step], sizeof e->clip);
        e->clip_ok = 1;
        say(e, "step %d's locks copied: %s+R1 pastes", e->step + 1, hold_name(e));
        return;
    case PN_R1: {
        if (repeat) return;
        if (!e->clip_ok) {
            say(e, "nothing copied: %s+L1 copies a step's locks", hold_name(e));
            return;
        }
        /* only the locks this lane has: a stutter's x3 means nothing on a rhythm */
        const SteLane *in = &e->info[e->sel];
        int all = pasted == e->step + 1, n = 0;
        take(l);
        if (!all) sq_set(l, e->step, 1);
        for (int i = 0; i < l->len; i++) {
            if (all ? !sq_hit(l, i) : i != e->step) continue;
            for (int k = 0; k < in->nlocks; k++)
                l->lock[i][in->locks[k].slot] = (int8_t)clampi(e->clip[in->locks[k].slot], in->locks[k].lo, in->locks[k].hi);
            n++;
        }
        changed(e, STE_STEP);
        if (all) say(e, "pasted on all %d steps", n);
        else e->pasted = e->step + 1, say(e, "pasted on step %d (again: on every step)", e->step + 1);
        return;
    }
    }
}

int ste_button(StepEdit *e, int b, unsigned mods, int repeat)
{
    if (!e->open_ || e->n < 1) return 0;
    SqLane *l = lane_now(e);
    int pasted = e->pasted;
    if (b == PN_L2 || b == PN_R2) return 1; /* (a modifier: L2 + R1 twice stays on the same step) */
    if (b == PN_START) return 0;
    e->pasted = 0;
    if (mods & PN_BIT(PN_L2)) {
        with_l2(e, l, b, repeat, pasted);
        return 1;
    }
    switch (b) {
    case PN_UP:
    case PN_DOWN:
        e->sel = wrapi(e->sel + (b == PN_DOWN ? 1 : -1), e->n);
        lane_now(e);
        break;
    case PN_LEFT:
    case PN_RIGHT: e->step = wrapi(e->step + (b == PN_RIGHT ? 1 : -1), l->len); break;
    case PN_A:
        if (repeat) break;
        if (l->off) {
            l->off = 0;
            changed(e, STE_ON);
            say(e, "%s on", e->info[e->sel].name);
            break;
        }
        take(l);
        sq_set(l, e->step, !sq_hit(l, e->step));
        changed(e, STE_STEP);
        say(e, "%s step %d %s  %d/%d", e->info[e->sel].name, e->step + 1, sq_hit(l, e->step) ? "on" : "off", sq_hits(l), l->len);
        break;
    case PN_X:
    case PN_B: lock_turn(e, l, b == PN_X ? 1 : -1); break;
    case PN_Y:
        if (repeat || !e->rnd) break;
        take(l);
        sq_dice(l, e->rnd, e->ud);
        changed(e, STE_STEP);
        say(e, "%s: new steps, %d/%d", e->info[e->sel].name, sq_hits(l), l->len);
        break;
    case PN_SELECT: {
        int n = e->info[e->sel].nlocks;
        if (repeat || n < 1) break;
        e->lk = (clampi(e->lk, 0, n - 1) + 1) % n;
        say(e, "X / %s: %s", down_name(e), lock_now(e)->name);
        break;
    }
    case PN_R1:
        if (!repeat) tap(e, l);
        break;
    case PN_L1:
        if (repeat) break;
        e->erasing = 1;
        if (!e->now || e->now(e->sel, e->ud) < 0) say(e, "hold L1 while it plays: the steps are erased as they pass");
        else ste_tick(e, 1);
        break;
    }
    return 1;
}

void ste_where(const StepEdit *e, char *buf, int n)
{
    const SqLane *l = &e->lane[e->sel];
    const SteLock *k = lock_now(e);
    char t[24] = "";
    if (k) lock_text(k, l->lock[e->step][k->slot], t, sizeof t);
    snprintf(buf, (size_t)n, "%s, step %d: %s%s%s%s", e->info[e->sel].name, e->step + 1, sq_hit(l, e->step) ? "on" : "off",
             k ? ", " : "", k ? k->name : "", k ? (t[0] ? " " : " as set") : "");
    size_t at = strlen(buf);
    if (t[0] && at < (size_t)n) snprintf(buf + at, (size_t)n - at, "%s", t);
}

/* ---------------------------------------------------------------- drawing */
static void put(const UapDraw *d, int x, int y, const char *s, int max, unsigned rgb)
{
    char t[160];
    if (max < 1) return;
    snprintf(t, sizeof t, "%.*s", max < (int)sizeof t ? max : (int)sizeof t - 1, s);
    d->text(x, y, t, rgb, d->ud);
}

static unsigned mix(unsigned a, unsigned b, int pc) /* pc % of b */
{
    unsigned c = 0;
    for (int s = 0; s <= 16; s += 8) c |= (((a >> s & 255) * (unsigned)(100 - pc) + (b >> s & 255) * (unsigned)pc) / 100) << s;
    return c;
}

static void box_line(const UapDraw *d, int x, int y, int w, int h, int t, unsigned rgb)
{
    d->fill(x, y, w, t, rgb, d->ud), d->fill(x, y + h - t, w, t, rgb, d->ud);
    d->fill(x, y, t, h, rgb, d->ud), d->fill(x + w - t, y, t, h, rgb, d->ud);
}

void ste_draw(StepEdit *e, const UapDraw *d, int x, int y, int w, int h, int l2)
{
    if (!e->open_ || e->n < 1 || !d->fill || !d->text || d->cw <= 0 || d->lh <= 0) return;
    lane_now(e);
    const int cw = d->cw, lh = d->lh, pad = cw;
    int namec = 1, longest = 1;
    for (int i = 0; i < e->n; i++) {
        namec = clampi((int)strlen(e->info[i].name), namec, 12);
        longest = clampi(e->lane[i].len, longest, SQ_STEPS);
    }
    char t[160], v[24];
    /* the steps are as wide as the longest lane needs, so steps under one another are the same number */
    const int bw = w - 2 * cw, bx = x + cw, gx = bx + pad + (namec + 1) * cw, gw = bx + bw - pad - gx;
    const int step = gw / longest;
    if (step < 3) return;
    const int fixed = 5 * lh + 3 * pad; /* the title, the step's locks (two lines), the hint (two) */
    const int rh = clampi((h - lh - fixed) / e->n, lh + 2, 2 * lh + 8), bh = fixed + rh * e->n, by = y + (h - bh) / 2;
    if (d->shade) d->fill(x, y, w, h, d->shade, d->ud);
    d->fill(bx - 2, by - 2, bw + 4, bh + 4, d->frame, d->ud);
    d->fill(bx, by, bw, bh, d->box, d->ud);
    const int cols = (bw - 2 * pad) / cw, tx = bx + pad;
    const SteLane *in = &e->info[e->sel];
    const SqLane *cur = &e->lane[e->sel];
    const SteLock *k = lock_now(e);
    int ty = by + pad;
    put(d, tx, ty, e->title ? e->title : "STEPS", cols, d->title);
    snprintf(t, sizeof t, "%s  %d/%d  %s", in->name, sq_hits(cur), cur->len, cur->off ? "off" : cur->own ? "steps" : "even");
    put(d, tx + (cols - (int)strlen(t)) * cw, ty, t, cols, in->rgb);
    ty += lh + pad / 2;

    for (int i = 0; i < e->n; i++, ty += rh) {
        const SteLane *li = &e->info[i];
        const SqLane *l = &e->lane[i];
        int sel = i == e->sel, gh = rh - 6, len = clampi(l->len, 1, longest);
        int two = rh >= 2 * lh && e->note;
        put(d, tx, two ? ty : ty + (gh - lh) / 2 + 1, li->name, namec, sel ? d->fg : l->off ? d->dim : li->rgb);
        if (two) {
            e->note(i, v, sizeof v, e->ud);
            put(d, tx, ty + lh, v, namec, d->dim);
        }
        double at = e->now && !l->off ? e->now(i, e->ud) : -1;
        int playing = at < 0 ? -1 : (int)((long)floor(at) % len);
        const SteLock *lk = li->nlocks > 0 ? &li->locks[clampi(e->lk, 0, li->nlocks - 1)] : NULL;
        for (int s = 0; s < len; s++) {
            int sx = gx + s * step, sw = step - 2, on = sq_hit(l, s);
            unsigned lit = l->off ? mix(d->box, li->rgb, 25) : l->own ? li->rgb : mix(d->box, li->rgb, 50);
            unsigned c = on ? lit : s % 4 ? mix(d->box, d->frame, 60) : d->frame;
            if (s == playing) c = on ? mix(lit, 0xffffff, 75) : d->dim;
            d->fill(sx, ty, sw, gh, c, d->ud);
            if (on && l->own && lk && sq_locked(l, s)) { /* the chosen lock, or a mark for any other */
                lock_text(lk, l->lock[s][lk->slot], v, sizeof v);
                int tw = (int)strlen(v) * cw;
                if (tw && tw <= step) d->text(sx + (sw - tw) / 2, ty + (gh - lh) / 2 + 1, v, d->box, d->ud);
                else d->fill(sx + sw / 2 - 2, ty + gh - 8, 5, 5, d->box, d->ud);
            }
            if (sel && s == e->step) box_line(d, sx - 2, ty - 2, sw + 4, gh + 4, 2, d->fg);
        }
    }

    /* the step picked: everything it does, the one X / B change lit */
    ty += pad / 2;
    const int left = namec + 1, col = in->nlocks ? (cols - left) / in->nlocks : 0;
    snprintf(t, sizeof t, "STEP %d", e->step + 1);
    put(d, tx, ty, t, left - 1 > 7 ? left - 1 : 7, d->fg);
    put(d, tx, ty + lh, sq_hit(cur, e->step) ? "on" : "off", left, d->dim);
    for (int i = 0; i < in->nlocks; i++) {
        int lx = tx + (left + i * col) * cw, sel = &in->locks[i] == k;
        if (sel) d->fill(lx - cw / 2, ty - 1, col * cw, 2 * lh, d->sel, d->ud);
        lock_text(&in->locks[i], cur->lock[e->step][in->locks[i].slot], v, sizeof v);
        put(d, lx, ty, in->locks[i].name, col - 1, sel ? d->accent : d->dim);
        put(d, lx, ty + lh, v[0] ? v : "-", col - 1, v[0] || sel ? d->fg : d->dim);
    }
    ty += 2 * lh + pad / 2;
    if (l2) {
        put(d, tx, ty, "<> turn it  ^v longer / shorter  A even / steps", cols, d->dim);
        if (e->dice) snprintf(t, sizeof t, "Y clear locks  L1 copy  R1 paste (again: all)  %s dice", e->dice);
        else snprintf(t, sizeof t, "Y clear its locks  L1 copy them  R1 paste (again: all)");
        put(d, tx, ty + lh, t, cols, d->dim);
    } else {
        const char *dice = e->dice ? "" : "Y dice  ";
        if (k) snprintf(t, sizeof t, "A set  X/%s change  SELECT which  %sR1 tap  L1 erase", down_name(e), dice);
        else snprintf(t, sizeof t, "A set  %sR1 tap  hold L1 erase", dice);
        put(d, tx, ty, t, cols, d->dim);
        snprintf(t, sizeof t, "hold %s: turn, length, even, copy   %s close", hold_name(e), e->close ? e->close : "B");
        put(d, tx, ty + lh, t, cols, d->dim);
    }
}
