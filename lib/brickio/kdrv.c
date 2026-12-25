/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The newer USB audio driver, for the app (part of brickio): see kdrv.h */
#define _GNU_SOURCE
#include "kdrv.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define OLD "snd-usb-audio"
#define NEW "snd-usb-audio-bk"
#define KO "snd-usb-audio-bk.ko"
#define RUN "driver.run"      /* in the working folder: a run with the newer driver, not ended yet */
#define OFF "driver-off.txt"  /* ... and one that didn't end cleanly: the built-in driver from then on */

static char root[128], note[200];

void kd_root(const char *r) { snprintf(root, sizeof root, "%s", r ? r : ""); }
const char *kd_note(void) { return note; }

static void drv(char *p, size_t n, const char *driver, const char *file)
{
    snprintf(p, n, "%s/sys/bus/usb/drivers/%s%s%s", root, driver, file ? "/" : "", file ? file : "");
}

int kd_loaded(void)
{
    char p[256];
    struct stat st;
    drv(p, sizeof p, NEW, NULL);
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

int kd_load(const char *ko)
{
    if (kd_loaded()) {
        snprintf(note, sizeof note, "%s loaded already", NEW);
        return 0;
    }
    if (*root) { /* (the tests can't load a module) */
        snprintf(note, sizeof note, "%s not loaded (a stand-in root)", NEW);
        return -1;
    }
    if (!ko) ko = KO;
    int fd = open(ko, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(note, sizeof note, "%s: %s: the built-in driver stays", ko, strerror(errno));
        return -1;
    }
#ifdef SYS_finit_module
    /* one MIDI input transfer queued, not 7: with 7, an open MIDI port (a bluebox's, clock running) stalled the audio
     * for ~65 ms at a time at small buffers; 1 ran 64 x 3 and 96 x 3 clean (Probe, 0.7.5). A module without the
     * parameter ignores it */
    long r = syscall(SYS_finit_module, fd, "midi_in_urbs=1", 0);
    int e = errno;
#else
    long r = -1;
    int e = ENOSYS;
#endif
    close(fd);
    if (r != 0 && e != EEXIST) {
        /* ENOEXEC / EINVAL: another kernel than the one it was built for (dmesg says more) */
        snprintf(note, sizeof note, "%s refused by the kernel (%s): the built-in driver stays", ko, strerror(e));
        return -1;
    }
    snprintf(note, sizeof note, "%s loaded (Linux 5.15's USB audio driver)", NEW);
    return 0;
}

static void boot_id(char *b, size_t n)
{
    char p[192];
    snprintf(p, sizeof p, "%s/proc/sys/kernel/random/boot_id", root);
    b[0] = 0;
    FILE *f = fopen(p, "r");
    if (f) {
        if (!fgets(b, (int)n, f)) b[0] = 0;
        fclose(f);
    }
    b[strcspn(b, "\r\n")] = 0;
}

int kd_guard(int force)
{
    char now[64], was[64] = "";
    boot_id(now, sizeof now);
    FILE *f = fopen(RUN, "r");
    if (f) { /* the last run with it didn't get to kd_guard_clear */
        if (!fgets(was, sizeof was, f)) was[0] = 0;
        fclose(f);
        was[strcspn(was, "\r\n")] = 0;
        int restarted = *was && *now && strcmp(was, now);
        FILE *o = fopen(OFF, "w");
        if (o) {
            fprintf(o, "The newer USB audio driver (%s) is off for this app: the last run with it %s.\n"
                       "The built-in driver is used instead. Delete this file to try the newer one again.\n",
                    NEW, restarted ? "ended with the Brick restarting (a freeze?)" : "didn't end cleanly (the app crashed or was killed)");
            fclose(o);
        }
        unlink(RUN);
    }
    if (!force && access(OFF, F_OK) == 0) {
        snprintf(note, sizeof note, "the built-in driver: %s says the last run with %s didn't end cleanly (delete it to try again)", OFF, NEW);
        return 0;
    }
    f = fopen(RUN, "w");
    if (f) fprintf(f, "%s\n", now), fclose(f);
    return 1;
}

void kd_guard_clear(void) { unlink(RUN); }
int kd_blocked(void) { return access(OFF, F_OK) == 0; }
void kd_forget(void) { unlink(OFF); }

static int write_to(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t n = strlen(s);
    int ok = write(fd, s, n) == (ssize_t)n;
    close(fd);
    return ok ? 0 : -1;
}

static int (*filter)(const char *key);
void kd_filter(int (*want_new)(const char *key)) { filter = want_new; }

/* an interface's device ("1-1.2:1.0": 1-1.2) as "vvvv:pppp"; 0 if unknown */
static int dev_key(const char *iface, char *key, size_t n) /* (key: 24 bytes) */
{
    char p[256], v[8] = "", d[8] = "";
    int l = (int)strcspn(iface, ":");
    snprintf(p, sizeof p, "%s/sys/bus/usb/devices/%.*s/idVendor", root, l, iface);
    FILE *f = fopen(p, "r");
    if (f) { if (!fgets(v, sizeof v, f)) v[0] = 0; fclose(f); }
    snprintf(p, sizeof p, "%s/sys/bus/usb/devices/%.*s/idProduct", root, l, iface);
    f = fopen(p, "r");
    if (f) { if (!fgets(d, sizeof d, f)) d[0] = 0; fclose(f); }
    v[strcspn(v, "\r\n")] = 0, d[strcspn(d, "\r\n")] = 0;
    if (!*v || !*d) return 0;
    snprintf(key, n, "%s:%s", v, d);
    return 1;
}

/* every interface on driver `from` moved to `to` (one that `to` won't take goes back to `from`); to the new
 * driver, only the devices the filter wants there; back to the built-in one, only those it doesn't */
static int move_all(const char *from, const char *to)
{
    char p[256], names[16][64];
    int n = 0, kept = 0;
    drv(p, sizeof p, from, NULL);
    DIR *d = opendir(p);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < 16) {
        size_t l = strlen(e->d_name);
        if (!strchr(e->d_name, ':') || l >= sizeof names[0]) continue; /* 1-1.2:1.0: an interface */
        char key[24];
        if (filter && dev_key(e->d_name, key, sizeof key) && !filter(key) == !strcmp(to, NEW)) { kept++; continue; }
        memcpy(names[n++], e->d_name, l + 1);
    }
    closedir(d);
    if (!n) {
        if (kept) snprintf(note, sizeof note, "no USB interface moved to %s: %d kept on %s (their setting)", to, kept,
                           strcmp(to, NEW) ? "the newer driver" : "the built-in driver");
        return 0;
    }
    /* all off the first driver first: its control interface lets its streams go with it */
    drv(p, sizeof p, from, "unbind");
    for (int i = 0; i < n; i++) write_to(p, names[i]);
    /* then each to the other: the control interface claims its streams and MIDI, which then answer busy */
    drv(p, sizeof p, to, "bind");
    for (int i = 0; i < n; i++) write_to(p, names[i]);
    int moved = 0, back = 0;
    struct stat st;
    char q[256];
    for (int i = 0; i < n; i++) {
        drv(p, sizeof p, to, names[i]);
        if (stat(p, &st) == 0) { moved++; continue; }
        /* not taken: back where it was, never left with none */
        drv(q, sizeof q, from, "bind");
        write_to(q, names[i]);
        back++;
    }
    snprintf(note, sizeof note, "%d USB interface%s moved to %s%s%s", moved, moved == 1 ? "" : "s", to,
             back ? ", the rest given back" : "", kept ? (strcmp(to, NEW) ? "; others kept on the newer driver (their setting)" : "; others kept on the built-in driver (their setting)") : "");
    return moved;
}

/* transfers the newer driver never got back from the host controller. Unbinding the interface waits for them in the
 * kernel, for good: the app would freeze as it ends */
static int stuck(void)
{
    char p[256], l[32];
    snprintf(p, sizeof p, "%s/sys/module/snd_usb_audio_bk/parameters/stuck_urbs", root);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    if (!fgets(l, sizeof l, f)) l[0] = 0;
    fclose(f);
    return atoi(l) > 0;
}

int kd_take(void)
{
    if (!kd_loaded()) return -1;
    return move_all(OLD, NEW);
}

int kd_give_back(void)
{
    if (!kd_loaded()) return -1;
    if (stuck()) {
        snprintf(note, sizeof note, "left on the newer driver: a USB transfer never came back. Restart the Brick to use the interface again");
        return -1;
    }
    return move_all(NEW, OLD);
}

/* ---------------------------------------------------------------- 5.15's low-latency playback */
static int read_line(const char *path, char *out, size_t n)
{
    FILE *f = fopen(path, "r");
    out[0] = 0;
    if (!f) return -1;
    if (!fgets(out, (int)n, f)) out[0] = 0;
    fclose(f);
    out[strcspn(out, "\r\n")] = 0;
    return 0;
}

/* the playback's sync endpoint is one of the capture's data endpoints: implicit feedback (the playback
 * clock taken from the input), which 5.15 keeps on its usual path. From stream0: "Endpoint: 0x82 (2 IN)"
 * under Capture, "Sync Endpoint: 0x82 (2 IN)" under Playback */
static int implicit_fb(int card)
{
    char p[256], line[256];
    unsigned sync[16], data[16];
    int ns = 0, nd = 0;
    for (int s = 0; s < 8; s++) { /* (every PCM device's stream file: the interface's streams may be on more than one) */
        snprintf(p, sizeof p, "%s/proc/asound/card%d/stream%d", root, card, s);
        FILE *f = fopen(p, "r");
        if (!f) { if (s > 0) break; continue; }
        int dir = 0; /* 1 playback, 2 capture */
        while (fgets(line, sizeof line, f)) {
            unsigned ep;
            char *q;
            if (!strncmp(line, "Playback:", 9)) dir = 1;
            else if (!strncmp(line, "Capture:", 8)) dir = 2;
            else if ((q = strstr(line, "Sync Endpoint: 0x"))) {
                if (dir == 1 && ns < 16 && sscanf(q, "Sync Endpoint: 0x%x", &ep) == 1) sync[ns++] = ep;
            } else if ((q = strstr(line, "Endpoint: 0x"))) {
                if (dir == 2 && nd < 16 && sscanf(q, "Endpoint: 0x%x", &ep) == 1) data[nd++] = ep;
            }
        }
        fclose(f);
    }
    for (int i = 0; i < ns; i++)
        for (int j = 0; j < nd; j++)
            if (sync[i] == data[j]) return 1;
    return 0;
}

int kd_card_driver(int card, char *d, int n)
{
    char p[256], l[256];
    d[0] = 0;
    /* /sys/class/sound/cardN/device is its USB interface */
    snprintf(p, sizeof p, "%s/sys/class/sound/card%d/device/driver", root, card);
    const ssize_t k = card < 0 ? 0 : readlink(p, l, sizeof l - 1);
    if (k <= 0) return 0;
    l[k] = 0;
    snprintf(d, (size_t)n, "%s", strrchr(l, '/') ? strrchr(l, '/') + 1 : l);
    return 1;
}

int kd_lowlat(int card, char *why, int n)
{
    char p[256], l[256], d[64], acc[48] = "";
    why[0] = 0;
    if (!kd_card_driver(card, d, sizeof d)) return -1;
    if (strcmp(d, NEW)) {
        snprintf(why, (size_t)n, "card %d on %s: no low-latency playback (that's Linux 5.15's driver)", card, d);
        return 0;
    }
    /* how the playback is written: RW_INTERLEAVED (snd_pcm_writei) or MMAP_INTERLEAVED */
    glob_t g;
    snprintf(p, sizeof p, "%s/proc/asound/card%d/pcm*p/sub*/hw_params", root, card);
    if (glob(p, 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc && !*acc; i++) {
            FILE *f = fopen(g.gl_pathv[i], "r");
            if (!f) continue;
            while (fgets(l, sizeof l, f))
                if (sscanf(l, "access: %47s", acc) == 1) break;
            fclose(f);
        }
        globfree(&g);
    }
    if (!*acc) return -1; /* closed: not playing yet */
    snprintf(p, sizeof p, "%s/sys/module/snd_usb_audio_bk/parameters/lowlatency", root);
    if (read_line(p, l, sizeof l) == 0 && (l[0] == 'N' || l[0] == '0')) {
        snprintf(why, (size_t)n, "card %d on %s, low-latency playback OFF: its lowlatency parameter is off", card, NEW);
        return 0;
    }
    if (implicit_fb(card)) {
        snprintf(why, (size_t)n, "card %d on %s, low-latency playback OFF: implicit feedback (the playback clock taken from the "
                 "input), which 5.15 keeps on its usual path", card, NEW);
        return 0;
    }
    if (strncmp(acc, "RW_", 3)) {
        snprintf(why, (size_t)n, "card %d on %s, low-latency playback OFF: the card is written by %s (ALSA's plug layer does that "
                 "when it converts the format), the usual path", card, NEW, acc);
        return 0;
    }
    snprintf(why, (size_t)n, "card %d on %s, low-latency playback ON (written with writei, %s)", card, NEW, acc);
    return 1;
}
