/* SPDX-License-Identifier: GPL-3.0-or-later */
/* TrimFX engine: a four-module stereo FX chain at 48 kHz.
 *
 *   in -> TONE (mastering / tonal shaping) -> MOD -> DELAY -> REVERB -> out
 *
 * (MOD, DELAY and REVERB can be put in any order; TONE always comes first.)
 * Every module has several algorithms, eight parameters per algorithm
 * (0..1 each, each algorithm keeps its own), a mix that goes to 100 % wet
 * (no dry at all: for an FX send / return), and a bypass. DELAY and REVERB
 * bypass with trails: their input closes and what is ringing rings out.
 *
 * Parameters come in as a whole Patch each block (the UI thread publishes
 * one with the sticks' movement already applied); the engine glides them. */
#pragma once
#include <math.h>
#include <stdint.h>

enum { M_TONE, M_MOD, M_DELAY, M_VERB, NMOD };
#define NPARAM 16  /* 0-7 on the board (0-3 on the sticks), 8-15 on the DEEP page */
#define NBOARD 8
#define MAXALGO 12
#define NORDER 6

typedef struct {
    int algo;
    int bypass;
    float mix;                    /* the module's level: 0 silent .. 1 unity. No dry: only its wet goes on */
    float p[MAXALGO][NPARAM];     /* each algorithm's own settings, 0..1 */
} ModState;

typedef struct {
    ModState m[NMOD];
    float in_db, out_db;          /* -24..+24 */
    float dry;                    /* the dry input added at the very end, 0..1 (0 for an FX send) */
    float loop;                   /* LOOP: how much of what the effects make goes round into TONE again, 0..1 */
    float bpm;                    /* tempo for the rhythmic delay, 40..240 */
    int order;                    /* 0..NORDER-1: the order of MOD, DELAY, REVERB */
    int route;                    /* ROUTE_SERIES or ROUTE_SEND: what MOD, DELAY and REVERB hear */
    int freeze_dly, freeze_verb;  /* hold the delay's / reverb's contents, input closed */
    /* not a setting (never saved): where a MIDI clock being followed is at this block's start, in 16th
     * notes (brickio's mcbeat), or -1 while none leads. Tempo-synced LFOs and repeats then sit on its beat */
    double pos16;
    float cut;                    /* nor this: the input (and DRY) held shut, 0 open .. 1 shut (a DROP) */
} Patch;

/* ROUTE_SERIES: each module hears only the wet of the one before it (TONE's, for the first).
 * ROUTE_SEND: each hears the signal from TONE plus every wet before it, and adds its own; at the
 * end the signal from TONE is taken away again, so only the effects come out. Either way a module
 * has no dry of its own: the dry is MASTER > DRY only. With MOD, DELAY and REVERB all bypassed,
 * TONE's own sound comes out (or, TONE bypassed too, the input) */
enum { ROUTE_SERIES, ROUTE_SEND, NROUTE };
const char *eng_route_name(int route);       /* "SERIES" */

/* what the UI shows about each module and algorithm */
typedef struct {
    const char *name;                       /* "TONE" */
    int nalgo;
    const char *algo[MAXALGO];              /* "LONDON" */
    const char *blurb[MAXALGO];             /* one line about the algorithm */
    const char *pname[MAXALGO][NPARAM];     /* "" = unused */
    float pdef[MAXALGO][NPARAM];
    float mixdef;
    /* the value as text, e.g. "2.4 s" */
    void (*fmt)(int algo, int p, float v, const Patch *pt, char *out, int n);
} ModInfo;

extern const ModInfo tone_info, modu_info, delay_info, verb_info;
const ModInfo *eng_info(int mod);
const char *eng_order_name(int order);      /* "MOD>DLY>VERB" */
void eng_order(int order, int out[3]);      /* the three modules after TONE */

/* stepped parameters: a 0..1 value as one of n steps */
static inline int pstep(float v, int n)
{
    int i = (int)(v * (float)n);
    return i < 0 ? 0 : i >= n ? n - 1 : i;
}

/* tempo sync for a rate: FREE (the free rate), or one cycle per bar / note value */
#define NSYNC 10
static const float SYNC_BEATS[NSYNC] = {0.f, 16.f, 8.f, 4.f, 2.f, 1.f, 0.5f, 0.25f, 2.f / 3.f, 1.f / 3.f}; /* beats a cycle */
static inline float sync_hz(float raw, float bpm, float free_hz)
{
    int s = pstep(raw, NSYNC);
    return s ? (bpm > 1.f ? bpm : 120.f) / 60.f / SYNC_BEATS[s] : free_hz;
}
/* where a tempo-synced cycle is on a followed clock's beat at the block's start: 0..1, 0 on the downbeat
 * (the clock's START puts it there). -1: FREE, or no clock leads (the LFO runs on from where it was) */
static inline float sync_phase(float raw, const Patch *pt)
{
    int s = pstep(raw, NSYNC);
    if (!s || pt->pos16 < 0.0) return -1.f;
    double c = pt->pos16 / (4.0 * SYNC_BEATS[s]);
    return (float)(c - floor(c));
}
/* the same for a cycle of `quarters` quarter notes (a rhythmic delay's step) */
static inline float clock_phase(double quarters, const Patch *pt)
{
    if (pt->pos16 < 0.0 || quarters <= 0.0) return -1.f;
    double c = pt->pos16 / (4.0 * quarters);
    return (float)(c - floor(c));
}
static inline const char *sync_name(float v)
{
    static const char *const N[NSYNC] = {"FREE", "4 BARS", "2 BARS", "1 BAR", "1/2", "1/4", "1/8", "1/16", "1/4 T", "1/8 T"};
    return N[pstep(v, NSYNC)];
}

void patch_default(Patch *p);
/* a factory preset: 0..NFACTORY-1 */
#define NFACTORY 8
const char *patch_factory(Patch *p, int i);

typedef struct Engine Engine;
Engine *engine_new(void);
void engine_free(Engine *e);
/* a helper thread makes new algorithms ready (clears their memory) off the audio thread; the
 * app turns it on, the tests leave it off (deterministic) */
int engine_set_async(Engine *e, int on);
/* how many algorithm changes cleared their memory on the audio thread (0 with the helper on) */
unsigned engine_audio_clears(const Engine *e);
void engine_reset(Engine *e);
/* n frames of interleaved stereo in, out (may be the same) */
void engine_process(Engine *e, const Patch *p, const float *in, float *out, int n);
/* Routing (a multichannel interface): the modules in ORDER (TONE first). Each hears the module before it
 * (from_prev; the first, the main input) or an input of its own (in[m]), and goes on to the next (EDEST_NEXT:
 * only if the next takes it, else into the main mix; the last, into the main mix), into the main mix
 * (EDEST_MAIN) or out on its own (EDEST_OWN: out[m]; NULL, the interface hasn't it: into the main mix; keep: into
 * the main mix as well).
 * mono_out: its output summed to mono (a mono input feeds both sides: MISO, stereo out, by default).
 * MASTER's IN, OUT, DRY and the safety limiter work on the main lane and on each module's own; a bypassed
 * module passes its input on. ROUTE (SEND) applies to the plain chain only (engine_process). All buffers
 * interleaved stereo, n frames; NULL in: silence; NULL main_out: made and thrown away */
enum { EDEST_NEXT, EDEST_MAIN, EDEST_OWN };
typedef struct {
    int from_prev[NMOD];
    int dest[NMOD];
    int mono_out[NMOD];
    int keep[NMOD]; /* EDEST_OWN: in the main mix too */
} EngRoute;
void eng_route_chain(EngRoute *rt);          /* every module from the one before, on to the next: the chain */
void eng_route_split(EngRoute *rt);          /* every module from its own input, out on its own: PER EFFECT */
int eng_route_is_chain(const EngRoute *rt);
void engine_process_routed(Engine *e, const Patch *p, const EngRoute *rt, const float *main_in, float *main_out,
                           const float *const in[NMOD], float *const out[NMOD], int n);
/* PER EFFECT: the four side by side (eng_route_split), with no main input or output */
void engine_process_split(Engine *e, const Patch *p, const float *const in[NMOD], float *const out[NMOD], int n);

typedef struct {
    float in_pk[2], out_pk[2];     /* peaks since the last read, linear */
    float mod_pk[NMOD];            /* each module's output */
    float gr_db;                   /* TONE's gain reduction */
    int algo_now[NMOD];
    /* each module's input and output under routing (engine_process_routed), linear, the louder side */
    float lane_in_pk[NMOD], lane_out_pk[NMOD];
} EngMeters;
/* read (and reset) the meters: from the UI thread, lock-free (approximate) */
void engine_meters(Engine *e, EngMeters *m);

/* for the log: the levels since the last read (and reset), apart from the meters */
typedef struct {
    float in_pk;                   /* the input, linear (1 = full scale) */
    float mod_pk[NMOD];            /* each module's output */
    float pre_lim;                 /* what went into the safety limiter */
    unsigned lim_hits;             /* times the limiter cut in (each one can be heard as a click) */
    float lim_min;                 /* its deepest cut, linear gain */
} EngLevels;
void engine_levels(Engine *e, EngLevels *lv);
