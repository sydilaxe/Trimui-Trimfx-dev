/* SPDX-License-Identifier: GPL-3.0-or-later */
/* brickio: USB audio, MIDI and sync for the sydilaxe TrimUI apps. One include for all of it; or take the
 * modules one at a time (each .c needs only its own .h, but for usbaudio.c: aring, duplex, tune, kdrv, SDL2). */
#pragma once
#define BRICKIO_VERSION "0.10.0"
#define BRICKIO_VERSION_NUM 1000 /* major * 10000 + minor * 100 + patch */

#include "aclock.h"   /* the audio clock: where the music is at the speaker, at any moment */
#include "aring.h"    /* the input's ring between two callbacks: cushion, drift, resampling */
#include "blink.h"    /* the Brick link's data channel: its frames */
#include "blinkio.h"  /* the Brick link's data channel: sessions, audio and MIDI between Bricks */
#include "blinkauto.h" /* the data channel managed: every Brick on the hub, or the leader, from the audio thread */
#include "duplex.h"   /* one interface straight through ALSA: full duplex, or playback only */
#include "kdrv.h"     /* the newer USB audio driver (kmod/snd-usb-audio-bk): loaded, the interfaces moved to it */
#include "link.h"     /* the clock link between Bricks over USB (the bottom port as a device) */
#include "linkpos.h"  /* the link's position message (F0 7D 'T' 'L') */
#include "mcbeat.h"   /* a beat position for the musical clock to follow, for an app with no sequencer (an effect) */
#include "mclock.h"   /* the musical clock: MIDI clock and the link, in and out, on one timeline */
#include "mclockio.h" /* the musical clock wired to the MIDI ports and the link: one call, both ways */
#include "midi.h"     /* USB MIDI: the devices, a reader thread, clock out, raw tap, SysEx hook */
#include "padnav.h"   /* the control scheme every app shares: d-pad moves, X/B change, hold L2 fine, Y dice */
#include "perflog.h"  /* the performance log: STAT, PROC, JUMP, HINT, END */
#include "plat.h"     /* the firmware: MustardOS, NextUI or TrimUI OS; its Wi-Fi script and board */
#include "blocktime.h" /* the time an audio block stands for: events on their own frame */
#include "rtsys.h"    /* the system around the audio: memory locked, no deep idle, USB awake, its interrupt placed */
#include "stepseq.h"  /* a lane of steps set by hand, with locks and conditions (audio thread safe) */
#include "stepedit.h" /* the step editor: every lane's steps in a pop-up, the same in every app */
#include "sync.h"     /* HI5S, the Wi-Fi sync: tempo, bar phase, transport over UDP */
#include "uapanel.h"  /* the audio pop-up every app shares: hold MENU; devices, buffer, latency, audio mode, driver */
#include "namepop.h"  /* the name pop-up: a sample's name on an on-screen keyboard, and the folder it goes in */
#include "uaroute.h"  /* the routing page: what each lane hears and where it goes, the same in every app */
#include "samplefs.h" /* sample files: names, folders and listing, the same in every app */
#include "safefile.h" /* a file saved whole or not at all: a full card never costs the old one */
#include "tune.h"     /* the audio mode: full speed, interrupts off the audio cores, Wi-Fi off, put back at the end */
#include "usbaudio.h" /* the audio devices: USB first, direct, real-time, the buffer, the watchdog */
