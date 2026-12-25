/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A lane of steps set by hand (part of brickio, from 0.10.0): which of its steps play, and what each one does
 * differently (its locks). HI5's and Columbia Street's step sequencers made general; `stepedit` is the pop-up that
 * edits it.
 *
 * A lane is plain memory with no pointers: copy it, compare it (zero it first), keep it in a song or a scene, swap it
 * under the app's own lock. Everything here is safe on the audio thread, but for the text of a lane.
 *
 * `own` 0: the lane is the app's Euclidean pattern (or whatever the app makes), and `on` only shows it. 1: its steps
 * are the player's. A lane of zeros is therefore the app as it was: old saves load as they were.
 *
 * A lock is a small number a step has for something the app names: its chance, its pitch, a pad. 0 is always "as the
 * lane is set". What the numbers mean is the app's, but for a condition (SQ_COND_*), the same in every app. */
#pragma once
#include <stdint.h>

#define SQ_STEPS 32
#define SQ_LOCKS 8

typedef struct {
    uint32_t on;                         /* bit i: step i plays (bits past len are kept, for when it's longer again) */
    int8_t lock[SQ_STEPS][SQ_LOCKS];     /* 0: none */
    uint8_t len;                         /* 1 .. SQ_STEPS */
    uint8_t own;                         /* 1: set by hand */
    uint8_t off;                         /* 1: the lane is switched off (shown dim) */
    uint8_t spare;
} SqLane;

int sq_hit(const SqLane *l, int step);   /* does it play (step: any, it goes round) */
int sq_hits(const SqLane *l);            /* how many of its steps play */
int sq_locked(const SqLane *l, int i);   /* step i has a lock */
void sq_set(SqLane *l, int i, int on);   /* a step taken out loses its locks */
void sq_clear_locks(SqLane *l, int i);   /* i -1: every step's */
void sq_even(SqLane *l, int hits);       /* the pattern: hits spread evenly, from step 1 (own, locks: left) */
void sq_turn(SqLane *l, int dir);        /* the steps and their locks, one place round */
/* new steps: about as many as there were, more likely on the beats. rnd: 0 .. 1, below 1 */
void sq_dice(SqLane *l, float (*rnd)(void *ud), void *ud);

/* a condition: which times round a step plays */
enum { SQ_COND_NONE, SQ_COND_1OF2, SQ_COND_2OF2, SQ_COND_1OF3, SQ_COND_2OF3, SQ_COND_3OF3, SQ_COND_1OF4, SQ_COND_2OF4,
       SQ_COND_3OF4, SQ_COND_4OF4, SQ_COND_FIRST, SQ_COND_NOTFIRST, SQ_NCOND };
int sq_cond(int cond, long pass);        /* does it play on this pass (0: the first since the start) */
const char *sq_cond_name(int cond);      /* "1:2", "FIRST", "NOT 1ST"; "" for none */

/* A lane as a line of text, for a settings file: "own on(hex) step:lock,lock,.. step:.." (len is the app's to keep, or
 * not). sq_write: its length, 0 when it doesn't fit; SQ_TEXT always does. sq_read: 0 for a line that isn't one (the
 * lane is then left as it was); len and off are left alone; a number out of range is brought in */
#define SQ_TEXT 1500
int sq_write(const SqLane *l, char *buf, int n);
int sq_read(SqLane *l, const char *s);
