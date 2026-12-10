/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Full duplex on one USB interface (part of brickio): its capture and playback opened straight
 * through ALSA (libasound, loaded at run time as SDL does: nothing to ship), linked so they start
 * together on the interface's one clock, and run by one real-time thread:
 *
 *   read one period from the input -> the effects -> write it to the output
 *
 * No cushion between two callbacks: the round trip is the input's period plus what the output keeps
 * queued (DX periods, 2 by default), about 3 periods: 4 ms at 64 frames, plus the interface's own
 * converters. An xrun (a period missed) restarts both streams together, silence first, and is
 * counted. The device gone (unplugged) ends the thread; the owner sees dx_alive() go 0. */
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
unsigned dx_periods_done(void);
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
