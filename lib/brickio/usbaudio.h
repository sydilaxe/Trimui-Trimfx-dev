/* SPDX-License-Identifier: GPL-3.0-or-later */
/* USB audio for the TrimUI Brick and Brick Pro on MustardOS (SDL2, ALSA), made to be shared by the
 * sydilaxe TrimUI apps (TrimFX first; Conduit and the others to follow). Self-contained: SDL2 and
 * aring.c, no other part of the app.
 *
 * The app gives one function that turns stereo input into stereo output, 48 kHz float; this does
 * the rest:
 *   - picks the USB interface first, for input and output (by name, or by the kernel's list of
 *     USB-Audio cards, as many show only a product name), follows hot-plugging, keeps a choice made
 *     in SETUP across hot-plugs and restarts (audio.txt)
 *   - DIRECT: a USB interface is opened straight through ALSA's plughw (format conversion only),
 *     not the shared dmix / dsnoop path whose fixed 1024-frame periods set a latency floor of
 *     about 90 ms; the period then follows the buffer. Checked against the kernel after opening,
 *     with the shared path as the fallback. <app>_DIRECT=0 turns it off
 *   - opens it in 32-bit float with its native channels (from the kernel's stream0), so a 24- or
 *     32-bit interface keeps its bits and a multichannel one (a MixPre) offers its channel pairs:
 *     up to 32 channels on the direct path (16 pairs), 8 through SDL
 *   - the input through aring: a small cushion, clock drift followed by resampling (no skips), mono
 *     to both sides
 *   - the audio threads at real-time priority (SCHED_FIFO)
 *   - the buffer: AUTO starts small (lowest latency), matches the interface's own period, and grows
 *     a step if the output keeps running dry; or a fixed size, remembered for each interface
 *   - one interface both ways (DIRECT): one clock, so a smaller input cushion
 *   - a watchdog: a device that stops calling back is opened again
 *   - optionally keeps the sound out of the internal speaker unless it is chosen (an FX send)
 *   - logs what the hardware really runs (format, rate, channels, period) and every decision
 *   - the system around it (rtsys.h), each step best effort and logged: the process's memory locked as
 *     touched (<app>_MLOCK=0 off, 2 new mappings too), the cores out of deep idle while audio runs
 *     (<app>_NOIDLE=0 off), the USB interface's autosuspend off (<app>_USBPM=0 off), its controller's
 *     interrupt on the input thread's core, put back by ua_stop (<app>_IRQ=0 off)
 *   - the direct path: an interface that can't run the rate converted by ALSA there, not two streams
 *     (<app>_RESAMPLE=0 off); hw: in the interface's own format, no plug layer, plughw when the
 *     interface won't (<app>_NATIVE=0 off)
 *   - AUTO on the direct path starts at 64 frames (the least latency), grows if the interface can't
 *     keep up, and remembers where it settled for that interface (audio.txt auto@<card>=)
 * Costs: the ring's cubic interpolation, a few dozen operations a frame; nothing on the main thread
 * but a status check each frame. */
#pragma once
#include <SDL2/SDL.h>
#include <stdint.h>

typedef struct {
    const char *app;   /* settings prefix: <app>_BUFFER, <app>_AUDIO, <app>_INPUT */
    int speaker_guard; /* 1: with no USB output, the internal speaker stays silent unless chosen */
    /* the audio thread: stereo in (silence while there is none), stereo out, at the rate below */
    void (*process)(const float *in, float *out, int frames, int have_input, void *ud);
    void *ud;
    void (*log)(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
    const char *settings; /* where to keep the choices (audio.txt), or NULL */
    /* optional: the output was (re)opened, with this many frames a callback (for the app's log) */
    void (*opened)(int frames, const char *device);
    /* new in brickio 0.1 (0 keeps the old behaviour) */
    int rate;          /* frames a second: 44100, 48000 (0: 48000), 88200 or 96000. On the direct path the
                        * interface must run it (no resampling there): one that can't uses the SDL path */
    int no_input;      /* 1: playback only (a synth): no input is opened, and a USB output runs straight
                        * through ALSA from one real-time thread (duplex.c), float to the interface's own
                        * 24- or 32-bit format at the very end */
} UaConfig;

/* first thing, before SDL_Init: the audio threads get cores of their own, and every thread started
 * from here on (SDL's own: its device watch, its video) keeps to the others. The audio mode starts
 * here too (tune.h; <app>_TUNE=0 not), and the newer USB audio driver is loaded and the interfaces
 * moved to it (kdrv.h; <app>_DRIVER=builtin not, and its safety net: driver-off.txt). Both on by
 * default from brickio 0.4. app: the settings prefix */
void ua_pin(const char *app);
/* the app is done with the network (0: its update check has answered, or it doesn't check): the audio
 * mode turns Wi-Fi off now; 1: it needs it again (a check asked for in SETUP), on again. Until the first
 * ua_wifi(0), Wi-Fi stays as it is (<app>_WIFI=0: off from the start; <app>_WIFI=1: never touched) */
void ua_wifi(int on);
/* the cores ua_pin gave the output and input threads (-1: none); 1 if pinned. An app with threads of
 * its own to place (a render-ahead thread, say) keeps them off these. <app>_CORES=out,in chooses them */
int ua_cores(int *out, int *in);
/* after SDL_Init(SDL_INIT_AUDIO): opens the devices */
void ua_start(const UaConfig *c);
/* each SDL event (hot-plug) */
void ua_event(const SDL_Event *e);
/* main thread, each frame: the watchdog, the buffer, the logs (through UaConfig.log: LATENCY each time
 * it changes, ISSUE for each 10 s with dropouts, clips or reopens in it, SUMMARY at ua_stop). Returns
 * UA_NOTE_* bits for the app to show (ua_note_text gives a line for each) */
enum { UA_NOTE_GUARD = 1, UA_NOTE_UNGUARD = 2, UA_NOTE_BUFFER = 4, UA_NOTE_REOPEN = 8 };
int ua_tick(void);
const char *ua_note_text(int note, char *buf, int n);
/* the devices closed, everything put back, the run's SUMMARY logged; the newer driver's safety net
 * cleared (a run that never gets here turns that driver off for the app: kdrv.h) */
void ua_stop(void);

/* SETUP */
void ua_cycle_device(int capture, int dir); /* AUTO (USB first), then each device */
void ua_cycle_pair(int capture, int dir);   /* channels 1-2, 3-4... of a multichannel interface */
void ua_keep_buffer(void);                  /* the buffer running now kept as this interface's (saved) */
void ua_cycle_buffer(int dir);              /* AUTO, 32 (DUPLEX only: 64 elsewhere), 64, 128, ... 2048 */

/* the round trip, measured: needs a cable from the output to the input (the effects go quiet for
 * about 2 s). ua_latency_result: 1 running, 2 done (ms set), -1 nothing came back, 0 not run */
void ua_latency_test(void);

/* from inside the process callback only: the moment (CLOCK_MONOTONIC ns) this block's frame 0 stands for, and
 * the ns a frame, so an event stamped with that clock goes on its own frame (frame i is t0 + i * ns_per_frame).
 * With midi_poll_block, a synth plays each note a fixed time after it arrived, with no jitter:
 *
 *     uint64_t t0; double npf; MidiEv ev[64]; int at[64];
 *     ua_block_time(&t0, &npf);
 *     int n = midi_poll_block(ev, at, 64, t0, npf, frames);
 *     for each event: render up to at[i], apply ev[i]; then render the rest
 *
 * The block stands for the stretch of time that has just ended (on the direct thread, as the input's period
 * came in), steadied across callbacks (blocktime.h) */
void ua_block_time(uint64_t *t0, double *ns_per_frame);
int ua_latency_result(float *ms);

typedef struct {
    char in_name[128], out_name[128]; /* what is open ("" = none) */
    int in_auto, out_auto;            /* chosen automatically */
    int in_ch, out_ch, in_pair, out_pair;
    int buffer, buffer_auto;          /* frames */
    int guard;                        /* the speaker is being kept silent */
    int direct_in, direct_out;        /* opened through plughw, not the shared path */
    int duplex;                       /* the direct thread (duplex.c): one interface both ways, no cushion;
                                       * with no_input, the output alone (have_input 0) */
    int rate;                         /* frames a second */
    int have_input;
    int rt;                           /* the audio threads: 1 real-time, -1 refused, 0 not yet */
    char hw_in[64], hw_out[64];       /* "S24_3LE 48000 Hz 2 ch, period 1024" */
    unsigned underruns, skips, dropouts, in_clips, out_clips, reopens;
    unsigned cushion, margin;         /* frames: the input's cushion as the ring holds it (0.6.1: the level it
                                       * steers to, not the level this instant), and its margin for jitter */
    int drift_ppm;
    int exact;                        /* the input read sample for sample (one interface, one clock) */
    unsigned slips;                   /* exact: whole-frame corrections, crossfaded */
    float latency_ms;                 /* the round trip: what the input and the output hold (the
                                       * interface's own converters apart); out alone without an input */
    /* new in brickio 0.3 */
    int native;                       /* DUPLEX on hw: in the interface's own format (<app>_NATIVE=0: never) */
    int resampling;                   /* DUPLEX with ALSA converting the rate: the interface can't run it */
    /* new in brickio 0.6.1: latency_ms in its two parts (with an input; out_ms alone without). Steady:
     * they change with the path, the buffer or the DUPLEX measurement, not with each callback */
    float in_ms, out_ms;              /* from the sound arriving to the app having it; from the app's
                                       * frame to the interface (the interface's own converters apart) */
} UaStatus;
void ua_status(UaStatus *s);

/* For the pop-up (uapanel.h), new in brickio 0.5. The audio mode and the driver chosen there are kept in audio.txt
 * (tune=, driver=); <app>_TUNE / <app>_DRIVER in the environment win over them (ua_*_forced) */
void ua_settings(const char *path); /* before ua_pin: where audio.txt is (UaConfig.settings; default: audio.txt in
                                     * the working folder), so ua_pin can read the two choices */
int ua_tune_state(void);   /* the audio mode is on now */
int ua_tune_next(void);    /* ... and will be at the next start */
int ua_tune_forced(void);  /* <app>_TUNE set: the environment decides */
void ua_set_tune(int on);  /* off: put back now; on: from the next start */
int ua_driver_state(void); /* the newer USB audio driver is in use now */
int ua_driver_next(void);  /* ... and will be at the next start (0 after a crash: ua_driver_blocked) */
int ua_driver_forced(void);
int ua_driver_blocked(void); /* driver-off.txt: a run with it didn't end cleanly */
void ua_set_driver(int on);  /* from the next start; on also deletes driver-off.txt */
int ua_wifi_state(void);   /* -1 not the audio mode's to change (the app keeps it, or no audio mode); 0 off; 1 on.
                            * ua_wifi changes it */
int ua_no_input(void);     /* UaConfig.no_input: a synth, no input opened */
