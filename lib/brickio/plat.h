/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BRICKIO_PLAT_H
#define BRICKIO_PLAT_H
/* The firmware the app runs on (part of brickio), header only: MustardOS, NextUI, or TrimUI's own.
 *
 * The audio is the same on all three (ALSA, the same 4.9 kernel on a Brick); what differs is around it:
 *   - MustardOS: /opt/muos, PipeWire, Wi-Fi through its network script, the board named in its config
 *   - NextUI:    started from its MinUI.pak (IS_NEXT=yes, DEVICE=brick|brickpro|smartpro), no PipeWire,
 *                Wi-Fi through the stock firmware's /etc/wifi/wifi_init.sh, as NextUI itself does
 *   - TrimUI OS: the stock firmware, Wi-Fi through the same script as NextUI
 * root: a folder standing in for / (the tests); NULL or "" for the real one. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef enum { PLAT_TRIMUI = 0, PLAT_MUSTARDOS, PLAT_NEXTUI } Plat;

#define PLAT_MUOS_NETSCRIPT "/opt/muos/script/init/async/S02network.sh"
#define PLAT_STOCK_NETSCRIPT "/etc/wifi/wifi_init.sh"

static inline Plat plat_at(const char *root)
{
    char p[256];
    const char *r = root ? root : "";
    snprintf(p, sizeof p, "%s/opt/muos", r);
    if (access(p, F_OK) == 0) return PLAT_MUSTARDOS;
    const char *n = getenv("IS_NEXT");
    if (n && !strcmp(n, "yes")) return PLAT_NEXTUI;
    snprintf(p, sizeof p, "%s/mnt/SDCARD/.system/tg5040/paks/MinUI.pak", r);
    if (access(p, F_OK) == 0) return PLAT_NEXTUI;
    snprintf(p, sizeof p, "%s/mnt/SDCARD/.system/tg5050/paks/MinUI.pak", r);
    if (access(p, F_OK) == 0) return PLAT_NEXTUI;
    return PLAT_TRIMUI;
}

static inline Plat plat_get(void) { return plat_at(NULL); }

static inline const char *plat_name(Plat p)
{
    return p == PLAT_MUSTARDOS ? "MustardOS" : p == PLAT_NEXTUI ? "NextUI" : "TrimUI OS";
}

/* the script that stops and starts Wi-Fi ("stop" / "start"), under / */
static inline const char *plat_netscript(Plat p)
{
    return p == PLAT_MUSTARDOS ? PLAT_MUOS_NETSCRIPT : PLAT_STOCK_NETSCRIPT;
}

/* the board as the firmware names it ("tui-brick", "tui-brick-pro" on MustardOS; "brick", "brickpro" on
 * NextUI), or "" */
static inline void plat_board_at(const char *root, Plat p, char *b, size_t n)
{
    if (!n) return;
    b[0] = 0;
    if (p == PLAT_MUSTARDOS) {
        char path[256];
        snprintf(path, sizeof path, "%s/opt/muos/device/config/board/name", root ? root : "");
        FILE *f = fopen(path, "r");
        if (!f) return;
        if (!fgets(b, (int)n, f)) b[0] = 0;
        fclose(f);
        b[strcspn(b, "\r\n")] = 0;
    } else {
        const char *d = getenv("DEVICE");
        if (d) snprintf(b, n, "%s", d);
    }
}

static inline void plat_board(Plat p, char *b, size_t n) { plat_board_at(NULL, p, b, n); }

/* 1 on a Brick Pro (by the board's name), 0 not, -1 can't tell */
static inline int plat_is_pro(const char *board)
{
    if (!board || !*board) return -1;
    return strstr(board, "pro") != NULL && strstr(board, "smartpro") == NULL && strstr(board, "smpro") == NULL;
}

#endif
