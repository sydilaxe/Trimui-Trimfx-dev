/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The step editor (part of brickio, from 0.10.0): a pop-up over the page where every lane's steps are set by hand,
 * the same in every app. HI5's and Columbia Street's step pop-ups made general, on padnav's buttons and with every
 * lane on one page.
 *
 * There is no mode to switch first. A lane shows the pattern it plays (dim while it is the app's Euclidean one); the
 * first step changed makes its steps the player's, the rest of the beat as it was. L2 + A makes it even again.
 *
 *   D-pad            the lanes (up / down) and their steps
 *   A                the step on / off (a lane that's switched off: on)
 *   X / B            the chosen lock of the step, up / down (a step that's off is set)
 *   SELECT           the next lock (chance, pitch ...: the app's)
 *   Y                the dice: new steps on the lane
 *   R1               tap a step in as it plays: the nearest to what is heard
 *   hold L1          erase the steps as they pass
 *   L2 + left/right  the lane turned a step         L2 + up/down   longer / shorter
 *   L2 + A           an even (Euclidean) pattern again, or steps
 *   L2 + Y           the step's locks cleared
 *   L2 + L1 / R1     the step's locks copied / pasted (pasted again on the same step: on every step of the lane)
 * START, MENU and closing it are the app's.
 *
 * The app gives its lanes as SqLane (stepseq.h), either the ones it plays or a copy it fills before each use and
 * takes back in `changed`. Main thread only; it draws with the audio pop-up's UapDraw. No allocation. */
#pragma once
#include "padnav.h"
#include "stepseq.h"
#include "uapanel.h"

#define STE_LANES 8

/* a lock the app has: 0 is none, X goes toward hi, B toward lo. Its number is kept in lock[step][slot] */
typedef struct {
    const char *name;                       /* "CHANCE" (upper case, 8 letters at most) */
    int slot, lo, hi;                       /* lo <= 0 <= hi, within -127 .. 127 */
    void (*text)(int v, char *buf, int n);  /* v (never 0) in 4 characters or so: "80%", "+7", "x3" */
} SteLock;

typedef struct {
    const char *name;     /* "A", "KICK" */
    unsigned rgb;
    const SteLock *locks; /* n of them (0: the lane has none) */
    int nlocks;
} SteLane;

enum { STE_STEP, STE_LEN, STE_EVEN, STE_ON }; /* what changed */

typedef struct {
    const char *title;    /* "STEPS" */
    const char *close;    /* how it closes, for the hint: "START+Y" */
    const SteLane *info;  /* n lanes */
    SqLane *lane;
    int n, max_len;       /* the longest a lane can be */
    /* the app's own names for three buttons, for the hints and messages (NULL: "B", "L2", "Y"), where it passes others
     * as PN_B, as PN_L2 held, and as PN_Y (then one pressed with `hold`: "SELECT") */
    const char *down, *hold, *dice;
    /* a lane has changed (its steps or locks, its length, own, or off): take it into the engine, save.
     * STE_EVEN: own is now 0, and `on` still has the steps that were: the app sets it to its own pattern of as many */
    void (*changed)(int lane, int what, void *ud);
    /* what is heard now, in the lane's steps since the downbeat (3.5: half way through its fourth); below 0: stopped */
    double (*now)(int lane, void *ud);
    void (*note)(int lane, char *buf, int n, void *ud); /* a few letters under the lane's name ("1/16"), or NULL */
    void (*say)(const char *s, void *ud);               /* the app's toast */
    float (*rnd)(void *ud);                             /* 0 .. 1 */
    void *ud;
    /* its own */
    int open_, sel, step, lk;
    int8_t clip[SQ_LOCKS];
    int clip_ok, pasted; /* the step just pasted on + 1 */
    int erasing;
} StepEdit;

void ste_open(StepEdit *e, int lane); /* on that lane */
void ste_close(StepEdit *e);
int ste_is_open(const StepEdit *e);
/* a button (PN_*) pressed, or repeating while held (repeat 1); mods: PN_BIT of what is held with it. 1: used */
int ste_button(StepEdit *e, int b, unsigned mods, int repeat);
/* every frame while it's open; l1: L1 is held (it erases what passes, if it was pressed for that) */
void ste_tick(StepEdit *e, int l1);
/* centred in the area; l2: L2 is held (the hint shows what it does) */
void ste_draw(StepEdit *e, const UapDraw *d, int x, int y, int w, int h, int l2);
/* the chosen lock and the step, for the app's help: "A, STEP 5: CHANCE 80%" */
void ste_where(const StepEdit *e, char *buf, int n);
