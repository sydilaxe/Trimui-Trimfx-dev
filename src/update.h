/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Self-update (brickio's appupdate): TrimFX's release, one package for the Brick, Brick Hammer and Brick Pro, and the
 * files that are the player's. main.c reads the status and drives it. */
#pragma once
#include "appupdate.h"

#ifndef TFX_VERSION
#define TFX_VERSION "0.7.0"
#endif
#define TFX_AGENT "TrimFX/" TFX_VERSION " (TrimUI Brick)"
extern const UpdateApp tfx_release;
