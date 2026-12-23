/* SPDX-License-Identifier: GPL-3.0-or-later */
/* USB MIDI for the TrimUI Brick / Brick Pro (part of brickio, made to be shared by the sydilaxe
 * TrimUI apps). Reads ALSA's raw MIDI devices (/dev/snd/midiC*D*), so no libasound to ship; works
 * alongside USB audio on the same port or hub.
 *
 *   - a reader thread: each message is parsed the moment it arrives (running status, SysEx skipped)
 *     and queued with its time; the app is woken (wake callback) so it can act at once rather than
 *     at its next screen frame
 *   - every port of every device: an interface with several MIDI cables (4 in / 4 out) is one ALSA
 *     device with a port (subdevice) per cable, and each is opened (up to 16 ports in all)
 *   - devices plugged in later are found at once (it watches /dev/snd, and looks every two seconds
 *     too); ones pulled out are dropped; a USB device's autosuspend is turned off while it is in use
 *   - notes, CCs, program change, pitch bend, aftertouch, and the clock / start / stop /
 *     continue real-time messages (for tempo sync)
 *   - midi_send: bytes out to every device that takes them; never waits behind incoming MIDI, and what
 *     a port can't take at once waits for it in order (a whole message or none: never half of one),
 *     with clock / start / stop ahead of anything waiting
 *   - midi_clock_out: the MIDI clock sent from a thread of its own, steady (absolute timetable)
 * Costs: a sleeping thread, woken only by MIDI and the two-second look for devices. */
#pragma once
#include <stdint.h>

enum { MIDI_CC, MIDI_NOTE, MIDI_PROGRAM, MIDI_BEND, MIDI_TOUCH, MIDI_CLOCK, MIDI_START, MIDI_CONTINUE, MIDI_STOP };

typedef struct {
    uint8_t type; /* MIDI_* */
    uint8_t ch;   /* 0..15 (channel messages) */
    uint8_t note; /* 1 for a note (num = note; val = velocity, 0 = off), else 0 (kept for older code) */
    uint8_t num;  /* CC number, note, program; pitch bend: the low 7 bits */
    uint8_t val;  /* CC value, velocity, pressure; pitch bend: the high 7 bits */
    uint64_t t_ns;/* when it was read (CLOCK_MONOTONIC) */
} MidiEv;

/* starts the reader thread. pattern: another device glob (tests: a FIFO), or NULL;
 * wake: called from the thread when messages are queued (e.g. push an SDL user event), or NULL */
int midi_start(const char *pattern, void (*wake)(void));
/* the messages queued since the last call, up to max (any thread, one reader) */
int midi_poll(MidiEv *out, int max);
/* from the audio thread, sample-accurate: the messages that arrived in the stretch of time this block stands for
 * (ua_block_time gives t0 and ns_per_frame), oldest first, each with the frame it falls on (frame[i],
 * 0..frames-1; one that came before the stretch, as after a stall, on 0); later ones stay queued for the next
 * block. Each message is then heard a fixed time after it arrived (a block, plus the output's latency), where
 * taking them at the start of whichever block comes next moves each by up to a block. Use it or midi_poll, from
 * one thread: they share the one queue */
int midi_poll_block(MidiEv *out, int *frame, int max, uint64_t t0, double ns_per_frame, int frames);
/* one whole message out to every open device that takes it; how many devices took it (sent, or waiting
 * for a port that couldn't take it at once). Any thread; never blocks */
int midi_send(const uint8_t *bytes, int n);
/* the same to every device but one (dev, as the hooks number them: the port a clock came in on, so a
 * relayed clock never goes back to its source); -1 sends to all */
int midi_send_except(int dev, const uint8_t *bytes, int n);
/* the same to one port only (as the hooks number them) */
int midi_send_to(int dev, const uint8_t *bytes, int n);
/* messages dropped on the way out since midi_start: a port that took nothing for 4 KB of output (a
 * 5-pin port drains 3 KB a second), or gone with output waiting */
unsigned midi_dropped(void);
/* clock out to every device: 24 a beat at bpm, from a thread of its own on an absolute timetable;
 * start (FA) as it begins, stop (FC) at 0. A new bpm takes effect from the next tick */
void midi_clock_out(float bpm);
/* (0.7.5) port numbers (dev, as the hooks, midi_send_to and midi_port_name use them) are only good until a port is
 * dropped: the last port takes a dropped one's number (a new port is added at the end). This moves on at each drop,
 * so a number kept across calls can be checked (and the port looked up again) */
unsigned midi_ports_gen(void);
/* how many devices are open, and the first one's name ("" if none) */
int midi_count(void);
const char *midi_name(void);
/* port dev's name: the card's id, then its port number from the second port on ("UM-ONE", "MIDISPORT 2");
 * 0 if there is no such port */
int midi_port_name(int dev, char *out, int n);
void midi_stop(void);
/* (0.7.5) leave a USB interface's MIDI alone (on 1), by its identity ("368e:0018"), or take it again (0): its ports
 * are let go of at once and not opened while it's left alone. For an interface whose MIDI on the same USB link stalls
 * the audio (the bluebox on the Brick: 60-80 ms stalls whenever its MIDI port is open). usbaudio.c sets it from
 * midi@<vendor:product>=off in audio.txt and the pop-up's USB MIDI row. Any time, before or after midi_start */
void midi_ignore(const char *key, int on);
int midi_ignored(const char *key);
#define midi_close midi_stop /* the older name (TrimFX) */

/* ---------------------------------------------------------------- for an app with its own MIDI code
 * A raw MIDI port can be read by one opener only, so brickio opens the devices and an app that keeps
 * its own parser takes the bytes from here: every byte read, as read, on the reader thread (copy them
 * out; don't block). dev: which device (0..midi_count()-1). NULL stops it. midi_poll still works. */
void midi_set_raw(void (*fn)(int dev, const uint8_t *bytes, int n, uint64_t t_ns, void *ud), void *ud);

/* the reader thread's real-time priority (SCHED_FIFO prio, 1-99; 70 by default, below the audio threads;
 * 0: as other threads), so each message is read and stamped the moment it arrives, not when the scheduler
 * gets round to the thread (the screen's work can delay a normal thread by milliseconds: a note's latency,
 * and a clock follower's tempo and phase, come from those times). Before midi_start; refused (no
 * permission), the thread runs as other threads do */
void midi_set_priority(int prio);

/* the clock as it arrives, on the reader thread, before anything is queued: each real-time byte (F8 clock,
 * FA start, FB continue, FC stop; songpos -1), and song position (b F2, songpos in 16ths). For a clock
 * follower (mclockio.h wires it to mclock): t_ns is when the read woke, the closest to the byte's arrival.
 * The real-time bytes still queue as MIDI_CLOCK ... events for midi_poll. NULL stops it */
void midi_set_clock(void (*fn)(int dev, uint8_t b, int songpos, uint64_t t_ns, void *ud), void *ud);

/* each complete SysEx (F0 ... F7, up to 64 bytes; longer ones are passed by), on the reader thread:
 * e.g. the clock link's position message (linkpos.h) from a MIDI port. NULL stops it. */
void midi_set_sysex(void (*fn)(int dev, const uint8_t *msg, int n, uint64_t t_ns, void *ud), void *ud);
