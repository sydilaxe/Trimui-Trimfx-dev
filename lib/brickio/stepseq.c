/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A lane of steps set by hand: see stepseq.h */
#include "stepseq.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int len_of(const SqLane *l) { return l->len < 1 ? 1 : l->len > SQ_STEPS ? SQ_STEPS : l->len; }
static uint32_t low(int n) { return n >= 32 ? 0xffffffffu : (1u << n) - 1u; }
static int round_to(int i, int n) { return (i % n + n) % n; }

int sq_hit(const SqLane *l, int step) { return (int)(l->on >> round_to(step, len_of(l)) & 1u); }

int sq_hits(const SqLane *l)
{
    int n = 0;
    for (uint32_t m = l->on & low(len_of(l)); m; m &= m - 1) n++;
    return n;
}

int sq_locked(const SqLane *l, int i)
{
    if (i < 0 || i >= SQ_STEPS) return 0;
    for (int k = 0; k < SQ_LOCKS; k++)
        if (l->lock[i][k]) return 1;
    return 0;
}

void sq_clear_locks(SqLane *l, int i)
{
    if (i < 0) memset(l->lock, 0, sizeof l->lock);
    else if (i < SQ_STEPS) memset(l->lock[i], 0, sizeof l->lock[i]);
}

void sq_set(SqLane *l, int i, int on)
{
    if (i < 0 || i >= SQ_STEPS) return;
    if (on) l->on |= 1u << i;
    else l->on &= ~(1u << i), sq_clear_locks(l, i);
}

void sq_even(SqLane *l, int hits)
{
    int n = len_of(l);
    l->on = 0;
    for (int i = 0; i < n; i++)
        if (i * hits % n < hits) l->on |= 1u << i;
}

void sq_turn(SqLane *l, int dir)
{
    int n = len_of(l);
    uint32_t on = l->on & ~low(n);
    int8_t lock[SQ_STEPS][SQ_LOCKS];
    memcpy(lock, l->lock, sizeof lock);
    for (int i = 0; i < n; i++) {
        int j = round_to(i + dir, n);
        on |= (l->on >> i & 1u) << j;
        memcpy(lock[j], l->lock[i], sizeof lock[j]);
    }
    l->on = on;
    memcpy(l->lock, lock, sizeof lock);
}

void sq_dice(SqLane *l, float (*rnd)(void *ud), void *ud)
{
    int n = len_of(l), want = sq_hits(l) + (int)(rnd(ud) * 3) - 1;
    want = want < 1 ? 1 : want > n ? n : want;
    float w[SQ_STEPS];
    for (int i = 0; i < n; i++) w[i] = rnd(ud) + (i % 4 == 0 ? 0.35f : i % 2 == 0 ? 0.15f : 0);
    uint32_t on = 0;
    for (int k = 0; k < want; k++) { /* the heaviest first */
        int best = -1;
        for (int i = 0; i < n; i++)
            if (!(on >> i & 1u) && (best < 0 || w[i] > w[best])) best = i;
        on |= 1u << best;
    }
    for (int i = 0; i < n; i++) sq_set(l, i, (int)(on >> i & 1u)); /* (a step that stays keeps its locks) */
}

int sq_cond(int cond, long pass)
{
    if (pass < 0) pass = 0;
    if (cond >= SQ_COND_1OF2 && cond <= SQ_COND_2OF2) return pass % 2 == cond - SQ_COND_1OF2;
    if (cond >= SQ_COND_1OF3 && cond <= SQ_COND_3OF3) return pass % 3 == cond - SQ_COND_1OF3;
    if (cond >= SQ_COND_1OF4 && cond <= SQ_COND_4OF4) return pass % 4 == cond - SQ_COND_1OF4;
    if (cond == SQ_COND_FIRST) return pass == 0;
    if (cond == SQ_COND_NOTFIRST) return pass > 0;
    return 1;
}

const char *sq_cond_name(int cond)
{
    static const char *const names[SQ_NCOND] = {"",    "1:2", "2:2", "1:3", "2:3",   "3:3",
                                                "1:4", "2:4", "3:4", "4:4", "FIRST", "NOT 1ST"};
    return cond > 0 && cond < SQ_NCOND ? names[cond] : "";
}

int sq_write(const SqLane *l, char *buf, int n)
{
    int at = snprintf(buf, (size_t)n, "%d %x", l->own ? 1 : 0, (unsigned)l->on);
    for (int i = 0; i < SQ_STEPS && at < n; i++) {
        if (!sq_locked(l, i)) continue;
        int last = SQ_LOCKS - 1;
        while (!l->lock[i][last]) last--;
        at += snprintf(buf + at, (size_t)(n - at), " %d:", i + 1);
        for (int k = 0; k <= last && at < n; k++) at += snprintf(buf + at, (size_t)(n - at), k ? ",%d" : "%d", l->lock[i][k]);
    }
    return at < n ? at : 0;
}

int sq_read(SqLane *l, const char *s)
{
    char *e;
    SqLane t = *l;
    long own = strtol(s, &e, 10);
    if (e == s || (own != 0 && own != 1)) return 0;
    s = e;
    unsigned long on = strtoul(s, &e, 16);
    if (e == s) return 0;
    t.own = (uint8_t)own, t.on = (uint32_t)on;
    memset(t.lock, 0, sizeof t.lock);
    for (s = e;; s = e) {
        long i = strtol(s, &e, 10);
        if (e == s || *e != ':') break;
        s = e;
        for (int k = 0; *s == (k ? ',' : ':'); k++, s = e) {
            long v = strtol(s + 1, &e, 10);
            if (e == s + 1) { e = (char *)s + 1; break; }
            if (i >= 1 && i <= SQ_STEPS && k < SQ_LOCKS) t.lock[i - 1][k] = (int8_t)(v < -127 ? -127 : v > 127 ? 127 : v);
        }
    }
    *l = t;
    return 1;
}
