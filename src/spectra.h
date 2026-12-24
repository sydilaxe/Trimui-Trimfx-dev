/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The spectrum of a stereo sound, taken apart and put together again (MOD's SPECTRAL): 1024 bands, each with a level
 * that can be smeared in time, thinned to the tones or to the noise, and swept by ripples that rise or fall for ever.
 * Frames of 2048 samples, one every 512: the sound comes out 2048 samples (43 ms) late. Two transforms a frame, at once
 * (the busiest moment of the effect). No allocation once made. */
#pragma once

typedef struct Spectra Spectra;
typedef struct {
    float blur;       /* 0 .. 1: how long a band's level lingers; 0, and all else off: what went in comes out */
    float ripple;     /* 0 .. 1: how deep the ripples cut */
    float thin;       /* -1 only the noise .. 0 all .. 1 only the tones */
    float bands;      /* ripples an octave */
    float sharp;      /* 0 round ripples .. 1 narrow ones */
    float stereo;     /* 0 .. 1: how far the right side's ripples are from the left's (1: opposite) */
    float scatter;    /* 0 .. 1: bands that take the new sound only now and then, each in its own time */
    float phase;      /* where the ripples are, 0 .. 1 (going up they rise) */
} SpectraSet;

#define SPECTRA_LATE 2048

Spectra *spectra_new(void);
void spectra_free(Spectra *s);
void spectra_clear(Spectra *s);
void spectra_run(Spectra *s, const SpectraSet *set, float *l, float *r, int n);
