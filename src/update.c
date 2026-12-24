/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "update.h"

#include <string.h>

/* the whole state, the MIDI map, the log, the audio choices, the routing, the clock's mode, the LEDs' saved settings, the
 * preset slots, the recordings */
static int mine(const char *rel, int exists)
{
    static const char *const file[] = {"state.txt", "midimap.txt", "log.txt", "audio.txt", "routing.txt", "midiclock.txt",
                                       "ringleds_saved.txt"};
    (void)exists;
    for (unsigned i = 0; i < sizeof file / sizeof *file; i++)
        if (!strcmp(rel, file[i])) return 1;
    return !strncmp(rel, "presets/slot", 12) || !strncmp(rel, "rec/", 4);
}

const UpdateApp tfx_release = {
    .repo = "sydilaxe/Trimui-Trimfx-dev",
    .version = TFX_VERSION,
    .asset = "TrimFX-mustardos.muxapp",
    .folder = "TrimFX/", /* (MustardOS unpacks a .muxapp into its application folder) */
    .binary = "trimfx",
    .api_env = "TFX_UPDATE_API",
    .mine = mine,
};
