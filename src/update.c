/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "update.h"

#include <string.h>

/* the whole state, the MIDI map, the log, the audio choices, the routing, the clock's mode, the LEDs' saved settings, the
 * preset slots, the recordings */
static int mine(const char *rel, int exists)
{
    (void)exists;
    return !strcmp(rel, "state.txt") || !strcmp(rel, "midimap.txt") || !strcmp(rel, "log.txt") || !strcmp(rel, "audio.txt") ||
           !strcmp(rel, "routing.txt") || !strcmp(rel, "midiclock.txt") || !strcmp(rel, "ringleds_saved.txt") ||
           !strncmp(rel, "presets/slot", 12) || !strncmp(rel, "rec/", 4);
}

const UpdateApp tfx_release = {
    .repo = "sydilaxe/Trimui-Trimfx-dev",
    .version = TFX_VERSION,
    .asset = "TrimFX-mustardos.muxapp",
    .folder = "TrimFX/",
    .binary = "trimfx",
    .api_env = "TFX_UPDATE_API",
    .mine = mine,
};
