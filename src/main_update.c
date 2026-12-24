/* SPDX-License-Identifier: GPL-3.0-or-later */
/* TrimFX's update on its own, for tools/update_test.sh: checks GitHub (or TFX_UPDATE_API) and installs into a folder.
 *
 *   build/trimfx_update APP_DIR [--force] */
#include "update.h"

int main(int argc, char **argv)
{
    update_setup(&tfx_release);
    return update_main(argc, argv);
}
