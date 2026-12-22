/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The routing page (part of brickio, 0.7.4): on a multichannel interface, what each of the app's lanes hears and
 * where it goes, the same page in every app. TrimFX's ROUTING page made general.
 *
 * A lane is whatever the app routes: TrimFX's four modules, Hi5's voices, Conduit's tracks, Columbia Street's
 * breaks, Jaffedrone's strings. The app names them and says what each can do (UAR_LANE_*); for each lane the
 * routing keeps:
 *   IN    OFF            nothing (UAR_LANE_IN_OFF)
 *         FROM <before>  what the lane before it in the signal order made (UAR_LANE_CHAIN; the first: MAIN IN)
 *         MAIN IN        the pair chosen in the audio pop-up (IN CH)
 *         IN 1-2 .. 7-8  an input pair, or one input channel, IN 1 .. IN 8 (UAR_LANE_INPUT)
 *   MONO  for a one-channel input: STEREO OUT (MISO, the default: the channel feeds both sides and the lane's
 *         stereo comes out) or MONO OUT (its output summed to mono)
 *   OUT   ON TO <next>   on to the next lane (UAR_LANE_CHAIN): only if that one takes it (FROM), else and after
 *                        the last, into the main mix
 *         MAIN OUT       into the main mix, out on the pair chosen in the audio pop-up (OUT CH)
 *         OUT 1-2 .. 8   an output pair, or one output channel, of its own
 *   KEEP  a lane on an output of its own stays in the main mix too (YES) or leaves it (NO)
 * An input the interface hasn't is silence and its row says NOT ON THIS INTERFACE; an output it hasn't goes into
 * the main mix (NOT HERE: INTO MAIN). A pair with only its first channel on the interface is that channel, mono
 * (both sides in, (L + R) / 2 out). Nothing is written past the interface's channels.
 *
 * Four parts, each usable alone:
 *   - the routing (UarRouting) and its presets, kept in a file of the app's (routing.txt);
 *   - the plan (uar_resolve): the routing made concrete for the interface of the moment, for the audio thread;
 *   - the hand-over (UarBox, UarFollow): the main thread publishes, the audio thread follows with a 10 ms dip
 *     around a change; no locks, no allocation;
 *   - the page (UarPage): drawn and driven like the audio pop-up (UapDraw, UAP_* buttons), and a row for the
 *     pop-up that shows the preset and opens the page.
 * The page and the file are the main thread's; the plan, uar_take and uar_put are safe on the audio thread. */
#pragma once
#include <stdatomic.h>

#include "uapanel.h"

#define UAR_MAX_LANES 16
#define UAR_MAXCH 8 /* the channels a routing names, each way: four pairs, eight single channels */

/* a lane's input */
enum {
    UAR_IN_OFF,
    UAR_IN_PREV,
    UAR_IN_MAIN,
    UAR_IN_PAIR,                            /* + 0 .. 3: 1-2 .. 7-8 */
    UAR_IN_CH = UAR_IN_PAIR + UAR_MAXCH / 2, /* + 0 .. 7: 1 .. 8 */
    UAR_NIN = UAR_IN_CH + UAR_MAXCH
};
/* a lane's output */
enum {
    UAR_OUT_NEXT,
    UAR_OUT_MAIN,
    UAR_OUT_PAIR,                              /* + 0 .. 3 */
    UAR_OUT_CH = UAR_OUT_PAIR + UAR_MAXCH / 2, /* + 0 .. 7 */
    UAR_NOUT = UAR_OUT_CH + UAR_MAXCH
};

typedef struct {
    unsigned char in, out; /* UAR_IN_*, UAR_OUT_* */
    unsigned char mono;    /* a one-channel input: its output summed to mono (0: stereo out, MISO) */
    unsigned char keep;    /* on an output of its own: in the main mix too */
} UarLane;
typedef struct {
    UarLane l[UAR_MAX_LANES];
} UarRouting;

/* what a lane can do */
#define UAR_LANE_INPUT 1u  /* it takes an input: MAIN IN, a pair, a channel */
#define UAR_LANE_IN_OFF 2u /* ... or none */
#define UAR_LANE_CHAIN 4u  /* it can hear the lane before it, and go on to the next */
#define UAR_LANE_MIXED 8u  /* its sound is always in the main mix as well (a stem the app copies out of a mix it
                            * makes itself): on an output of its own it stays in the mix, and IN MAIN MIX isn't shown */
typedef struct {
    const char *name; /* "TONE", "BREAK 1", "KICK" (upper case, short) */
    unsigned flags;
} UarLaneInfo;

/* "IN 3-4", "IN 5", "OUT 7-8", "MAIN", "OFF" ...: a short name of a choice */
const char *uar_in_name(int in);
const char *uar_out_name(int out);
/* a choice on an interface of ch channels: its first channel and how many (2: a pair, 1: one channel); 0 when it
 * isn't a channel choice or isn't there (a pair with its first channel only: 1) */
int uar_in_chans(int in, int ch, int *c0);
int uar_out_chans(int out, int ch, int *c0);

/* ---------------------------------------------------------------- presets */
/* A preset sets every lane (the page then keeps each lane to what it can do). Built in, for n lanes:
 *   uar_fill_chain     every lane FROM the one before, ON TO the next (an effect chain)
 *   uar_fill_parallel  every lane from MAIN IN, into the main mix (side by side)
 *   uar_fill_mix       every lane into the main mix, inputs as they were (the stereo app, as before)
 *   uar_fill_pairs     lane m in and out on pair m + 1 (TrimFX's PER EFFECT, Conduit's STEREO TRACKS); leaves
 *                      the mix
 *   uar_fill_stems     lane m out on channel 3 + m alone, mono, and in the mix too (Hi5's and Jaffedrone's
 *                      layouts, Columbia Street's default); inputs as they were */
typedef struct {
    const char *name;
    void (*fill)(UarRouting *r, int n);
} UarPreset;
void uar_fill_chain(UarRouting *r, int n);
void uar_fill_parallel(UarRouting *r, int n);
void uar_fill_mix(UarRouting *r, int n);
void uar_fill_pairs(UarRouting *r, int n);
void uar_fill_stems(UarRouting *r, int n);

/* ---------------------------------------------------------------- the plan */
enum { UAR_SRC_SILENT, UAR_SRC_PREV, UAR_SRC_CH };
typedef struct {
    signed char src;          /* UAR_SRC_*: silence, what the lane before made, or channels of the input */
    signed char in_c, in_n;   /* UAR_SRC_CH: the first channel, and 1 (mono, to both sides) or 2 */
    signed char own_c, own_n; /* its own output: the first channel and 1 or 2; own_n 0: none */
    unsigned char to_next;    /* on to the next lane (and not into the mix) */
    unsigned char to_mix;     /* into the main mix */
    unsigned char mono;       /* its output summed to mono */
    unsigned char in_missing, out_missing; /* chosen, but not on this interface */
} UarLanePlan;
typedef struct {
    int n;                            /* lanes */
    signed char order[UAR_MAX_LANES]; /* the lanes in signal order */
    UarLanePlan l[UAR_MAX_LANES];     /* by lane (not by position) */
    signed char main_in_c, main_in_n; /* the main input: first channel, 1 or 2 (main_in_n 0: no input) */
    signed char main_out_c, main_out_n;
    int any_own;                      /* any lane on an output of its own: the app renders its lanes apart */
    int any_input;                    /* any lane with an input of its own (not MAIN, not FROM) */
} UarPlan;
/* The routing on an interface of in_ch / out_ch channels (in_ch 0: no input), with the pop-up's pairs (0 is 1-2;
 * UaStatus in_pair / out_pair; one the interface hasn't: 1-2) and the lanes in order (NULL: as listed). A few
 * comparisons a lane: call it each callback (the counts change when an interface is swapped) */
void uar_resolve(UarPlan *p, const UarRouting *r, int n, const int *order, int in_ch, int out_ch, int in_pair,
                 int out_pair);
/* is it the plain chain: every lane FROM and ON TO (the app's own stereo path may apply) */
int uar_is_chain(const UarRouting *r, int n);

/* The audio thread's copies. uar_take: c0 .. c0 + nch - 1 of in (in_ch interleaved) as stereo st (one channel to
 * both sides); 0, and st untouched, when there's nothing (in NULL, nch 0, past in_ch). uar_put: stereo st added
 * onto out (out_ch interleaved): a pair, or one channel as (L + R) / 2; never past out_ch */
int uar_take(const float *in, int in_ch, int c0, int nch, float *st, int frames);
void uar_put(float *out, int out_ch, int c0, int nch, const float *st, int frames);
/* a lane's input by its plan (UAR_SRC_CH), the main input, the main output */
int uar_take_lane(const UarPlan *p, int lane, const float *in, int in_ch, float *st, int frames);
int uar_take_main(const UarPlan *p, const float *in, int in_ch, float *st, int frames);
void uar_put_lane(const UarPlan *p, int lane, float *out, int out_ch, const float *st, int frames);
void uar_put_main(const UarPlan *p, float *out, int out_ch, const float *st, int frames);

/* ---------------------------------------------------------------- the hand-over */
/* The main thread publishes the routing (after every change, and once at the start); the audio thread takes a
 * whole copy (a sequence count over per-lane atomic words: never half of one, never a lock) */
typedef struct {
    atomic_uint seq; /* even: steady; 0: never published */
    atomic_uint w[UAR_MAX_LANES];
} UarBox;
void uar_box_publish(UarBox *b, const UarRouting *r);
int uar_box_take(UarBox *b, UarRouting *into); /* 1: a whole copy taken */

/* The audio thread follows the box: a change dips the sound out over 10 ms, changes while silent and comes back
 * over 10 ms. Each callback: uar_follow, then route by f->cur, with the gain going from *g0 to *g1 over the block
 * (both 1 when steady). Zero it to start (static storage) */
typedef struct {
    UarRouting cur, want;
    float gain;
    int have;
} UarFollow;
void uar_follow(UarFollow *f, UarBox *b, int frames, int rate, float *g0, float *g1);

/* ---------------------------------------------------------------- the page */
typedef struct {
    int in_ch, out_ch;     /* the interface's channels now (0: none) */
    int in_pair, out_pair; /* the pop-up's IN CH / OUT CH (0 is 1-2) */
} UarChannels;
typedef struct UarPage {
    const char *title;           /* "ROUTING" */
    const char *app_name;        /* in the title, as the pop-up's: "ROUTING  -  TrimFX" (NULL: none) */
    const UarLaneInfo *lanes;    /* n of them */
    int n;
    UarRouting *r;               /* the app's, changed in place */
    const UarPreset *presets;    /* the PRESET row's (npresets 0: no PRESET row) */
    int npresets;
    void (*order)(int *order, void *ud);          /* the lanes in signal order (NULL: as listed) */
    void (*channels)(UarChannels *c, void *ud);   /* the interface now (ua_status); NULL: 8 each way */
    void (*changed)(void *ud);                    /* after every change: publish (uar_box_publish), save */
    void (*note)(int lane, char *buf, int n, void *ud); /* after a lane's name ("(OFF)"), or NULL */
    const char *footer;          /* a line of the app's over the hint, or NULL */
    void *ud;
    /* the page's own */
    int open_, sel;
} UarPage;
/* every lane kept to what it can do (after a preset, a load, or the app's own change) */
void uar_page_fix(UarPage *p);
/* the preset the routing is (-1: none, CUSTOM), and applying one (then fix, changed) */
int uar_page_which(const UarPage *p);
void uar_page_apply(UarPage *p, int k);
const char *uar_page_preset_name(const UarPage *p); /* or "CUSTOM" */

void uar_page_open(UarPage *p, int on);
int uar_page_is_open(const UarPage *p);
/* while open, every button is the page's (1): up / down a row, left / right (Y / X) change it, A steps it on,
 * B closes. MENU is the app's (it opens the audio pop-up over the page) */
int uar_page_button(UarPage *p, int b);
/* the box, centred in the area, as the audio pop-up's */
void uar_page_draw(UarPage *p, const UapDraw *d, int x, int y, int w, int h);

/* The audio pop-up's row for it: the preset ("CHAIN  (A: open)"), left / right step the presets, A closes the
 * pop-up and opens the page. ud: the UarPage.
 *   static const UapRow rows[] = {{"ROUTING", uar_row_value, uar_row_adjust, uar_row_press, &page}}; */
void uar_row_value(char *buf, int n, void *page);
void uar_row_adjust(int dir, void *page);
void uar_row_press(void *page);

/* ---------------------------------------------------------------- the file */
/* One line a lane, by its name: "TONE=in:prev out:next", "BREAK 1=in:off out:3 keep", "MOD=in:5 out:main mono".
 * TrimFX's first routing.txt ("TONE=0,1,0") is read too. Load: lanes not in the file, or not there, keep what
 * they had; then fixed. 0 when the file can't be opened */
int uar_save(const UarPage *p, const char *path);
int uar_load(UarPage *p, const char *path);
