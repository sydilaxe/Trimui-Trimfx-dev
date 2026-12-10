/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A beat position for the musical clock (mclock.h) to follow, for an app with no sequencer of its own (an
 * effect: TrimFX). With it, tempo-synced LFOs, delays and repeats sit on the clock's beat, not only at its
 * tempo, and the clock's START puts them back on the downbeat, as it does every other app's sequencer.
 *
 *   the clock's START   the position goes to the top (the downbeat heard a latency later, as the other
 *                       apps' engines start: so it starts that latency on)
 *   the audio thread    mcb_block each block: the position at its start, then moved on at the tempo and
 *                       mclock's speed trim. Lock-free: mclock's jumps (from the MIDI thread) and the
 *                       audio thread's steps meet in one atomic (compare and swap), neither is lost
 *   STOP, no clock      mcb_block gives -1: the app's LFOs run free from where they were, as before
 *
 * The tempo is held here (atomic): the app gives its own (a knob, tap tempo) with mcb_set_bpm, and the UI
 * thread takes the one a clock set with mcb_bpm_from_clock, for its settings.
 *
 *   mcb_init(patch.bpm, latency_s);
 *   McioConfig mc = {.host = mcb_host(), .midi = 1};   (no lock: the host is atomics)
 *   mcio_init(&mc); midi_start(...); mcio_start(); mclock_set_mode(MCLOCK_FOLLOW);
 *   audio:  double pos = mcb_block(frames, 48000);  (16th notes; -1: free)
 *           lfo_phase = mcb_phase(pos, 4.0 * beats_a_cycle);
 * New in brickio 0.7.4 */
#pragma once
#include <math.h>

#include "mclock.h"

void mcb_init(float bpm, float latency_s);
const ClockHost *mcb_host(void);

void mcb_set_bpm(float bpm);          /* the app's own tempo, any thread */
float mcb_bpm(void);
int mcb_bpm_from_clock(float *bpm);   /* 1 (once) when a clock has set a new tempo since the last call */
void mcb_set_latency(float seconds);  /* from the position to the sound heard: the output's real queue */

/* the audio thread, each block: the position (16th notes) at its start, -1 while no clock leads or it
 * has stopped. Then moves it on by frames at the tempo (rate: the audio's, 48000) */
double mcb_block(int frames, int rate);
int mcb_running(void);                /* a clock leads, and has started */

/* where a cycle of `sixteenths` 16th notes is at pos: 0..1 (0 on the downbeat) */
static inline double mcb_phase(double pos16, double sixteenths)
{
    if (sixteenths <= 0.0) return 0.0;
    double c = pos16 / sixteenths;
    return c - floor(c);
}
