/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Movement without hands: three modulators and the morph.
 *
 * A modulator is an LFO (six shapes, random steps or a drift), a looping eight-step pattern, or a follower of the
 * input's level. Each moves up to two targets: any parameter or LEVEL in the chain, or the MORPH. The morph blends the
 * board (A) into another preset (B): what turns glides across; algorithms, footswitches and the order change over half
 * way (an algorithm only one side uses keeps that side's settings).
 *
 * The UI thread publishes a Sound; the audio thread runs motion_step and motion_render once a block, so the movement
 * keeps its time whatever the screen does. Synced rates sit on a followed MIDI clock's beat. No allocation, no locks. */
#pragma once
#include "engine.h"

/* what a stick axis or a modulator moves: param -1 is LEVEL; mod -1 nothing; mod TGT_MORPH the morph;
 * TGT_LOOP LOOP */
typedef struct { int mod, param; float depth; } Target;
#define TGT_MORPH NMOD
#define TGT_LOOP (NMOD + 1)
/* the targets in a row, to step through: NONE, MORPH, LOOP, then per module LEVEL, P1..P16 */
#define NTARGET (3 + NMOD * (1 + NPARAM))
Target target_of(int i);
int index_of(Target t);
int target_ok(Target t);
float *target_ptr(Patch *p, Target t); /* in p's running algorithm; NULL: NONE, MORPH */

enum { SH_SINE, SH_TRIANGLE, SH_RISE, SH_FALL, SH_SQUARE, SH_RANDOM, SH_DRIFT, SH_PATTERN, SH_FOLLOW, NSHAPE };
extern const char *const SHAPE_NAME[NSHAPE];
#define NMOTION 3
#define NRATE 17
typedef struct {
    int shape, rate;  /* rate: 0-8 synced (4 bars .. 1/8 T), 9-16 free (0.05 .. 8 Hz); FOLLOW: how fast it lets go */
    unsigned seed;    /* RANDOM's, DRIFT's and PATTERN's numbers */
    Target to[2];
} Motion;
void rate_name(const Motion *m, char *o, int n);
void motion_default(Motion m[NMOTION]);

typedef struct {
    Patch a, b;       /* the board, and what the morph goes to */
    int has_b;
    float morph;      /* 0 A .. 1 B */
    Motion mo[NMOTION];
} Sound;

typedef struct {
    double pos[NMOTION];  /* cycles since the start */
    float out[NMOTION];   /* -1..1; FOLLOW 0..1 */
    float env[NMOTION];
} MotionState;

/* a modulator's shape at pos cycles, -1..1 (FOLLOW: 0) */
float motion_shape(const Motion *m, double pos);
/* on by n frames; in: ch interleaved channels, for FOLLOW (NULL: silence) */
void motion_step(MotionState *st, const Sound *s, const float *in, int ch, int n);
/* the patch to play now, with the modulators at v. Returns the morph as moved */
float motion_render(Patch *out, const Sound *s, const float v[NMOTION]);
