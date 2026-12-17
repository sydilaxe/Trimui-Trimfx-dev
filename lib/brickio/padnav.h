/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The control scheme every app shares (part of brickio, from 0.7.3): the front panel does the work, the
 * shoulders only modify.
 *
 *   D-pad        moves (a row, a column, a pedal, a ring); held, it walks at a steady pace
 *   X / B        change the selected thing up / down; held, they repeat and speed up (bigger steps after a while)
 *   hold L2      X / B take fine steps (and never speed up). L2 tapped alone is the app's (RadioScan: grab)
 *   A            the app's press (a footswitch, on / off, open)
 *   Y            the app's dice: roll the selected thing or its section
 *   START        tapped alone is the app's (play / stop); held, it is a modifier for the app's combos
 * and the page and the row on every page kept for the next start (pn_place_*).
 *
 * It decides nothing about what a page is. The app passes its buttons in (as PN_*) with the time, and gets back
 * actions: MOVE dx dy, CHANGE dir at a speed, PRESS, DICE, TAP (a modifier let go alone) or BUTTON (any other
 * button, for the app's own use). Every action carries the modifiers held, so L2 + D-pad, R2 + X and the like
 * stay the app's. pn_step_int / pn_step_float turn a CHANGE into a new value the same way in every app.
 * Main thread only; no allocation, no I/O but pn_place_load / pn_place_save. */
#pragma once

#include <stdio.h>

/* the buttons */
enum { PN_UP, PN_DOWN, PN_LEFT, PN_RIGHT, PN_A, PN_B, PN_X, PN_Y, PN_L1, PN_R1, PN_L2, PN_R2, PN_SELECT,
       PN_START, PN_COUNT };
#define PN_BIT(b) (1u << (b))

/* what a press means */
enum {
    PN_NONE,
    PN_MOVE,   /* the D-pad: dx, dy (-1, 0, 1) */
    PN_CHANGE, /* X (dir +1) / B (dir -1), at speed */
    PN_PRESS,  /* A */
    PN_DICE,   /* Y */
    PN_TAP,    /* a tap modifier (L2, START by default) let go with nothing pressed while it was held */
    PN_BUTTON, /* any other button down (L1, R1, R2, SELECT, a tap modifier's press): the app's */
};
enum { PN_FINE = -1, PN_NORMAL = 0, PN_COARSE = 1 };

typedef struct {
    int kind;
    int button;     /* the PN_* button it came from */
    int dx, dy;     /* PN_MOVE */
    int dir;        /* PN_CHANGE: +1 (X) or -1 (B) */
    int speed;      /* PN_CHANGE: PN_FINE (L2 held), PN_NORMAL, PN_COARSE (held long enough) */
    int repeat;     /* 0: the press itself; n: the nth repeat of a held button */
    unsigned mods;  /* PN_BIT of every modifier held (L1, R1, L2, R2, SELECT, START), the button itself left out */
} PnAction;

typedef struct {
    /* timings, in ms (pn_init sets the defaults; change them after if an app must) */
    unsigned delay;       /* before a held button repeats: 320 */
    unsigned move_every;  /* the D-pad's pace: 110 */
    unsigned change_every;/* X / B: 70 */
    unsigned fast_after;  /* X / B held this long go every fast_every: 1500 */
    unsigned fast_every;  /* 30 */
    int coarse_after;     /* repeats of X / B before they take PN_COARSE steps (never with L2): 12 */
    unsigned tap_mods;    /* the modifiers whose lone tap is PN_TAP: PN_BIT(PN_L2) | PN_BIT(PN_START) */
    unsigned mod_mask;    /* the buttons that count as modifiers: L1 R1 L2 R2 SELECT START */
    unsigned repeats;     /* the buttons that repeat when held: the D-pad, X, B */
    /* state */
    int held[PN_COUNT];
    unsigned down_at[PN_COUNT], next_at[PN_COUNT];
    int n[PN_COUNT];
    int used[PN_COUNT]; /* a modifier that had another button pressed while it was held */
} PadNav;

void pn_init(PadNav *p);
/* a button pressed (down 1) or let go (0) at now_ms: at most one action in *a, returns 1 when there is one */
int pn_button(PadNav *p, int b, int down, unsigned now_ms, PnAction *a);
/* each frame: the repeats of held buttons (one each per call at most), up to max actions; returns how many */
int pn_tick(PadNav *p, unsigned now_ms, PnAction *a, int max);
/* the app used a modifier for its own combo (so its release is not a tap) */
void pn_use(PadNav *p, int b);
/* forget every held button (the pop-up opened over the page, the app lost focus) */
void pn_release_all(PadNav *p);
int pn_held(const PadNav *p, int b);

/* a CHANGE applied to a value. Integers: 1 a step; COARSE, on a range over 30, about a 32nd of it (0..127: 4).
 * wrap: past an end goes round to the other. Floats: step a step, FINE a fifth of it, COARSE five times it,
 * kept inside lo..hi */
int pn_step_int(int v, const PnAction *a, int lo, int hi, int wrap);
float pn_step_float(float v, const PnAction *a, float step, float lo, float hi);

/* a list: the next row from sel, d (-1 up, +1 down) at a time, round the ends, skipping rows ok() says no to
 * (headers, gaps). ok NULL: every row. Returns sel when no other row is ok */
int pn_list_move(int sel, int n, int d, int (*ok)(int row, void *ud), void *ud);

/* ---- where the app was: its page, and the row and column on each page, kept for the next start */
#define PN_PAGES 24
typedef struct {
    int page;
    int row[PN_PAGES], col[PN_PAGES];
} PnPlace;
void pn_place_init(PnPlace *pl);
/* in the app's own settings file: pn_place_write puts "place.page=3", "place.row.3=5", "place.col.3=1" lines
 * (only those not 0); pn_place_line reads one such line back (1: it was one, 0: another of the app's lines) */
void pn_place_write(const PnPlace *pl, FILE *f);
int pn_place_line(PnPlace *pl, const char *line);
/* or a file of its own (written whole, then renamed over the old one); 0 when it worked */
int pn_place_save(const PnPlace *pl, const char *path);
int pn_place_load(PnPlace *pl, const char *path); /* missing: pl left as it was, -1 */
/* page, row and column brought inside the app's: n pages, rows_on(page) rows, cols_on(page) columns (NULL: 1) */
void pn_place_clamp(PnPlace *pl, int npages, int (*rows_on)(int page), int (*cols_on)(int page));

/* the footer's hint, for the apps' help lines */
#define PN_HINT "dpad move  X/B change  hold L2 fine  Y dice"
