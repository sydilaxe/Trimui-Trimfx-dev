/* SPDX-License-Identifier: GPL-3.0-or-later */
/* An interface's clock source, for the app (part of brickio, new in 0.7.2): a USB Audio 2.0 interface with
 * more than one clock (its own, or one from an input: the MCHStreamer's ADAT, an S/PDIF in) has a clock
 * selector, which Linux shows as one of the card's controls ("miniDSP Clock Selector Clock Source": one of
 * "miniDSP Internal Clock", "miniDSP ADAT Clock"), and each clock's "<clock> Validity" (whether it's
 * locked: an ADAT clock with nothing on the ADAT input isn't). Through ALSA's controls (libasound, opened
 * when first needed; nothing else of ALSA's), so on either driver.
 *
 * Set before the streams open (a clock changed under a running stream stops it). The choice is kept by the
 * interface's USB identity in audio.txt: clock@2752:0019=adat (a word of the source's name will do).
 *
 * Header only, as uadev.h: nothing more for an app to compile. */
#pragma once
#include <ctype.h>
#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define UC_MAX 8
typedef struct {
    int n;                   /* the sources (0: no selector: one clock, nothing to choose) */
    int cur;                 /* the one chosen now (-1: not known) */
    char name[UC_MAX][64];   /* as the interface names them */
    int valid[UC_MAX];       /* locked: 1, 0 not, -1 not said */
} UcClock;

/* card's clock sources; 0 when it has no selector (or ALSA can't be asked) */
static inline int uc_read(int card, UcClock *c);
/* the source for want: its name, or a word in it ("adat", "internal"; any case); -1 if none matches */
static inline int uc_match(const UcClock *c, const char *want);
/* card's clock set to source i (0 .. n-1). 0 done (or it was already), -1 not (note says why) */
static inline int uc_set(int card, int i, char *note, size_t n);
/* a short name for the pop-up: the source's name less the words every source shares ("miniDSP ADAT Clock",
 * "miniDSP Internal Clock": "ADAT", "Internal") */
static inline void uc_short(const UcClock *c, int i, char *out, size_t n);

/* ---------------------------------------------------------------- the rest: how */

/* ---------------------------------------------------------------- libasound, opened when first needed */
typedef struct snd_ctl uc_ctl_t;
typedef struct snd_ctl_elem_list uc_list_t;
typedef struct snd_ctl_elem_id uc_id_t;
typedef struct snd_ctl_elem_info uc_info_t;
typedef struct snd_ctl_elem_value uc_value_t;
enum { UC_T_ENUMERATED = 3, UC_IFACE_MIXER = 2 };

static struct {
    int (*open)(uc_ctl_t **, const char *, int);
    int (*close)(uc_ctl_t *);
    int (*list_malloc)(uc_list_t **);
    void (*list_free)(uc_list_t *);
    int (*list)(uc_ctl_t *, uc_list_t *);
    int (*list_alloc)(uc_list_t *, unsigned);
    void (*list_free_space)(uc_list_t *);
    unsigned (*list_count)(const uc_list_t *);
    unsigned (*list_used)(const uc_list_t *);
    void (*list_id)(const uc_list_t *, unsigned, uc_id_t *);
    int (*id_malloc)(uc_id_t **);
    void (*id_free)(uc_id_t *);
    const char *(*id_name)(const uc_id_t *);
    int (*id_iface)(const uc_id_t *);
    int (*info_malloc)(uc_info_t **);
    void (*info_free)(uc_info_t *);
    void (*info_set_id)(uc_info_t *, const uc_id_t *);
    int (*info)(uc_ctl_t *, uc_info_t *);
    int (*info_type)(const uc_info_t *);
    unsigned (*info_items)(const uc_info_t *);
    void (*info_set_item)(uc_info_t *, unsigned);
    const char *(*info_item_name)(const uc_info_t *);
    int (*val_malloc)(uc_value_t **);
    void (*val_free)(uc_value_t *);
    void (*val_set_id)(uc_value_t *, const uc_id_t *);
    int (*read)(uc_ctl_t *, uc_value_t *);
    int (*write)(uc_ctl_t *, uc_value_t *);
    unsigned (*get_enum)(const uc_value_t *, unsigned);
    void (*set_enum)(uc_value_t *, unsigned, unsigned);
    int (*get_bool)(const uc_value_t *, unsigned);
} uc_C;
static int uc_loaded; /* 1 ready, -1 not to be had */

static inline int uc_load(void)
{
    if (uc_loaded) return uc_loaded > 0;
    uc_loaded = -1;
    void *l = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!l) return 0;
#define S(f, name) if (!(*(void **)&uc_C.f = dlsym(l, name))) { dlclose(l); return 0; }
    S(open, "snd_ctl_open") S(close, "snd_ctl_close")
    S(list_malloc, "snd_ctl_elem_list_malloc") S(list_free, "snd_ctl_elem_list_free") S(list, "snd_ctl_elem_list")
    S(list_alloc, "snd_ctl_elem_list_alloc_space") S(list_free_space, "snd_ctl_elem_list_free_space")
    S(list_count, "snd_ctl_elem_list_get_count") S(list_used, "snd_ctl_elem_list_get_used") S(list_id, "snd_ctl_elem_list_get_id")
    S(id_malloc, "snd_ctl_elem_id_malloc") S(id_free, "snd_ctl_elem_id_free") S(id_name, "snd_ctl_elem_id_get_name")
    S(id_iface, "snd_ctl_elem_id_get_interface")
    S(info_malloc, "snd_ctl_elem_info_malloc") S(info_free, "snd_ctl_elem_info_free") S(info_set_id, "snd_ctl_elem_info_set_id")
    S(info, "snd_ctl_elem_info") S(info_type, "snd_ctl_elem_info_get_type") S(info_items, "snd_ctl_elem_info_get_items")
    S(info_set_item, "snd_ctl_elem_info_set_item") S(info_item_name, "snd_ctl_elem_info_get_item_name")
    S(val_malloc, "snd_ctl_elem_value_malloc") S(val_free, "snd_ctl_elem_value_free") S(val_set_id, "snd_ctl_elem_value_set_id")
    S(read, "snd_ctl_elem_read") S(write, "snd_ctl_elem_write")
    S(get_enum, "snd_ctl_elem_value_get_enumerated") S(set_enum, "snd_ctl_elem_value_set_enumerated")
    S(get_bool, "snd_ctl_elem_value_get_boolean")
#undef S
    uc_loaded = 1;
    return 1;
}

/* ---------------------------------------------------------------- the card's controls */
typedef struct {
    uc_ctl_t *ctl;
    uc_list_t *list;
    uc_id_t *id, *sel; /* sel: the selector's */
    uc_info_t *info;
    uc_value_t *val;
} UcCtl;

static inline void uc_ctl_close(UcCtl *k)
{
    if (k->val) uc_C.val_free(k->val);
    if (k->info) uc_C.info_free(k->info);
    if (k->sel) uc_C.id_free(k->sel);
    if (k->id) uc_C.id_free(k->id);
    if (k->list) uc_C.list_free_space(k->list), uc_C.list_free(k->list);
    if (k->ctl) uc_C.close(k->ctl);
    memset(k, 0, sizeof *k);
}

static inline int uc_ctl_open(int card, UcCtl *k)
{
    memset(k, 0, sizeof *k);
    if (card < 0 || !uc_load()) return 0;
    char dev[24];
    snprintf(dev, sizeof dev, "hw:%d", card);
    if (uc_C.open(&k->ctl, dev, 0) < 0) { k->ctl = NULL; return 0; }
    if (uc_C.list_malloc(&k->list) < 0 || uc_C.id_malloc(&k->id) < 0 || uc_C.id_malloc(&k->sel) < 0 || uc_C.info_malloc(&k->info) < 0 ||
        uc_C.val_malloc(&k->val) < 0 || uc_C.list(k->ctl, k->list) < 0) {
        uc_ctl_close(k);
        return 0;
    }
    unsigned n = uc_C.list_count(k->list);
    if (uc_C.list_alloc(k->list, n) < 0 || uc_C.list(k->ctl, k->list) < 0) { uc_ctl_close(k); return 0; }
    return 1;
}

/* the selector: a mixer control, one of a list, named "... Clock Source" (4.9's and 5.15's drivers alike) */
static inline int uc_is_selector(const char *name) { return name && strstr(name, "Clock Source") && !strstr(name, "Validity"); }

/* the selector's sources into c, its id into k->sel. 1 if found */
static inline int uc_find(UcCtl *k, UcClock *c)
{
    memset(c, 0, sizeof *c);
    c->cur = -1;
    unsigned used = uc_C.list_used(k->list);
    for (unsigned i = 0; i < used; i++) {
        uc_C.list_id(k->list, i, k->id);
        if (uc_C.id_iface(k->id) != UC_IFACE_MIXER || !uc_is_selector(uc_C.id_name(k->id))) continue;
        uc_C.info_set_id(k->info, k->id);
        if (uc_C.info(k->ctl, k->info) < 0 || uc_C.info_type(k->info) != UC_T_ENUMERATED) continue;
        unsigned items = uc_C.info_items(k->info);
        if (items < 2) continue;
        for (unsigned j = 0; j < items && c->n < UC_MAX; j++) {
            uc_C.info_set_item(k->info, j);
            if (uc_C.info(k->ctl, k->info) < 0) break;
            snprintf(c->name[c->n], sizeof c->name[0], "%s", uc_C.info_item_name(k->info));
            c->valid[c->n++] = -1;
        }
        uc_C.list_id(k->list, i, k->sel);
        uc_C.val_set_id(k->val, k->sel);
        if (uc_C.read(k->ctl, k->val) >= 0) c->cur = (int)uc_C.get_enum(k->val, 0);
        if (c->cur >= c->n) c->cur = -1;
        return c->n > 1;
    }
    return 0;
}

/* each source's "<source> Validity", where the card has it */
static inline void uc_validity(UcCtl *k, UcClock *c)
{
    unsigned used = uc_C.list_used(k->list);
    for (unsigned i = 0; i < used; i++) {
        uc_C.list_id(k->list, i, k->id);
        const char *nm = uc_C.id_name(k->id);
        size_t l = nm ? strlen(nm) : 0;
        if (l < 10 || strcmp(nm + l - 9, " Validity")) continue;
        for (int s = 0; s < c->n; s++) {
            if (strlen(c->name[s]) != l - 9 || strncmp(nm, c->name[s], l - 9)) continue;
            uc_C.val_set_id(k->val, k->id);
            if (uc_C.read(k->ctl, k->val) >= 0) c->valid[s] = uc_C.get_bool(k->val, 0) ? 1 : 0;
        }
    }
}

static inline int uc_read(int card, UcClock *c)
{
    UcCtl k;
    memset(c, 0, sizeof *c);
    c->cur = -1;
    if (!uc_ctl_open(card, &k)) return 0;
    if (uc_find(&k, c)) uc_validity(&k, c);
    uc_ctl_close(&k);
    return c->n;
}

static inline int uc_set(int card, int i, char *note, size_t n)
{
    UcCtl k;
    UcClock c;
    if (note && n) note[0] = 0;
    if (!uc_ctl_open(card, &k)) {
        if (note) snprintf(note, n, "card %d's controls can't be read", card);
        return -1;
    }
    int r = -1;
    if (!uc_find(&k, &c)) {
        if (note) snprintf(note, n, "card %d has no clock selector", card);
    } else if (i < 0 || i >= c.n) {
        if (note) snprintf(note, n, "card %d has no clock source %d", card, i + 1);
    } else if (c.cur == i) {
        r = 0;
    } else {
        uc_C.val_set_id(k.val, k.sel);
        uc_C.set_enum(k.val, 0, (unsigned)i);
        int e = uc_C.write(k.ctl, k.val);
        if (e >= 0) r = 0;
        else if (note) snprintf(note, n, "card %d refused clock source '%s' (%d)", card, c.name[i], e);
    }
    uc_ctl_close(&k);
    return r;
}

/* ---------------------------------------------------------------- names */
static inline int uc_match(const UcClock *c, const char *want)
{
    if (!want || !*want || !c->n) return -1;
    char *end;
    long v = strtol(want, &end, 10);
    if (!*end && v >= 1 && v <= c->n) return (int)v - 1; /* "2": the second, as the pop-up counts */
    for (int i = 0; i < c->n; i++) if (!strcasecmp(c->name[i], want)) return i;
    for (int i = 0; i < c->n; i++) if (strcasestr(c->name[i], want)) return i;
    return -1;
}

/* the words of s; 0 at their ends in buf */
static inline int uc_words(const char *s, char *buf, size_t n, char **w, int max)
{
    snprintf(buf, n, "%s", s);
    int k = 0;
    for (char *t = strtok(buf, " "); t && k < max; t = strtok(NULL, " ")) w[k++] = t;
    return k;
}

static inline void uc_short(const UcClock *c, int i, char *out, size_t n)
{
    if (i < 0 || i >= c->n) { snprintf(out, n, "?"); return; }
    char buf[64], *w[16];
    int nw = uc_words(c->name[i], buf, sizeof buf, w, 16);
    out[0] = 0;
    for (int a = 0; a < nw; a++) {
        int everywhere = c->n > 1;
        for (int s = 0; s < c->n && everywhere; s++) {
            if (s == i) continue;
            char b2[64], *w2[16];
            int n2 = uc_words(c->name[s], b2, sizeof b2, w2, 16), has = 0;
            for (int b = 0; b < n2; b++) has |= !strcasecmp(w[a], w2[b]);
            everywhere = has;
        }
        if (everywhere) continue;
        size_t l = strlen(out);
        snprintf(out + l, n - l, "%s%s", l ? " " : "", w[a]);
    }
    if (!out[0]) snprintf(out, n, "%s", c->name[i]); /* (nothing of its own: the whole name) */
}
