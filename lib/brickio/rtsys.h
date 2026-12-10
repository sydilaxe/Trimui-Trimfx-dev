/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The system around the audio (part of brickio): what an audio app can ask of the kernel so that its
 * real-time threads are never made to wait. Header only (static inline), so a module that uses it adds
 * no file to an app's build. Every step is best effort: refused (no permission, an older kernel, a file
 * that isn't there), nothing changes and the reason is in the note.
 *
 *   rts_lock_memory   the process's memory kept in RAM (mlockall, MCL_ONFAULT): a page the audio thread
 *                     touched is never evicted and read back from the SD card mid-period. ONFAULT: only
 *                     what is touched is locked (no thread's 8 MB stack made resident)
 *   rts_noidle_*      the cores kept out of deep idle while audio runs (/dev/cpu_dma_latency, 0 us):
 *                     waking from deep idle adds jitter to every period
 *   rts_usb_awake     a USB card's device never autosuspended (power/control = on)
 *   rts_irq_*         the USB controller's interrupt that serves a card moved to a core of the audio's
 *                     own (smp_affinity_list), off the core the screen and every other interrupt share;
 *                     put back as it was by rts_irq_restore */
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

/* the audio mode (tune.c), if the app links it: a weak reference, so a module built without tune.c (an
 * app with MIDI and no audio) still links, and sees it off */
int tune_on(void) __attribute__((weak));

/* a real-time thread's priority under the audio mode: the audio threads go to 90-92, above MustardOS's
 * PipeWire (88), so the threads that take the music in and send its clock out go just above PipeWire too
 * (89), still below the audio. Off (prio 0: as other threads), it stays off */
static inline int rts_prio(int prio) { return prio > 0 && tune_on && tune_on() ? 89 : prio; }

#ifndef MCL_ONFAULT
#define MCL_ONFAULT 4 /* (Linux 4.4; glibc headers before 2.27 lack it) */
#endif

/* future: also every mapping made from now on (as it is touched). Off by default: an app that maps big
 * files (samples) would keep them all in RAM */
static inline int rts_lock_memory(int future, char *note, int n)
{
    int flags = MCL_CURRENT | MCL_ONFAULT;
    struct rlimit rl;
    int unlimited = getrlimit(RLIMIT_MEMLOCK, &rl) == 0 && rl.rlim_cur == RLIM_INFINITY;
    if (future && (geteuid() == 0 || unlimited)) flags |= MCL_FUTURE; /* (never past a limit: later maps would fail) */
    if (mlockall(flags) == 0) {
        snprintf(note, (size_t)n, "memory locked as touched%s", flags & MCL_FUTURE ? ", new mappings too" : "");
        return 1;
    }
    snprintf(note, (size_t)n, "memory not locked (%s)", errno == EINVAL ? "the kernel has no MCL_ONFAULT" : strerror(errno));
    return 0;
}

/* the PM QoS request lasts as long as the file is open: -1 if refused */
static inline int rts_noidle_open(char *note, int n)
{
    int fd = open("/dev/cpu_dma_latency", O_WRONLY | O_CLOEXEC);
    int32_t us = 0;
    if (fd >= 0 && write(fd, &us, sizeof us) == (ssize_t)sizeof us) {
        snprintf(note, (size_t)n, "the cores kept out of deep idle while audio runs");
        return fd;
    }
    snprintf(note, (size_t)n, "deep idle left on (%s)", strerror(errno));
    if (fd >= 0) close(fd);
    return -1;
}
static inline void rts_noidle_close(int *fd)
{
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

/* the sysfs directory of the USB device an ALSA card belongs to ("" and 0 if it isn't USB) */
static inline int rts_usb_dir(int card, char *dir, int n)
{
    char p[64], real[PATH_MAX];
    dir[0] = 0;
    snprintf(p, sizeof p, "/sys/class/sound/card%d/device", card);
    if (!realpath(p, real) || !strstr(real, "/usb")) return 0;
    char *slash = strrchr(real, '/'); /* .../2-1/2-1:1.0: the interface; its parent is the device */
    if (!slash || !strchr(slash, ':')) return 0;
    *slash = 0;
    snprintf(dir, (size_t)n, "%s", real);
    return 1;
}

static inline int rts_write_file(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t w = write(fd, s, strlen(s));
    close(fd);
    return w == (ssize_t)strlen(s) ? 0 : -1;
}

/* 1: set now, 0: already on, -1 not USB or refused. keep (or NULL): told the file and what was in it, before
 * it is changed, so it can be put back (tune_remember) */
static inline int rts_usb_awake_kept(int card, void (*keep)(const char *path, const char *was))
{
    char dir[PATH_MAX], p[PATH_MAX + 32], was[16] = "";
    if (card < 0 || !rts_usb_dir(card, dir, sizeof dir)) return -1;
    snprintf(p, sizeof p, "%s/power/control", dir);
    FILE *f = fopen(p, "r");
    if (f) { if (fgets(was, sizeof was, f)) was[strcspn(was, "\r\n")] = 0; fclose(f); }
    if (!strcmp(was, "on")) return 0;
    if (keep && *was) keep(p, was);
    return rts_write_file(p, "on") == 0 ? 1 : -1;
}
static inline int rts_usb_awake(int card) { return rts_usb_awake_kept(card, NULL); }

/* ---------------------------------------------------------------- the USB controller's interrupt */
#define RTS_IRQS 4
typedef struct {
    int n;
    struct { int irq; char was[32]; } e[RTS_IRQS];
} RtsIrq;

/* the bus a card's device is on (usbN from its sysfs path), 0 if none */
static inline int rts_usb_bus(int card)
{
    char dir[PATH_MAX];
    if (!rts_usb_dir(card, dir, sizeof dir)) return 0;
    const char *s = dir;
    int bus = 0;
    while ((s = strstr(s, "/usb"))) { /* the last /usbN/ is the root hub: the bus */
        int b;
        char c;
        if (sscanf(s, "/usb%d%c", &b, &c) == 2 && c == '/') bus = b;
        s += 4;
    }
    return bus;
}

/* the interrupts of the controller serving a card (named "<driver>:usbN" in /proc/interrupts) moved to
 * core; the old settings kept in saved. How many were moved; the note says what happened */
static inline int rts_irq_steer(int card, int core, RtsIrq *saved, char *note, int n)
{
    int bus = rts_usb_bus(card), moved = 0;
    note[0] = 0;
    if (!bus || core < 0) { snprintf(note, (size_t)n, "USB interrupt left as it is (%s)", core < 0 ? "no audio core" : "bus not found"); return 0; }
    FILE *f = fopen("/proc/interrupts", "r");
    if (!f) { snprintf(note, (size_t)n, "USB interrupt left as it is (no /proc/interrupts)"); return 0; }
    char line[512], want[16], core_s[16];
    snprintf(want, sizeof want, ":usb%d", bus);
    snprintf(core_s, sizeof core_s, "%d", core);
    int seen = 0;
    while (fgets(line, sizeof line, f)) {
        int irq;
        if (sscanf(line, " %d:", &irq) != 1) continue;
        line[strcspn(line, "\r\n")] = 0;
        const char *m = strstr(line, want);
        if (!m || (m[strlen(want)] >= '0' && m[strlen(want)] <= '9')) continue; /* usb1 is not usb12 */
        seen++;
        char p[64], was[32] = "";
        snprintf(p, sizeof p, "/proc/irq/%d/smp_affinity_list", irq);
        FILE *a = fopen(p, "r");
        if (a) { if (fgets(was, sizeof was, a)) was[strcspn(was, "\r\n")] = 0; fclose(a); }
        int have = 0;
        for (int i = 0; i < saved->n; i++) have |= saved->e[i].irq == irq;
        if (!strcmp(was, core_s)) { moved++; continue; } /* already there */
        if (!have && saved->n >= RTS_IRQS) continue; /* (no room to remember it: left, so it is never left moved) */
        if (rts_write_file(p, core_s) != 0) continue;
        if (!have && saved->n < RTS_IRQS) {
            saved->e[saved->n].irq = irq;
            snprintf(saved->e[saved->n].was, sizeof saved->e[saved->n].was, "%s", was);
            saved->n++;
        }
        moved++;
    }
    fclose(f);
    if (moved) snprintf(note, (size_t)n, "USB interrupt (bus %d) on core %d", bus, core);
    else snprintf(note, (size_t)n, "USB interrupt (bus %d) left as it is (%s)", bus, seen ? "refused" : "not in /proc/interrupts");
    return moved;
}

static inline void rts_irq_restore(RtsIrq *saved)
{
    for (int i = 0; i < saved->n; i++) {
        char p[64];
        snprintf(p, sizeof p, "/proc/irq/%d/smp_affinity_list", saved->e[i].irq);
        if (*saved->e[i].was) rts_write_file(p, saved->e[i].was);
    }
    saved->n = 0;
}
