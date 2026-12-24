/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Full duplex on one USB interface (part of brickio): its capture and playback opened straight
 * through ALSA (libasound, loaded at run time as SDL does: nothing to ship), linked so they start
 * together on the interface's one clock, and run by one real-time thread:
 *
 *   read one period from the input -> the effects -> write it to the output
 *
 * No cushion between two callbacks: the round trip is the input's period plus what the output keeps
 * queued (DX periods, 2 by default), about 3 periods: 4 ms at 64 frames, plus the interface's own
 * converters. The app late by more than the output holds: the output runs on in silence and the app
 * catches up (0.9.3; before, and where that isn't possible, both streams are restarted together,
 * silence first, which costs tens of ms). Either is counted, as an xrun. The device gone (unplugged) ends the thread; the owner sees dx_alive() go 0. */
#pragma once

typedef struct {
    const char *card;  /* the ALSA card id ("desktop"): plughw:CARD=<card>,DEV=0 */
    int ch_in, ch_out; /* the interface's channels each way; ch_in 0: playback only (a synth) */
    int frames;        /* the period asked for (the interface may give another) */
    int periods;       /* what the output keeps queued, in periods: 2 (the least) or 3 */
    /* the real-time thread, once, as it starts (priority, core) */
    void (*on_thread)(void);
    /* each period: cap is ch_in interleaved, play ch_out interleaved, frames each (float) */
    void (*period)(const float *cap, float *play, int frames, void *ud);
    void *ud;
    void (*log)(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
    /* new in brickio 0.1, last so that older initialisers still line up (0 keeps the old behaviour) */
    int rate;          /* frames a second (0: 48000): the interface must run it, no resampling */
    /* new in brickio 0.3, last as well (0 keeps the old behaviour) */
    int resample;      /* 1: an interface that can't run the rate is converted by ALSA's rate plugin here,
                        * on the direct path, rather than failing (the caller's fallback, two streams
                        * through the same plugin, adds a cushion) */
    int native;        /* 1: hw: in the interface's own integer format (S32 / S24_3 / S24 / S16), converted
                        * here, no plug layer; plughw as before when the interface won't (the rate) */
    /* new in brickio 0.7, last as well (0 keeps the old behaviour): for the probe (probe/), which tries
     * each way on its own */
    int way;           /* 0: the first that starts (as above); else only this one: DX_WAY_* */
    int any_period;    /* 1: the period as asked, even below a full-speed interface's packet (dx_packet_frames) */
    int dev_out, dev_in; /* the PCM device each way (an interface with its inputs on a second one: DEV=1) */
    /* new in brickio 0.9.3, last as well (0 keeps the default) */
    int stop_dry;      /* 1: an output that runs dry is stopped, and both streams restarted, as before 0.9.3 */
    const char *late_log; /* a file for a record of each late moment and where it came from (dxlog.h); NULL none */
} DxConfig;

/* the ways of running both directions, for DxConfig.way */
enum { DX_WAY_AUTO, DX_WAY_HW_LINKED, DX_WAY_PLUG_LINKED, DX_WAY_PLUG, DX_WAY_HW };
const char *dx_way_name(int way); /* "hw: linked", "plughw", ... */

/* opens, configures and starts; 0 on success. It tries native (hw:) then plughw, each linked then not, and
 * keeps the first that starts; otherwise err has what each said ("plughw: start: Broken pipe; ...") */
int dx_start(const DxConfig *c, char *err, int n);
void dx_stop(void);
int dx_alive(void);           /* the thread is running (0 once the device has gone) */
int dx_native(void);          /* running on hw: in the interface's own format */
int dx_resampling(void);      /* ALSA converting the rate (the interface can't run it) */
int dx_frames(void);          /* the period the interface gave */
int dx_linked(void);          /* the two streams started as one (snd_pcm_link) */
int dx_way(void);             /* the way running: DX_WAY_* */
unsigned dx_xruns(void);      /* periods missed since dx_start */
int dx_rides_out(void);       /* a late moment is ridden out, not a restart (what the interface's driver allows) */
unsigned dx_rides(unsigned *worst); /* how many were (in dx_xruns too); *worst: the most the app was behind, in frames */
unsigned dx_added(void);      /* frames put into the output since dx_start: an interface that takes more than it sends */
unsigned dx_periods_done(void);
/* for late_log, from inside period() (they do nothing without it): a step of the app's work has ended (its name, a
 * string that stays), and a lock was found taken: by which thread, and where in the program (NULL not known) */
void dx_mark(const char *step);
void dx_waited(int tid, const void *at);
/* what each direction holds now, in frames, the driver's own queue included (snd_pcm_delay, sampled
 * every 64 periods): out, from a frame written to it being heard; in, frames come in but not yet
 * read. 0 until known. Their sum plus a period is the round trip, the interface's converters apart */
int dx_held(int *out, int *in);
/* converting the rate: the period, at or above want, that is whole frames at both rates (44100 on a
 * 48000 Hz interface: 147, 294...); want itself when the rates are the same or no such period is near */
unsigned long dx_whole_period(unsigned long want, unsigned app_rate, unsigned hw_rate);
/* a USB 1.1 (full- or low-speed) interface, from the text of /proc/asound/cards: 1 if card's entry says so */
int dx_full_speed_in(const char *cards, const char *card);
/* the least period on such an interface at rate: a packet (a millisecond), as a power of two: 64 at 48 kHz */
int dx_packet_frames(unsigned rate);
