/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The audio mode (part of brickio): the system around the app set for sound, while it runs.
 *
 *   - the processor at full speed (every cpufreq policy's governor: performance), so a burst of
 *     work doesn't wait for the clock to rise (MustardOS runs ondemand)
 *   - every interrupt kept off the audio cores, new ones too (MustardOS spreads them over all but the
 *     first), but the USB controllers': rtsys.h puts the interface's on the input thread's core, and
 *     turns its autosuspend off, by default
 *   - Wi-Fi off (the firmware's Wi-Fi script, plat.h: MustardOS's network script, or on NextUI and TrimUI OS
 *     /etc/wifi/wifi_init.sh; stop, then start again), unless the app keeps it, for
 *     HI5S sync: a radio on the SDIO bus is a source of interrupts and of bus traffic. From the start,
 *     or (wifi_later) once the app says it's done with the network (tune_wifi(0): its update check),
 *     and on again if it needs it back (tune_wifi(1))
 *
 * Everything changed is read first and put back afterwards, by a keeper: a small process forked by
 * tune_start that holds what was there and waits on a pipe from the app. The pipe closes when the
 * app ends, however it ends (quit, crash, killed), and the keeper then puts it all back and exits.
 * tune_stop is the same, early. Root is needed (the apps run as root on MustardOS and NextUI); what can't be
 * changed is passed over and said in the note. */
#pragma once

typedef struct {
    unsigned keep_off;  /* cores (bit n: core n) interrupts are kept off: the audio threads' */
    int keep_wifi;      /* 1: Wi-Fi left as it is (an app syncing over HI5S) */
    int wifi_later;     /* 1: Wi-Fi stays on until tune_wifi(0) (an update check first) */
    const char *root;   /* NULL on the Brick; the tests' stand-in for / */
} TuneConfig;

/* reads, changes, forks the keeper; 0 once started (even if some of it couldn't be done: the note
 * says what), -1 if nothing could be (not root, or already started) */
int tune_start(const TuneConfig *c);
/* puts it all back now (the keeper does, and is waited for) */
void tune_stop(void);
int tune_on(void);
/* Wi-Fi off (0) or on again (1), now; nothing if it's kept or was off when the audio mode started */
void tune_wifi(int on);
/* -1: not the audio mode's to change (kept, was off, or no audio mode); 0 off now; 1 on */
int tune_wifi_state(void);
/* a file the app changed itself after tune_start (rtsys.h: the USB controller's interrupt, its autosuspend), and
 * what was there before: the keeper puts it back too when the app ends, however it ends. The first value told
 * for a path is the one kept. Nothing without the audio mode */
void tune_remember(const char *path, const char *was);
/* what was done, one line, for the log: "governor performance (was ondemand) on 1 of 1, ..." */
const char *tune_note(void);
