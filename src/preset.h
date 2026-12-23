/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What a preset file holds (presets/slotNN.txt, state.txt: plain text, a setting a line), and reading and writing it.
 * What a file hasn't stays at its default; what is out of range is brought in. */
#pragma once
#include "motion.h"

enum { AX_LX, AX_LY, AX_RX, AX_RY, NAX };
typedef struct {
    char name[48];
    Patch patch;
    Target matrix[NAX][2];
    int stick_matrix, stick_latch;
    int morph_to;               /* the slot the morph goes to, 0-15; -1 off */
    float morph;
    Motion mo[NMOTION];
} Preset;

void matrix_defaults(Target matrix[NAX][2]);
void preset_default(Preset *p);
int preset_read(const char *path, Preset *p);        /* 0 read; -1: no file, *p as it was */
int preset_write(const char *path, const Preset *p); /* 0 written whole; -1: not, the old file as it was */
