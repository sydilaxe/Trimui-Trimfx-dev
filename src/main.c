/* SPDX-License-Identifier: GPL-3.0-or-later */
/* TrimFX: a four-module FX chain for the TrimUI Brick Pro (and Brick), for
 * an FX send: audio comes in from a USB interface, goes through
 *
 *     TONE -> MOD -> DELAY -> REVERB
 *
 * and back out, all wet if you like. The two analog sticks play the
 * effects as two X/Y pads: in FOCUS mode they move the four PERFORM
 * parameters of the module on screen, in MATRIX mode each stick axis moves
 * up to two parameters anywhere in the chain. See README.md.
 *
 * Settings (env, in launch.sh): TFX_BUFFER, TFX_AUDIO=<output name part>,
 * TFX_INPUT=<capture name part>, TFX_LEDS=0, TFX_LOG=0|1|2, TFX_WINDOWED=1,
 * TFX_MIDI=<device glob> (default /dev/snd/midiC*D*), TFX_SCREEN_WAKE (set by mux_launch.sh), TFX_SHOT=<file.bmp> (desktop: run
 * a scripted tour and save screenshots, then quit). */
#define _GNU_SOURCE
#include <SDL2/SDL.h>
#include <errno.h>
#include <glob.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "brick_input.h"
#include "dsp.h"
#include "preset.h"
#include "gfx.h"
#include "mcbeat.h"
#include "safefile.h"
#include "mclockio.h"
#include "midi.h"
#include "usbaudio.h"
#include "uapanel.h"
#include "padnav.h"
#include "namepop.h"
#include "uaroute.h"
#include "https.h"
#include "update.h"
#include "perflog.h"
#include "ringleds.h"
#include "undo.h"
#include "wavrec.h"

#define W SCREEN_W
#define H SCREEN_H

static int env_int(const char *n, int def)
{
    const char *v = getenv(n);
    return v && *v ? atoi(v) : def;
}

/* ================================================================ the patch, shared with the audio thread */
/* the UI owns `base` (what is stored) and builds `sound` each frame: base and the board the morph goes to, both moved
 * by the sticks, with the modulators. It publishes that under a sequence lock; the audio thread copies it at the start
 * of each buffer and moves it on (motion.h). `live` is what the audio thread last made of it, for the screen */
static Patch base, live;
static Sound sound, pub;
static _Atomic float mo_now[NMOTION]; /* the modulators, from the audio thread */
static float morph_now;               /* ... and the morph as they move it */
static atomic_uint pub_seq;
static char patch_name[48] = "INIT";

static void publish(const Sound *p)
{
    unsigned a = atomic_load_explicit(&pub_seq, memory_order_relaxed);
    atomic_store_explicit(&pub_seq, a + 1, memory_order_relaxed); /* odd: writing */
    atomic_thread_fence(memory_order_release);                    /* ... seen before any of the copy is */
    memcpy(&pub, p, sizeof pub);
    atomic_store_explicit(&pub_seq, a + 2, memory_order_release);
}

/* 1 with the newest sound in *into; 0 (and *into as it was) if the UI was writing it: the last one stands */
static int take(Sound *into)
{
    static Sound t; /* (the audio thread only) */
    for (int tries = 0; tries < 3; tries++) {
        unsigned a = atomic_load_explicit(&pub_seq, memory_order_acquire);
        if (a & 1) continue;
        memcpy(&t, &pub, sizeof t);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&pub_seq, memory_order_relaxed) != a) continue;
        *into = t;
        return 1;
    }
    return 0;
}

/* ================================================================ sound */
/* The devices, the input's cushion, the threads, the buffer and the watchdog are lib/brickio's
 * usbaudio (shared with the other TrimUI apps); here only what TrimFX makes of the sound. */
static Engine *eng;

/* ROUTING (MASTER > ROUTE opens its page: brickio's routing page, lib/brickio/uaroute.h; kept in routing.txt, for
 * the device, not the preset): what each module hears and where it goes, on a multichannel interface. The modules
 * in ORDER (TONE first); for each IN (FROM the one before, MAIN IN, a pair, one channel), MONO IN (a one-channel
 * input: STEREO OUT (MISO, the default) or MONO OUT), OUT (ON TO the next, MAIN OUT, a pair, one channel) and, on an
 * output of its own, IN MAIN MIX (YES: out on its own and in the main mix too). A module that's off passes what it
 * hears straight on. An input the interface hasn't is silence; an output it hasn't goes into the main mix. The
 * presets: CHAIN (the default: every module FROM and ON TO, ROUTE's SERIES / SEND), PER EFFECT (module m: in and
 * out on pair m + 1), PARALLEL (every module from the main input, into the main mix) */
enum { RP_CHAIN, RP_PER_EFFECT, RP_PARALLEL, NRP };
static UarRouting routing;                 /* the UI's */
static UarBox rt_box;                      /* ... handed to the audio thread */
static atomic_int mc_in_pair, mc_out_pair; /* the main pairs chosen in the audio pop-up (from ua_status) */
static int mc_tour_ch = -1;                /* the screenshot tour: an interface's channel count, both ways */
static UarLaneInfo rt_lanes[NMOD];         /* the modules (their names from eng_info, at the start) */
static const UarPreset RT_PRESETS[NRP] = {{"CHAIN", uar_fill_chain}, {"PER EFFECT", uar_fill_pairs}, {"PARALLEL", uar_fill_parallel}};
static void rt_order(int *o, void *ud);
static void rt_channels(UarChannels *c, void *ud);
static void rt_changed(void *ud);
static void rt_note(int lane, char *b, int n, void *ud);
static UarPage rpage = {"ROUTING", "TrimFX", rt_lanes, NMOD, &routing, RT_PRESETS, NRP, rt_order, rt_channels, rt_changed, rt_note,
                        "A module that's off passes its input on. SERIES/SEND: CHAIN only", NULL, 0, 0};
static int route_which(void) { return uar_page_which(&rpage); }
/* the routing, made concrete for the interface now, as the engine takes it */
static void route_eng(const UarRouting *r, const UarPlan *pl, EngRoute *er)
{
    for (int m = 0; m < NMOD; m++) {
        er->from_prev[m] = r->l[m].in == UAR_IN_PREV;
        er->dest[m] = r->l[m].out == UAR_OUT_NEXT ? EDEST_NEXT : pl->l[m].own_n ? EDEST_OWN : EDEST_MAIN;
        er->mono_out[m] = pl->l[m].mono;
        er->keep[m] = pl->l[m].own_n && pl->l[m].to_mix;
    }
}

/* the audio thread: every channel of the interface in (in_ch, 0 with no input) and out (out_ch, zeroed),
 * routed as ROUTING says. in_ch / out_ch change when the interface does: read each call */
static void process_mc(const float *in, int in_ch, float *out, int out_ch, int frames, int have_input, void *ud)
{
    (void)ud;
    static Sound snd;
    static MotionState motion;
    static Patch p;
    static int have_p;
    static UarFollow fol;                          /* the routing: dips to 0 around a change */
    static float li[NMOD + 1][4096 * 2], lo[NMOD][4096 * 2];
    static float mon[4096 * 2];                    /* what the LEDs' meter and the log see: everything out, summed */
    static int16_t s16[4096 * 2]; /* a 16-bit copy for the LEDs' meter and the log's click check */
    if (frames > 4096) frames = 4096;
    if (out_ch < 1) return;
    uint64_t t0 = perf_audio_begin(frames);
    if (take(&snd)) have_p = 1;
    snd.a.pos16 = mcb_block(frames, 48000); /* a followed clock's beat at this block (-1: none, LFOs run free) */
    if (!have_input || in_ch < 1) in = NULL, in_ch = 0;
    if (have_p) {
        motion_step(&motion, &snd, in, in_ch, frames);
        motion_render(&p, &snd, motion.out);
        for (int k = 0; k < NMOTION; k++) atomic_store_explicit(&mo_now[k], motion.out[k], memory_order_relaxed);
    }
    float g0, gain;
    uar_follow(&fol, &rt_box, frames, 48000, &g0, &gain);
    int O[NMOD] = {M_TONE};
    eng_order(p.order, O + 1);
    UarPlan pl;
    uar_resolve(&pl, &fol.cur, NMOD, O, in_ch, out_ch, atomic_load_explicit(&mc_in_pair, memory_order_relaxed),
                atomic_load_explicit(&mc_out_pair, memory_order_relaxed));
    float *main_in = uar_take_main(&pl, in, in_ch, li[NMOD], frames) ? li[NMOD] : NULL;
    memset(mon, 0, sizeof(float) * 2 * (size_t)frames);
    if (!have_p) {
    } else if (uar_is_chain(&fol.cur, NMOD)) { /* the chain, with ROUTE's SERIES / SEND */
        if (!main_in) memset(li[NMOD], 0, sizeof(float) * 2 * (size_t)frames);
        engine_process(eng, &p, li[NMOD], mon, frames);
        uar_put_main(&pl, out, out_ch, mon, frames);
    } else {
        EngRoute er;
        route_eng(&fol.cur, &pl, &er);
        const float *lin[NMOD];
        float *lout[NMOD];
        for (int m = 0; m < NMOD; m++) {
            lin[m] = uar_take_lane(&pl, m, in, in_ch, li[m], frames) ? li[m] : NULL;
            lout[m] = pl.l[m].own_n ? lo[m] : NULL;
        }
        engine_process_routed(eng, &p, &er, main_in, mon, lin, lout, frames);
        uar_put_main(&pl, out, out_ch, mon, frames);
        for (int m = 0; m < NMOD; m++) {
            if (!lout[m]) continue;
            uar_put_lane(&pl, m, out, out_ch, lo[m], frames);
            for (int i = 0; i < 2 * frames; i++) mon[i] += lo[m][i];
        }
    }
    if (g0 < 1.f || gain < 1.f)
        for (int i = 0; i < frames; i++) {
            float g = g0 + (gain - g0) * (float)i / (float)frames;
            for (int c = 0; c < out_ch; c++) out[i * out_ch + c] *= g;
            mon[2 * i] *= g, mon[2 * i + 1] *= g;
        }
    for (int i = 0; i < 2 * frames; i++) {
        float v = mon[i];
        s16[i] = (int16_t)((v > 1.f ? 1.f : v < -1.f ? -1.f : v) * 32767.f);
    }
    ringleds_audio(s16, frames);
    wr_push(s16, frames, 48000, 0., 0.);
    perf_audio_output(s16, frames);
    perf_audio_end(t0);
}

static void audio_opened(int frames, const char *device) { perf_audio_open(48000, frames, device); }

/* MIDI wakes the main loop (an SDL event) so it acts at once, not at the next screen frame */
static Uint32 midi_wake_type;
static atomic_int midi_wake_pending;
static void midi_wake(void)
{
    if (!midi_wake_type || atomic_exchange(&midi_wake_pending, 1)) return;
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = midi_wake_type;
    SDL_PushEvent(&ev);
}

/* ================================================================ presets and state */
static char app_dir[512] = ".";
static int preset_slot = 0; /* 0..15 */

/* the sticks, the modulators and the morph, part of a preset (preset.h) */
static Target matrix[NAX][2];
static int stick_matrix = 0; /* 0 FOCUS, 1 MATRIX */
static int stick_latch = 0;  /* 0 SPRING (offsets), 1 LATCH (drag the setting) */
static Motion mo[NMOTION];
static float morph_at;       /* 0 the board .. 1 the morph's slot */
static int morph_to = -1;    /* that slot; -1 off */
static Patch board_b;        /* what is in it */
static char board_b_name[48];

/* v in 0..n-1, wrapping both ways */
static int wrap(int v, int n) { return ((v % n) + n) % n; }

/* the board as it is, as a preset, and a preset onto the board */
static void gather(Preset *p)
{
    memset(p, 0, sizeof *p);
    snprintf(p->name, sizeof p->name, "%s", patch_name);
    p->patch = base;
    memcpy(p->matrix, matrix, sizeof matrix);
    p->stick_matrix = stick_matrix, p->stick_latch = stick_latch;
    p->morph_to = morph_to, p->morph = morph_at;
    memcpy(p->mo, mo, sizeof mo);
}
static void morph_slot(int slot);
static void adopt(const Preset *p)
{
    snprintf(patch_name, sizeof patch_name, "%s", p->name);
    base = p->patch;
    memcpy(matrix, p->matrix, sizeof matrix);
    stick_matrix = p->stick_matrix, stick_latch = p->stick_latch;
    memcpy(mo, p->mo, sizeof mo);
    morph_at = p->morph;
    morph_slot(p->morph_to);
}
/* a factory preset onto the board: the sticks' mode stays */
static const char *adopt_factory(int k)
{
    Preset p;
    preset_default(&p);
    snprintf(p.name, sizeof p.name, "%s", patch_factory(&p.patch, k));
    p.stick_matrix = stick_matrix, p.stick_latch = stick_latch;
    adopt(&p);
    return patch_name;
}

static void slot_path(char *out, int n, int slot) { snprintf(out, n, "%s/presets/slot%02d.txt", app_dir, slot + 1); }
static void state_path(char *out, int n) { snprintf(out, n, "%s/state.txt", app_dir); }
static int save_state(void)
{
    char path[600];
    state_path(path, sizeof path);
    Preset p;
    gather(&p);
    int rc = preset_write(path, &p);
    if (rc) perf_log("SAVE", "couldn't write %s: is the card full, or read-only?", path);
    return rc;
}

/* what the morph goes to: slot 0-15 as it is on the card (or the factory preset an empty one plays), -1 nothing */
static void morph_slot(int slot)
{
    morph_to = slot;
    if (slot < 0) return;
    char path[600];
    slot_path(path, sizeof path, slot);
    Preset p;
    if (preset_read(path, &p) == 0) board_b = p.patch, snprintf(board_b_name, sizeof board_b_name, "%s", p.name);
    else snprintf(board_b_name, sizeof board_b_name, "%s", patch_factory(&board_b, slot % NFACTORY));
}

static SDL_Surface *surf;

/* ================================================================ the UI: one pane, a pedalboard */
/* Four pedals side by side (TONE, MOD, DELAY, REVERB) and a MASTER strip. Each pedal: an LCD
 * (the algorithm and the control being set), four PERFORM knobs (on the sticks), a LEVEL knob
 * and a footswitch. Everything else of the algorithm is on its DEEP pop-up (F1). Below: the selected pedal's two X/Y pads. Rarely used
 * things (devices, save / load, the stick matrix) are in overlays opened from MASTER. */
enum { COL_TONE, COL_MOD, COL_DELAY, COL_VERB, COL_MASTER, NCOL };
enum { R_ALGO, R_K1, R_K2, R_K3, R_K4, R_MIX, NPROW };
enum { MR_IN, MR_OUT, MR_DRY, MR_LOOP, MR_TEMPO, MR_ORDER, MR_ROUTE, MR_SLOT, MR_SETUP, MR_STICKS, NMROW };
#define MR_TOGS NMROW /* after the list: the sticks' three toggles, M L H (tog_sel picks one) */
enum { OV_NONE, OV_SETUP, OV_STICKS, OV_MOTION, OV_DEEP, OV_ROUTING, NOV };
/* the sound devices, buffer and latency test are on brickio's audio pop-up (hold MENU, or A on AUDIO) */
enum { SR_AUDIO, SR_SAVE, SR_LOAD, SR_FACTORY, SR_MIDI, SR_MIDIMAP, SR_CLOCK, SR_UPDATE, SR_LOG, SR_INIT, NSROW };
#define NXROW (3 + NAX * 2 * 2)
/* MOTION: the morph's two rows, then six a modulator */
enum { MO_SHAPE, MO_RATE, MO_TO1, MO_DEPTH1, MO_TO2, MO_DEPTH2, NMOROW };
#define NMRROW (2 + NMOTION * NMOROW)
static int col = COL_MOD, focus_mod = M_MOD;
static int sel[NCOL] = {R_K1, R_K1, R_K1, R_K1, MR_IN};
static int overlay, ov_sel[NOV], ov_scroll[NOV];
static int tog_sel;             /* MASTER's toggle row: 0 M (matrix), 1 L (latch), 2 H (hold) */
static int ret_col = COL_VERB;  /* the pedal MASTER was entered from: <- and F2 go back to it */
/* brickio's shared controls: the repeats' pace, L2 held for FINE, and L2 tapped alone (the algorithm back) */
_Static_assert((int)BI_UP == (int)PN_UP && (int)BI_A == (int)PN_A && (int)BI_L2 == (int)PN_L2 &&
                   (int)BI_START == (int)PN_START && (int)BI_MENU == (int)PN_COUNT, "TrimFX's buttons are padnav's, in its order");
static PadNav nav;
static void nav_init(void) { pn_init(&nav), nav.tap_mods = PN_BIT(PN_L2) | PN_BIT(PN_R2); } /* (START saves, on its press) */
#define fine_now pn_held(&nav, PN_L2) /* L2 held: X / B turn in fine steps */
static char toast_msg[96];
static Uint32 toast_until;
static float sx[2], sy[2];     /* the sticks: x right, y up */
static float hold_v[NAX];      /* HOLD: the stick values caught */
static int hold_on;
static Uint32 tap_t[4];
static int taps;
static Uint32 last_change, saved_at;
static int dirty;
static EngMeters meters;
static float vu_in[2], vu_out[2], vu_mod[NMOD], vu_lane_in[NMOD], vu_lane_out[NMOD];
static int factory_pick = 0;
static int is_pro;

static void toast(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void toast(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(toast_msg, sizeof toast_msg, fmt, ap);
    va_end(ap);
    toast_until = SDL_GetTicks() + 1800;
}

static void changed(void) { dirty = 1; last_change = SDL_GetTicks(); }

/* ---------------------------------------------------------------- UNDO, and A / B */
/* The whole board, both sides of A / B, as undo.h takes it. FREEZE and HOLD aren't in it: they are played.
 * A / B: two boards to go between (R2 + Y). B starts as a copy of A; the side not on is kept in cmp */
static Preset cmp;
static int cmp_on, cmp_side, cmp_slot; /* the side now, 0 A 1 B; the other's preset slot */
typedef struct {
    Preset now, cmp;
    int cmp_on, cmp_side;
    int slot, cmp_slot; /* (last: choosing a slot, with nothing loaded, is no change) */
} Board;

static void board_get(Board *b)
{
    memset(b, 0, sizeof *b);
    gather(&b->now);
    b->now.patch.freeze_dly = b->now.patch.freeze_verb = 0;
    b->cmp = cmp, b->cmp_on = cmp_on, b->cmp_side = cmp_side;
    b->slot = preset_slot, b->cmp_slot = cmp_slot;
}
static void adopt_playing(const Preset *p) /* ... with what is frozen left so */
{
    int fd = base.freeze_dly, fv = base.freeze_verb;
    adopt(p);
    base.freeze_dly = fd, base.freeze_verb = fv;
}
static void board_set(const Board *b)
{
    adopt_playing(&b->now);
    cmp = b->cmp, cmp_on = b->cmp_on, cmp_side = b->cmp_side;
    preset_slot = b->slot, cmp_slot = b->cmp_slot;
}

/* round whatever may change the board by hand: keep, then note */
static Board kept;
static void undo_keep(void) { board_get(&kept); }
static void undo_now_at(int key, Uint32 ms)
{
    static Board b;
    board_get(&b);
    if (!memcmp(&kept, &b, offsetof(Board, slot))) b = kept;
    undo_note(&kept, &b, key, 0, ms);
}
static void undo_now(int key) { undo_now_at(key, SDL_GetTicks()); }

/* what went from a to b, in a few words with b's value */
static void change_name(const Board *a, const Board *b, char *o, int n)
{
    const Preset *x = &a->now, *y = &b->now;
    const Patch *p = &x->patch, *q = &y->patch;
    int k = 0;
    snprintf(o, n, "%s", y->name);
    if (a->cmp_side != b->cmp_side) { snprintf(o, n, "ON %c  %s", 'A' + b->cmp_side, y->name); return; }
    if (memcmp(x->name, y->name, sizeof x->name)) return;
    for (int m = 0; m < NMOD; m++) {
        const ModInfo *mi = eng_info(m);
        const ModState *s = &p->m[m], *t = &q->m[m];
        char v[48];
        if (s->algo != t->algo) k++, snprintf(o, n, "%s: %s", mi->name, mi->algo[t->algo]);
        if (s->bypass != t->bypass) k++, snprintf(o, n, "%s %s", mi->name, t->bypass ? "BYPASSED" : "ON");
        if (s->mix != t->mix) k++, snprintf(o, n, "%s LEVEL  %.0f%%", mi->name, t->mix * 100.f);
        for (int g = 0; g < mi->nalgo; g++)
            for (int i = 0; i < NPARAM; i++) {
                if (s->p[g][i] == t->p[g][i]) continue;
                mi->fmt(g, i, t->p[g][i], q, v, sizeof v);
                k++, snprintf(o, n, "%s %s  %s", mi->name, mi->pname[g][i], v);
            }
    }
    if (p->in_db != q->in_db) k++, snprintf(o, n, "IN %+.1f dB", q->in_db);
    if (p->out_db != q->out_db) k++, snprintf(o, n, "OUT %+.1f dB", q->out_db);
    if (p->dry != q->dry) k++, snprintf(o, n, "DRY %.0f%%", q->dry * 100.f);
    if (p->loop != q->loop) k++, snprintf(o, n, "LOOP %.0f%%", q->loop * 100.f);
    if (p->bpm != q->bpm) k++, snprintf(o, n, "TEMPO %.1f BPM", q->bpm);
    if (p->order != q->order) k++, snprintf(o, n, "ORDER %s", eng_order_name(q->order));
    if (p->route != q->route) k++, snprintf(o, n, "ROUTE %s", eng_route_name(q->route));
    if (memcmp(x->matrix, y->matrix, sizeof x->matrix) || x->stick_matrix != y->stick_matrix || x->stick_latch != y->stick_latch) k++, snprintf(o, n, "STICKS");
    if (memcmp(x->mo, y->mo, sizeof x->mo) || x->morph_to != y->morph_to) k++, snprintf(o, n, "MOTION");
    if (x->morph != y->morph) k++, snprintf(o, n, "MORPH %.0f%%", y->morph * 100.f);
    if (!k) snprintf(o, n, "THE COPY TO %c", 'B' - b->cmp_side);
    else if (k > 1) snprintf(o, n, "%d SETTINGS", k);
}

static void undo_go(int dir)
{
    static Board was, b;
    char s[80];
    board_get(&was);
    b = was;
    if (undo_step(dir, &b) < 0) { toast(dir < 0 ? "NOTHING TO UNDO" : "NOTHING TO REDO"); return; }
    board_set(&b);
    change_name(&was, &b, s, sizeof s);
    toast("%s: %s", dir < 0 ? "UNDONE" : "REDONE", s);
    changed();
}

/* over to the other side; the first time, a B is made of the board as it is */
static void cmp_flip(void)
{
    static Preset now;
    gather(&now);
    now.patch.freeze_dly = now.patch.freeze_verb = 0;
    int slot = preset_slot, fresh = !cmp_on;
    if (fresh) cmp = now, cmp_slot = slot, cmp_on = 1;
    adopt_playing(&cmp);
    preset_slot = cmp_slot;
    cmp = now, cmp_slot = slot;
    cmp_side ^= 1;
    if (fresh) toast("B: A COPY OF A TO CHANGE   R2 + Y: BACK");
    else toast("%c  %s", 'A' + cmp_side, patch_name);
    changed();
}
/* the other side made the same as this one */
static void cmp_copy(void)
{
    gather(&cmp);
    cmp.patch.freeze_dly = cmp.patch.freeze_verb = 0;
    cmp_slot = preset_slot, cmp_on = 1;
    toast("%c COPIED TO %c", 'A' + cmp_side, 'B' - cmp_side);
}

/* ---------------------------------------------------------------- RECORDING (brickio's wavrec): what goes out, to rec/ */
static void rec_said(void) /* one that has just ended: what came of it */
{
    char m[600];
    if (!wr_poll(m, sizeof m)) return;
    perf_log("RECORD", "%s", m);
    size_t l = strlen(app_dir);
    char *p = l ? strstr(m, app_dir) : NULL; /* the folder's own path left out: rec/TrimFX_001.wav */
    if (p && p[l] == '/') memmove(p, p + l + 1, strlen(p + l + 1) + 1);
    toast("%s", m);
}
static void rec_toggle(void)
{
    char dir[600];
    rec_said();
    if (wr_state() == WR_ENDING) { toast("STILL WRITING THE LAST RECORDING"); return; }
    if (wr_state() != WR_OFF) { wr_stop(); return; }
    snprintf(dir, sizeof dir, "%s/rec", app_dir);
    if (wr_start(dir, "TrimFX", 0.)) toast("RECORDING   R2 + START ENDS IT");
    else toast("CAN'T RECORD: %s", strerror(errno));
}

/* the stick axes now (HOLD keeps them where they were caught) */
static void axes(float a[NAX])
{
    float v[NAX] = {sx[0], sy[0], sx[1], sy[1]};
    for (int k = 0; k < NAX; k++) a[k] = hold_on ? hold_v[k] : v[k];
}

/* the parameters a stick axis moves, in FOCUS or MATRIX mode */
static int axis_targets(int ax, Target out[2])
{
    if (!stick_matrix) {
        out[0] = (Target){focus_mod, ax, 1.f};
        return 1;
    }
    int n = 0;
    for (int s = 0; s < 2; s++)
        if (matrix[ax][s].mod >= 0) out[n++] = matrix[ax][s];
    return n;
}

/* ---------------------------------------------------------------- THROWS: played while a button is held, never kept */
/* DELAY and REVERB: that footswitch the other way (off, it lets a word through and rings on). BUILD: the repeats' and
 * the reverb's decay climb, and fall back. DROP: the input is shut and only the tails go on */
enum { TH_DELAY, TH_VERB, TH_BUILD, TH_DROP, NTHROW };
static const char *const THROW_NAME[NTHROW] = {"DELAY THROW", "REVERB THROW", "BUILD", "DROP"};
static unsigned throw_pad, throw_midi; /* the ones held, a bit each: on R2 + the D-pad; over MIDI */
static float build_amt;                /* how far BUILD has climbed, 0..1 */
static int throwing(int t) { return (throw_pad | throw_midi) >> t & 1; }
static void throw_set(unsigned *who, int t, int on)
{
    int was = throwing(t);
    *who = on ? *who | 1u << t : *who & ~(1u << t);
    if (throwing(t) && !was) toast("%s", THROW_NAME[t]);
}
/* a pedal as it sounds now, bypassed or not */
static int off_now(int m) { return base.m[m].bypass ^ (m == M_DELAY ? throwing(TH_DELAY) : m == M_VERB ? throwing(TH_VERB) : 0); }
static void throws(Patch *p)
{
    p->m[M_DELAY].bypass ^= throwing(TH_DELAY);
    p->m[M_VERB].bypass ^= throwing(TH_VERB);
    p->cut = throwing(TH_DROP) ? 1.f : 0.f;
    if (build_amt <= 0.f) return;
    for (int m = M_DELAY; m <= M_VERB; m++) {
        ModState *s = &p->m[m];
        const char *const *n = eng_info(m)->pname[s->algo];
        for (int k = 0; k < 2; k++) /* (the first two knobs: every delay's and reverb's are there) */
            if (!strcmp(n[k], "FEEDBACK") || !strcmp(n[k], "DECAY") || !strcmp(n[k], "CHANCE"))
                s->p[s->algo][k] = fmaxf(s->p[s->algo][k], lerpf(s->p[s->algo][k], 0.95f, build_amt));
    }
}

/* a target moved by d, on the board and on what the morph goes to alike */
static void nudge(Sound *s, Target t, float d)
{
    if (t.mod == TGT_MORPH) { s->morph = clampf(s->morph + d, 0.f, 1.f); return; }
    float *a = target_ptr(&s->a, t), *b = target_ptr(&s->b, t);
    if (a) *a = clampf(*a + d, 0.f, 1.f), *b = clampf(*b + d, 0.f, 1.f);
}

/* the controls whose changes go on as one (undo_note's key); 0: each press by itself */
enum { UK_TURN = 1, UK_ROW, UK_TAP, UK_STICKS, UK_MIDI };
/* sound = the board, moved by the sticks (SPRING: an offset while held; LATCH: the setting itself is dragged) */
static void build_live(float dt)
{
    float a[NAX];
    axes(a);
    int drag = stick_latch && !hold_on;
    int dragging = 0;
    for (int ax = 0; ax < NAX; ax++) dragging |= drag && fabsf(a[ax]) >= 0.02f;
    if (dragging) undo_keep();
    if (!drag) sound.a = base, sound.b = board_b, sound.morph = morph_at;
    for (int ax = 0; ax < NAX; ax++) {
        if (drag && fabsf(a[ax]) < 0.02f) continue;
        Target t[2];
        int n = axis_targets(ax, t);
        for (int k = 0; k < n; k++) {
            float d = a[ax] * t[k].depth;
            if (!drag) nudge(&sound, t[k], d);
            else {
                float *v = t[k].mod == TGT_MORPH ? &morph_at : target_ptr(&base, t[k]);
                if (v) *v = clampf(*v + d * dt * 0.6f, 0.f, 1.f);
            }
        }
        if (drag) changed();
    }
    if (dragging) undo_now(UK_STICKS);
    if (drag) sound.a = base, sound.b = board_b, sound.morph = morph_at;
    sound.has_b = morph_to >= 0;
    memcpy(sound.mo, mo, sizeof mo);
    static int devs;
    int d = midi_count();
    if (d < devs) throw_midi = 0; /* (unplugged while it held one: its letting go never comes) */
    devs = d;
    build_amt = clampf(build_amt + (throwing(TH_BUILD) ? dt / 2.f : -dt / 0.4f), 0.f, 1.f);
    throws(&sound.a), throws(&sound.b);
    if (throw_pad | throw_midi) toast_until = SDL_GetTicks() + 200;
    float v[NMOTION];
    for (int k = 0; k < NMOTION; k++) v[k] = atomic_load_explicit(&mo_now[k], memory_order_relaxed);
    morph_now = motion_render(&live, &sound, v);
}

static int param_used(int m, int k)
{
    const char *n = eng_info(m)->pname[base.m[m].algo][k];
    return n && *n;
}

/* what the DEEP pop-up leaves out, to keep it to eight controls: the parameter keeps its stored
 * value (the default, or a preset's), and MIDI and the stick matrix still reach it */
static int deep_hidden(int m, int a, int k)
{
    /* box, algorithm, the parameters it leaves out ("|" between them) */
    static const struct { int m; const char *algo, *drop; } D[] = {
        {M_DELAY, "GRANULAR", "DUCK"}, {M_DELAY, "TAPE", "DUCK"}, {M_VERB, "CLASSIC", "DUCK"},
        {M_VERB, "CONCERT", "DUCK|WIDTH"}, {M_VERB, "PLATE", "DUCK|WIDTH"}, {M_VERB, "CHAMBER 8X8", "DUCK|WIDTH"},
        {M_VERB, "HALO", "DUCK|WIDTH"}, {M_VERB, "SPRING", "DUCK|WIDTH"},
    };
    const ModInfo *mi = eng_info(m);
    const char *n = mi->pname[a][k];
    size_t nl = strlen(n);
    for (unsigned i = 0; i < sizeof D / sizeof *D; i++) {
        if (D[i].m != m || strcmp(D[i].algo, mi->algo[a])) continue;
        for (const char *q = D[i].drop; *q;) {
            const char *e = strchr(q, '|');
            size_t l = e ? (size_t)(e - q) : strlen(q);
            if (l == nl && !strncmp(q, n, l)) return 1;
            q += l + (e != NULL);
        }
    }
    return 0;
}

/* the DEEP pop-up of box m: its algorithm's parameters past the four on the board (named ones only) */
#define NDEEP (NPARAM - 4)
static int deep_rows(int m, int idx[NDEEP])
{
    int n = 0, a = base.m[m].algo;
    for (int k = 4; k < NPARAM; k++)
        if (param_used(m, k) && !deep_hidden(m, a, k)) idx[n++] = k;
    return n;
}

/* the target dir on, past the parameters the running algorithm hasn't; its depth stays */
static void target_step(Target *t, int dir)
{
    int i = index_of(*t);
    Target n;
    do i = wrap(i + dir, NTARGET), n = target_of(i);
    while (n.mod >= 0 && n.mod < NMOD && n.param >= 0 && !param_used(n.mod, n.param));
    n.depth = t->depth == 0.f ? 0.5f : t->depth;
    *t = n;
}
static void target_name(Target t, char *o, int n)
{
    if (t.mod < 0) { snprintf(o, n, "NONE"); return; }
    if (t.mod >= TGT_MORPH) { snprintf(o, n, t.mod == TGT_LOOP ? "LOOP" : "MORPH"); return; }
    const ModInfo *mi = eng_info(t.mod);
    if (t.param < 0) snprintf(o, n, "%s LEVEL", mi->name);
    else {
        const char *pn = mi->pname[base.m[t.mod].algo][t.param];
        snprintf(o, n, "%s %s", mi->name, pn && *pn ? pn : "-");
    }
}

/* the slots' names, for SETUP and the name pop-up: "" an empty one */
static char slot_name[16][48];
static void slot_names(void)
{
    char path[600];
    static Preset p;
    for (int k = 0; k < 16; k++) {
        slot_path(path, sizeof path, k);
        slot_name[k][0] = 0;
        if (preset_read(path, &p) == 0) snprintf(slot_name[k], sizeof slot_name[k], "%s", p.name);
    }
}
static const char *slot_label(int k)
{
    static Patch p;
    return *slot_name[k] ? slot_name[k] : patch_factory(&p, k % NFACTORY);
}

static void load_slot(int slot)
{
    char path[600];
    slot_path(path, sizeof path, slot);
    Preset p;
    if (preset_read(path, &p) == 0) { adopt(&p); toast("LOADED SLOT %d: %s", slot + 1, patch_name); changed(); }
    else toast("SLOT %d IS EMPTY", slot + 1);
}

static void save_slot(int slot)
{
    char path[600];
    snprintf(path, sizeof path, "%s/presets", app_dir);
    mkdir(path, 0755);
    slot_path(path, sizeof path, slot);
    if (!strcmp(patch_name, "INIT") || !*patch_name) snprintf(patch_name, sizeof patch_name, "SLOT %d", slot + 1);
    Preset p;
    gather(&p);
    if (preset_write(path, &p) == 0) {
        toast("SAVED TO SLOT %d: %s", slot + 1, patch_name);
        snprintf(slot_name[slot], sizeof slot_name[slot], "%s", patch_name);
        if (slot == morph_to) morph_slot(slot); /* (the morph goes to what is there now) */
    }
    else toast("SLOT %d NOT SAVED: CARD FULL?", slot + 1), perf_log("SAVE", "couldn't write %s", path);
}

/* Y on a slot: brickio's name pop-up. What is in the slot takes the name (its settings stay as they were saved), and so
 * does the board if it came from there; an empty slot is saved to */
static void name_open(void)
{
    char title[32];
    snprintf(title, sizeof title, "NAME PRESET %d", preset_slot + 1);
    np_open(&(NpOpen){.title = title, .name = *slot_name[preset_slot] ? slot_name[preset_slot] : patch_name});
}
static void name_button(BiButton b)
{
    static const signed char key[BI_COUNT] = {[BI_UP] = NP_UP + 1, [BI_DOWN] = NP_DOWN + 1, [BI_LEFT] = NP_LEFT + 1, [BI_RIGHT] = NP_RIGHT + 1,
                                              [BI_A] = NP_A + 1, [BI_B] = NP_B + 1, [BI_X] = NP_X + 1, [BI_Y] = NP_Y + 1,
                                              [BI_L1] = NP_L1 + 1, [BI_R1] = NP_R1 + 1, [BI_START] = NP_START + 1};
    if (!key[b] || np_button(key[b] - 1) != NP_SAVED) return;
    char nm[NP_NAME_MAX + 1], path[600];
    np_result(nm, sizeof nm, NULL, NULL, 0);
    if (!*nm) return;
    for (char *c = nm; *c; c++) if (*c == '-') *c = ' '; /* (as the factory's are written) */
    int here = !*slot_name[preset_slot] || !strcmp(patch_name, slot_name[preset_slot]); /* (SETUP: the slot chosen, not what plays) */
    if (here) snprintf(patch_name, sizeof patch_name, "%s", nm), changed();
    slot_path(path, sizeof path, preset_slot);
    static Preset p;
    if (preset_read(path, &p)) { save_slot(preset_slot); return; }
    snprintf(p.name, sizeof p.name, "%s", nm);
    if (preset_write(path, &p)) { toast("SLOT %d NOT NAMED: CARD FULL?", preset_slot + 1); return; }
    snprintf(slot_name[preset_slot], sizeof slot_name[preset_slot], "%s", nm);
    if (preset_slot == morph_to) morph_slot(morph_to);
    toast("SLOT %d IS NOW %s", preset_slot + 1, nm);
}

static void tap_tempo(void)
{
    Uint32 t = SDL_GetTicks();
    if (taps > 0 && t - tap_t[(taps - 1) & 3] > 2000) taps = 0;
    tap_t[taps & 3] = t;
    taps++;
    if (taps >= 2) {
        int n = taps > 4 ? 4 : taps;
        Uint32 ms = t - tap_t[(taps - n) & 3];
        float bpm = ms ? 60000.f * (n - 1) / ms : 0.f;
        if (bpm >= 40.f && bpm <= 240.f) { base.bpm = roundf(bpm * 10.f) / 10.f; changed(); }
    }
    toast("TAP  %.1f BPM", base.bpm);
}

static void load_factory(int k, const char *from)
{
    toast("%s: %s", from, adopt_factory(k));
    changed();
}

static void load_factory_or_slot(int dir)
{
    preset_slot = wrap(preset_slot + dir, 16);
    char path[600];
    slot_path(path, sizeof path, preset_slot);
    if (access(path, R_OK) == 0) load_slot(preset_slot);
    else {
        char from[32];
        snprintf(from, sizeof from, "SLOT %d (FACTORY)", preset_slot + 1);
        load_factory(preset_slot % NFACTORY, from);
    }
}

/* the module's algorithm, d on (L2 / R2, MIDI) */
static void algo_step(int m, int d)
{
    const ModInfo *mi = eng_info(m);
    base.m[m].algo = wrap(base.m[m].algo + d, mi->nalgo);
    toast("%s: %s", mi->name, mi->algo[base.m[m].algo]);
    changed();
}

static void bypass_toggle(int m)
{
    base.m[m].bypass ^= 1;
    toast("%s %s", eng_info(m)->name, base.m[m].bypass ? "BYPASSED" : "ON");
    changed();
}

/* FREEZE: 0 the delay, 1 the reverb, 2 both (not kept: a freeze is played) */
static void freeze_toggle(int which)
{
    if (which == 2) {
        int f = !(base.freeze_dly && base.freeze_verb);
        base.freeze_dly = base.freeze_verb = f;
        toast("ALL %s", f ? "FROZEN" : "FLOWING");
    } else if (which) base.freeze_verb ^= 1, toast("REVERB %s", base.freeze_verb ? "FROZEN" : "FLOWING");
    else base.freeze_dly ^= 1, toast("DELAY %s", base.freeze_dly ? "FROZEN" : "FLOWING");
}

static int rows_now(void)
{
    if (overlay == OV_SETUP) return NSROW;
    if (overlay == OV_STICKS) return NXROW;
    if (overlay == OV_MOTION) return NMRROW;
    if (overlay == OV_ROUTING) return 1; /* (the page keeps its own) */
    if (overlay == OV_DEEP) { int idx[NDEEP], n = deep_rows(col, idx); return n ? n : 1; }
    return col == COL_MASTER ? NMROW + 1 : NPROW;
}
static int *sel_now(void) { return overlay ? &ov_sel[overlay] : &sel[col]; }

static void set_col(int c)
{
    int from = col;
    col = wrap(c, NCOL);
    if (col < COL_MASTER) focus_mod = col;
    else if (from < COL_MASTER) ret_col = from;
}

/* the board as one grid for the D-pad. Each pedal is two knobs wide and three high, and the rows line up
 * across the pedals: K1 K2 / K3 K4 / ALGORITHM LEVEL. <- -> walk along a row into the next pedal, past
 * REVERB into MASTER's list (<- from there goes back to the knob left); up / down stay in the pedal, wrapping. */
static const signed char GRID[3][2] = {{R_K1, R_K2}, {R_K3, R_K4}, {R_ALGO, R_MIX}};
static int grid_row(int s) { return s == R_ALGO || s == R_MIX ? 2 : (s - R_K1) / 2; }
static int grid_side(int s) { return s == R_ALGO ? 0 : s == R_MIX ? 1 : (s - R_K1) & 1; }

static void board_move(int dx, int dy)
{
    if (col == COL_MASTER) {
        int *s = &sel[COL_MASTER];
        if (dy) { *s = (*s + dy + NMROW + 1) % (NMROW + 1); return; }
        if (*s == MR_TOGS && tog_sel + dx >= 0 && tog_sel + dx < 3) { tog_sel += dx; return; }
        if (dx < 0) set_col(ret_col);
        return;
    }
    int r = grid_row(sel[col]), sd = grid_side(sel[col]);
    if (dy) { sel[col] = GRID[(r + dy + 3) % 3][sd]; return; }
    sd += dx;
    if (sd == 0 || sd == 1) { sel[col] = GRID[r][sd]; return; }
    if (col + dx < 0) return; /* TONE's left edge */
    set_col(col + dx);
    if (col < COL_MASTER) sel[col] = GRID[r][dx > 0 ? 0 : 1];
}

/* the sticks' toggles (MASTER's M L H, MIDI's STICK): v < 0 flips */
static void stick_toggle(int which, int v)
{
    if (which == 0) {
        stick_matrix = v < 0 ? !stick_matrix : v;
        toast("STICKS: %s", stick_matrix ? "MATRIX" : "FOCUS");
        changed();
    } else if (which == 1) {
        stick_latch = v < 0 ? !stick_latch : v;
        toast("STICKS: %s", stick_latch ? "LATCH" : "SPRING");
        changed();
    } else {
        int on = v < 0 ? !hold_on : v;
        if (on && !hold_on) { float hv[NAX] = {sx[0], sy[0], sx[1], sy[1]}; memcpy(hold_v, hv, sizeof hv); }
        hold_on = on;
        toast("STICKS %s", hold_on ? "HELD" : "LIVE");
    }
}

/* ---------------------------------------------------------------- turning things */
static int init_armed;
/* what a MIDI mapping does (see the MIDI section) */
enum { MA_PARAM, MA_MIX, MA_ALGO, MA_ALGOSTEP, MA_BYPASS, MA_FREEZE, MA_MASTER, MA_ORDER, MA_PAGE, MA_PAGETO,
       MA_PRESET, MA_SAVE, MA_TAP, MA_STICK, MA_JOG, MA_MORPH, MA_THROW, MA_N };
static void update_row_a(void);
static int midi_learn;      /* MIDI LEARN: on until B (or SELECT held) */
static int learn_custom;    /* 1: a button chose the target (footswitch, freeze...), not the board */
static signed char learn_act, learn_mod, learn_arg;
static int learn_last = -1; /* the CC / note just learned (src << 12 | ch << 8 | num): not learned again at once */
static Uint32 sel_down_at;
static int sel_long;
static void learn_on(int on);
static void midimap_default(void);
static void midimap_path(char *out, int n);

/* ---------------------------------------------------------------- MIDI clock
 * FOLLOW (the default): an incoming clock sets the tempo, and its beat: brickio's mclock follows it (the tempo
 * from a line through the last four beats of ticks, stamped as they arrive) against mcbeat, a beat position the
 * audio thread moves on, so tempo-synced LFOs and the stutter's grid sit on the clock's beat and go back to the
 * downbeat on its START. Its STOP, or a clock gone quiet, lets them run free again. The tempo moves only when the
 * clock's really has (mclock's own threshold, and 0.05 BPM here), so the delays don't wobble.
 * SEND: TrimFX's tempo goes out as clock (midi.c's own thread). OFF: neither. Kept in midiclock.txt */
enum { CLK_FOLLOW, CLK_OFF, CLK_SEND, NCLK };
static const char *const CLK_N[NCLK] = {"FOLLOW", "OFF", "SEND"};
static int clock_mode = CLK_FOLLOW;

static void clock_path(char *out, int n) { snprintf(out, n, "%s/midiclock.txt", app_dir); }
static void clock_save(void)
{
    char path[600];
    clock_path(path, sizeof path);
    SafeFile sf;
    FILE *f = safe_open(&sf, path);
    if (f) fprintf(f, "clock=%s\n", CLK_N[clock_mode]);
    safe_close(&sf, 1);
}
static void clock_load(void)
{
    char path[600], line[64];
    clock_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(line, sizeof line, f))
        for (int k = 0; k < NCLK; k++)
            if (strstr(line, CLK_N[k])) clock_mode = k;
    fclose(f);
}
static void clock_apply(void)
{
    midi_clock_out(clock_mode == CLK_SEND ? base.bpm : 0.f);
    mclock_set_mode(clock_mode == CLK_FOLLOW ? MCLOCK_FOLLOW : MCLOCK_OFF);
}

/* the UI loop: the tempo a followed clock set, into the patch; the patch's (a knob, tap, a preset) to mcbeat */
static void clock_poll(void)
{
    static float sent = -1.f;
    static int was;
    static Uint32 lat_at;
    float cb;
    if (mcb_bpm_from_clock(&cb) && clock_mode == CLK_FOLLOW) {
        cb = clampf(cb, 40.f, 240.f);
        if (fabsf(cb - base.bpm) >= 0.05f) base.bpm = cb, changed();
        sent = base.bpm;
    }
    if (base.bpm != sent) mcb_set_bpm(sent = base.bpm);
    int fol = clock_mode == CLK_FOLLOW && mclock_following();
    if (fol && !was) perf_log("MIDI", "clock in: following it, %.1f BPM", base.bpm), toast("MIDI CLOCK  %.1f BPM", base.bpm);
    if (!fol && was && clock_mode == CLK_FOLLOW) perf_log("MIDI", "clock in stopped: the tempo stays at %.1f BPM", base.bpm);
    was = fol;
    /* from the beat position to the sound heard: the output's queue */
    if (SDL_GetTicks() - lat_at > 1000) {
        lat_at = SDL_GetTicks();
        UaStatus st;
        ua_status(&st);
        float l = (st.out_ms > 0.f ? st.out_ms : st.latency_ms) / 1000.f;
        if (l > 0.f && l < 0.5f) mclock_set_latency(l), mcb_set_latency(l);
    }
}

/* ROUTING: routing.txt beside midiclock.txt (brickio's format, one line a module; an older multichannel.txt that
 * says per-effect is read as PER EFFECT), and its row in the audio pop-up (under TRIMFX): the preset, A opens the page */
static void route_path(char *out, int n, const char *name) { snprintf(out, n, "%s/%s", app_dir, name); }
static void route_load(void)
{
    char path[600], line[64];
    for (int m = 0; m < NMOD; m++) rt_lanes[m] = (UarLaneInfo){eng_info(m)->name, UAR_LANE_INPUT | UAR_LANE_CHAIN};
    uar_fill_chain(&routing, NMOD);
    route_path(path, sizeof path, "routing.txt");
    if (uar_load(&rpage, path)) return;
    route_path(path, sizeof path, "multichannel.txt"); /* (0.3.x's MULTICHANNEL) */
    FILE *f = fopen(path, "r");
    if (f) {
        if (fgets(line, sizeof line, f) && strstr(line, "per-effect")) uar_fill_pairs(&routing, NMOD);
        fclose(f);
    }
}
static void rt_changed(void *ud)
{
    (void)ud;
    char path[600];
    uar_box_publish(&rt_box, &routing);
    route_path(path, sizeof path, "routing.txt");
    uar_save(&rpage, path);
    perf_log("AUDIO", "routing: %s", uar_page_preset_name(&rpage));
}
static void rt_order(int *o, void *ud) { (void)ud, o[0] = M_TONE, eng_order(base.order, o + 1); }
static void rt_channels(UarChannels *c, void *ud)
{
    (void)ud;
    UaStatus st;
    ua_status(&st);
    c->in_ch = st.in_name[0] ? st.in_ch : 0, c->out_ch = st.out_name[0] ? st.out_ch : 0;
    if (mc_tour_ch >= 0) c->in_ch = c->out_ch = mc_tour_ch;
    c->in_pair = atomic_load(&mc_in_pair), c->out_pair = atomic_load(&mc_out_pair);
}
static void rt_note(int lane, char *b, int n, void *ud) { (void)ud, snprintf(b, n, "%s", base.m[lane].bypass ? "(OFF)" : ""); }
static void mc_press(void *ud)
{
    uar_row_press(ud);
    overlay = OV_ROUTING;
}
static const UapRow MC_ROWS[1] = {{"ROUTING", uar_row_value, uar_row_adjust, mc_press, &rpage}};
static void mc_rows(void) { uap_set_rows("TRIMFX", MC_ROWS, 1); }
static void route_open(void)
{
    uar_page_open(&rpage, 1);
    overlay = OV_ROUTING;
}

static void adjust(int dir, int big)
{
    if (fine_now) big = 0;
    float step = fine_now ? 0.002f : big ? 0.05f : 0.01f;
    if (overlay == OV_SETUP) {
        switch (ov_sel[OV_SETUP]) {
        case SR_SAVE: case SR_LOAD: preset_slot = (preset_slot + dir + 16) % 16; break;
        case SR_FACTORY: factory_pick = (factory_pick + dir + NFACTORY) % NFACTORY; break;
        case SR_CLOCK:
            clock_mode = (clock_mode + dir + NCLK) % NCLK;
            clock_save();
            clock_apply();
            perf_log("MIDI", "clock %s", CLK_N[clock_mode]);
            break;
        case SR_LOG:
            perf_set_level((perf_level() + dir + 3) % 3);
            perf_log("LOG", "level %d", perf_level());
            break;
        default: break;
        }
        changed();
        return;
    }
    if (overlay == OV_DEEP) {
        int idx[NDEEP], nd = deep_rows(col, idx);
        if (!nd) return;
        int r = ov_sel[OV_DEEP] < nd ? ov_sel[OV_DEEP] : nd - 1;
        ModState *ms = &base.m[col];
        ms->p[ms->algo][idx[r]] = clampf(ms->p[ms->algo][idx[r]] + dir * step, 0.f, 1.f);
        changed();
        return;
    }
    if (overlay == OV_ROUTING) { uar_page_button(&rpage, dir > 0 ? UAP_RIGHT : UAP_LEFT); return; }
    if (overlay == OV_STICKS) {
        int r = ov_sel[OV_STICKS];
        if (r == 0) stick_matrix ^= 1;
        else if (r == 1) stick_latch ^= 1;
        else if (r == 2) { matrix_defaults(matrix); toast("MATRIX RESET"); }
        else {
            int q = r - 3, ax = q / 4, s = (q / 2) % 2, isdepth = q & 1;
            Target *t = &matrix[ax][s];
            if (isdepth) t->depth = clampf(t->depth + dir * (big ? 0.1f : 0.05f), -1.f, 1.f);
            else target_step(t, dir);
        }
        changed();
        return;
    }
    if (overlay == OV_MOTION) {
        int r = ov_sel[OV_MOTION];
        if (r == 0) morph_slot(wrap(morph_to + 1 + dir, 17) - 1);
        else if (r == 1) morph_at = clampf(morph_at + dir * step, 0.f, 1.f);
        else {
            Motion *m = &mo[(r - 2) / NMOROW];
            int f = (r - 2) % NMOROW;
            Target *t = &m->to[f >= MO_TO2];
            if (f == MO_SHAPE) m->shape = wrap(m->shape + dir, NSHAPE);
            else if (f == MO_RATE) m->rate = (int)clampf((float)(m->rate + dir), 0.f, NRATE - 1);
            else if (f == MO_TO1 || f == MO_TO2) target_step(t, dir);
            else t->depth = clampf(t->depth + dir * (fine_now ? 0.01f : 0.05f), -1.f, 1.f);
        }
        changed();
        return;
    }
    if (col == COL_MASTER) {
        switch (sel[col]) {
        case MR_IN: base.in_db = clampf(base.in_db + dir * (fine_now ? 0.1f : big ? 3.f : 0.5f), -24.f, 24.f); break;
        case MR_OUT: base.out_db = clampf(base.out_db + dir * (fine_now ? 0.1f : big ? 3.f : 0.5f), -24.f, 24.f); break;
        case MR_DRY: base.dry = clampf(base.dry + dir * step, 0.f, 1.f); break;
        case MR_LOOP: base.loop = clampf(base.loop + dir * step, 0.f, 1.f); break;
        case MR_TEMPO: base.bpm = clampf(roundf(base.bpm + dir * (big ? 5.f : 1.f)), 40.f, 240.f); break;
        case MR_ORDER: base.order = (base.order + dir + NORDER) % NORDER; break;
        case MR_ROUTE: base.route = (base.route + dir + NROUTE) % NROUTE; break;
        case MR_SLOT: load_factory_or_slot(dir); return;
        case MR_TOGS: stick_toggle(tog_sel, dir > 0); return; /* X: up (1), B: down (0) */
        default: return;
        }
        changed();
        return;
    }
    int m = col;
    ModState *ms = &base.m[m];
    int r = sel[col];
    if (r == R_ALGO) {
        int na = eng_info(m)->nalgo;
        ms->algo = (ms->algo + dir + na) % na;
    } else if (r == R_MIX)
        ms->mix = clampf(ms->mix + dir * step, 0.f, 1.f);
    else {
        int k = r - R_K1;
        if (!param_used(m, k)) return;
        ms->p[ms->algo][k] = clampf(ms->p[ms->algo][k] + dir * step, 0.f, 1.f);
    }
    changed();
}

static void open_deep(void) { overlay = OV_DEEP; ov_sel[OV_DEEP] = 0; ov_scroll[OV_DEEP] = 0; }

/* A on a target: the knob last chosen on the board */
static void target_from_board(Target *t)
{
    int m = col < COL_MASTER ? col : ret_col, r = sel[m];
    char nm[64];
    if (r == R_ALGO || (r != R_MIX && !param_used(m, r - R_K1))) { toast("CHOOSE A KNOB ON THE BOARD FIRST"); return; }
    t->mod = m, t->param = r == R_MIX ? -1 : r - R_K1;
    if (t->depth == 0.f) t->depth = 0.5f;
    target_name(*t, nm, sizeof nm);
    toast("MOVES %s", nm);
    changed();
}
static void press_a_motion(void)
{
    int r = ov_sel[OV_MOTION];
    if (r == 0) { morph_slot(morph_to < 0 ? preset_slot : -1); changed(); return; }
    if (r == 1) { morph_at = morph_at < 0.5f ? 1.f : 0.f; changed(); return; }
    Motion *m = &mo[(r - 2) / NMOROW];
    switch ((r - 2) % NMOROW) {
    case MO_TO1: target_from_board(&m->to[0]); return;
    case MO_TO2: target_from_board(&m->to[1]); return;
    case MO_DEPTH1: m->to[0].depth = -m->to[0].depth; break;
    case MO_DEPTH2: m->to[1].depth = -m->to[1].depth; break;
    default: /* new numbers for the shapes that have them */
        if (m->shape < SH_RANDOM || m->shape == SH_FOLLOW) return;
        m->seed = m->seed * 1664525u + 1013904223u;
        toast("NEW %s", SHAPE_NAME[m->shape]);
        break;
    }
    changed();
}

static int foot_mod = -1, foot_n; /* the footswitch A is on now (-1 none), and which press it is */
static Uint32 foot_at;
static void press_a(void)
{
    if (overlay == OV_SETUP) {
        switch (ov_sel[OV_SETUP]) {
        case SR_AUDIO: uap_open(1); return;
        case SR_SAVE: save_slot(preset_slot); break;
        case SR_LOAD: load_slot(preset_slot); break;
        case SR_FACTORY: load_factory(factory_pick, "FACTORY"); break;
        case SR_MIDI:
            overlay = OV_NONE;
            learn_on(1);
            return;
        case SR_UPDATE: update_row_a(); return;
        case SR_LOG: adjust(1, 0); return;
        case SR_MIDIMAP: {
            char path[600];
            midimap_path(path, sizeof path);
            unlink(path);
            midimap_default();
            toast("MIDI MAP: THE TRIMFX TEMPLATE");
        } return;
        case SR_INIT:
            if (init_armed) {
                Preset p;
                preset_default(&p);
                adopt(&p);
                toast("ALL BACK TO INIT");
                init_armed = 0;
                changed();
                return;
            }
            init_armed = 1;
            toast("PRESS A AGAIN TO RESET EVERYTHING");
            return;
        }
        return;
    }
    if (overlay == OV_ROUTING) { uar_page_button(&rpage, UAP_A); return; }
    if (overlay == OV_MOTION) { press_a_motion(); return; }
    if (overlay == OV_STICKS) {
        int k = ov_sel[OV_STICKS] - 3;
        if (k < 0) adjust(1, 0);
        else if (k & 1) matrix[k / 4][k / 2 % 2].depth *= -1.f, changed();
        else target_from_board(&matrix[k / 4][k / 2 % 2]);
        return;
    }
    if (overlay == OV_DEEP) { /* A: back to the default */
        int idx[NDEEP], nd = deep_rows(col, idx);
        if (!nd) return;
        int r = ov_sel[OV_DEEP] < nd ? ov_sel[OV_DEEP] : nd - 1;
        ModState *ms = &base.m[col];
        ms->p[ms->algo][idx[r]] = eng_info(col)->pdef[ms->algo][idx[r]];
        toast("%s: DEFAULT", eng_info(col)->pname[ms->algo][idx[r]]);
        changed();
        return;
    }
    if (col == COL_MASTER) {
        if (sel[col] == MR_SETUP) overlay = OV_SETUP;
        else if (sel[col] == MR_STICKS) overlay = OV_STICKS;
        else if (sel[col] == MR_ROUTE) route_open();
        else if (sel[col] == MR_SLOT) save_slot(preset_slot);
        else if (sel[col] == MR_TOGS) stick_toggle(tog_sel, -1);
        return;
    }
    /* the footswitch, from any knob of the pedal (DEEP is F1); held, only for as long as it is (foot_up) */
    bypass_toggle(col);
    foot_mod = col;
}

/* ---------------------------------------------------------------- input */
static int held[BI_COUNT];
static int running = 1;

/* ---------------------------------------------------------------- the log (perflog.h) */
/* With each STAT line (every 10 s, every second at DETAIL): what the input did since the last one.
 * A crackle with "underruns" or "skips" here is the USB input's timing; with "input clips" the
 * interface's input is overloaded (turn its gain down); with "output clips" TrimFX's output is
 * (MASTER > OUT down); with none of these and no JUMP line, it is after TrimFX (the driver). */
static void log_input(void)
{
    static unsigned u0, o0, ic0, oc0;
    static unsigned d0;
    UaStatus a;
    ua_status(&a);
    perf_log("INPUT", "underruns +%u, skips +%u, output dropouts +%u, input clips +%u, output clips +%u | cushion %u frames (margin %u), "
                      "drift %+d ppm%s, latency ~%.0f ms, buffer %d%s, %s | %s",
             a.underruns - u0, a.skips - o0, a.dropouts - d0, a.in_clips - ic0, a.out_clips - oc0, a.cushion, a.margin, a.drift_ppm, a.exact ? " (one clock: bit-exact)" : "", a.latency_ms,
             a.buffer, a.buffer_auto ? " AUTO" : "", a.duplex ? "DUPLEX" : a.direct_out ? "DIRECT" : "shared", *a.in_name ? a.in_name : "no input");
    u0 = a.underruns, o0 = a.skips, d0 = a.dropouts, ic0 = a.in_clips, oc0 = a.out_clips;

    /* LEVEL: how hot each stage ran since the last line, in dBFS (0 = full scale). Over 0 inside the
     * chain is no clip yet (the engine is float), but the safety limiter at the end cuts in at about
     * -1 dBFS, and each cut can be heard as a click */
    if (!eng) return;
    EngLevels lv;
    engine_levels(eng, &lv);
    char mods[160] = "";
    int ml = 0, hot = 0;
    for (int m = 0; m < NMOD; m++) {
        float db = 20.f * log10f(fmaxf(lv.mod_pk[m], 1e-5f));
        if (base.m[m].bypass && db < -90.f) { /* bypassed (a DELAY / REVERB tail still shows its level) */
            ml += snprintf(mods + ml, sizeof mods - (size_t)ml, "%s %s off", m ? "," : "", eng_info(m)->name);
            continue;
        }
        ml += snprintf(mods + ml, sizeof mods - (size_t)ml, "%s %s %+.1f", m ? "," : "", eng_info(m)->name, db);
        if (db > 0.f) hot = 1;
    }
    float in_db = 20.f * log10f(fmaxf(lv.in_pk, 1e-5f)), pre_db = 20.f * log10f(fmaxf(lv.pre_lim, 1e-5f));
    perf_log("LEVEL", "in %+.1f dBFS%s |%s | into the limiter %+.1f dBFS%s", in_db, in_db > -0.5f ? " (at full scale: the interface's gain down)" : "", mods, pre_db,
             lv.lim_hits ? "" : ", untouched");
    if (lv.lim_hits)
        perf_log("LIMIT", "the safety limiter cut in %u time%s, by up to %.1f dB: each can click. Turn MASTER > OUT%s down",
                 lv.lim_hits, lv.lim_hits == 1 ? "" : "s", -20.f * log10f(lv.lim_min), hot ? " or the hot module's LEVEL" : "");
}

/* ---------------------------------------------------------------- self-update (update.h) */
/* As in Conduit, Columbia Street and Jaffedrone: a few seconds after starting (so Wi-Fi is up), then
 * every minute until GitHub has answered, five tries; a newer release brings up a prompt (the sound
 * goes on underneath); A downloads it and swaps the files in, keeping the presets, state, MIDI map
 * and log; the app then quits with RELAUNCH_STATUS and launch.sh starts the new version. */
static int upd_auto, upd_tries, upd_asked, upd_open, upd_net;
static int upd_wifi; /* brickio's audio mode: 0 Wi-Fi on for the check, 1 handed over (off), 2 wanted back */
static Uint32 upd_next, relaunch_at;

static void upd_net_init(void)
{
    if (upd_net) return;
    char ca[600];
    snprintf(ca, sizeof ca, "%s/cacert.pem", app_dir);
    https_init("TrimFX/" TFX_VERSION " (TrimUI Brick)", ca);
    upd_net = 1;
}

static void update_watch(Uint32 now)
{
    const UpdateStatus *u = update_status();
    static int logged;
    if ((u->state == UP_CURRENT || u->state == UP_AVAILABLE) && !logged) {
        logged = 1;
        perf_log("UPDATE", "the latest release is v%s, this is v" TFX_VERSION, u->latest);
    }
    if (upd_auto && (u->state == UP_IDLE || u->state == UP_CHECK_FAILED) && upd_tries < 5 && (Sint32)(now - upd_next) >= 0) {
        if (u->state == UP_CHECK_FAILED) perf_log("UPDATE", "%s", u->err);
        upd_tries++;
        upd_next = now + 60000;
        update_check_start();
    }
    if (u->state == UP_AVAILABLE && !upd_asked) upd_asked = upd_open = 1;
    /* the check has answered (or won't be made, or gave up), and no prompt is up: brickio's audio mode
     * turns Wi-Fi off from here, for steadier audio (TFX_WIFI=1 keeps it on) */
    if (!upd_wifi && (!upd_auto || u->state == UP_CURRENT || (u->state == UP_CHECK_FAILED && upd_tries >= 5) ||
                      (u->state == UP_AVAILABLE && !upd_open))) {
        upd_wifi = 1;
        ua_wifi(0);
    }
    if (u->state == UP_INSTALLED && !relaunch_at) {
        perf_log("UPDATE", "v%s installed, restarting", u->latest);
        relaunch_at = now + 1200; /* long enough to read "restarting" */
        if (!relaunch_at) relaunch_at = 1;
    }
    if (relaunch_at && (Sint32)(now - relaunch_at) >= 0) running = 0;
}

/* asked to check or install with Wi-Fi handed to the audio mode: on again for the rest of the run, and
 * the press waits for it to connect (1) */
static int upd_wifi_back(void)
{
    if (upd_wifi != 1) return 0;
    upd_wifi = 2;
    ua_wifi(1);
    perf_log("UPDATE", "Wi-Fi on again for the update (off for the audio mode until now)");
    toast("WI-FI COMING BACK ON: TRY AGAIN IN A FEW SECONDS");
    return 1;
}

/* SETUP > UPDATES: A checks now, or opens the prompt when a release is waiting */
static void update_row_a(void)
{
    const UpdateStatus *u = update_status();
    if (u->state == UP_AVAILABLE || u->state == UP_FAILED) { overlay = OV_NONE; upd_open = 1; return; }
    if (u->state == UP_CHECKING || u->state == UP_INSTALLING || u->state == UP_INSTALLED) return;
    if (upd_wifi_back()) return;
    upd_net_init();
    upd_asked = 0;
    update_check_start();
    toast("CHECKING FOR AN UPDATE");
}

/* the prompt owns the buttons while it is up: A updates (or tries again), B closes it */
static void update_button(BiButton b)
{
    const UpdateStatus *u = update_status();
    if (u->state == UP_INSTALLING || u->state == UP_INSTALLED) return;
    if (b == BI_A && (u->state == UP_AVAILABLE || u->state == UP_FAILED)) {
        if (!upd_wifi_back()) update_install_start(app_dir);
        return;
    }
    if (b == BI_B || b == BI_MENU) {
        upd_open = 0;
        if (u->state == UP_AVAILABLE) toast("v%s: SETUP > UPDATES WHEN YOU WANT IT", u->latest);
    }
}

static void move_row(int dir)
{
    if (overlay == OV_ROUTING) { uar_page_button(&rpage, dir < 0 ? UAP_UP : UAP_DOWN); return; }
    int *s = sel_now(), n = rows_now();
    *s = (*s + dir + n) % n;
}

/* brickio's audio pop-up: while it's up the buttons are its own (START still saves) */
static int pop_button(BiButton b)
{
    static const int map[BI_COUNT] = {[BI_UP] = UAP_UP + 1, [BI_DOWN] = UAP_DOWN + 1, [BI_LEFT] = UAP_LEFT + 1,
                                      [BI_RIGHT] = UAP_RIGHT + 1, [BI_A] = UAP_A + 1, [BI_B] = UAP_B + 1, [BI_X] = UAP_X + 1,
                                      [BI_Y] = UAP_Y + 1, [BI_L1] = UAP_L1 + 1, [BI_R1] = UAP_R1 + 1};
    if (!uap_is_open() || b == BI_START) return 0;
    if (map[b]) uap_button(map[b] - 1);
    return 1;
}

/* R2 held: UNDO / REDO on L1 / R1, as in HI5, A / B on Y and A, the recorder on START, the throws on the D-pad */
static signed char throw_btn[BI_COUNT]; /* the throw a D-pad button holds, + 1: until it is let go, whatever R2 does */
static int combo(BiButton b)
{
    static const signed char TH[BI_COUNT] = {[BI_LEFT] = TH_DELAY + 1, [BI_RIGHT] = TH_VERB + 1, [BI_UP] = TH_BUILD + 1, [BI_DOWN] = TH_DROP + 1};
    if (!held[BI_R2]) return 0;
    if (TH[b]) {
        if (midi_learn && !overlay) learn_custom = 1, learn_act = MA_THROW, learn_mod = 0, learn_arg = (signed char)(TH[b] - 1), learn_last = -1;
        else throw_btn[b] = TH[b], throw_set(&throw_pad, TH[b] - 1, 1);
        return 1;
    }
    switch (b) {
    case BI_L1: undo_go(-1); return 1;
    case BI_R1: undo_go(1); return 1;
    case BI_Y: cmp_flip(); return 1;
    case BI_A: cmp_copy(); return 1;
    case BI_START: rec_toggle(); return 1;
    default: return 0;
    }
}

static void button_act(BiButton b, int down)
{
    /* MENU: held, brickio's audio pop-up; a tap quits (or closes the update prompt), as it is let go */
    if (b == BI_MENU) {
        static int ate; /* it closed the name pop-up */
        if (held[b] == down) return;
        held[b] = down;
        if (down && np_is_open()) { np_close(); ate = 1; return; }
        if (!down && ate) { ate = 0; return; }
        if (down) uap_menu_press(SDL_GetTicks());
        else if (uap_menu_release(SDL_GetTicks()) == UAP_MENU_QUIT) {
            if (upd_open) update_button(b);
            else running = 0;
        }
        return;
    }
    if (down && held[BI_MENU]) uap_menu_combo();
    held[b] = down;
    PnAction pa;
    int tap = (int)b < PN_COUNT && pn_button(&nav, (int)b, down, SDL_GetTicks(), &pa) && pa.kind == PN_TAP;
    if (!down && (int)b < BI_COUNT && throw_btn[b]) throw_set(&throw_pad, throw_btn[b] - 1, 0), throw_btn[b] = 0;
    if (!down) { /* L2 / R2 alone: the algorithm back / on; with another button they were FINE and combo's */
        if (tap && !np_is_open() && !uap_is_open() && !upd_open && !(midi_learn && !overlay)) algo_step(focus_mod, b == BI_R2 ? 1 : -1);
        return;
    }
    if (pop_button(b)) return;
    if (upd_open) { update_button(b); return; }
    if (np_is_open()) { name_button(b); return; }
    if (combo(b)) return;
    if (b == BI_SELECT) { sel_down_at = SDL_GetTicks(); sel_long = 0; }
    if (b != BI_A) init_armed = 0;
    if (midi_learn && !overlay) {
        /* the buttons choose what to learn: press one, then the MIDI control */
        int a = -1, m = 0, g = 0;
        switch (b) {
        case BI_A: if (col < COL_MASTER) a = MA_BYPASS, m = col; break;
        case BI_L3: a = MA_FREEZE, g = 0; break;
        case BI_R3: a = MA_FREEZE, g = 1; break;
        case BI_X: a = MA_STICK, g = 1; break;
        case BI_Y: a = MA_STICK, g = 2; break;
        case BI_SELECT: a = MA_TAP; break;
        case BI_START: a = MA_SAVE; break;
        case BI_L2: case BI_R2: a = MA_ALGOSTEP, m = focus_mod, g = b == BI_R2 ? 1 : -1; break;
        case BI_B: learn_on(0); return;
        default: learn_custom = 0; learn_last = -1; break; /* moving on the board: learn what is chosen there */
        }
        if (a >= 0) { learn_custom = 1; learn_act = (signed char)a; learn_mod = (signed char)m; learn_arg = (signed char)g; learn_last = -1; return; }
    }
    /* the board: the D-pad only moves, X / B turn (hold L2: fine), A is the footswitch.
     * The overlays are lists: up / down choose, <- -> change, B closes. */
    switch (b) {
    case BI_UP: case BI_DOWN:
        if (overlay) move_row(b == BI_UP ? -1 : 1);
        else board_move(0, b == BI_UP ? -1 : 1);
        break;
    case BI_LEFT: case BI_RIGHT:
        if (overlay) adjust(b == BI_LEFT ? -1 : 1, 0);
        else board_move(b == BI_LEFT ? -1 : 1, 0);
        break;
    case BI_L1: case BI_R1: /* a whole pedal at a time, on the same knob */
        if (overlay == OV_DEEP) { set_col((col + (b == BI_R1 ? 1 : -1) + NMOD) % NMOD); ov_sel[OV_DEEP] = 0; }
        else if (overlay == OV_ROUTING) break;
        else if (overlay) overlay = OV_SETUP + wrap(overlay - OV_SETUP + (b == BI_R1 ? 1 : -1), 3); /* SETUP, STICKS, MOTION */
        else {
            int from = col, s = sel[col];
            set_col(col + (b == BI_R1 ? 1 : -1));
            if (from < COL_MASTER && col < COL_MASTER) sel[col] = s;
        }
        break;
    case BI_F1: /* the pop-up of where you are: a pedal's DEEP, MASTER's SETUP; again: close it */
        if (overlay) overlay = OV_NONE;
        else if (col < COL_MASTER) open_deep();
        else overlay = OV_SETUP;
        break;
    case BI_F2: /* MASTER, and back to the knob you were on */
        overlay = OV_NONE;
        set_col(col < COL_MASTER ? COL_MASTER : ret_col);
        break;
    case BI_L2: case BI_R2: break; /* the algorithm's step is on release, if tapped alone */
    case BI_A: press_a(); break;
    case BI_B: case BI_X:
        if (overlay) { if (b == BI_B) overlay = OV_NONE; break; }
        adjust(b == BI_X ? 1 : -1, 0);
        break;
    case BI_Y:
        if (overlay == OV_SETUP ? ov_sel[OV_SETUP] == SR_SAVE || ov_sel[OV_SETUP] == SR_LOAD : !overlay && col == COL_MASTER && sel[col] == MR_SLOT) name_open();
        else stick_toggle(2, -1);
        break;
    case BI_SELECT: tap_tempo(); break;
    case BI_START: save_slot(preset_slot); break;
    case BI_L3: freeze_toggle(0); break;
    case BI_R3: freeze_toggle(1); break;
    case BI_HOME: overlay = overlay ? OV_NONE : OV_SETUP; break;
    default: break;
    }
}

/* A let go: a tap leaves the footswitch where it put it; held, the pedal was on (or off) only for that long, and there
 * is nothing to undo */
#define FOOT_HOLD 400
static void foot_up(void)
{
    int m = foot_mod;
    foot_mod = -1;
    if (m < 0 || SDL_GetTicks() - foot_at < FOOT_HOLD) return;
    undo_keep();
    bypass_toggle(m);
    undo_now_at(-foot_n, foot_at);
}

/* a button, and what it changed kept for UNDO: a knob's turning as one change, every other press by itself */
static void button(BiButton b, int down)
{
    if (!down && b == BI_A) { button_act(b, down); foot_up(); return; }
    if ((!down && b != BI_L2 && b != BI_R2) || (held[BI_R2] && (b == BI_L1 || b == BI_R1))) { button_act(b, down); return; }
    int one = col == COL_MASTER && !overlay && (sel[col] == MR_SLOT || sel[col] == MR_TOGS);
    undo_keep();
    button_act(b, down);
    if (b == BI_A && foot_mod >= 0) { undo_now(-++foot_n); foot_at = SDL_GetTicks(); return; }
    undo_now((b == BI_X || b == BI_B) && !one ? UK_TURN : b == BI_LEFT || b == BI_RIGHT ? UK_ROW : b == BI_SELECT ? UK_TAP : 0);
}

/* ---------------------------------------------------------------- MIDI */
/* A USB MIDI controller (a Korg nanoKONTROL Studio with the TRIMFX template,
 * docs/midi.md, or anything else through MIDI LEARN). The map: which CC or
 * note on which channel does what. midimap.txt in the app folder, if there,
 * replaces the built-in template. */
static const char *const MA_NAME[MA_N] = {"PARAM", "LEVEL", "ALGO", "ALGOSTEP", "BYPASS", "FREEZE", "MASTER", "ORDER",
                                          "PAGE", "PAGETO", "PRESET", "SAVE", "TAP", "STICK", "JOG", "MORPH", "THROW"};
#define MM_PAGE (-1)  /* the module on screen */
#define MM_CHAN (-2)  /* by channel: 1 = the module on screen, 2..5 = TONE, MOD, DELAY, REVERB */
static const char *const MM_NAME[NMOD + 2] = {"CHAN", "PAGE", "TONE", "MOD", "DELAY", "VERB"}; /* [mod + 2] */
static int uses_mod(int act) { return act <= MA_BYPASS; }
typedef struct { signed char ch; unsigned char note, num; signed char act, mod, arg; } MidiMap; /* ch -1: any */
#define MAXMAP 160
static MidiMap mtab[MAXMAP];
static int nmap, midi_seen;
static Uint32 midi_flash;
static unsigned char mlast[2][16][128];

/* the TRIMFX template (docs/midi.md); knobs per channel, the rest on any channel */
static void midimap_default(void)
{
    nmap = 0, throw_midi = 0;
#define MAP(c, n, a, m, g) mtab[nmap++] = (MidiMap){c, 0, n, a, m, g}
    for (int k = 0; k < 8; k++) MAP(-1, 21 + k, MA_PARAM, MM_CHAN, k);           /* knobs 1-8 */
    for (int m = 0; m < NMOD; m++) MAP(-1, 31 + m, MA_MIX, m, 0);                /* faders 1-4 */
    MAP(-1, 35, MA_MASTER, 0, 0); MAP(-1, 36, MA_MASTER, 0, 2);                  /* faders 5-8: IN DRY */
    MAP(-1, 37, MA_MASTER, 0, 1); MAP(-1, 38, MA_MASTER, 0, 3);                  /* OUT TEMPO */
    for (int m = 0; m < NMOD; m++) MAP(-1, 41 + m, MA_BYPASS, m, 0);             /* SOLO 1-4: footswitches */
    MAP(-1, 45, MA_FREEZE, 0, 0); MAP(-1, 46, MA_FREEZE, 0, 1);                  /* SOLO 5-6 */
    MAP(-1, 47, MA_STICK, 0, 2); MAP(-1, 48, MA_STICK, 0, 1);                    /* SOLO 7-8: HOLD, LATCH */
    for (int m = 0; m < NMOD; m++) MAP(-1, 51 + m, MA_ALGOSTEP, m, -1);          /* MUTE 1-4: algorithm down */
    MAP(-1, 55, MA_ORDER, 0, -1); MAP(-1, 56, MA_STICK, 0, 0);                   /* MUTE 5-6 */
    for (int m = 0; m < NMOD; m++) MAP(-1, 61 + m, MA_ALGOSTEP, m, +1);          /* REC 1-4: algorithm up */
    MAP(-1, 65, MA_ORDER, 0, +1);                                                /* REC 5 */
    for (int c = 0; c < NCOL; c++) MAP(-1, 71 + c, MA_PAGETO, 0, c);             /* SELECT 1-5: show a page */
    MAP(-1, 81, MA_PAGE, 0, -1); MAP(-1, 82, MA_PAGE, 0, +1);                    /* TRACK < > */
    MAP(-1, 83, MA_PRESET, 0, -1); MAP(-1, 84, MA_PRESET, 0, +1);                /* MARKER < > */
    MAP(-1, 85, MA_TAP, 0, 0);                                                   /* MARKER SET */
    MAP(-1, 86, MA_STICK, 0, 0);                                                 /* CYCLE: FOCUS / MATRIX */
    MAP(-1, 87, MA_ALGOSTEP, MM_PAGE, -1); MAP(-1, 88, MA_ALGOSTEP, MM_PAGE, +1); /* REW FF */
    MAP(-1, 89, MA_FREEZE, 0, 2); MAP(-1, 90, MA_BYPASS, MM_PAGE, 0);            /* PLAY: freeze both, STOP: footswitch */
    MAP(-1, 91, MA_SAVE, 0, 0);                                                  /* REC */
    MAP(-1, 92, MA_JOG, 0, 0);                                                   /* the jog wheel */
    MAP(-1, 57, MA_THROW, 0, TH_DELAY); MAP(-1, 58, MA_THROW, 0, TH_VERB);       /* MUTE 7-8: throws, while held */
    MAP(-1, 67, MA_THROW, 0, TH_BUILD); MAP(-1, 68, MA_THROW, 0, TH_DROP);       /* REC 7-8 */
    MAP(-1, 1, MA_MORPH, 0, 0);                                                  /* a keyboard's modulation wheel */
#undef MAP
}

static void midimap_path(char *out, int n) { snprintf(out, n, "%s/midimap.txt", app_dir); }

static int midimap_save(void)
{
    char path[600];
    midimap_path(path, sizeof path);
    SafeFile sf;
    FILE *f = safe_open(&sf, path);
    if (!f) return -1;
    fprintf(f, "# TrimFX MIDI map: channel (1-16 or *), cc<n> or note<n>, action, module, value. See docs/midi.md.\n");
    for (int i = 0; i < nmap; i++) {
        MidiMap *m = &mtab[i];
        char ch[8];
        if (m->ch < 0) snprintf(ch, sizeof ch, "*"); else snprintf(ch, sizeof ch, "%d", m->ch + 1);
        fprintf(f, "%s %s%d %s %s %d\n", ch, m->note ? "note" : "cc", m->num, MA_NAME[(int)m->act], uses_mod(m->act) ? MM_NAME[m->mod + 2] : "-", m->arg);
    }
    return safe_close(&sf, 1) ? 0 : -1;
}

static void midimap_load(void)
{
    midimap_default();
    char path[600], line[160];
    midimap_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    nmap = 0;
    while (fgets(line, sizeof line, f) && nmap < MAXMAP) {
        char ch[8], src[16], act[16], mod[16];
        int arg = 0;
        if (line[0] == '#' || sscanf(line, "%7s %15s %15s %15s %d", ch, src, act, mod, &arg) < 4) continue;
        int chn = ch[0] == '*' ? 0 : atoi(ch), note = !strncmp(src, "note", 4), num;
        if (note) num = atoi(src + 4);
        else if (!strncmp(src, "cc", 2)) num = atoi(src + 2);
        else continue;
        /* a line edited by hand: what isn't MIDI, or a value no action has, is left out */
        if ((ch[0] != '*' && (chn < 1 || chn > 16)) || num < 0 || num > 127 || arg < -16 || arg > 16) continue;
        MidiMap m = {(signed char)(chn - 1), (unsigned char)note, (unsigned char)num, -1, -3, (signed char)arg};
        for (int a = 0; a < MA_N; a++) if (!strcmp(act, MA_NAME[a])) m.act = (signed char)a;
        if (!strcmp(act, "MIX")) m.act = MA_MIX; /* LEVEL's old name, in an older midimap.txt */
        for (int k = 0; k < NMOD + 2; k++) if (!strcmp(mod, MM_NAME[k])) m.mod = (signed char)(k - 2);
        if (m.act >= 0 && !uses_mod(m.act)) m.mod = 0;
        if (m.act < 0 || m.mod < -2 || (m.act == MA_PARAM && (arg < 0 || arg >= NPARAM))) continue;
        mtab[nmap++] = m;
    }
    fclose(f);
}

/* the module a mapping means, for a message on channel ch; -1 none */
static int map_mod(const MidiMap *m, int ch)
{
    if (m->mod == MM_PAGE) return focus_mod;
    if (m->mod == MM_CHAN) return ch == 0 ? focus_mod : ch <= NMOD ? ch - 1 : ch <= 2 * NMOD ? ch - 1 - NMOD : -1;
    return m->mod;
}

static void midi_apply(const MidiMap *m, int ch, int val, int rise)
{
    float v = val / 127.f;
    int mod = map_mod(m, ch);
    char b[48];
    switch (m->act) {
    case MA_PARAM: {
        /* by channel: 2-5 the boxes' board knobs, 6-9 their DEEP pages; 1 the box on screen (its
         * DEEP page while that is open) */
        int k = m->arg;
        if (m->mod == MM_CHAN && k < NBOARD && (ch > NMOD || (ch == 0 && overlay == OV_DEEP))) k += NBOARD;
        if (mod < 0 || k >= NPARAM || !param_used(mod, k)) return;
        ModState *ms = &base.m[mod];
        ms->p[ms->algo][k] = v;
        eng_info(mod)->fmt(ms->algo, k, v, &base, b, sizeof b);
        toast("%s %s  %s", eng_info(mod)->name, eng_info(mod)->pname[ms->algo][k], b);
    } break;
    case MA_MIX:
        if (mod < 0) return;
        base.m[mod].mix = v;
        toast("%s LEVEL  %.0f%%", eng_info(mod)->name, v * 100.f);
        break;
    case MA_ALGO: {
        if (mod < 0) return;
        int na = eng_info(mod)->nalgo, a = val * na / 128;
        if (a == base.m[mod].algo) return;
        base.m[mod].algo = a;
        toast("%s: %s", eng_info(mod)->name, eng_info(mod)->algo[a]);
    } break;
    case MA_ALGOSTEP: if (mod >= 0 && rise) algo_step(mod, m->arg); return;
    case MA_BYPASS: if (mod >= 0 && rise) bypass_toggle(mod); return;
    case MA_FREEZE: if (rise) freeze_toggle(m->arg); return;
    case MA_MASTER:
        switch (m->arg) {
        case 0: base.in_db = -24.f + 48.f * v; toast("IN %+.1f dB", base.in_db); break;
        case 1: base.out_db = -24.f + 48.f * v; toast("OUT %+.1f dB", base.out_db); break;
        case 2: base.dry = v; toast("DRY %.0f%%", v * 100.f); break;
        case 3: base.bpm = roundf(40.f + 200.f * v); toast("TEMPO %.0f BPM", base.bpm); break;
        case 4: base.loop = v; toast("LOOP %.0f%%", v * 100.f); break;
        default: return;
        }
        break;
    case MA_ORDER:
        if (!rise) return;
        base.order = wrap(base.order + m->arg, NORDER);
        toast("ORDER %s", eng_order_name(base.order));
        break;
    case MA_PAGE: if (rise) { overlay = OV_NONE; set_col(col + m->arg); } return;
    case MA_PAGETO: if (rise) { overlay = OV_NONE; set_col(m->arg); } return;
    case MA_PRESET: if (rise) load_factory_or_slot(m->arg); return;
    case MA_SAVE: if (rise) save_slot(preset_slot); return;
    case MA_TAP: if (rise) tap_tempo(); return;
    case MA_STICK: if (rise) stick_toggle(m->arg, -1); return;
    case MA_MORPH: morph_at = v; toast(morph_to < 0 ? "MORPH %.0f%%  (NO SLOT CHOSEN: MOTION)" : "MORPH %.0f%%", v * 100.f); break;
    case MA_THROW: if (m->arg >= 0 && m->arg < NTHROW) throw_set(&throw_midi, m->arg, m->note ? val > 0 : val >= 64); return;
    case MA_JOG: {
        /* relative: 1..63 up, 65..127 down (two's complement); 64 nothing */
        int d = val < 64 ? val : val - 128;
        for (int i = 0; i < abs(d) && i < 16; i++) adjust(d > 0 ? 1 : -1, 0);
        return;
    }
    default: return;
    }
    changed();
}

/* MIDI LEARN: the control chosen on the board, as a mapping */
static int learn_target(MidiMap *m)
{
    if (learn_custom) { m->act = learn_act; m->mod = learn_mod; m->arg = learn_arg; return 1; }
    if (overlay == OV_DEEP) {
        int idx[NDEEP], nd = deep_rows(col, idx);
        if (!nd) return 0;
        m->act = MA_PARAM, m->mod = (signed char)col, m->arg = (signed char)idx[ov_sel[OV_DEEP] < nd ? ov_sel[OV_DEEP] : nd - 1];
        return 1;
    }
    m->mod = 0;
    m->arg = 0;
    if (col == COL_MASTER) {
        static const int R[] = {MR_IN, MR_OUT, MR_DRY, MR_TEMPO, MR_LOOP};
        for (int i = 0; i < 5; i++) if (sel[col] == R[i]) { m->act = MA_MASTER; m->arg = (signed char)i; return 1; }
        if (sel[col] == MR_ORDER) { m->act = MA_ORDER; m->arg = 1; return 1; }
        if (sel[col] == MR_SLOT) { m->act = MA_PRESET; m->arg = 1; return 1; }
        return 0;
    }
    m->mod = (signed char)col;
    int r = sel[col];
    if (r == R_ALGO) m->act = m->note ? MA_ALGOSTEP : MA_ALGO, m->arg = 1;
    else if (r == R_MIX) m->act = MA_MIX;
    else m->act = MA_PARAM, m->arg = (signed char)(r - R_K1);
    return 1;
}

static void learn_name(const MidiMap *m, char *o, int n)
{
    if (m->act == MA_MASTER) { static const char *const N[] = {"IN", "OUT", "DRY", "TEMPO", "LOOP"}; snprintf(o, n, "MASTER %s", m->arg >= 0 && m->arg < 5 ? N[(int)m->arg] : "-"); return; }
    if (m->act == MA_THROW) { snprintf(o, n, "%s", m->arg >= 0 && m->arg < NTHROW ? THROW_NAME[(int)m->arg] : "-"); return; }
    if (m->act == MA_ORDER) { snprintf(o, n, "ORDER"); return; }
    if (m->act == MA_PRESET) { snprintf(o, n, "PRESET"); return; }
    if (m->act == MA_FREEZE) { snprintf(o, n, "FREEZE %s", m->arg == 2 ? "ALL" : m->arg ? "REVERB" : "DELAY"); return; }
    if (m->act == MA_STICK) { snprintf(o, n, "STICKS %s", m->arg == 2 ? "HOLD" : m->arg ? "LATCH" : "MATRIX"); return; }
    if (m->act == MA_TAP) { snprintf(o, n, "TAP TEMPO"); return; }
    if (m->act == MA_SAVE) { snprintf(o, n, "SAVE"); return; }
    if (m->act > MA_BYPASS) { snprintf(o, n, "%s", MA_NAME[(int)m->act]); return; }
    const ModInfo *mi = eng_info(m->mod < 0 ? focus_mod : m->mod);
    if (m->act == MA_BYPASS) { snprintf(o, n, "%s FOOTSWITCH", mi->name); return; }
    if (m->act == MA_ALGOSTEP) { snprintf(o, n, "%s ALGO %s", mi->name, m->arg > 0 ? "+" : "-"); return; }
    if (m->act == MA_PARAM) snprintf(o, n, "%s P%d %s", mi->name, m->arg + 1, mi->pname[base.m[m->mod].algo][m->arg]);
    else snprintf(o, n, "%s %s", mi->name, m->act == MA_MIX ? "LEVEL" : "ALGO");
}

static void learn_on(int on)
{
    midi_learn = on;
    learn_custom = 0;
    learn_last = -1;
    throw_midi = 0;
    toast(on ? "MIDI LEARN ON" : "MIDI LEARN OFF");
}

/* what the pending target is mapped from now, for the banner */
static void learn_now(const MidiMap *t, char *o, int n)
{
    int k = 0;
    o[0] = 0;
    for (int i = 0; i < nmap && k < 3; i++) {
        const MidiMap *m = &mtab[i];
        if (m->act != t->act || m->arg != t->arg) continue;
        if (uses_mod(m->act) && m->mod != t->mod && m->mod >= 0) continue;
        char c[8];
        if (m->ch < 0) snprintf(c, sizeof c, "*"); else snprintf(c, sizeof c, "%d", m->ch + 1);
        size_t l = strlen(o);
        snprintf(o + l, n - l, "%s%s %d CH %s", k ? ", " : "", m->note ? "NOTE" : "CC", m->num, c);
        k++;
    }
    if (!k) snprintf(o, n, "NOT MAPPED");
}

static void midi_act(const MidiEv *e)
{
    if (e->type == MIDI_PROGRAM && !midi_learn) { /* a program change: its slot, 1-16 (any channel; 17 is 1 again) */
        midi_seen = 1, midi_flash = SDL_GetTicks() + 120;
        preset_slot = e->num & 15;
        load_factory_or_slot(0);
        return;
    }
    if (e->type != MIDI_CC && e->type != MIDI_NOTE) return; /* (the clock, start and stop: mclock's, on the reader's thread) */
    int src = e->note, ch = e->ch, num = e->num & 127, val = e->val & 127;
    int rise = val >= 64 && mlast[src][ch][num] < 64;
    mlast[src][ch][num] = (unsigned char)val;
    midi_seen = 1;
    midi_flash = SDL_GetTicks() + 120;
    if (perf_level() >= PERF_DETAIL) perf_log("MIDI", "ch %d %s %d = %d", ch + 1, src ? "note" : "cc", num, val);
    if (midi_learn) {
        if (src && val == 0) return; /* a note's release */
        int id = src << 12 | ch << 8 | num;
        if (id == learn_last) return;    /* still turning the knob just learned */
        MidiMap m = {(signed char)ch, (unsigned char)src, (unsigned char)num, 0, 0, 0};
        if (!learn_target(&m)) { toast("LEARN: CHOOSE A CONTROL OR PRESS A BUTTON"); return; }
        learn_last = id;
        /* the new one replaces whatever that CC / note did */
        for (int i = 0; i < nmap; i++)
            if (mtab[i].note == m.note && mtab[i].num == m.num && (mtab[i].ch < 0 || mtab[i].ch == m.ch)) mtab[i--] = mtab[--nmap];
        if (nmap == MAXMAP) { toast("THE MIDI MAP IS FULL (%d)", MAXMAP); return; }
        mtab[nmap++] = m;
        char nm[64];
        learn_name(&m, nm, sizeof nm);
        toast("LEARNED %s %d CH %d: %s%s", src ? "NOTE" : "CC", num, ch + 1, nm, midimap_save() ? " (NOT SAVED: CARD FULL?)" : "");
        return;
    }
    for (int i = 0; i < nmap; i++) {
        const MidiMap *m = &mtab[i];
        if (m->note != src || m->num != num || (m->ch >= 0 && m->ch != ch)) continue;
        midi_apply(m, ch, val, rise);
    }
}

static void midi_event(const MidiEv *e)
{
    if (e->type != MIDI_PROGRAM && e->type != MIDI_CC && e->type != MIDI_NOTE) return;
    undo_keep();
    midi_act(e);
    undo_now(e->type == MIDI_PROGRAM ? 0 : UK_MIDI + (e->note << 12 | e->ch << 8 | (e->num & 127)));
}

static void repeats(void)
{
    Uint32 now = SDL_GetTicks();
    if (held[BI_SELECT] && !sel_long && now - sel_down_at > 1000) { sel_long = 1; if (overlay != OV_DEEP) overlay = OV_NONE; learn_on(!midi_learn); }
    if (midi_learn || uap_is_open() || upd_open) return;
    /* brickio's padnav paces the repeats: the D-pad steady, X / B faster the longer they're held (not with L2) */
    PnAction r[8];
    int n = pn_tick(&nav, now, r, 8);
    for (int i = 0; i < n; i++) {
        BiButton b = (BiButton)r[i].button;
        if (!held[b] || throw_btn[b]) continue;
        if (np_is_open()) { if (b <= BI_RIGHT) name_button(b); continue; }
        int turn = overlay ? b == BI_LEFT || b == BI_RIGHT : b == BI_X || b == BI_B;
        if (!turn) {
            if (b == BI_X || b == BI_B) continue; /* in an overlay: B closes, X does nothing */
            if (overlay) move_row(b == BI_UP ? -1 : 1);
            else if (b == BI_UP || b == BI_DOWN) board_move(0, b == BI_UP ? -1 : 1);
            else board_move(b == BI_LEFT ? -1 : 1, 0);
        } else if (!(col == COL_MASTER && !overlay && (sel[col] == MR_SLOT || sel[col] == MR_TOGS))) {
            undo_keep();
            adjust(b == BI_LEFT || b == BI_B ? -1 : 1, r[i].speed == PN_COARSE || (overlay && r[i].repeat > 12));
            undo_now(b == BI_X || b == BI_B ? UK_TURN : UK_ROW);
        }
    }
}

/* desktop: the keyboard as the device's buttons and sticks */
static void keyboard(const SDL_Event *e)
{
    if (e->type != SDL_KEYDOWN && e->type != SDL_KEYUP) return;
    if (e->key.repeat) return;
    int down = e->type == SDL_KEYDOWN;
    BiButton b = BI_NONE;
    switch (e->key.keysym.sym) {
    case SDLK_UP: b = BI_UP; break;
    case SDLK_DOWN: b = BI_DOWN; break;
    case SDLK_LEFT: b = BI_LEFT; break;
    case SDLK_RIGHT: b = BI_RIGHT; break;
    case SDLK_z: b = BI_A; break;
    case SDLK_x: b = BI_B; break;
    case SDLK_a: b = BI_X; break;
    case SDLK_s: b = BI_Y; break;
    case SDLK_q: b = BI_L1; break;
    case SDLK_e: b = BI_R1; break;
    case SDLK_1: b = BI_L2; break;
    case SDLK_3: b = BI_R2; break;
    case SDLK_TAB: b = BI_SELECT; break;
    case SDLK_RETURN: b = BI_START; break;
    case SDLK_ESCAPE: b = BI_MENU; break;
    case SDLK_f: b = BI_L3; break;
    case SDLK_g: b = BI_R3; break;
    case SDLK_5: b = BI_F1; break;
    case SDLK_6: b = BI_F2; break;
    case SDLK_h: b = BI_HOME; break;
    case SDLK_i: sy[0] = down ? 1.f : 0.f; return;
    case SDLK_k: sy[0] = down ? -1.f : 0.f; return;
    case SDLK_j: sx[0] = down ? -1.f : 0.f; return;
    case SDLK_l: sx[0] = down ? 1.f : 0.f; return;
    case SDLK_KP_8: sy[1] = down ? 1.f : 0.f; return;
    case SDLK_KP_2: sy[1] = down ? -1.f : 0.f; return;
    case SDLK_KP_4: sx[1] = down ? -1.f : 0.f; return;
    case SDLK_KP_6: sx[1] = down ? 1.f : 0.f; return;
    default: return;
    }
    button(b, down);
}

/* ================================================================ drawing */
#define C_BG 0x1c1d20
#define C_PANEL 0x15171f
#define C_PANEL2 0x1d2030
#define C_LINE 0x2c3044
#define C_TEXT 0xe4e7f0
#define C_DIM 0x7c8398
#define C_ACC 0x8a7dff
#define C_GOOD 0x6ee7a0
#define C_BAD 0xff5a6e
static const uint32_t MODCOL[NMOD] = {0xe8961e, 0x6a4fd0, 0x2fb04a, 0x1f78d6}; /* the name bands */
static const uint32_t AXCOL[NAX] = {0xff7ab6, 0xffd15a, 0x5ad1ff, 0x8affc1};
static const char *const AXN[NAX] = {"LX", "LY", "RX", "RY"};
static const uint32_t MOCOL[NMOTION] = {0xc9a6ff, 0xffa65a, 0xa8e05a};
static const char *const MON[NMOTION] = {"M1", "M2", "M3"};

static void text_c(int cx, int y, const char *s, uint32_t c, int font) { gfx_text(cx - gfx_text_w(s, font) / 2, y, s, c, font); }
static void text_r(int rx, int y, const char *s, uint32_t c, int font) { gfx_text(rx - gfx_text_w(s, font), y, s, c, font); }

/* fit a string into w pixels of the small font */
static void fit(char *s, int w)
{
    int max = w / 9;
    if ((int)strlen(s) > max && max > 2) s[max - 1] = '.', s[max] = 0;
}

/* an X/Y pad: the stored setting as a ring, where the sticks have it as a dot, a line between */
static void xy_pad(int x, int y, int sz, float bx, float by, float lx, float ly, uint32_t col_, const char *xl, const char *yl, int big)
{
    gfx_fill(x, y, sz, sz, 0x0e1119);
    gfx_rect(x, y, sz, sz, 1, C_LINE);
    for (int g = 1; g < 4; g++) {
        gfx_fill(x + sz * g / 4, y + 1, 1, sz - 2, 0x171b28);
        gfx_fill(x + 1, y + sz * g / 4, sz - 2, 1, 0x171b28);
    }
    float px = x + 6 + bx * (sz - 12), py = y + sz - 6 - by * (sz - 12);
    float qx = x + 6 + lx * (sz - 12), qy = y + sz - 6 - ly * (sz - 12);
    gfx_fill_a((int)qx, y + 1, 1, sz - 2, col_, 70);
    gfx_fill_a(x + 1, (int)qy, sz - 2, 1, col_, 70);
    if (fabsf(px - qx) > 1.f || fabsf(py - qy) > 1.f) gfx_line(px, py, qx, qy, big ? 2.f : 1.2f, gfx_mix(C_LINE, col_, 0.6f));
    gfx_ring(px, py, big ? 8.f : 5.f, big ? 2.f : 1.5f, gfx_mix(C_DIM, col_, 0.3f));
    gfx_disc(qx, qy, big ? 7.f : 4.f, col_);
    if (big && xl && *xl) {
        gfx_text(x + 4, y + sz + 2, xl, C_DIM, FONT_SMALL);
        text_r(x + sz - 2, y - 22, yl, C_DIM, FONT_SMALL);
    }
}

/* ---------------------------------------------------------------- knobs and sliders */
/* ---------------------------------------------------------------- the board's look: raw-aluminium
 * boxes with black lettering, black knurled knobs with a pointer nub, chrome footswitches,
 * a Dymo-tape readout, and two joystick gimbals on the master box for the sticks. */
#define INK 0x08090a         /* the lettering */
#define INK_LIGHT 0xe9eaeb   /* the lit edge of a dot punched in the metal */
#define ACCENT 0xff9a1f      /* what is selected */
#define BOARD 0x15171d
#define KNOB_A0 (0.75f * TFX_PI)   /* 7:30 */
#define KNOB_SPAN (1.5f * TFX_PI)  /* to 4:30 */

#define PED_W 196
#define PED_Y 36
#define PED_H 724
#define PED_X(k) (10 + (k) * (PED_W + 10))
#define MST_X PED_X(4)
#define MST_W (W - 10 - MST_X)

static void knob_pt(float cx, float cy, float r, float v, float *x, float *y)
{
    float a = KNOB_A0 + KNOB_SPAN * v;
    *x = cx + r * cosf(a);
    *y = cy + r * sinf(a);
}

static uint32_t hash32(uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352d; x ^= x >> 15; x *= 0x846ca68b; x ^= x >> 16;
    return x;
}

/* the board and the five boxes, made once: speckled metal, rounded corners, lit top edges */
static uint32_t *bg;
static void make_bg(void)
{
    bg = malloc(sizeof(uint32_t) * W * H);
    if (!bg) return;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint32_t h = hash32((uint32_t)(y * W + x) * 2654435761u);
            int v = 0x17 + (int)(h & 3);                     /* the board: dark, faintly grainy */
            bg[y * W + x] = (uint32_t)(v << 16 | v << 8 | (v + 5));
        }
    for (int k = 0; k < 5; k++) {
        int x0 = PED_X(k), w = k < 4 ? PED_W : MST_W, y0 = PED_Y, h = PED_H, rr = 12;
        for (int y = y0; y < y0 + h; y++)
            for (int x = x0; x < x0 + w; x++) {
                /* the rounded corners */
                int dx = x < x0 + rr ? x0 + rr - x : x >= x0 + w - rr ? x - (x0 + w - rr - 1) : 0;
                int dy = y < y0 + rr ? y0 + rr - y : y >= y0 + h - rr ? y - (y0 + h - rr - 1) : 0;
                if (dx * dx + dy * dy > rr * rr) continue;
                uint32_t hsh = hash32((uint32_t)(y * 7919 + x * 104729 + k));
                int v = 0xbe + (int)(hsh % 22) - 11;          /* the blast's speckle */
                if ((hsh >> 8) % 97 == 0) v -= 38;              /* a pit here and there */
                v += (int)(10.f * (1.f - (float)(y - y0) / h)); /* a little lighter at the top */
                int edge = x - x0 < 2 || y - y0 < 2 ? 22 : (x0 + w - x <= 3 || y0 + h - y <= 3) ? -45 : 0;
                v = v + edge;
                v = v < 0 ? 0 : v > 255 ? 255 : v;
                bg[y * W + x] = (uint32_t)(v << 16 | v << 8 | (v + 2 > 255 ? 255 : v + 2));
            }
        /* its shadow on the board */
        for (int y = y0 + h; y < y0 + h + 4 && y < H; y++)
            for (int x = x0 + 4; x < x0 + w + 2 && x < W; x++) bg[y * W + x] = 0x0a0b0e;
    }
}

/* lettering on the metal: solid black, dead straight, so it can be read at arm's length */
static int stamp(int x, int y, const char *s, int big, int spacing)
{
    int font = big ? FONT_LARGE : FONT_SMALL, cw = (big ? 16 : 9) + spacing;
    char ch[2] = {0, 0};
    for (int i = 0; s[i]; i++) {
        ch[0] = s[i];
        gfx_text(x + i * cw, y, ch, INK, font);
    }
    return (int)strlen(s) * cw;
}
static int stamp_w(const char *s, int big, int spacing) { return (int)strlen(s) * ((big ? 16 : 9) + spacing); }
static void stamp_c(int cx, int y, const char *s, int big, int spacing) { stamp(cx - stamp_w(s, big, spacing) / 2, y, s, big, spacing); }

/* a black knurled knob with a pointer nub; the stored value as a small punched dot on the metal,
 * the stick's colour beside the nub while a stick moves it */
static void knob(int cx, int cy, int r, float stored, float lv, uint32_t axc, int used, int selected)
{
    if (selected) gfx_ring(cx, cy, r + 15, 2.5f, ACCENT);
    if (used) {
        float dx_, dy_;
        knob_pt(cx, cy, r + 10, stored, &dx_, &dy_);
        gfx_disc(dx_ + 1, dy_ + 1, 2.2f, INK_LIGHT);
        gfx_disc(dx_, dy_, 2.2f, INK);
    }
    gfx_disc(cx + 2, cy + 3, r + 1, 0x7d7f82); /* its shadow on the metal */
    /* the pointer nub */
    float a = KNOB_A0 + KNOB_SPAN * (used ? lv : 0.5f);
    /* the teardrop: the cap tapers into its pointer */
    float tip[6] = {cx + (r + 12) * cosf(a), cy + (r + 12) * sinf(a), cx + (r - 2) * cosf(a - 0.62f), cy + (r - 2) * sinf(a - 0.62f),
                    cx + (r - 2) * cosf(a + 0.62f), cy + (r - 2) * sinf(a + 0.62f)};
    gfx_tri(tip[0] + 2, tip[1] + 3, tip[2] + 2, tip[3] + 3, tip[4] + 2, tip[5] + 3, 0x7d7f82);
    gfx_tri(tip[0], tip[1], tip[2], tip[3], tip[4], tip[5], 0x1b1c1f);
    gfx_disc(cx, cy, r, 0x1b1c1f);
    for (int i = 0; i < 48; i++) { /* the knurling */
        float t = i * TFX_2PI / 48.f;
        gfx_disc(cx + (r - 1.5f) * cosf(t), cy + (r - 1.5f) * sinf(t), 1.f, 0x3c3e43);
    }
    gfx_disc(cx, cy, r - 4, 0x26272b);
    gfx_disc(cx, cy, r - 7, 0x1e1f23);
    /* the gloss: a soft sheen and a bright streak, as on a lacquered cap */
    gfx_disc(cx - r * 0.2f, cy - r * 0.28f, r * 0.42f, 0x2b2c31);
    gfx_line(cx - r * 0.55f, cy - r * 0.12f, cx + r * 0.05f, cy - r * 0.42f, r > 20 ? 3.f : 2.f, 0x8d9096);
    gfx_line(cx + r * 0.1f, cy + r * 0.45f, cx + r * 0.45f, cy + r * 0.3f, 1.5f, 0x4a4c52);
    if (!used) return;
    float px = cx + (r - 3) * cosf(a), py = cy + (r - 3) * sinf(a);
    gfx_line(cx + r * 0.35f * cosf(a), cy + r * 0.35f * sinf(a), px, py, r > 20 ? 3.f : 2.f, 0xf4f4f4);
    if (fabsf(lv - stored) > 0.004f) gfx_disc(cx + (r + 13) * cosf(a), cy + (r + 13) * sinf(a), 3.5f, axc);
}

/* the LED: a ribbed lens in its bezel, lit or dark */
static void led(int cx, int cy, uint32_t c, int lit)
{
    gfx_disc(cx + 1, cy + 2, 13.f, 0x7d7f82);
    gfx_disc(cx, cy, 13.f, 0x2a2b2e);
    uint32_t lens = lit ? c : gfx_mix(0x1c1d20, c, 0.22f);
    gfx_disc(cx, cy, 11.f, lens);
    for (int i = 3; i <= 9; i += 3) gfx_ring(cx, cy, (float)i, 1.f, gfx_mix(lens, lit ? 0xffffff : 0x000000, 0.25f));
    if (lit) gfx_ring(cx, cy, 14.f, 2.f, gfx_mix(0x9a9c9f, c, 0.5f));
    gfx_disc(cx - 3, cy - 4, 2.f, lit ? 0xffffff : 0x8a8c90);
}

/* a mini toggle on its nut: lever up (1) or down (0), the letter beside it, 1 and 0 stamped */
static void toggle(int cx, int cy, const char *letter, int up, int selected)
{
    if (selected) gfx_rect(cx - 30, cy - 44, 52, 88, 2, ACCENT);
    stamp_c(cx, cy - 44, "1", 0, 0);
    stamp_c(cx, cy + 22, "0", 0, 0);
    stamp(cx - 26, cy - 11, letter, 0, 0);
    float hx[12];
    for (int i = 0; i < 6; i++) hx[2 * i] = cx + 13 * cosf(i * TFX_PI / 3 + 0.5f), hx[2 * i + 1] = cy + 13 * sinf(i * TFX_PI / 3 + 0.5f);
    gfx_poly(hx, 6, 0x9fa1a4);
    gfx_ring(cx, cy, 12.f, 1.f, 0x6a6c70);
    gfx_disc(cx, cy, 8.f, 0xc9cbce);
    gfx_disc(cx, cy, 5.f, 0x55575b);
    float ty = up ? cy - 17 : cy + 17;
    gfx_line(cx + 1, cy + 1, cx + 1, ty + 1, 5.f, 0x55575b);
    gfx_line(cx, cy, cx, ty, 5.f, 0xe6e7e9);
    gfx_disc(cx, ty, 4.5f, 0xf6f7f8);
}

/* a chrome footswitch on its nut */
static void footswitch(int cx, int cy, int pressed)
{
    float hx[12];
    for (int i = 0; i < 6; i++) hx[2 * i] = cx + 26 * cosf(i * TFX_PI / 3), hx[2 * i + 1] = cy + 26 * sinf(i * TFX_PI / 3);
    gfx_poly(hx, 6, 0xb9bbbe);
    gfx_disc(cx, cy, 21.f, 0x8e9094);
    gfx_disc(cx, cy, 17.f, pressed ? 0xc7c9cc : 0xe2e4e6);
    gfx_disc(cx - 5, cy - 6, 7.f, 0xf8f9fa);
    gfx_ring(cx, cy, 17.f, 1.5f, 0x6f7175);
}

/* a strip of Dymo tape: raised white capitals on black */
static void dymo(int cx, int y, const char *s, uint32_t tape)
{
    char b[48];
    snprintf(b, sizeof b, "%s", s);
    fit(b, PED_W - 30);
    int w = gfx_text_w(b, FONT_SMALL) + 20;
    gfx_fill(cx - w / 2 + 2, y + 2, w, 26, 0x55575b);
    gfx_fill(cx - w / 2, y, w, 26, tape);
    gfx_fill(cx - w / 2, y + 3, w, 1, gfx_mix(tape, 0xffffff, 0.12f));
    text_c(cx, y + 2, b, 0xf2f2f2, FONT_SMALL);
}

/* a Janus-style joystick: the gimbal plate, the boot, the stick leaning where it is pushed */
static void screen_led(int cx, int cy, float r, uint32_t c);
static const float RCX[4] = {-1.f, -1.f, 1.f, 1.f}, RCY[4] = {1.f, -1.f, -1.f, 1.f}; /* UL LL LR UR */
static uint32_t led_bar[8], led_ring[8], led_f[2];
static float led_pt[2][2];      /* the sticks' parameter points, -1..1 */
static uint32_t led_pcol[2];
/* s: which stick (its ring LEDs and parameter point from led_model), -1 none */
static void joystick(int cx, int cy, int sz, float jx, float jy, uint32_t c, int s)
{
    int h = sz / 2;
    gfx_fill(cx - h + 3, cy - h + 3, sz, sz, 0x6f7174);
    gfx_fill(cx - h, cy - h, sz, sz, 0x141518);
    for (int k = 0; k < 4; k++) { /* the ring's four LEDs in the corners (UL LL LR UR) */
        int lx = cx + (int)(RCX[k] * (h - 9)), ly = cy - (int)(RCY[k] * (h - 9));
        if (s >= 0) screen_led(lx, ly, 4.f, led_ring[4 * s + k]);
        else gfx_disc(lx, ly, 3.f, 0x3a3c40);
    }
    gfx_disc(cx, cy, h - 8, 0x0a0a0c);
    gfx_ring(cx, cy, h - 8, 3.f, 0x2b2d31);
    gfx_disc(cx, cy, h - 18, 0x1d1e22); /* the rubber boot */
    gfx_ring(cx, cy, h * 0.45f, 1.5f, 0x26272b);
    if (s >= 0) { /* where the stick's parameters are now: a cross-hair in the box's colour */
        float px = cx + led_pt[s][0] * (h - 18), py = cy - led_pt[s][1] * (h - 18);
        uint32_t pc = gfx_mix(led_pcol[s], 0xffffff, 0.25f);
        gfx_line(px - 7, py, px + 7, py, 2.f, pc);
        gfx_line(px, py - 7, px, py + 7, 2.f, pc);
        gfx_ring(px, py, 5.f, 1.5f, pc);
    }
    float tx = cx + jx * (h - 22), ty = cy - jy * (h - 22);
    gfx_line(cx, cy, tx, ty, 9.f, 0x2e3035);
    gfx_disc(tx + 2, ty + 3, 12.f, 0x050506);
    gfx_disc(tx, ty, 12.f, 0x2a2b30);
    gfx_disc(tx - 3, ty - 4, 5.f, 0x4a4c52);
    gfx_ring(tx, ty, 12.f, 2.f, c);
}

static void hslider(int x, int y, int w, float stored, float lv, uint32_t col_, uint32_t axc, int thick)
{
    gfx_fill(x, y, w, thick, 0x0e1119);
    gfx_fill(x, y, (int)(w * stored), thick, gfx_mix(C_LINE, col_, 0.7f));
    gfx_fill(x + (int)(w * stored) - 2, y - 3, 4, thick + 6, col_);
    if (fabsf(lv - stored) > 0.004f) gfx_fill(x + (int)(w * lv) - 2, y - 5, 4, thick + 10, axc);
}

/* what moves parameter k of module m now, a stick axis or else a modulator (NULL: none; k -1: LEVEL) */
static const char *axis_of(int m, int k, uint32_t *c)
{
    if (!stick_matrix) {
        if (m == focus_mod && k >= 0 && k < 4) { *c = AXCOL[k]; return AXN[k]; }
    } else
        for (int ax = 0; ax < NAX; ax++)
            for (int s = 0; s < 2; s++)
                if (matrix[ax][s].mod == m && matrix[ax][s].param == k) { *c = AXCOL[ax]; return AXN[ax]; }
    for (int i = 0; i < NMOTION; i++)
        for (int s = 0; s < 2; s++)
            if (mo[i].to[s].mod == m && mo[i].to[s].param == k) { *c = MOCOL[i]; return MON[i]; }
    return NULL;
}

/* pass 0: the box as it stands (drawn into the cache when something on it changes); pass 1: what
 * moves with the sound (the level bar), every frame */
static void pedal(int x, int m, int pass)
{
    static const char *const CODE[NMOD] = {"TF0101", "TF0401", "TF0501", "TF0901"};
    const ModInfo *mi = eng_info(m);
    const ModState *ms = &base.m[m];
    int a = ms->algo, on = !off_now(m), focused = col == m && !overlay, s = sel[m];
    int y = PED_Y;
    if (pass) {
        if (route_which() != RP_CHAIN) {
            /* routed: the module's input and output, under the name (as MASTER's IN / OUT), green / amber / red */
            for (int k = 0; k < 2; k++) {
                float lv = k ? vu_lane_out[m] : vu_lane_in[m], db = lin2db(lv + 1e-9f);
                int seg = 16, lit = (int)(clampf((db + 48.f) / 48.f, 0.f, 1.f) * seg + 0.5f);
                int my = y + 32 + k * 15, bx = x + 50, bw = PED_W - 50 - 14;
                float sw = (float)bw / seg;
                stamp(x + 14, my - 9, k ? "OUT" : "IN", 0, 0);
                gfx_fill(bx - 2, my - 2, bw + 4, 10, 0x101114);
                for (int g = 0; g < seg; g++) {
                    float sdb = -48.f + 48.f * (g + 1) / seg;
                    uint32_t on = sdb > -3.f ? 0xff3a2a : sdb > -12.f ? 0xffb020 : 0x3ad06a;
                    gfx_fill(bx + (int)(g * sw), my, (int)sw - 1, 6, g < lit ? on : gfx_mix(0x101114, on, 0.18f));
                }
            }
        }
        /* the level, a thin bar under the readout */
        float t = clampf((lin2db(vu_mod[m] + 1e-9f) + 48.f) / 48.f, 0.f, 1.f);
        gfx_fill(x + 30, y + 598, PED_W - 60, 3, 0x7a7c80);
        gfx_fill(x + 30, y + 598, (int)((PED_W - 60) * t), 3, on ? 0x2f3135 : 0x8a8c90);
        return;
    }
    if (focused) gfx_rect(x - 4, y - 4, PED_W + 8, PED_H + 8, 3, ACCENT);
    char b[64], v[48];

    /* the maker and the box's name, stamped across the top */
    stamp(x + 14, y + 10, "TRIMFX", 0, 2);
    snprintf(b, sizeof b, "%s", mi->name);
    stamp(x + PED_W - 14 - stamp_w(b, 0, 2), y + 10, b, 0, 2);

    /* the four big knobs (the sticks' four); the rest is on the DEEP pop-up (F1) */
    for (int k = 0; k < 4; k++) {
        int cx = x + PED_W / 4 + (k & 1) * PED_W / 2 + 1, cy = y + 104 + (k >> 1) * 168;
        int used = param_used(m, k);
        uint32_t axc = ACCENT;
        const char *ax = axis_of(m, k, &axc);
        knob(cx, cy, 31, ms->p[a][k], live.m[m].p[a][k], axc, used, focused && s == R_K1 + k);
        snprintf(b, sizeof b, "%s", used ? mi->pname[a][k] : "");
        fit(b, PED_W / 2 - 4);
        stamp_c(cx, cy + 46, b, 0, 1);
        if (ax) { /* which stick: a small painted dot and its letters */
            gfx_disc(cx - 40, cy - 44, 5.f, axc);
            stamp(cx - 32, cy - 55, ax, 0, 0);
        }
    }

    /* the algorithm: a big selector knob, its name stamped under it */
    int acx = x + 58, acy = y + 462;
    float apos = mi->nalgo > 1 ? (float)a / (mi->nalgo - 1) : 0.f;
    for (int i = 0; i < mi->nalgo; i++) { /* a punched dot for each position */
        float px, py;
        knob_pt(acx, acy, 46, mi->nalgo > 1 ? (float)i / (mi->nalgo - 1) : 0.f, &px, &py);
        gfx_disc(px + 1, py + 1, 2.f, INK_LIGHT);
        gfx_disc(px, py, 2.f, i == a ? ACCENT : INK);
    }
    knob(acx, acy, 34, apos, apos, ACCENT, 1, focused && s == R_ALGO);
    snprintf(v, sizeof v, "%d", a + 1);
    stamp_c(acx, acy + 50, v, 0, 0);

    /* LEVEL */
    uint32_t axc = ACCENT;
    axis_of(m, -1, &axc);
    knob(x + 150, acy - 8, 24, ms->mix, live.m[m].mix, axc, 1, focused && s == R_MIX);
    stamp_c(x + 150, acy + 26, "LEVEL", 0, 2);

    /* the name of the algorithm, then the Dymo readout */
    snprintf(b, sizeof b, "%s", mi->algo[a]);
    stamp_c(x + PED_W / 2, y + 538, b, 0, 2);
    if (focused && s >= R_K1 && s <= R_K4 && param_used(m, s - R_K1)) {
        int k = s - R_K1;
        mi->fmt(a, k, live.m[m].p[a][k], &live, v, sizeof v);
        snprintf(b, sizeof b, "%s %s", mi->pname[a][k], v);
    } else if (focused && s == R_MIX)
        snprintf(b, sizeof b, "LEVEL %.0f%%", live.m[m].mix * 100.f);
    else if (focused && s == R_ALGO)
        snprintf(b, sizeof b, "%d/%d %s  F1:DEEP", a + 1, mi->nalgo, mi->algo[a]);
    else if ((int)strlen(mi->blurb[a]) * 9 <= PED_W - 30)
        snprintf(b, sizeof b, "%s", mi->blurb[a]);
    else /* (a longer one is on the DEEP page, whole) */
        snprintf(b, sizeof b, "LEVEL %.0f%%", live.m[m].mix * 100.f);
    dymo(x + PED_W / 2, y + 566, b, focused ? 0x14161a : 0x2a2c31);

    /* the LED, the footswitch, the serial */
    int frozen = (m == M_DELAY && base.freeze_dly) || (m == M_VERB && base.freeze_verb);
    led(x + 146, y + 622, frozen ? 0x4fb8ff : 0xffa21a, on || frozen);
    footswitch(x + 146, y + 676, !on);
    stamp(x + 16, y + 694, CODE[m], 0, 2);
    if (m == M_DELAY || m == M_VERB) toggle(x + 58, y + 640, "F", frozen, 0); /* FREEZE: L3 / R3 */
    else if (!on) stamp(x + 18, y + 620, "BYPASS", 0, 1);
}

/* pass 0: the strip as it stands (cached); pass 1: the meters and the joysticks, every frame */
static void master_strip(int x, int w, int pass)
{
    int focused = col == COL_MASTER && !overlay, y = PED_Y;
    if (!pass) {
        if (focused) gfx_rect(x - 4, y - 4, w + 8, PED_H + 8, 3, ACCENT);
        stamp_c(x + w / 2, y + 8, "TRIMFX", 0, 4);
    }
    /* the levels: input and output, left and right, with a peak hold and a clip light each */
    if (pass) {
        static float hold[2][2];
        static Uint32 hold_t[2][2], clip_t[2];
        static unsigned ic_seen, oc_seen;
        Uint32 now = SDL_GetTicks();
        UaStatus ast;
        ua_status(&ast);
        unsigned ic = ast.in_clips, oc = ast.out_clips;
        if (ic != ic_seen) ic_seen = ic, clip_t[0] = now + 2000;
        if (oc != oc_seen) oc_seen = oc, clip_t[1] = now + 2000;
        for (int k = 0; k < 2; k++) {
            const float *vu = k ? vu_out : vu_in;
            int my = y + 36 + k * 22, bx = x + 44, bw = w - 44 - 26, seg = 22;
            stamp(x + 10, my - 1, k ? "OUT" : "IN", 0, 0);
            gfx_fill(bx - 2, my - 2, bw + 4, 17, 0x101114);
            for (int c = 0; c < 2; c++) {
                float db = vu[c] > 1e-6f ? 20.f * log10f(vu[c]) : -120.f, pos = clampf((db + 48.f) / 48.f, 0.f, 1.f);
                if (pos >= hold[k][c] || (Sint32)(now - hold_t[k][c]) > 0) hold[k][c] = pos, hold_t[k][c] = now + 1500;
                int lit = (int)(pos * seg + 0.5f), hs = (int)(hold[k][c] * seg + 0.5f) - 1;
                float sw = (float)bw / seg;
                for (int sgi = 0; sgi < seg; sgi++) {
                    float sdb = -48.f + 48.f * (sgi + 1) / seg;
                    uint32_t on = sdb > -3.f ? 0xff3a2a : sdb > -12.f ? 0xffb020 : 0x3ad06a;
                    uint32_t cc = sgi < lit ? on : sgi == hs && hs > 0 ? gfx_mix(on, 0xffffff, 0.3f) : gfx_mix(0x101114, on, 0.18f);
                    gfx_fill(bx + (int)(sgi * sw), my + c * 7, (int)sw - 1, 6, cc);
                }
            }
            int clipped = (Sint32)(clip_t[k] - now) > 0;
            gfx_fill(x + w - 22, my - 1, 12, 15, clipped ? 0xff2b1a : 0x3a1a18);
        }
    }
    int ry0 = y + 86;
    for (int r = 0; r < NMROW && !pass; r++) {
        int ry = ry0 + r * 26, here = focused && sel[COL_MASTER] == r;
        char lab[24], v[48];
        switch (r) {
        case MR_IN: snprintf(lab, sizeof lab, "IN"); snprintf(v, sizeof v, "%+.1f", base.in_db); break;
        case MR_OUT: snprintf(lab, sizeof lab, "OUT"); snprintf(v, sizeof v, "%+.1f", base.out_db); break;
        case MR_DRY: snprintf(lab, sizeof lab, "DRY"); snprintf(v, sizeof v, base.dry < 0.005f ? "OFF" : "%.0f%%", base.dry * 100.f); break;
        case MR_LOOP: snprintf(lab, sizeof lab, "LOOP"); snprintf(v, sizeof v, base.loop < 0.005f ? "OFF" : "%.0f%%", base.loop * 100.f); break;
        case MR_TEMPO: snprintf(lab, sizeof lab, "BPM"); snprintf(v, sizeof v, "%.0f", base.bpm); break;
        case MR_ORDER: snprintf(lab, sizeof lab, "ORDER"); snprintf(v, sizeof v, "%d", base.order + 1); break;
        case MR_ROUTE:
            snprintf(lab, sizeof lab, "ROUTE");
            if (route_which() == RP_CHAIN) snprintf(v, sizeof v, "%s >", eng_route_name(base.route));
            else snprintf(v, sizeof v, "%s >", uar_page_preset_name(&rpage));
            break;
        case MR_SLOT: snprintf(lab, sizeof lab, "PRESET"); snprintf(v, sizeof v, "%d", preset_slot + 1); break;
        case MR_SETUP: snprintf(lab, sizeof lab, "SETUP"); snprintf(v, sizeof v, ">"); break;
        default: snprintf(lab, sizeof lab, "STICKS"); snprintf(v, sizeof v, ">"); break;
        }
        if (here) gfx_rect(x + 6, ry - 2, w - 12, 25, 2, ACCENT);
        stamp(x + 12, ry, lab, 0, 1);
        stamp(x + w - 12 - stamp_w(v, 0, 1), ry, v, 0, 1);
    }
    /* the preset's name on tape, and the chain's order */
    int ny = ry0 + NMROW * 26 + 8; /* (rows 26 apart: ten fit) */
    char nm[48];
    int tyy = ny + 90;
    if (!pass) {
    snprintf(nm, sizeof nm, "%s", eng_order_name(base.order));
    stamp_c(x + w / 2, ny, nm, 0, 0);
    snprintf(nm, sizeof nm, "%s", patch_name);
    fit(nm, w - 30);
    int tw = gfx_text_w(nm, FONT_SMALL) + 16;
    gfx_fill(x + w / 2 - tw / 2, ny + 22, tw, 24, 0x14161a);
    text_c(x + w / 2, ny + 23, nm, 0xf2f2f2, FONT_SMALL);
    /* the two joysticks: where the sticks are, and what they move */
    /* the sticks' three toggles: M matrix, L latch, H hold (the D-pad reaches them under the list; A flips, Y is HOLD) */
    int ton = focused && sel[COL_MASTER] == MR_TOGS;
    toggle(x + w / 2 - 50, tyy, "M", stick_matrix, ton && tog_sel == 0);
    toggle(x + w / 2 + 6, tyy, "L", stick_latch, ton && tog_sel == 1);
    toggle(x + w / 2 + 62, tyy, "H", hold_on, ton && tog_sel == 2);
    }
    float av[NAX];
    axes(av);
    int m = focus_mod, a = base.m[m].algo, sz = 84;
    for (int s = 0; s < 2; s++) {
        int cy = tyy + 54 + sz / 2 + s * (sz + 30);
        if (pass) { joystick(x + w / 2, cy, sz, av[2 * s], av[2 * s + 1], stick_matrix ? 0x8a8c90 : AXCOL[2 * s], s); continue; }
        char lab[40];
        if (stick_matrix) snprintf(lab, sizeof lab, "%s MATRIX", s ? "R" : "L");
        else {
            const char *px = eng_info(m)->pname[a][2 * s], *py = eng_info(m)->pname[a][2 * s + 1];
            snprintf(lab, sizeof lab, "%s/%s", px, py);
            if (stamp_w(lab, 0, 0) > w - 8) snprintf(lab, sizeof lab, "%.8s/%.8s", px, py);
        }
        stamp_c(x + w / 2, cy + sz / 2 + 3, lab, 0, 0);
    }
}

/* ---------------------------------------------------------------- the lights */
/* One model for the Brick Pro's LEDs and their copies on screen.
 *   rings   where the sticks' parameters are now (the live value, sticks
 *           included): the corner nearest the X/Y point glows brightest, in
 *           the colour of the box the stick plays; breathing while HELD
 *   top bar the chain in signal order, two lights a box: its wet level as a
 *           two-step meter over a glow; dark when bypassed (dim red if it is
 *           the box on screen), pulsing white while frozen; the ends flash
 *           red when the output nears clipping
 *   F1, F2  F1: the box on screen (its pop-up), bright while one is open; F2: where it jumps to */
static int led_meter;           /* TFX_LED_BAR=meter: the top bar is the old output meter */

static float lvl01(float pk) { float db = pk > 1e-6f ? 20.f * log10f(pk) : -120.f; return clampf((db + 42.f) / 42.f, 0.f, 1.f); }
static uint32_t page_col(int c) { c = (c + NCOL) % NCOL; return c < COL_MASTER ? MODCOL[c] : 0xc8c8c8; }

static void led_model(void)
{
    float t = SDL_GetTicks() / 1000.f;
    for (int s = 0; s < 2; s++) {
        float v[2] = {0.5f, 0.5f};
        uint32_t c = 0x404040;
        for (int a = 0; a < 2; a++) {
            Target tg[2];
            int n = axis_targets(2 * s + a, tg);
            float *pv = n ? target_ptr(&live, tg[0]) : NULL;
            if (pv) {
                v[a] = *pv;
                if (a == 0 || c == 0x404040) c = tg[0].mod < NMOD ? MODCOL[tg[0].mod] : 0xc8c8c8;
            }
        }
        float px = 2.f * v[0] - 1.f, py = 2.f * v[1] - 1.f;
        led_pt[s][0] = px, led_pt[s][1] = py, led_pcol[s] = c;
        float breathe = hold_on ? 0.55f + 0.45f * sinf(t * 5.f) : 1.f;
        for (int k = 0; k < 4; k++) {
            float d = 1.f - hypotf(px - RCX[k], py - RCY[k]) / 2.83f;
            led_ring[4 * s + k] = ringleds_glow(c, (0.12f + 0.88f * d * d) * breathe);
        }
    }
    int ord[4] = {M_TONE, 0, 0, 0};
    eng_order(base.order, ord + 1);
    float pulse = 0.5f + 0.5f * sinf(t * 6.f);
    for (int k = 0; k < 4; k++) {
        int m = ord[k];
        uint32_t *b = &led_bar[2 * k];
        int frozen = (m == M_DELAY && base.freeze_dly) || (m == M_VERB && base.freeze_verb);
        if (off_now(m)) {
            b[0] = b[1] = m == focus_mod && col < COL_MASTER ? 0x401010 : 0;
            continue;
        }
        if (frozen) { b[0] = b[1] = ringleds_glow(0xffffff, 0.35f + 0.65f * pulse); continue; }
        float l = lvl01(vu_mod[m]), floor_ = m == focus_mod && col < COL_MASTER ? 0.4f : 0.15f;
        b[0] = ringleds_glow(MODCOL[m], fmaxf(floor_, 2.f * l));
        b[1] = ringleds_glow(MODCOL[m], fmaxf(floor_, 2.f * l - 1.f));
    }
    if (fmaxf(vu_out[0], vu_out[1]) > 0.97f) led_bar[0] = led_bar[7] = 0xff2010;
    led_f[0] = ringleds_glow(page_col(col), overlay ? 1.f : 0.5f); /* F1: this box's pop-up, bright while open */
    led_f[1] = ringleds_glow(page_col(col < COL_MASTER ? COL_MASTER : ret_col), 0.5f); /* F2: where it jumps */
}

/* an LED on screen: its hardware colour, brightened (a lit LED looks brighter than its RGB value) */
static void screen_led(int cx, int cy, float r, uint32_t c)
{
    gfx_disc(cx, cy, r + 2.f, 0x0b0c0e);
    if (!c) { gfx_disc(cx, cy, r, 0x26272b); return; }
    float k = 1.f;
    int mx = (int)fmaxf(fmaxf((c >> 16) & 255, (c >> 8) & 255), c & 255);
    if (mx > 0) k = fminf(255.f / mx, 1.f + 3.f * (1.f - mx / 255.f));
    uint32_t rr = (uint32_t)fminf(255.f, ((c >> 16) & 255) * k), gg = (uint32_t)fminf(255.f, ((c >> 8) & 255) * k),
             bb = (uint32_t)fminf(255.f, (c & 255) * k);
    uint32_t cc = rr << 16 | gg << 8 | bb;
    gfx_disc(cx, cy, r, gfx_mix(0x26272b, cc, 0.35f + 0.65f * mx / 255.f));
    gfx_disc(cx - r * 0.3f, cy - r * 0.3f, r * 0.35f, gfx_mix(cc, 0xffffff, 0.5f));
}

static void draw_top(void)
{
    char b[96];
    UaStatus ast;
    ua_status(&ast);
    int guard = ast.guard, in_dev = ast.have_input;
    static unsigned dro_seen;
    static Uint32 dro_until;
    unsigned dro = ast.underruns + ast.skips + ast.dropouts;
    if (dro != dro_seen) { if (dro_seen) dro_until = SDL_GetTicks() + 3000; dro_seen = dro; }
    int dropping = (Sint32)(dro_until - SDL_GetTicks()) > 0;
    snprintf(b, sizeof b, "%d  %s   %.0f BPM%s", preset_slot + 1, patch_name, base.bpm,
             guard ? "   NO USB OUT: SPEAKER MUTED" : dropping ? "   AUDIO DROPOUT" : in_dev ? "" : "   NO INPUT");
    int w = gfx_text_w(b, FONT_SMALL) + 20;
    gfx_fill(10, 5, w, 26, 0x14161a);
    gfx_text(20, 7, b, in_dev && !guard && !dropping ? 0xf2f2f2 : 0xff8080, FONT_SMALL);
    /* the Brick Pro's top bar, as lit now */
    gfx_fill(326, 5, 8 * 18 + 12, 26, 0x14161a);
    for (int k = 0; k < 8; k++) screen_led(338 + k * 18, 18, 5.f, led_meter ? 0 : led_bar[k]);
    /* beside it: the recorder's light and time (blinking till sound comes), which of A / B is on, the MIDI controller */
    int mx = 494, rec = wr_state();
    if (rec == WR_ON || rec == WR_ARMED) {
        snprintf(b, sizeof b, "%d:%02d", wr_seconds() / 60, wr_seconds() % 60);
        int rw = gfx_text_w(b, FONT_SMALL) + 40;
        gfx_fill(mx, 5, rw, 26, 0x14161a);
        gfx_disc((float)mx + 16, 18, 6.f, rec == WR_ON || SDL_GetTicks() / 250 % 2 ? 0xff2b1a : 0x3a1a18);
        gfx_text(mx + 30, 7, b, 0xf2f2f2, FONT_SMALL);
        mx += rw + 6;
    }
    if (cmp_on) {
        gfx_fill(mx, 5, 52, 26, 0x14161a);
        for (int k = 0; k < 2; k++) {
            if (k == cmp_side) gfx_fill(mx + 3 + k * 23, 8, 23, 20, ACCENT);
            text_c(mx + 15 + k * 23, 7, k ? "B" : "A", k == cmp_side ? 0x14161a : C_DIM, FONT_SMALL);
        }
        mx += 58;
    }
    if (midi_count() || midi_learn) {
        snprintf(b, sizeof b, "%s %s", midi_learn ? "LEARN" : "MIDI", midi_count() ? midi_name() : "-");
        fit(b, 714 - mx);
        int mw = gfx_text_w(b, FONT_SMALL) + 20;
        gfx_fill(mx, 5, mw, 26, midi_learn ? ACCENT : 0x14161a);
        gfx_text(mx + 10, 7, b, midi_learn ? 0x14161a : SDL_GetTicks() < midi_flash ? ACCENT : 0xf2f2f2, FONT_SMALL);
    }
    snprintf(b, sizeof b, "STICKS %s %s%s", stick_matrix ? "MATRIX" : "FOCUS", stick_latch ? "LATCH" : "SPRING", hold_on ? " HELD" : "");
    w = gfx_text_w(b, FONT_SMALL) + 20;
    gfx_fill(W - 10 - w, 5, w, 26, 0x14161a);
    text_r(W - 20, 7, b, hold_on ? ACCENT : 0xf2f2f2, FONT_SMALL);
}

static void row_box(int x, int y, int w, int here, const char *label, const char *val, uint32_t c, const char *axn, uint32_t axc, float bar)
{
    gfx_fill(x, y, w, 32, here ? C_PANEL2 : C_PANEL);
    if (here) gfx_fill(x, y, 4, 32, c);
    gfx_text(x + 14, y + 5, label, here ? C_TEXT : C_DIM, FONT_SMALL);
    if (axn) { gfx_fill(x + 150, y + 6, 30, 20, gfx_mix(C_PANEL, axc, 0.35f)); text_c(x + 165, y + 5, axn, axc, FONT_SMALL); }
    if (bar >= 0.f) hslider(x + 196, y + 14, 150, bar, bar, c, c, 5);
    char v[80];
    snprintf(v, sizeof v, "%s", val);
    fit(v, w - (bar >= 0.f ? 370 : 200));
    text_r(x + w - 10, y + 5, v, here ? C_TEXT : C_DIM, FONT_SMALL);
}

/* a DEEP pop-up cell, half the page wide: the name and the value, the slider under them */
static void deep_cell(int x, int y, int w, int here, const char *label, const char *val, uint32_t c, const char *axn, uint32_t axc, float bar)
{
    gfx_fill(x, y, w, 50, here ? C_PANEL2 : C_PANEL);
    if (here) gfx_fill(x, y, 4, 50, c);
    gfx_text(x + 14, y + 6, label, here ? C_TEXT : C_DIM, FONT_SMALL);
    if (axn) { gfx_fill(x + w - 46, y + 28, 36, 18, gfx_mix(C_PANEL, axc, 0.35f)); text_c(x + w - 28, y + 28, axn, axc, FONT_SMALL); }
    char v[80];
    snprintf(v, sizeof v, "%s", val);
    fit(v, w / 2 - 10);
    text_r(x + w - 10, y + 6, v, here ? C_TEXT : C_DIM, FONT_SMALL);
    hslider(x + 14, y + 36, w - (axn ? 74 : 28), bar, bar, c, c, 4);
}

/* the DEEP pop-up: the box's algorithm's own further parameters, in two columns */
static void draw_deep(void)
{
    int x = 92, y = 70, w = 840, h = 620, m = col;
    const ModInfo *mi = eng_info(m);
    int a = base.m[m].algo;
    gfx_fill_a(0, 0, W, H, 0x000000, 150);
    gfx_fill(x, y, w, h, C_BG);
    gfx_rect(x, y, w, h, 2, MODCOL[m]);
    /* the four boxes as tabs */
    for (int k = 0; k < NMOD; k++) {
        int tx = x + 20 + k * (w - 40) / NMOD, tw = (w - 40) / NMOD - 10;
        gfx_fill(tx, y + 12, tw, 34, k == m ? gfx_mix(C_BG, MODCOL[k], 0.35f) : C_PANEL);
        if (k == m) gfx_fill(tx, y + 44, tw, 3, MODCOL[k]);
        text_c(tx + tw / 2, y + 16, eng_info(k)->name, k == m ? C_TEXT : C_DIM, FONT_SMALL);
    }
    char t[96];
    snprintf(t, sizeof t, "%s  DEEP", mi->algo[a]);
    gfx_text(x + 24, y + 62, t, C_TEXT, FONT_LARGE);
    snprintf(t, sizeof t, "%s", mi->blurb[a]);
    fit(t, w - 48);
    gfx_text(x + 24, y + 100, t, C_DIM, FONT_SMALL);
    int idx[NDEEP], nd = deep_rows(m, idx), ry = y + 140;
    if (!nd) gfx_text(x + 24, ry + 10, "NOTHING DEEPER HERE: ALL OF IT IS ON THE BOARD", C_DIM, FONT_SMALL);
    if (ov_sel[OV_DEEP] >= nd) ov_sel[OV_DEEP] = nd ? nd - 1 : 0;
    /* two columns side by side, the left one filled first (up / down run down it, then on into
     * the right one) */
    int per = (nd + 1) / 2, cw = (w - 32 - 12) / 2;
    if (per < 1) per = 1;
    for (int r = 0; r < nd; r++) {
        int k = idx[r];
        char v[64];
        float val = base.m[m].p[a][k];
        mi->fmt(a, k, val, &base, v, sizeof v);
        /* a parameter a stick or a modulator moves shows which */
        uint32_t axc = 0;
        const char *axn = axis_of(m, k, &axc);
        int dflt = fabsf(val - mi->pdef[a][k]) < 0.004f;
        char lab[48];
        snprintf(lab, sizeof lab, "%s%s", mi->pname[a][k], dflt ? "" : " *");
        deep_cell(x + 16 + (r / per) * (cw + 12), ry + (r % per) * 60, cw, ov_sel[OV_DEEP] == r, lab, v, MODCOL[m], axn, axc, val);
    }
    gfx_text(x + 24, y + h - 58, "* changed from the algorithm's default", C_DIM, FONT_SMALL);
    gfx_text(x + 16, y + h - 30, "L1/R1 box   up/down choose   left/right change   A default   B/F1 close", C_DIM, FONT_SMALL);
}

/* ROUTING: brickio's routing page, in the pop-up's colours */
static void pop_fill(int x, int y, int w, int h, unsigned rgb, void *ud);
static void pop_text(int x, int y, const char *s, unsigned rgb, void *ud);
static void draw_routing(void)
{
    static const UapDraw pd = {pop_fill, pop_text, 0, 0, 0, C_BG, C_LINE, C_ACC, C_TEXT, C_DIM, C_PANEL2, C_GOOD, C_BAD, NULL};
    UapDraw d = pd;
    d.cw = gfx_text_w("M", FONT_SMALL), d.lh = gfx_font_h(FONT_SMALL) + 6;
    gfx_fill_a(0, 0, W, H, 0x000000, 150);
    uar_page_draw(&rpage, &d, 92, 40, 840, 680);
}

/* a list taller than the page: ov_scroll follows the choice, with a bar beside it that says where it is */
static void list_scroll(int ov, int n, int vis, int x, int y, int rowh)
{
    int r = ov_sel[ov], *top = &ov_scroll[ov];
    if (r < *top) *top = r;
    if (r >= *top + vis) *top = r - vis + 1;
    if (n <= vis) return;
    int h = vis * rowh - 6;
    gfx_fill(x, y, 6, h, C_PANEL);
    gfx_fill(x, y + h * *top / n, 6, h * vis / n, C_ACC);
}
/* what A does on the row chosen, over the page's last line */
static void list_help(int x, const char *s) { gfx_text(x + 16, 40 + 680 - 58, s, C_TEXT, FONT_SMALL); }

/* MOTION: the morph and the modulators on the left; on the right each modulator's shape and where it is now */
static void draw_motion(int x, int ry, int w)
{
    enum { VIS = 13 };
    int r = ov_sel[OV_MOTION];
    list_scroll(OV_MOTION, NMRROW, VIS, x + 560, ry, 38);
    for (int i = ov_scroll[OV_MOTION]; i < NMRROW && i < ov_scroll[OV_MOTION] + VIS; i++) {
        static const char *const N[NMOROW] = {"SHAPE", "RATE", " MOVES", " DEPTH", " MOVES 2", " DEPTH 2"};
        char lab[32], v[96];
        const char *tag = NULL;
        uint32_t c = C_ACC;
        float bar = -1.f;
        if (i == 0) {
            snprintf(lab, sizeof lab, "MORPH TO");
            if (morph_to < 0) snprintf(v, sizeof v, "OFF");
            else snprintf(v, sizeof v, "SLOT %d  %s", morph_to + 1, board_b_name);
        } else if (i == 1) snprintf(lab, sizeof lab, "MORPH"), snprintf(v, sizeof v, "%.0f%%", morph_at * 100.f), bar = morph_at;
        else {
            int k = (i - 2) / NMOROW, f = (i - 2) % NMOROW;
            const Motion *m = &mo[k];
            const Target *t = &m->to[f >= MO_TO2];
            c = MOCOL[k], tag = MON[k];
            snprintf(lab, sizeof lab, "%s", f == MO_RATE && m->shape == SH_FOLLOW ? "LETS GO" : N[f]);
            if (f == MO_SHAPE) snprintf(v, sizeof v, "%s", SHAPE_NAME[m->shape]);
            else if (f == MO_RATE) rate_name(m, v, sizeof v);
            else if (f == MO_TO1 || f == MO_TO2) target_name(*t, v, sizeof v);
            else snprintf(v, sizeof v, "%+.0f%%", t->depth * 100.f), bar = 0.5f + 0.5f * t->depth;
        }
        row_box(x + 16, ry + (i - ov_scroll[OV_MOTION]) * 38, 540, i == r, lab, v, c, tag, c, bar);
    }
    int f = r < 2 ? -1 : (r - 2) % NMOROW, sh = r < 2 ? 0 : mo[(r - 2) / NMOROW].shape;
    list_help(x, r == 0 ? "A: this slot / off" : r == 1 ? "A: across" : f == MO_TO1 || f == MO_TO2 ? "A: the knob last chosen on the board"
                 : f == MO_DEPTH1 || f == MO_DEPTH2 ? "A: turn it round" : sh >= SH_RANDOM && sh != SH_FOLLOW ? "A: new numbers" : "");
    for (int k = 0; k < NMOTION; k++) {
        int px = x + 590, py = ry + k * 164, pw = w - 610, ph = 124;
        float now = atomic_load_explicit(&mo_now[k], memory_order_relaxed);
        gfx_text(px, py, MON[k], MOCOL[k], FONT_SMALL);
        text_r(px + pw, py, SHAPE_NAME[mo[k].shape], C_DIM, FONT_SMALL);
        gfx_fill(px, py + 24, pw, ph, C_PANEL);
        gfx_fill(px, py + 24 + ph / 2, pw, 1, C_LINE);
        if (mo[k].shape != SH_FOLLOW)
            for (int i = 2, y0 = 0; i < pw - 14; i++) {
                /* one cycle; four steps of a random one or a drift */
                float cyc = mo[k].shape == SH_RANDOM || mo[k].shape == SH_DRIFT ? 4.f : 1.f;
                int y1 = py + 24 + ph / 2 - (int)(motion_shape(&mo[k], cyc * (float)(i - 2) / (float)(pw - 16)) * (ph / 2 - 8));
                if (i == 2) y0 = y1;
                gfx_fill(px + i, y0 < y1 ? y0 : y1, 2, abs(y1 - y0) + 2, MOCOL[k]);
                y0 = y1;
            }
        int yn = py + 24 + ph / 2 - (int)(now * (ph / 2 - 8));
        gfx_disc((float)(px + pw - 8), (float)yn, 5.f, C_TEXT);
    }
}

static void draw_overlay(void)
{
    if (overlay == OV_DEEP) { draw_deep(); return; }
    if (overlay == OV_ROUTING) { draw_routing(); return; }
    int x = 92, y = 40, w = 840, h = 680;
    gfx_fill_a(0, 0, W, H, 0x000000, 150);
    gfx_fill(x, y, w, h, C_BG);
    gfx_rect(x, y, w, h, 2, C_ACC);
    static const char *const TAB[3] = {"SETUP", "STICKS", "MOTION"};
    for (int k = 0; k < 3; k++) {
        int here = overlay == OV_SETUP + k;
        text_c(x + (2 * k + 1) * w / 6, y + 10, TAB[k], here ? C_TEXT : C_DIM, FONT_LARGE);
        if (here) gfx_fill(x + k * w / 3 + 30, y + 50, w / 3 - 60, 3, C_ACC);
    }
    gfx_text(x + 16, y + h - 30, overlay == OV_SETUP ? "L1/R1 tab   up/down choose   left/right change   A do   B/F1 close   hold MENU: audio"
             : "L1/R1 tab   up/down choose   left/right change   A: see the line above   B/F1 close", C_DIM, FONT_SMALL);
    int ry = y + 72;
    char lab[48], v[96];
    UaStatus ast;
    ua_status(&ast);
    if (overlay == OV_SETUP) {
        for (int r = 0; r < NSROW; r++) {
            switch (r) {
            case SR_AUDIO:
                snprintf(lab, sizeof lab, "AUDIO");
                if (ast.guard) snprintf(v, sizeof v, "NO USB, SPEAKER MUTED   SETTINGS (A / HOLD MENU)");
                else snprintf(v, sizeof v, "%s  %d (%.1f MS)   SETTINGS (A / HOLD MENU)", *ast.out_name ? ast.out_name : "NONE", ast.buffer, ast.buffer / 48.f);
                fit(v, w - 340);
                break;
            case SR_CLOCK:
                snprintf(lab, sizeof lab, "MIDI CLOCK");
                if (clock_mode == CLK_FOLLOW && mclock_following())
                    snprintf(v, sizeof v, "FOLLOW: IN %.1f BPM%s  < >", base.bpm, mcb_running() ? ", ON ITS BEAT" : "");
                else if (clock_mode == CLK_FOLLOW) snprintf(v, sizeof v, "FOLLOW: NONE COMING IN  < >");
                else if (clock_mode == CLK_SEND) snprintf(v, sizeof v, "SEND %.0f BPM  < >", base.bpm);
                else snprintf(v, sizeof v, "OFF  < >");
                break;
            case SR_SAVE: snprintf(lab, sizeof lab, "SAVE TO SLOT"); snprintf(v, sizeof v, "%d %s  (A)   NAME (Y)", preset_slot + 1, *slot_name[preset_slot] ? slot_name[preset_slot] : "EMPTY"); break;
            case SR_LOAD: snprintf(lab, sizeof lab, "LOAD SLOT"); snprintf(v, sizeof v, "%d %s  (A)", preset_slot + 1, slot_label(preset_slot)); break;
            case SR_FACTORY: { Patch tmp; snprintf(lab, sizeof lab, "FACTORY"); snprintf(v, sizeof v, "%d %s  (A)", factory_pick + 1, patch_factory(&tmp, factory_pick)); } break;
            case SR_MIDI: snprintf(lab, sizeof lab, "MIDI LEARN"); snprintf(v, sizeof v, "%s  (A)", midi_count() ? midi_name() : "NO MIDI DEVICE"); break;
            case SR_MIDIMAP: snprintf(lab, sizeof lab, "MIDI MAP"); snprintf(v, sizeof v, "%d MAPPINGS   TEMPLATE (A)", nmap); break;
            case SR_LOG: {
                static const char *const LV[3] = {"OFF", "BASIC: STATUS EVERY 10 S", "DETAIL: EVERY SECOND"};
                snprintf(lab, sizeof lab, "LOG");
                snprintf(v, sizeof v, "%s  < >", LV[perf_level() < 0 ? 0 : perf_level() > 2 ? 2 : perf_level()]);
            } break;
            case SR_UPDATE: {
                const UpdateStatus *u = update_status();
                snprintf(lab, sizeof lab, "UPDATES");
                switch (u->state) {
                case UP_CHECKING: snprintf(v, sizeof v, "v%s  CHECKING...", TFX_VERSION); break;
                case UP_CURRENT: snprintf(v, sizeof v, "v%s  THE LATEST  CHECK (A)", TFX_VERSION); break;
                case UP_AVAILABLE: snprintf(v, sizeof v, "v%s OUT  UPDATE (A)", u->latest); break;
                case UP_CHECK_FAILED: snprintf(v, sizeof v, "v%s  NO ANSWER  CHECK (A)", TFX_VERSION); break;
                case UP_INSTALLING: snprintf(v, sizeof v, "DOWNLOADING %d%%", u->progress); break;
                case UP_INSTALLED: snprintf(v, sizeof v, "UPDATED: RESTARTING"); break;
                case UP_FAILED: snprintf(v, sizeof v, "FAILED  TRY AGAIN (A)"); break;
                default: snprintf(v, sizeof v, "v%s  CHECK (A)", TFX_VERSION); break;
                }
            } break;
            default: snprintf(lab, sizeof lab, "INIT ALL"); snprintf(v, sizeof v, "A, twice"); break;
            }
            row_box(x + 16, ry + r * 33, w - 32, ov_sel[OV_SETUP] == r, lab, v, C_ACC, NULL, 0, -1.f);
        }
        /* what the hardware runs, and how the sound is doing */
        char l1[120], l2[120];
        snprintf(l1, sizeof l1, "HW  in: %s   out: %s", *ast.hw_in ? ast.hw_in : "-", *ast.hw_out ? ast.hw_out : "-");
        snprintf(l2, sizeof l2, "%s %s  %s  RT %s  drift %+d ppm  underruns %u  dropouts %u", TFX_VERSION, is_pro ? "Brick Pro" : "Brick",
                 ast.duplex ? "DUPLEX" : ast.direct_out ? "DIRECT" : "SHARED", ast.rt > 0 ? "on" : ast.rt < 0 ? "REFUSED" : "-", ast.drift_ppm, ast.underruns, ast.dropouts);
        fit(l1, w - 48);
        fit(l2, w - 48);
        gfx_text(x + 24, ry + NSROW * 33 + 10, l1, C_DIM, FONT_SMALL);
        gfx_text(x + 24, ry + NSROW * 33 + 34, l2, C_DIM, FONT_SMALL);
        return;
    }
    if (overlay == OV_MOTION) { draw_motion(x, ry, w); return; }
    /* STICKS: the matrix on the left, the sticks on the right */
    int vis = 13, r = ov_sel[OV_STICKS];
    list_scroll(OV_STICKS, NXROW, vis, x + 560, ry, 38);
    list_help(x, r < 3 ? "A: change it" : (r - 3) & 1 ? "A: turn it round" : "A: the knob last chosen on the board");
    for (int i = ov_scroll[OV_STICKS]; i < NXROW && i < ov_scroll[OV_STICKS] + vis; i++) {
        uint32_t ac = C_ACC;
        const char *axn = NULL;
        float bar = -1.f;
        if (i == 0) snprintf(lab, sizeof lab, "MODE"), snprintf(v, sizeof v, stick_matrix ? "MATRIX" : "FOCUS");
        else if (i == 1) snprintf(lab, sizeof lab, "BEHAVIOUR"), snprintf(v, sizeof v, stick_latch ? "LATCH" : "SPRING");
        else if (i == 2) snprintf(lab, sizeof lab, "RESET MATRIX"), snprintf(v, sizeof v, "< >");
        else {
            int q = i - 3, ax = q / 4, s = (q / 2) % 2;
            Target *t = &matrix[ax][s];
            ac = AXCOL[ax];
            axn = AXN[ax];
            if (q & 1) { snprintf(lab, sizeof lab, " DEPTH %d", s + 1); snprintf(v, sizeof v, "%+.0f%%", t->depth * 100.f); bar = 0.5f + 0.5f * t->depth; }
            else { snprintf(lab, sizeof lab, "TARGET %d", s + 1); target_name(*t, v, sizeof v); }
        }
        row_box(x + 16, ry + (i - ov_scroll[OV_STICKS]) * 38, 540, i == r, lab, v, ac, axn, ac, bar);
    }
    float av[NAX];
    axes(av);
    for (int s = 0; s < 2; s++) {
        int px = x + 600, py = ry + 24 + s * 250;
        gfx_text(px, py - 22, s ? "RIGHT STICK" : "LEFT STICK", C_TEXT, FONT_SMALL);
        xy_pad(px, py, 200, 0.5f, 0.5f, 0.5f + 0.5f * av[2 * s], 0.5f + 0.5f * av[2 * s + 1], AXCOL[2 * s], AXN[2 * s], AXN[2 * s + 1], 1);
    }
}

/* what a box shows, as a number: when it changes, the box is drawn again into the cache */
static uint64_t hmix(uint64_t h, int64_t v) { return (h ^ (uint64_t)v) * 0x100000001b3ull; }
static int64_t q(float v) { return (int64_t)lrintf(v * 2048.f); }
static int64_t qlive(float v) { return (int64_t)lrintf(v * 256.f); } /* what sticks and modulators move: a pixel of a knob */
static uint64_t box_hash(int k, int m)
{
    uint64_t h = 0xcbf29ce484222325ull;
    h = hmix(h, k), h = hmix(h, m), h = hmix(h, col), h = hmix(h, overlay != 0), h = hmix(h, stick_matrix), h = hmix(h, focus_mod);
    if (m >= 0) {
        const ModState *ms = &base.m[m];
        int a = ms->algo;
        h = hmix(h, sel[m]), h = hmix(h, a), h = hmix(h, off_now(m)), h = hmix(h, q(ms->mix)), h = hmix(h, qlive(live.m[m].mix));
        h = hmix(h, q(base.bpm)); /* a readout locked to the tempo says its time */
        h = hmix(h, m == M_DELAY ? base.freeze_dly : m == M_VERB ? base.freeze_verb : 0);
        for (int p = 0; p < NBOARD; p++) h = hmix(h, q(ms->p[a][p])), h = hmix(h, qlive(live.m[m].p[a][p]));
        for (int ax = 0; ax < NAX; ax++)
            for (int t = 0; t < 2; t++) h = hmix(h, matrix[ax][t].mod * 64 + matrix[ax][t].param), h = hmix(h, q(matrix[ax][t].depth));
        for (int i = 0; i < NMOTION; i++)
            for (int t = 0; t < 2; t++) h = hmix(h, index_of(mo[i].to[t]));
    } else {
        h = hmix(h, sel[COL_MASTER]), h = hmix(h, q(base.in_db)), h = hmix(h, q(base.out_db)), h = hmix(h, q(base.dry)), h = hmix(h, q(base.loop)), h = hmix(h, q(base.bpm));
        h = hmix(h, base.order), h = hmix(h, base.route), h = hmix(h, route_which()), h = hmix(h, preset_slot), h = hmix(h, stick_latch), h = hmix(h, hold_on), h = hmix(h, base.m[focus_mod].algo);
        for (const char *c = patch_name; *c; c++) h = hmix(h, *c);
    }
    return h | 1; /* never 0: 0 is "not drawn yet" */
}

static void pop_fill(int x, int y, int w, int h, unsigned rgb, void *ud) { (void)ud, gfx_fill(x, y, w, h, rgb); }
static void pop_text(int x, int y, const char *t, unsigned rgb, void *ud) { (void)ud, gfx_text(x, y, t, rgb, FONT_SMALL); }

static void draw(void)
{
    if (!bg) make_bg();
    led_model();
    if (!bg) gfx_clear(BOARD);
    int ord[4] = {M_TONE, 0, 0, 0};
    eng_order(base.order, ord + 1);
    /* the boxes in signal order, then the master box */
    /* the boxes are drawn into a cache, each again only when something on it has changed; what
     * moves with the sound and the sticks is drawn over them every frame */
    static uint32_t *cache;
    static uint64_t drawn[5];
    if (!cache && bg && (cache = malloc(sizeof(uint32_t) * W * H))) memcpy(cache, bg, sizeof(uint32_t) * W * H), memset(drawn, 0, sizeof drawn);
    if (cache) {
        gfx_target(cache);
        for (int k = 0; k < 5; k++) {
            uint64_t h = box_hash(k, k < 4 ? ord[k] : -1);
            if (h == drawn[k]) continue;
            drawn[k] = h;
            int bx = (k < 4 ? PED_X(k) : MST_X) - 5, bw = (k < 4 ? PED_W : MST_W) + 10;
            for (int yy = PED_Y - 6; yy < PED_Y + PED_H + 6 && yy < H; yy++)
                memcpy(cache + yy * W + bx, bg + yy * W + bx, sizeof(uint32_t) * (size_t)(bx + bw <= W ? bw : W - bx));
            if (k < 4) pedal(PED_X(k), ord[k], 0);
            else master_strip(MST_X, MST_W, 0);
        }
        gfx_target((uint32_t *)surf->pixels);
        memcpy(surf->pixels, cache, sizeof(uint32_t) * W * H);
    } else {
        for (int k = 0; k < 4; k++) pedal(PED_X(k), ord[k], 0);
        master_strip(MST_X, MST_W, 0);
    }
    draw_top();
    for (int k = 0; k < 4; k++) pedal(PED_X(k), ord[k], 1);
    master_strip(MST_X, MST_W, 1);
    if (overlay) draw_overlay();
    if (midi_learn && (!overlay || overlay == OV_DEEP)) {
        MidiMap t = {0, 0, 0, 0, 0, 0};
        char l1[96], l2[96], nm[64], now[64];
        if (learn_target(&t)) {
            learn_name(&t, nm, sizeof nm);
            learn_now(&t, now, sizeof now);
            snprintf(l1, sizeof l1, "LEARN  %s", nm);
            snprintf(l2, sizeof l2, "NOW: %s    MOVE A MIDI CONTROL    B: DONE", now);
        } else {
            snprintf(l1, sizeof l1, "LEARN  CHOOSE A CONTROL");
            snprintf(l2, sizeof l2, "OR PRESS A, L3, R3, X, Y, SELECT, START    B: DONE");
        }
        fit(l1, 640);
        fit(l2, 640);
        int bw = 680, bx = W / 2 - bw / 2, by = H - 92;
        gfx_fill_a(bx, by, bw, 66, 0x000000, 230);
        gfx_rect(bx, by, bw, 66, 2, ACCENT);
        text_c(W / 2, by + 6, l1, ACCENT, FONT_LARGE);
        text_c(W / 2, by + 40, l2, C_TEXT, FONT_SMALL);
    }
    if (uap_is_open()) {
        static const UapDraw pd = {pop_fill, pop_text, 0, 0, 0, C_BG, C_LINE, C_ACC, C_TEXT, C_DIM, C_PANEL2, C_GOOD, C_BAD, NULL};
        UapDraw d = pd;
        d.cw = gfx_text_w("M", FONT_SMALL), d.lh = gfx_font_h(FONT_SMALL) + 6;
        gfx_fill_a(0, 0, W, H, 0x000000, 150);
        uap_draw(&d, 112, 60, W - 224, H - 120);
    }
    if (np_is_open()) {
        const UapDraw d = {pop_fill, pop_text, gfx_text_w("M", FONT_SMALL), gfx_font_h(FONT_SMALL) + 6, 0, C_BG, C_LINE, C_ACC, C_TEXT, C_DIM, C_PANEL2, C_GOOD, C_BAD, NULL};
        gfx_fill_a(0, 0, W, H, 0x000000, 150);
        np_draw(&d, 112, 60, W - 224, H - 120);
    }
    if (upd_open) {
        const UpdateStatus *u = update_status();
        int st = u->state, w = 720, h = 300, x = W / 2 - w / 2, y = 200;
        char b2[200];
        gfx_fill_a(0, 0, W, H, 0x000000, 160);
        gfx_fill(x, y, w, h, C_BG);
        gfx_fill(x, y, w, 4, ACCENT);
        gfx_rect(x, y, w, h, 2, ACCENT);
        snprintf(b2, sizeof b2, "TrimFX v%s is out", u->latest);
        text_c(W / 2, y + 30, b2, ACCENT, FONT_LARGE);
        text_c(W / 2, y + 78, "this is v" TFX_VERSION, C_DIM, FONT_SMALL);
        if (st == UP_INSTALLING || st == UP_INSTALLED) {
            int bw = 520, bx = W / 2 - bw / 2, pc = st == UP_INSTALLED ? 100 : u->progress;
            pc = pc < 0 ? 0 : pc > 100 ? 100 : pc;
            gfx_fill(bx, y + 140, bw, 24, C_PANEL);
            gfx_fill(bx + 3, y + 143, (bw - 6) * pc / 100, 18, ACCENT);
            if (st == UP_INSTALLED) snprintf(b2, sizeof b2, "UPDATED: RESTARTING...");
            else snprintf(b2, sizeof b2, "DOWNLOADING... %d%%", pc);
            text_c(W / 2, y + 186, b2, C_TEXT, FONT_SMALL);
        } else if (st == UP_FAILED) {
            snprintf(b2, sizeof b2, "%s", u->err);
            fit(b2, w - 60);
            text_c(W / 2, y + 136, b2, C_BAD, FONT_SMALL);
            text_c(W / 2, y + 170, "nothing was changed", C_DIM, FONT_SMALL);
            text_c(W / 2, y + h - 50, "A try again    B close", C_TEXT, FONT_SMALL);
        } else {
            text_c(W / 2, y + 136, "Download it and restart?", C_TEXT, FONT_SMALL);
            text_c(W / 2, y + 170, "your presets, state and MIDI map stay as they are", C_DIM, FONT_SMALL);
            text_c(W / 2, y + h - 50, "A update and restart    B not now", C_TEXT, FONT_SMALL);
        }
    }
    if (SDL_GetTicks() < toast_until) {
        int w = gfx_text_w(toast_msg, FONT_LARGE) + 40;
        gfx_fill_a(W / 2 - w / 2, H / 2 - 30, w, 54, 0x000000, 225);
        gfx_rect(W / 2 - w / 2, H / 2 - 30, w, 54, 2, ACCENT);
        text_c(W / 2, H / 2 - 21, toast_msg, C_TEXT, FONT_LARGE);
    }
}

/* ================================================================ the screen */
static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex;
static int screen_reset, draw_fails;
static Uint32 last_rebuild;

static uint32_t *shown;   /* what the texture holds (upload_changed) */
static int shown_all;     /* 0: the texture must be filled whole (new, or rebuilt) */

static void make_screen(int renderer)
{
    if (tex) SDL_DestroyTexture(tex), tex = NULL;
    if (renderer) {
        if (ren) SDL_DestroyRenderer(ren);
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);
        if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    }
    tex = ren ? SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, W, H) : NULL;
    if (tex) SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
    shown_all = 0; /* a new texture: filled whole next time */
    last_rebuild = SDL_GetTicks();
}

static void screen_wake(void)
{
    const char *cmd = getenv("TFX_SCREEN_WAKE");
    if (!cmd || !*cmd) return;
    pid_t p = fork();
    if (p == 0) {
        if (fork() == 0) {
            execl("/bin/sh", "sh", cmd, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    if (p > 0) waitpid(p, NULL, 0);
}

/* only the rows that changed since the last frame go to the screen, in bands: uploading the whole
 * 3 MB frame 30 times a second cost the kernel ~23,000 page faults a second, and every one of them
 * is time the audio threads can be kept waiting */
#define BAND 16

static int upload_changed(void)
{
    if (!shown) shown = malloc(sizeof(uint32_t) * W * H), shown_all = 0;
    if (!shown || !shown_all) {
        if (SDL_UpdateTexture(tex, NULL, surf->pixels, surf->pitch) < 0) return -1;
        if (shown) {
            for (int y = 0; y < H; y++) memcpy(shown + y * W, (Uint8 *)surf->pixels + y * surf->pitch, sizeof(uint32_t) * W);
            shown_all = 1;
        }
        return 0;
    }
    int run0 = -1;
    for (int b = 0; b <= H / BAND; b++) {
        int changed = 0;
        if (b < H / BAND)
            for (int y = b * BAND; y < (b + 1) * BAND; y++) {
                const uint32_t *row_ = (const uint32_t *)((const Uint8 *)surf->pixels + y * surf->pitch);
                if (memcmp(row_, shown + y * W, sizeof(uint32_t) * W)) {
                    changed = 1;
                    break;
                }
            }
        if (changed && run0 < 0) run0 = b;
        if (!changed && run0 >= 0) { /* a run of changed bands: one upload */
            SDL_Rect rc = {0, run0 * BAND, W, (b - run0) * BAND};
            if (SDL_UpdateTexture(tex, &rc, (const Uint8 *)surf->pixels + rc.y * surf->pitch, surf->pitch) < 0) return -1;
            for (int y = rc.y; y < rc.y + rc.h; y++) memcpy(shown + y * W, (const Uint8 *)surf->pixels + y * surf->pitch, sizeof(uint32_t) * W);
            run0 = -1;
        }
    }
    return 0;
}

static void present(void)
{
    static int frames;
    for (int y = 0; y < H; y++) {
        Uint32 *row_ = (Uint32 *)((Uint8 *)surf->pixels + y * surf->pitch);
        for (int x = 0; x < W; x++) row_[x] |= 0xFF000000u; /* opaque: MustardOS shows alpha */
    }
    if (screen_reset) make_screen(screen_reset == 2), screen_reset = 0;
    int bad = !tex || upload_changed() < 0;
    if (ren) {
        SDL_RenderClear(ren);
        bad |= !tex || SDL_RenderCopy(ren, tex, NULL, NULL) < 0;
        SDL_RenderPresent(ren);
    } else
        bad = 1;
    if (bad && SDL_GetTicks() - last_rebuild > 1000) make_screen(++draw_fails > 2 || !ren);
    if (++frames == 10) screen_wake();
    if (frames == 10 + 75 && getenv("TFX_SCREEN_WAKE")) make_screen(1);
}

/* the loading screen, until the first frame of the app */
static void draw_loading(void)
{
    gfx_clear(C_BG);
    int w = gfx_text_w("TRIMFX", FONT_LARGE), x = (W - w) / 2, h = gfx_font_h(FONT_LARGE);
    for (int m = 0; m < NMOD; m++) gfx_fill(x - 40 + m * 7, 340, 5, h, MODCOL[m]); /* the four modules */
    gfx_text(x, 340, "TRIMFX", C_TEXT, FONT_LARGE);
    text_c(W / 2, 430, "LOADING...", C_DIM, FONT_SMALL);
}

/* ================================================================ the scripted tour (desktop screenshots) */
static void shot(const char *base_path, const char *tag)
{
    char p[600];
    snprintf(p, sizeof p, "%s_%s.bmp", base_path, tag);
    SDL_SaveBMP(surf, p);
}

static void tour(const char *path)
{
    Patch keep = base;
    draw_loading(), shot(path, "loading");
    patch_factory(&base, 2);
    uar_fill_chain(&routing, NMOD); /* whatever routing.txt says here */
    snprintf(patch_name, sizeof patch_name, "PS RITUAL");
    sx[0] = 0.55f; sy[0] = 0.35f; sx[1] = -0.4f; sy[1] = 0.6f;
    vu_in[0] = vu_in[1] = 0.3f; vu_out[0] = 0.5f; vu_out[1] = 0.45f;
    for (int m = 0; m < NMOD; m++) vu_mod[m] = 0.2f + 0.1f * m;
    mo[0] = (Motion){SH_DRIFT, 1, 1, {{M_VERB, 1, 0.4f}, {-1, 0, 0.5f}}};
    mo[1] = (Motion){SH_PATTERN, 3, 7, {{M_DELAY, 1, -0.35f}, {TGT_MORPH, 0, 0.5f}}};
    mo[2] = (Motion){SH_FOLLOW, 6, 3, {{M_VERB, -1, -0.5f}, {-1, 0, 0.5f}}};
    morph_slot(1), morph_at = 0.25f;
    static const struct { int col, sel, ov; const char *tag; } S[] = {
        {COL_MOD, R_K1, OV_NONE, "board_mod"}, {COL_VERB, R_K2, OV_NONE, "board_verb"}, {COL_MASTER, MR_TEMPO, OV_NONE, "board_master"},
        {COL_MASTER, MR_SETUP, OV_SETUP, "setup"}, {COL_MASTER, MR_STICKS, OV_STICKS, "sticks"}, {COL_MASTER, MR_STICKS, OV_MOTION, "motion"},
        {COL_MOD, R_ALGO, OV_DEEP, "deep_mod"}, {COL_MASTER, MR_SLOT, OV_NONE, "board_preset"}, {COL_VERB, R_ALGO, OV_DEEP, "deep_verb"}, {COL_DELAY, R_ALGO, OV_NONE, "board_algo"}, {COL_MASTER, MR_TOGS, OV_NONE, "board_toggles"},
    };
    for (unsigned i = 0; i < sizeof S / sizeof *S; i++) {
        set_col(S[i].col);
        sel[col] = S[i].sel;
        overlay = S[i].ov;
        ov_sel[OV_STICKS] = 3;
        ov_sel[OV_MOTION] = 4;
        ov_sel[OV_DEEP] = 1;
        tog_sel = 1;
        build_live(0.f);
        draw();
        shot(path, S[i].tag);
    }
    overlay = OV_NONE;
    /* a preset being named; SPECTRAL and its DEEP page; a throw */
    preset_slot = 2, set_col(COL_MASTER), sel[col] = MR_SLOT;
    name_open();
    draw();
    shot(path, "name");
    np_close(), preset_slot = 0;
    base.m[M_MOD].algo = eng_info(M_MOD)->nalgo - 1, base.loop = 0.35f, base.m[M_DELAY].bypass = 1, throw_pad = 1u << TH_DELAY;
    set_col(COL_MOD), sel[col] = R_K3;
    toast("%s", THROW_NAME[TH_DELAY]);
    build_live(0.f);
    draw();
    shot(path, "board_throw");
    throw_pad = 0, toast_until = 0, overlay = OV_DEEP;
    build_live(0.f);
    draw();
    shot(path, "deep_spectral");
    overlay = OV_NONE, base.m[M_MOD].algo = 0, base.loop = 0.f, base.m[M_DELAY].bypass = 0;
    /* A / B: on B */
    set_col(COL_DELAY), sel[col] = R_K2;
    cmp_flip();
    build_live(0.f);
    draw();
    shot(path, "board_ab");
    cmp_on = cmp_side = 0, toast_until = 0;
    /* ROUTING on a 6-channel interface: PER EFFECT (each pedal metering), then a custom routing on its page */
    uar_fill_pairs(&routing, NMOD);
    mc_tour_ch = 6;
    for (int m = 0; m < NMOD; m++) vu_lane_in[m] = 0.08f + 0.15f * m, vu_lane_out[m] = 0.12f + 0.25f * m;
    set_col(COL_DELAY);
    sel[col] = R_K1;
    build_live(0.f);
    draw();
    shot(path, "board_per_effect");
    uap_open(1);
    draw();
    shot(path, "audio_routing");
    uap_open(0);
    routing.l[M_TONE] = (UarLane){UAR_IN_CH + 0, UAR_OUT_NEXT, 0, 0};            /* a mono guitar on IN 1 into TONE, on to MOD */
    routing.l[M_MOD] = (UarLane){UAR_IN_PREV, UAR_OUT_MAIN, 0, 0};
    routing.l[M_DELAY] = (UarLane){UAR_IN_PAIR + 1, UAR_OUT_PAIR + 1, 0, 1};     /* a synth on 3-4 into DELAY, out 3-4, and in the mix */
    routing.l[M_VERB] = (UarLane){UAR_IN_CH + 5, UAR_OUT_MAIN, 0, 0};            /* IN 6 into REVERB, stereo */
    set_col(COL_MASTER);
    sel[col] = MR_ROUTE;
    route_open();
    rpage.sel = 2;
    draw();
    shot(path, "routing");
    overlay = OV_NONE;
    uar_fill_chain(&routing, NMOD);
    mc_tour_ch = -1;
    midimap_default();
    set_col(COL_MOD);
    sel[col] = R_K2;
    midi_learn = 1;
    build_live(0.f);
    draw();
    shot(path, "learn");
    midi_learn = 0;
    /* the audio pop-up over the board */
    set_col(COL_MOD);
    uap_open(1);
    build_live(0.f);
    draw();
    shot(path, "audio");
    uap_open(0);
    /* the update prompt, as if v9.9.9 were out */
    {
        UpdateStatus *u = update_status();
        snprintf(u->latest, sizeof u->latest, "9.9.9");
        u->state = UP_AVAILABLE;
        upd_open = 1;
        draw();
        shot(path, "update");
        upd_open = 0;
        u->state = UP_IDLE;
    }
    motion_default(mo);
    morph_slot(-1), morph_at = 0.f;
    base = keep;
}

/* ================================================================ main */
/* TFX_NAVTEST=1: the board's buttons, pressed in order, checked (make navtest) */
static int nav_fails;
static void nav_tap(BiButton b) { button(b, 1); button(b, 0); }
static void nav_is(const char *what, int c, int s)
{
    int ok = col == c && sel[col] == s && !overlay;
    printf("%s %s (col %d sel %d)\n", ok ? "ok  " : "FAIL", what, col, sel[col]);
    nav_fails += !ok;
}
static void nav_check(const char *what, int ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); nav_fails += !ok; }
static void nav_write(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (f) fputs(text, f), fclose(f);
}
/* the files: a preset or a MIDI map edited by hand, or cut short, can't put anything out of range; a save that
 * can't be written says so and leaves no trace */
static void nav_files(void)
{
    char dir[512], path[600];
    snprintf(dir, sizeof dir, "%s", app_dir);
    snprintf(app_dir, sizeof app_dir, "%.480s/navtest", dir);
    mkdir(app_dir, 0755);
    Preset p, was;
    gather(&was);
    state_path(path, sizeof path);
    nav_write(path, "in_db=900\nout_db=-900\ndry=7\norder=-1\nm1.algo=-3\nm2.algo=99\nm3.mix=5\nx0.0=1,2,40\nx1.0=1,99,1\n");
    nav_check("a bad preset loads", preset_read(path, &p) == 0);
    nav_check("... its levels in range", p.patch.in_db == 24.f && p.patch.out_db == -24.f && p.patch.dry == 1.f && p.patch.m[M_VERB].mix == 1.f);
    nav_check("... its order and algorithms too", p.patch.order >= 0 && p.patch.order < NORDER && p.patch.m[M_MOD].algo >= 0 && p.patch.m[M_MOD].algo < eng_info(M_MOD)->nalgo &&
                                                      p.patch.m[M_DELAY].algo >= 0 && p.patch.m[M_DELAY].algo < eng_info(M_DELAY)->nalgo);
    nav_check("... and the matrix", p.matrix[0][0].depth == 1.f && p.matrix[1][0].param < NPARAM);
    base.in_db = 3.f;
    nav_check("the state saves", save_state() == 0 && preset_read(path, &p) == 0 && p.patch.in_db == 3.f);

    /* the modulators and the morph: through a preset and back; what is out of range left out */
    Preset w, back;
    preset_default(&w);
    w.mo[1] = (Motion){SH_PATTERN, 11, 4000000000u, {{M_DELAY, 9, -0.25f}, {TGT_MORPH, 0, 1.f}}};
    w.morph_to = 15, w.morph = 0.5f, w.matrix[AX_RY][1] = (Target){TGT_MORPH, 0, 1.f};
    nav_check("a preset with MOTION saves and comes back whole",
              preset_write(path, &w) == 0 && preset_read(path, &back) == 0 && !memcmp(back.mo, w.mo, sizeof w.mo) &&
                  !memcmp(back.matrix, w.matrix, sizeof w.matrix) && back.morph_to == 15 && back.morph == 0.5f);
    nav_write(path, "morph.to=16\nmorph=9\nl0=99,1,1\nl1=1,99,1\nl9=1,1,1\nl0.0=9,1,1\nl2.7=1,1,1\nl2.0=1,2,-9\n");
    preset_default(&w);
    w.mo[2].to[0] = (Target){1, 2, -1.f};
    nav_check("... a bad one's lines left out", preset_read(path, &back) == 0 && back.morph_to == -1 && back.morph == 1.f && !memcmp(back.mo, w.mo, sizeof w.mo));

    midimap_path(path, sizeof path);
    nav_write(path, "* cc21 PARAM MOD -5\n* cc22 PARAM MOD 99\n0 cc23 LEVEL MOD 0\n17 cc24 LEVEL MOD 0\n* cc300 LEVEL MOD 0\n"
                    "3 cc25 ALGOSTEP MOD -16\n* note60 ORDER - -9\n");
    midimap_load();
    nav_check("a bad MIDI map: only its good lines", nmap == 2 && mtab[0].ch == 2 && mtab[1].note);
    for (int i = 0; i < 9; i++) midi_apply(&mtab[0], 2, 127, 1), midi_apply(&mtab[1], 0, 127, 1);
    nav_check("... and big steps wrap", base.order >= 0 && base.order < NORDER && base.m[M_MOD].algo >= 0 && base.m[M_MOD].algo < eng_info(M_MOD)->nalgo);

    while (nmap < MAXMAP) mtab[nmap++] = (MidiMap){15, 1, 127, MA_TAP, 0, 0};
    set_col(COL_MOD), sel[COL_MOD] = R_MIX, overlay = OV_NONE;
    learn_on(1);
    midi_event(&(MidiEv){.type = MIDI_CC, .ch = 0, .num = 99, .val = 64});
    nav_check("LEARN with the map full says so", nmap == MAXMAP && strstr(toast_msg, "FULL"));
    learn_on(0);
    midimap_default();
    base.dry = 0.f, base.out_db = 0.f;
    midi_event(&(MidiEv){.type = MIDI_CC, .ch = 0, .num = 36, .val = 127});
    nav_check("the template's fader 6 (CC 36) is DRY, not OUT", base.dry == 1.f && base.out_db == 0.f);
    base.dry = 0.f;
    midi_event(&(MidiEv){.type = MIDI_CC, .ch = 0, .num = 37, .val = 127});
    nav_check("... and fader 7 (CC 37) OUT", base.out_db > 23.f && base.dry == 0.f);
    base.out_db = 0.f;

    /* a folder that isn't there stands for a card that can't be written */
    snprintf(app_dir, sizeof app_dir, "%.480s/navtest/none", dir);
    nav_check("a save that can't be written fails", save_state() != 0 && midimap_save() != 0);
    snprintf(app_dir, sizeof app_dir, "%s", dir);

    /* the engine's guard, as this build's flags compile it */
    static const uint32_t BITS[] = {0x7fc00000u, 0xffc00000u, 0x7f800000u, 0xff800000u, 0x47c35000u};
    int bad = 0;
    for (unsigned i = 0; i < sizeof BITS / sizeof *BITS; i++) {
        volatile uint32_t v = BITS[i];
        uint32_t u = v;
        float x;
        memcpy(&x, &u, sizeof x);
        bad += sane(x);
    }
    nav_check("the engine's guard stops NaN, Inf and 1e5", !bad && sane(0.f) && sane(-1.f) && sane(9999.f));
    adopt(&was);
}

static int board_same(const Board *b)
{
    static Board n;
    board_get(&n);
    return !memcmp(b, &n, offsetof(Board, slot));
}
/* R2 + L1 / R1, Y, A, START: undo, A / B, the recorder */
static void nav_combo(BiButton b) { button(BI_R2, 1), nav_tap(b), button(BI_R2, 0); }
static void nav_undo(void)
{
    static Board a, b;
    adopt_factory(0), undo_reset(), cmp_on = cmp_side = 0;
    overlay = OV_NONE, set_col(COL_DELAY), sel[COL_DELAY] = R_K2;
    int algo = base.m[M_DELAY].algo;
    board_get(&a);
    nav_combo(BI_L1); nav_check("UNDO with nothing to undo says so", strstr(toast_msg, "NOTHING TO UNDO") && board_same(&a));
    for (int i = 0; i < 5; i++) nav_tap(BI_B);
    board_get(&b);
    nav_combo(BI_L1); nav_check("five turns of a knob undone as one, and named", board_same(&a) && strstr(toast_msg, "UNDONE: DELAY FEEDBACK"));
    nav_check("... R2 was no algorithm step, L1 no page", base.m[M_DELAY].algo == algo && col == COL_DELAY);
    nav_combo(BI_R1); nav_check("REDO", board_same(&b));
    nav_combo(BI_L1);
    float bpm = base.bpm; /* a tempo that is followed moves between two steps of the same turn */
    nav_tap(BI_B), base.bpm = bpm + 7.f, nav_tap(BI_B);
    nav_combo(BI_L1); nav_check("a followed tempo is no part of a turn: UNDO leaves it", base.bpm == bpm + 7.f && strstr(toast_msg, "UNDONE: DELAY FEEDBACK"));
    base.bpm = bpm; nav_check("... and takes the turn back", board_same(&a));
    for (int i = 0; i < 5; i++) nav_tap(BI_B);
    nav_check("... as it was", board_same(&b));
    nav_combo(BI_R1); nav_check("... no further", board_same(&b) && strstr(toast_msg, "NOTHING TO REDO"));
    nav_tap(BI_A); nav_tap(BI_A); nav_tap(BI_A);
    nav_combo(BI_L1); nav_combo(BI_L1); nav_check("the footswitch: a press at a time", base.m[M_DELAY].bypass == !b.now.patch.m[M_DELAY].bypass);
    nav_combo(BI_L1); nav_check("... to where it was", board_same(&b));
    nav_tap(BI_R2); nav_combo(BI_R1); nav_check("a new change ends REDO", strstr(toast_msg, "NOTHING TO REDO") && base.m[M_DELAY].algo != algo);
    nav_combo(BI_L1);
    set_col(COL_MASTER), sel[col] = MR_SLOT;
    nav_tap(BI_L3);
    int slot = preset_slot;
    nav_tap(BI_X); nav_check("a preset loaded", preset_slot != slot && !board_same(&b));
    base.freeze_dly = 1;
    nav_combo(BI_L1); nav_check("... undone whole, its slot too, the freeze as it is", board_same(&b) && preset_slot == slot && base.freeze_dly);
    base.freeze_dly = 0;
    for (int v = 0; v < 100; v += 9) midi_event(&(MidiEv){.type = MIDI_CC, .ch = 0, .num = 1, .val = v});
    nav_check("a MIDI wheel moves the morph", morph_at > 0.5f);
    nav_combo(BI_L1); nav_check("... undone as one", board_same(&b));
    stick_latch = 1, sx[0] = 1.f;
    board_get(&b);
    for (int i = 0; i < 20; i++) build_live(0.02f);
    sx[0] = 0.f, build_live(0.02f);
    nav_check("a stick drags a knob (LATCH)", !board_same(&b));
    nav_combo(BI_L1); nav_check("... undone as one", board_same(&b));
    stick_latch = 0;
    set_col(COL_DELAY), sel[COL_DELAY] = R_K2;
    for (int i = 0; i < 40; i++) nav_tap(BI_A);
    int n = 0;
    static Board u;
    for (board_get(&u); undo_step(-1, &u) >= 0; n++) { }
    nav_check("32 changes kept", n == 32);
    undo_reset();

    board_get(&a);
    int held_was = hold_on;
    nav_combo(BI_Y); nav_check("R2 + Y: B, a copy of A (and no HOLD)", cmp_on && cmp_side == 1 && !memcmp(&cmp, &a.now, sizeof cmp) && hold_on == held_was);
    nav_tap(BI_X); nav_tap(BI_A);
    board_get(&b);
    nav_combo(BI_Y); nav_check("... again: A as it was", cmp_side == 0 && !memcmp(&base.m, &a.now.patch.m, sizeof base.m));
    nav_combo(BI_Y); nav_check("... again: B with its changes", board_same(&b));
    nav_combo(BI_L1); nav_combo(BI_L1); nav_combo(BI_L1); nav_combo(BI_L1); nav_combo(BI_L1);
    nav_check("UNDO goes back through the flips to A alone", !cmp_on && board_same(&a));
    for (int i = 0; i < 5; i++) nav_combo(BI_R1);
    nav_check("REDO comes all the way back", board_same(&b));
    nav_combo(BI_A); nav_combo(BI_Y); nav_check("R2 + A: A made the same as B", cmp_side == 0 && !memcmp(&base.m, &b.now.patch.m, sizeof base.m));
    cmp_on = cmp_side = 0, undo_reset();

    static int16_t pcm[2 * 480];
    char path[700];
    struct stat st;
    for (int i = 1; i < 4; i++) snprintf(path, sizeof path, "%s/rec/TrimFX_%03d.wav", app_dir, i), unlink(path);
    snprintf(path, sizeof path, "%s/presets/slot%02d.txt", app_dir, preset_slot + 1);
    int had = access(path, F_OK);
    nav_combo(BI_START);
    nav_check("R2 + START: records, and saves no preset", wr_state() == WR_ARMED && access(path, F_OK) == had);
    for (int i = 0; i < 100; i++) wr_push(pcm, 480, 48000, 0., 0.);
    nav_check("... counts the seconds", wr_state() == WR_ON && wr_seconds() == 1);
    nav_combo(BI_START);
    for (int i = 0; i < 300 && wr_state() != WR_OFF; i++) SDL_Delay(10), rec_said();
    snprintf(path, sizeof path, "%s/rec/TrimFX_001.wav", app_dir);
    nav_check("... again: the file whole, and named", stat(path, &st) == 0 && st.st_size == 44 + 100 * 480 * 4 && strstr(toast_msg, "SAVED rec/TrimFX_001.wav"));
    unlink(path);
}

/* the footswitch held, the throws, LOOP, a preset's name */
static void nav_play(void)
{
    static Board a, b;
    char path[600];
    adopt_factory(0), undo_reset(), cmp_on = cmp_side = 0;
    overlay = OV_NONE, set_col(COL_DELAY), sel[COL_DELAY] = R_K2;
    base.m[M_DELAY].bypass = 1;
    board_get(&a);
    button(BI_A, 1);
    int on = !base.m[M_DELAY].bypass;
    SDL_Delay(FOOT_HOLD + 50);
    button(BI_A, 0);
    nav_check("A held: the pedal on for as long, then off again", on && board_same(&a));
    nav_combo(BI_L1); nav_check("... and nothing to undo", strstr(toast_msg, "NOTHING TO UNDO") != NULL);
    nav_tap(BI_A); nav_check("... a tap still stays", !base.m[M_DELAY].bypass);
    nav_combo(BI_L1); nav_check("... and is undone", board_same(&a));

    button(BI_R2, 1), button(BI_LEFT, 1), build_live(0.02f);
    nav_check("R2 + <-: DELAY on while held, the cursor where it was", !live.m[M_DELAY].bypass && !off_now(M_DELAY) && board_same(&a) && col == COL_DELAY && sel[col] == R_K2);
    button(BI_R2, 0), build_live(0.02f);
    nav_check("... R2 let go first: still on, and no algorithm step", !live.m[M_DELAY].bypass && board_same(&a));
    button(BI_LEFT, 0), build_live(0.02f);
    nav_check("... let go: off", live.m[M_DELAY].bypass && !throw_pad);
    float fb = live.m[M_DELAY].p[base.m[M_DELAY].algo][1], dc = live.m[M_VERB].p[base.m[M_VERB].algo][0];
    button(BI_R2, 1), button(BI_UP, 1);
    for (int i = 0; i < 110; i++) build_live(0.02f);
    nav_check("R2 + up: feedback and decay climb", live.m[M_DELAY].p[base.m[M_DELAY].algo][1] > fb + 0.1f && live.m[M_VERB].p[base.m[M_VERB].algo][0] > dc + 0.1f);
    button(BI_UP, 0), button(BI_DOWN, 1);
    for (int i = 0; i < 30; i++) build_live(0.02f);
    nav_check("... and fall back; R2 + down: the input shut", live.m[M_DELAY].p[base.m[M_DELAY].algo][1] == fb && live.cut == 1.f);
    button(BI_DOWN, 0), button(BI_R2, 0), build_live(0.02f);
    nav_check("... and open, the board untouched", live.cut == 0.f && board_same(&a));
    midi_event(&(MidiEv){.type = MIDI_CC, .ch = 0, .num = 58, .val = 127}), build_live(0.f);
    int in = live.m[M_VERB].bypass != base.m[M_VERB].bypass;
    midi_event(&(MidiEv){.type = MIDI_CC, .ch = 0, .num = 58, .val = 0}), build_live(0.f);
    nav_check("a MIDI button throws the reverb while held", in && live.m[M_VERB].bypass == base.m[M_VERB].bypass);
    learn_on(1), nav_combo(BI_DOWN);
    midi_event(&(MidiEv){.type = MIDI_NOTE, .note = 1, .ch = 2, .num = 40, .val = 90});
    learn_on(0);
    midi_event(&(MidiEv){.type = MIDI_NOTE, .note = 1, .ch = 2, .num = 40, .val = 20}), build_live(0.f);
    in = live.cut == 1.f;
    midi_event(&(MidiEv){.type = MIDI_NOTE, .note = 1, .ch = 2, .num = 40, .val = 0}), build_live(0.f);
    nav_check("a pad learned for DROP, held softly", in && live.cut == 0.f);
    midimap_path(path, sizeof path), unlink(path), midimap_default();

    set_col(COL_MASTER), sel[col] = MR_LOOP;
    for (int i = 0; i < 5; i++) nav_tap(BI_X);
    build_live(0.f);
    nav_check("LOOP turns up", fabsf(live.loop - 0.05f) < 1e-4f);
    nav_combo(BI_L1); nav_check("... undone as one, and named", board_same(&a) && strstr(toast_msg, "UNDONE: LOOP"));
    Target t = target_of(index_of((Target){TGT_LOOP, 0, 0.f}));
    char nm[64];
    target_name(t, nm, sizeof nm);
    matrix[0][0] = (Target){TGT_LOOP, 0, 1.f}, stick_matrix = 1, sx[0] = 0.5f, build_live(0.f), led_model();
    nav_check("a stick plays LOOP", !strcmp(nm, "LOOP") && fabsf(live.loop - 0.5f) < 1e-4f);
    sx[0] = 0.f;

    /* a preset's name: what is in the slot keeps its settings, the board takes the name, and it can be undone */
    snprintf(path, sizeof path, "%s/presets", app_dir), mkdir(path, 0755);
    preset_slot = 14;
    slot_path(path, sizeof path, preset_slot);
    adopt_factory(1), save_slot(preset_slot), undo_reset();
    float was = base.in_db;
    set_col(COL_MASTER), sel[col] = MR_IN, nav_tap(BI_X);
    sel[col] = MR_SLOT;
    int h = hold_on;
    nav_tap(BI_Y);
    nav_check("Y on PRESET: the name pop-up, not HOLD", np_is_open() && hold_on == h);
    button(BI_MENU, 1), button(BI_MENU, 0);
    nav_check("... MENU closes it, not TrimFX", !np_is_open() && running);
    nav_tap(BI_Y);
    nav_tap(BI_A); /* the keyboard */
    nav_tap(BI_B), nav_tap(BI_B), nav_tap(BI_B);
    nav_tap(BI_START);
    for (int i = 0; i < 4 && np_is_open(); i++) nav_tap(BI_DOWN), nav_tap(BI_A);
    Preset p;
    nav_check("... typed and saved: ASCENS", !np_is_open() && !strcmp(patch_name, "ASCENS") && !strcmp(slot_name[14], "ASCENS"));
    nav_check("... in the slot too, its settings as saved", preset_read(path, &p) == 0 && !strcmp(p.name, "ASCENS") && p.patch.in_db == was && base.in_db != was);
    board_get(&b);
    nav_combo(BI_L1); nav_check("... undone on the board", !strcmp(patch_name, "ASCENSION"));
    unlink(path), slot_names();
    nav_check("an empty slot has no name", !*slot_name[14]);
    preset_slot = 0, stick_matrix = 0, matrix_defaults(matrix), undo_reset();
}

static int nav_test(void)
{
    nav_init();
    patch_default(&base);
    overlay = OV_NONE;
    set_col(COL_TONE);
    for (int c = 0; c < NCOL; c++) sel[c] = c == COL_MASTER ? MR_IN : R_K1;
    nav_tap(BI_RIGHT); nav_is("-> K1 to K2", COL_TONE, R_K2);
    nav_tap(BI_RIGHT); nav_is("-> into MOD's K1", COL_MOD, R_K1);
    nav_tap(BI_DOWN); nav_tap(BI_DOWN); nav_is("down twice: ALGORITHM", COL_MOD, R_ALGO);
    nav_tap(BI_DOWN); nav_is("down wraps to K1", COL_MOD, R_K1);
    nav_tap(BI_UP); nav_is("up wraps to ALGORITHM", COL_MOD, R_ALGO);
    nav_tap(BI_RIGHT); nav_tap(BI_RIGHT); nav_is("LEVEL row: -> -> DELAY's ALGORITHM", COL_DELAY, R_ALGO);
    nav_tap(BI_LEFT); nav_is("<- MOD's LEVEL", COL_MOD, R_MIX);
    float lv = base.m[COL_MOD].mix;
    nav_tap(BI_B); nav_tap(BI_B); nav_check("B turns LEVEL down", base.m[COL_MOD].mix < lv);
    lv = base.m[COL_MOD].mix;
    nav_tap(BI_X); nav_check("X turns it up", base.m[COL_MOD].mix > lv);
    lv = base.m[COL_MOD].mix;
    int algo = base.m[COL_MOD].algo;
    button(BI_L2, 1); nav_tap(BI_X); button(BI_L2, 0);
    nav_check("L2 + X: a fine step", fabsf(base.m[COL_MOD].mix - lv - 0.002f) < 1e-4f);
    nav_check("L2 used for FINE: no algorithm step", base.m[COL_MOD].algo == algo);
    nav_tap(BI_L2); nav_check("L2 alone: the algorithm back", base.m[COL_MOD].algo == (algo - 1 + eng_info(COL_MOD)->nalgo) % eng_info(COL_MOD)->nalgo);
    nav_tap(BI_R2); nav_check("R2: the algorithm on", base.m[COL_MOD].algo == algo);
    int by = base.m[COL_MOD].bypass;
    button(BI_A, 1); nav_check("A: the footswitch on the press", base.m[COL_MOD].bypass != by); button(BI_A, 0);
    nav_tap(BI_A); nav_check("A again: back on", base.m[COL_MOD].bypass == by);
    nav_tap(BI_F1); nav_check("F1: DEEP", overlay == OV_DEEP && col == COL_MOD);
    nav_tap(BI_F1); nav_is("F1 again: closed", COL_MOD, R_MIX);
    nav_tap(BI_F2); nav_check("F2: MASTER", col == COL_MASTER);
    nav_tap(BI_F2); nav_is("F2 again: back to MOD's LEVEL", COL_MOD, R_MIX);
    nav_tap(BI_R1); nav_is("R1: DELAY, same knob", COL_DELAY, R_MIX);
    nav_tap(BI_RIGHT); nav_tap(BI_RIGHT); nav_tap(BI_RIGHT); nav_tap(BI_RIGHT);
    nav_check("-> past REVERB: MASTER", col == COL_MASTER);
    nav_tap(BI_LEFT); nav_is("<- back to REVERB's LEVEL", COL_VERB, R_MIX);
    nav_tap(BI_RIGHT);
    sel[COL_MASTER] = MR_STICKS;
    nav_tap(BI_DOWN); nav_check("down from STICKS: the toggles", sel[COL_MASTER] == MR_TOGS && tog_sel == 0);
    nav_tap(BI_RIGHT); nav_check("-> the L toggle", tog_sel == 1 && col == COL_MASTER);
    int la = stick_latch;
    nav_tap(BI_A); nav_check("A flips LATCH", stick_latch != la);
    nav_tap(BI_B); nav_check("B sets it down (0)", stick_latch == 0);
    nav_tap(BI_LEFT); nav_tap(BI_LEFT); nav_check("<- <- from L: back to REVERB", col == COL_VERB);
    nav_tap(BI_Y); nav_check("Y: HOLD", hold_on == 1);
    nav_tap(BI_Y);
    /* the ROUTING page (brickio's): A on MASTER > ROUTE opens it; up / down, right change it; B closes it */
    overlay = OV_NONE;
    uar_fill_chain(&routing, NMOD);
    set_col(COL_MASTER);
    sel[col] = MR_ROUTE;
    nav_tap(BI_A);
    nav_check("A on ROUTE: the ROUTING page", overlay == OV_ROUTING && uar_page_is_open(&rpage));
    nav_tap(BI_RIGHT);
    nav_check("right on PRESET: PER EFFECT", route_which() == RP_PER_EFFECT);
    nav_tap(BI_DOWN); nav_tap(BI_RIGHT);
    nav_check("down, right: TONE's IN on", routing.l[M_TONE].in == UAR_IN_PAIR + 1);
    nav_tap(BI_B);
    nav_check("B closes it", overlay == OV_NONE);
    uar_fill_chain(&routing, NMOD);
    /* MOTION: HOME, then L1 round to it; a target from the board's knob, the morph's slot */
    set_col(COL_VERB), sel[COL_VERB] = R_K2;
    nav_tap(BI_F2); nav_tap(BI_F1); nav_tap(BI_L1);
    nav_check("F2, F1, L1: MOTION", overlay == OV_MOTION);
    ov_sel[OV_MOTION] = 2 + MO_TO1;
    nav_tap(BI_A);
    nav_check("A on MOVES: REVERB's K2, the knob last chosen", mo[0].to[0].mod == M_VERB && mo[0].to[0].param == 1);
    nav_tap(BI_RIGHT);
    nav_check("-> the next one", index_of(mo[0].to[0]) > index_of((Target){M_VERB, 1, 0}));
    nav_tap(BI_DOWN);
    float dep = mo[0].to[0].depth;
    nav_tap(BI_A); nav_check("A on DEPTH turns it round", mo[0].to[0].depth == -dep);
    ov_sel[OV_MOTION] = 0;
    preset_slot = 2;
    nav_tap(BI_A); nav_check("A on MORPH TO: this slot", morph_to == 2 && *board_b_name);
    nav_tap(BI_DOWN); nav_tap(BI_A);
    build_live(0.f);
    nav_check("A on MORPH: across, and the screen shows it", morph_at == 1.f && live.m[M_VERB].algo == board_b.m[M_VERB].algo);
    midi_event(&(MidiEv){.type = MIDI_CC, .ch = 0, .num = 1, .val = 0});
    nav_check("the modulation wheel: MORPH", morph_at == 0.f);
    midi_event(&(MidiEv){.type = MIDI_PROGRAM, .ch = 3, .num = 17});
    nav_check("a program change: its slot", preset_slot == 1);
    nav_tap(BI_B); nav_check("B closes MOTION", overlay == OV_NONE);
    preset_slot = 0;
    nav_undo();
    nav_play();
    adopt_factory(0);
    nav_files();
    printf("%s\n", nav_fails ? "NAVTEST FAILED" : "NAVTEST PASSED");
    return nav_fails ? 1 : 0;
}

int main(int argc, char **argv)
{
    (void)argc;
    nav_init();
    /* the app's folder: where the binary is (presets and state live there) */
    {
        char exe[512];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n > 0) {
            exe[n] = 0;
            char *s = strrchr(exe, '/');
            if (s) *s = 0, snprintf(app_dir, sizeof app_dir, "%s", exe);
        } else if (argv[0] && strrchr(argv[0], '/')) {
            snprintf(app_dir, sizeof app_dir, "%s", argv[0]);
            *strrchr(app_dir, '/') = 0;
        }
        const char *d = getenv("TFX_DIR");
        if (d && *d) snprintf(app_dir, sizeof app_dir, "%s", d);
    }
    perf_init("TFX", NULL); /* one build for the Brick and the Brick Pro */
    {
        static char pin_cfg[600]; /* the audio pop-up's audio mode and driver, read before they start */
        snprintf(pin_cfg, sizeof pin_cfg, "%s/audio.txt", app_dir);
        ua_settings(pin_cfg);
        uap_set_title("TrimFX");
        route_load();
        uar_box_publish(&rt_box, &routing);
        mc_rows();
    }
    ua_pin("TFX"); /* before any thread starts (the engine's helper, SDL's, MIDI's): they keep off the audio cores */
    perf_before_stat(log_input);
    if (env_int("TFX_MLOCK", 1) && mlockall(MCL_CURRENT | MCL_FUTURE) != 0) perf_log("START", "could not lock memory");
    const char *shot_path = getenv("TFX_SHOT");

    /* the window before the engine, whose memory takes a moment: the loading screen meanwhile */
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_JOYSTICK) < 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_ShowCursor(SDL_DISABLE);
    win = SDL_CreateWindow("TrimFX", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, W, H,
                           SDL_WINDOW_SHOWN | (env_int("TFX_WINDOWED", 0) || shot_path ? 0 : SDL_WINDOW_FULLSCREEN));
    surf = SDL_CreateRGBSurface(0, W, H, 32, 0x00FF0000, 0x0000FF00, 0x000000FF, 0);
    if (!win || !surf) { fprintf(stderr, "screen: %s\n", SDL_GetError()); return 1; }
    gfx_target((uint32_t *)surf->pixels);
    make_screen(1);
    if (!shot_path) draw_loading(), present();

    eng = engine_new();
    if (!eng) { fprintf(stderr, "out of memory\n"); return 1; }
    if (engine_set_async(eng, 1) != 0) perf_log("START", "no helper thread: algorithm changes clear their memory in the audio thread");
    {
        char sp[600];
        state_path(sp, sizeof sp);
        Preset p;
        if (!shot_path && preset_read(sp, &p) == 0) adopt(&p);
        else adopt_factory(0);
    }
    if (!undo_init(sizeof(Board), 32)) perf_log("START", "no memory for UNDO");
    build_live(0.f);
    publish(&sound);
    midimap_load();
    slot_names();
    /* the self-updater: on by default on the TrimUI; TFX_UPDATE=0 (in launch.sh) turns it off,
     * TFX_UPDATE=1 turns it on in a desktop build */
#ifdef TFX_TRIMUI
    upd_auto = !shot_path;
#endif
    if (getenv("TFX_UPDATE")) upd_auto = atoi(getenv("TFX_UPDATE")) != 0;
    update_setup(&tfx_release); /* (with the check off too: SETUP > UPDATES can ask for one) */
    if (upd_auto) upd_net_init();
    perf_log("UPDATE", "check %s (%s from %s)", upd_auto ? "on" : "off", update_asset(), tfx_release.repo);

    if (getenv("TFX_NAVTEST")) {
        int rc = nav_test();
        engine_free(eng);
        SDL_Quit();
        return rc;
    }
    if (shot_path) {
        tour(shot_path);
        engine_free(eng);
        SDL_Quit();
        return 0;
    }

    bi_init("TFX");
    bi_open_joysticks();
    is_pro = bi_is_brickpro();
    {
        const char *lb = getenv("TFX_LED_BAR");
        led_meter = lb && !strcmp(lb, "meter");
    }
    int leds = env_int("TFX_LEDS", 1) ? ringleds_open("TFX", is_pro) : 0;
    perf_log("START", "TrimFX %s on %s, %s, LEDs %s", TFX_VERSION, is_pro ? "Brick Pro" : "Brick",
             bi_is_mustardos() ? "MustardOS" : "TrimUI OS", leds ? "on" : "off");
    if (!is_pro) toast("NO STICKS HERE: KNOBS ONLY (OR A GAMEPAD)");

    {
        static char audio_cfg[600];
        snprintf(audio_cfg, sizeof audio_cfg, "%s/audio.txt", app_dir);
        UaConfig ac = {.app = "TFX", .brick_name = "TrimFX", .speaker_guard = 1, .process_mc = process_mc, .log = perf_log, .settings = audio_cfg, .opened = audio_opened};
        ua_start(&ac);
        UaStatus st;
        ua_status(&st);
        atomic_store(&mc_in_pair, st.in_pair), atomic_store(&mc_out_pair, st.out_pair);
        perf_log("AUDIO", "routing: %s", uar_page_preset_name(&rpage));
    }
    midi_wake_type = SDL_RegisterEvents(1);
    if (midi_wake_type == (Uint32)-1) midi_wake_type = 0;
    /* the clock in: mclock on the MIDI reader's thread (each byte stamped as it arrives), following mcbeat */
    mcb_init(base.bpm, 0.02f);
    McioConfig mcc = {.host = mcb_host(), .midi = 1};
    mcio_init(&mcc);
    midi_start(getenv("TFX_MIDI"), midi_wake);
    clock_load();
    clock_apply();
    if (mcio_start() != 0) perf_log("MIDI", "no clock thread: the clock in follows the tempo only");
    upd_next = SDL_GetTicks() + 5000;

    Uint32 last = SDL_GetTicks(), last_frame = 0;
    /* The loop wakes on every button, stick move and MIDI message and acts on it at once (the sound
     * follows within one audio buffer); the screen is drawn at most 30 times a second. */
    while (running) {
        Uint32 t0 = SDL_GetTicks();
        float dt = (t0 - last) / 1000.f;
        last = t0;
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) running = 0;
            else if (e.type == SDL_AUDIODEVICEADDED || e.type == SDL_AUDIODEVICEREMOVED) ua_event(&e);
            else if (e.type == SDL_JOYDEVICEADDED) bi_open_joysticks();
            else if (e.type == SDL_RENDER_TARGETS_RESET) screen_reset = screen_reset > 1 ? screen_reset : 1;
            else if (e.type == SDL_RENDER_DEVICE_RESET) screen_reset = 2;
            keyboard(&e);
            BiEvent ev[8];
            int n = bi_event(&e, ev, 8);
            for (int i = 0; i < n; i++) {
                if (ev[i].type == BI_EV_STICK) { sx[ev[i].stick] = ev[i].x; sy[ev[i].stick] = ev[i].y; continue; }
                if (perf_level() >= PERF_DETAIL) perf_log("INPUT", "%s %s", bi_button_names[ev[i].button], ev[i].down ? "down" : "up");
                button(ev[i].button, ev[i].down);
            }
        }
        uap_menu_tick(SDL_GetTicks());
        {
            atomic_store(&midi_wake_pending, 0);
            MidiEv me[64];
            int nm = midi_poll(me, 64);
            for (int i = 0; i < nm; i++) midi_event(&me[i]);
        }
        {
            int notes = ua_tick();
            for (int bit = 1; bit <= UA_NOTE_LAST; bit <<= 1)
                if (notes & bit) { char nb[96]; toast("%s", ua_note_text(bit, nb, sizeof nb)); }
            /* MIDI clock: what goes out follows the tempo; an incoming one that stopped is let go */
            static float ck_sent;
            if (clock_mode == CLK_SEND && base.bpm != ck_sent) midi_clock_out(ck_sent = base.bpm);
            if (clock_mode != CLK_SEND) ck_sent = 0.f;
            clock_poll();
            static int lt_was;
            float lt_ms = 0.f;
            int lt_now = ua_latency_result(&lt_ms);
            if (lt_was == 1 && lt_now != 1) {
                UaStatus lst;
                ua_status(&lst);
                if (lt_now == 2) {
                    perf_log("LATENCY", "measured %.1f ms round trip (out, through the cable, in: the interface's converters and USB "
                                        "included), buffer %d, %s", lt_ms, lst.buffer, lst.duplex ? "DUPLEX" : lst.direct_out ? "DIRECT" : "shared");
                    toast("ROUND TRIP %.1f MS", lt_ms);
                } else {
                    perf_log("LATENCY", "nothing came back within 0.5 s: no cable from the output to the input?");
                    toast("LATENCY TEST: NOTHING CAME BACK");
                }
            }
            lt_was = lt_now;
            static int rt_logged;
            UaStatus ast;
            ua_status(&ast);
            if (!rt_logged && ast.rt) rt_logged = 1, perf_audio_rt(ast.rt > 0);
            atomic_store(&mc_in_pair, ast.in_pair), atomic_store(&mc_out_pair, ast.out_pair); /* (CHAIN's pairs) */
        }
        repeats();
        rec_said();
        update_watch(t0);
        build_live(dt);
        publish(&sound);

        /* the state, a couple of seconds after the last change */
        if (dirty && t0 - last_change > 2000 && t0 - saved_at > 2000) {
            if (save_state()) toast("SETTINGS NOT SAVED: CARD FULL?");
            dirty = 0;
            saved_at = t0;
        }
        perf_tick();
        if (last_frame && t0 - last_frame < 33) {
            Uint32 left = 33 - (SDL_GetTicks() - last_frame);
            if (left > 0 && left <= 33) SDL_WaitEventTimeout(NULL, (int)left);
            continue;
        }
        last_frame = t0;

        engine_meters(eng, &meters);
        for (int c = 0; c < 2; c++) {
            vu_in[c] = fmaxf(meters.in_pk[c], vu_in[c] * 0.85f);
            vu_out[c] = fmaxf(meters.out_pk[c], vu_out[c] * 0.85f);
        }
        for (int m = 0; m < NMOD; m++) {
            vu_mod[m] = fmaxf(meters.mod_pk[m], vu_mod[m] * 0.85f);
            vu_lane_in[m] = fmaxf(meters.lane_in_pk[m], vu_lane_in[m] * 0.85f);
            vu_lane_out[m] = fmaxf(meters.lane_out_pk[m], vu_lane_out[m] * 0.85f);
        }

        if (leds) {
            led_model();
            ringleds_custom(led_meter ? NULL : led_bar, led_ring);
            int step = (int)(t0 / (60000.f / base.bpm / 4.f));
            ringleds_update(sx[0], sy[0], MODCOL[focus_mod], sx[1], sy[1], AXCOL[2], 1, step, base.bpm, led_f[0], led_f[1]);
        }

        draw();
        present();
        perf_frame((uint64_t)(SDL_GetTicks() - t0) * 1000);
    }

    save_state();
    ua_stop();
    wr_close();
    ringleds_close();
    mcio_stop();
    midi_close();
    perf_close(); /* its last lines read the engine's levels (log_input): the engine goes after it */
    engine_free(eng);
    SDL_Quit();
    return update_status()->state == UP_INSTALLED ? RELAUNCH_STATUS : 0; /* launch.sh starts the new version */
}
