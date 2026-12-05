/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The time an audio block stands for (part of brickio), header only: so an event stamped with
 * CLOCK_MONOTONIC (a MIDI message's t_ns) can be put on the very frame it belongs to.
 *
 * A block handed to the audio callback stands for the stretch of time that has just ended: frames long,
 * ending as the callback wakes (on the direct thread, as the input's period has come in: so the MIDI and
 * the input played with it line up). An event that arrived in that stretch goes on its frame within the
 * block, so every event is heard the same time after it arrived (a block, plus the output's own latency),
 * with no jitter, where taking events at the start of whichever block comes next moves each by up to a block.
 *
 * The callback's waking is steadied: its stretch follows a line advancing a block at a time, pulled 1/16 of
 * the way towards where it woke, so a late or early wake (the scheduler, SDL's bursts) doesn't move the
 * events with it, while the line still follows the interface's clock as it drifts from the processor's. A
 * stall, a reopen or another block size (more than 4 blocks off, or frames changed) starts it again from
 * where it woke. */
#pragma once
#include <stdint.h>

typedef struct {
    uint64_t t0;     /* the start of the block's stretch (CLOCK_MONOTONIC ns) */
    uint64_t expect; /* where the next one is expected to start (0: not yet) */
    double npf;      /* ns a frame */
    int frames;
} BlockTime;

/* at the start of each block (the audio thread): now, when the callback woke */
static inline void bt_update(BlockTime *b, uint64_t now, int frames, int rate)
{
    double npf = 1e9 / (double)(rate > 0 ? rate : 48000);
    int64_t dur = (int64_t)((double)frames * npf + 0.5);
    uint64_t start = now - (uint64_t)dur;
    int64_t err = (int64_t)(start - b->expect);
    if (!b->expect || frames != b->frames || err > 4 * dur || err < -4 * dur) b->t0 = start;
    else b->t0 = b->expect + (uint64_t)(err / 16);
    b->expect = b->t0 + (uint64_t)dur;
    b->npf = npf, b->frames = frames;
}

/* the frame (0..frames-1) an event stamped t falls on: before the stretch (late), the first; after it, the last */
static inline int bt_frame(const BlockTime *b, uint64_t t)
{
    if (t <= b->t0 || b->frames <= 0) return 0;
    double f = (double)(t - b->t0) / b->npf;
    return f >= (double)(b->frames - 1) ? b->frames - 1 : (int)f;
}
