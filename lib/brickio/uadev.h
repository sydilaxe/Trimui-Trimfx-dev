/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What a USB audio interface offers, read from the kernel (part of brickio), so the library adapts to an
 * interface it has never seen rather than to the ones it was tested with:
 *
 *   - uad_read: every setting (alternate setting) of every stream (/proc/asound/cardN/streamM: PCM device
 *     M) one way: its format, channels and rates (a list, or a continuous range). Channels and rates go
 *     together: an interface may run 8 channels at 48 kHz but only 4 at 96 kHz, or have its inputs on a
 *     second PCM device
 *   - uad_channels: the most channels at a rate, and the PCM device that has them
 *   - uad_pick_rate: the rate to run, for an app that runs the interface's own (UA_RATE_DEVICE)
 *   - uad_key: the interface's identity for its settings: its USB vendor and product ("0926:0206"),
 *     the same whatever ALSA calls the card ("II", "Device", "Audio": many interfaces share those)
 *   - uad_configs: its USB configurations (sysfs descriptors), the channels each offers: some start in a
 *     USB Audio 1.0 configuration with 2 channels and have a 2.0 one with more (the MixPre-6 II: 8 in / 4 out)
 *
 * Header only (static), like pwfree.h: an app adds no file to its build (includers: usbaudio.c, the Probe, the
 * tests). Host-testable: uad_parse and uad_parse_configs take text and bytes; uad_root moves /proc and /sys. */
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define UAD_MAXALT 32
#define UAD_MAXRATES 16

typedef struct {
    int dev;                  /* the PCM device (its stream file's number) */
    int iface, alt;
    int ch;
    char fmt[16];             /* "S24_3LE" */
    int nrates, rates[UAD_MAXRATES];
    int rmin, rmax;           /* continuous (nrates 0): rmin..rmax */
} UadAlt;

typedef struct {
    int n;
    UadAlt a[UAD_MAXALT];
} UadDir;

static inline void uad_root(const char *root); /* tests: a stand-in for / (NULL: the real one) */

/* one stream file's text, the settings one way (capture 1: "Capture:", 0: "Playback:") appended to d,
 * as PCM device dev; how many */
/* every stream file of card, one way; how many settings (0: none: not USB, or that way absent) */

static inline int uad_alt_rate(const UadAlt *a, int rate); /* 1 if the setting runs rate */
static inline int uad_rate_ok(const UadDir *d, int rate);   /* 1 if any setting does (an empty d: 1, nothing to say) */
/* the most channels at rate (rate 0: at any), and the PCM device that has them (*dev; may be NULL); 0 none */
/* the rate to run: want, if both ways run it (in may be NULL or empty: output only); want 0: the interface's
 * own, 48000 if both run it, else the rate both run nearest it (by ratio; a tie: the higher), else the
 * output's nearest. Never 0: 48000 when nothing is known */
/* the rates one way, for the log: "44100, 48000, 96000", "8000-96000" */

/* card's identity: "vvvv:pppp" for a USB card (/proc/asound/cardN/usbid), else its ALSA id; 1, or 0 none */
/* the USB device directory of card (/sys/bus/usb/devices/1-1.2), or 0 */

typedef struct {
    int value;                /* bConfigurationValue */
    int uac;                  /* 1, 2, 3 (0: no audio streaming) */
    int ch_out, ch_in;        /* the most channels a setting offers each way */
} UadCfg;
/* the configurations in a device's raw descriptors (sysfs "descriptors": the device descriptor, then every
 * configuration's); how many */
/* the USB device at dir: its configurations, and the one in use (*active; may be NULL); how many */
/* the configuration with the most channels (in + out), if not the one in use and its audio is USB Audio 2.0
 * or older; 0 if none is better */
/* the device at dir moved to configuration value (the kernel lets its drivers go and binds them again: its
 * cards go and come back, maybe numbered anew). 0, or -1 (errno) */

static char uad_root_dir[128];
static inline void uad_root(const char *r) { snprintf(uad_root_dir, sizeof uad_root_dir, "%s", r ? r : ""); }

static inline int uad_read_file(const char *path, char *out, size_t n)
{
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t r = fread(out, 1, n - 1, f);
    fclose(f);
    out[r] = 0;
    return (int)r;
}

/* ---------------------------------------------------------------- the stream files */
static inline int uad_parse(const char *text, int dev, int capture, UadDir *d)
{
    int in_dir = 0, added = 0, iface = -1;
    UadAlt *cur = NULL;
    for (const char *l = text; l && *l;) {
        const char *e = strchr(l, '\n');
        size_t len = e ? (size_t)(e - l) : strlen(l);
        char line[256];
        snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), l);
        l = e ? e + 1 : NULL;
        const char *s = line + strspn(line, " \t");
        int v;
        if (!strncmp(s, "Playback:", 9)) { in_dir = !capture, cur = NULL; continue; }
        if (!strncmp(s, "Capture:", 8)) { in_dir = capture, cur = NULL; continue; }
        if (!in_dir || strchr(s, '=')) continue; /* (the running stream's own lines: "Altset = 1") */
        if (sscanf(s, "Interface %d", &v) == 1) { iface = v, cur = NULL; continue; }
        if (sscanf(s, "Altset %d", &v) == 1) {
            cur = NULL;
            if (d->n >= UAD_MAXALT) continue;
            cur = d->a + d->n++, added++;
            memset(cur, 0, sizeof *cur);
            cur->dev = dev, cur->iface = iface, cur->alt = v;
            continue;
        }
        if (!cur) continue;
        if (sscanf(s, "Format: %15s", cur->fmt) == 1) continue;
        if (sscanf(s, "Channels: %d", &v) == 1) { cur->ch = v; continue; }
        if (!strncmp(s, "Rates:", 6)) {
            int a, b;
            const char *r = s + 6;
            if (sscanf(r, " %d - %d", &a, &b) == 2) { cur->rmin = a, cur->rmax = b, cur->nrates = 0; continue; }
            while (*r && cur->nrates < UAD_MAXRATES) {
                r += strspn(r, " ,");
                if (*r < '0' || *r > '9') break;
                cur->rates[cur->nrates++] = atoi(r);
                r += strspn(r, "0123456789");
            }
        }
    }
    return added;
}

static inline int uad_read(int card, int capture, UadDir *d)
{
    d->n = 0;
    for (int dev = 0; dev < 8; dev++) {
        char p[PATH_MAX], t[8192];
        snprintf(p, sizeof p, "%s/proc/asound/card%d/stream%d", uad_root_dir, card, dev);
        if (uad_read_file(p, t, sizeof t) < 0) {
            if (dev > 0) break;
            continue;
        }
        uad_parse(t, dev, capture, d);
    }
    return d->n;
}

static inline int uad_alt_rate(const UadAlt *a, int rate)
{
    if (!a->nrates) return a->rmax > 0 && rate >= a->rmin && rate <= a->rmax;
    for (int i = 0; i < a->nrates; i++)
        if (a->rates[i] == rate) return 1;
    return 0;
}

static inline int uad_rate_ok(const UadDir *d, int rate)
{
    if (!d || !d->n) return 1;
    for (int i = 0; i < d->n; i++)
        if (uad_alt_rate(d->a + i, rate)) return 1;
    return 0;
}

static inline int uad_channels(const UadDir *d, int rate, int *dev)
{
    int best = 0, bdev = 0;
    for (int i = 0; d && i < d->n; i++) {
        const UadAlt *a = d->a + i;
        if (rate > 0 && !uad_alt_rate(a, rate)) continue;
        if (a->ch > best) best = a->ch, bdev = a->dev;
    }
    if (!best && rate > 0) return uad_channels(d, 0, dev); /* (no setting runs it: ALSA's plug converts it) */
    if (dev) *dev = bdev;
    return best;
}

/* how far a rate is from want, by ratio; a tie goes to the higher */
static inline double uad_rate_dist(int r, int want) { return fabs(log((double)r / (double)want)) - (r > want ? 1e-9 : 0.0); }

static inline int uad_pick_rate(const UadDir *out, const UadDir *in, int want)
{
    const int own = want <= 0;
    if (own) want = 48000;
    const int has_in = in && in->n > 0;
    if (uad_rate_ok(out, want) && (!has_in || uad_rate_ok(in, want))) return want;
    if (!own) return want; /* (asked for: ALSA's plug converts it, as before) */
    int best = 0;
    for (int pass = 0; pass < 2 && !best; pass++) /* 0: a rate both ways run; 1: the output's alone */
        for (int i = 0; out && i < out->n; i++) {
            const UadAlt *a = out->a + i;
            int cand[UAD_MAXRATES + 2], nc = 0;
            for (int k = 0; k < a->nrates; k++) cand[nc++] = a->rates[k];
            if (!a->nrates && a->rmax > 0) cand[nc++] = a->rmin, cand[nc++] = a->rmax;
            for (int k = 0; k < nc; k++) {
                int r = cand[k];
                if (r <= 0 || (pass == 0 && has_in && !uad_rate_ok(in, r))) continue;
                if (!best || uad_rate_dist(r, want) < uad_rate_dist(best, want)) best = r;
            }
        }
    return best ? best : 48000;
}

static inline void uad_rates_text(const UadDir *d, char *out, size_t n)
{
    int all[64], na = 0, cmin = 0, cmax = 0;
    for (int i = 0; d && i < d->n; i++) {
        const UadAlt *a = d->a + i;
        if (!a->nrates && a->rmax > 0) {
            if (!cmin || a->rmin < cmin) cmin = a->rmin;
            if (a->rmax > cmax) cmax = a->rmax;
        }
        for (int k = 0; k < a->nrates; k++) {
            int seen = 0;
            for (int j = 0; j < na; j++) seen |= all[j] == a->rates[k];
            if (!seen && na < 64) all[na++] = a->rates[k];
        }
    }
    for (int i = 1; i < na; i++) /* (sorted, for the log) */
        for (int j = i; j > 0 && all[j] < all[j - 1]; j--) { int t = all[j]; all[j] = all[j - 1], all[j - 1] = t; }
    size_t w = 0;
    out[0] = 0;
    for (int i = 0; i < na && w < n; i++) {
        int k = snprintf(out + w, n - w, "%s%d", w ? ", " : "", all[i]);
        if (k > 0) w += (size_t)k;
    }
    if (cmax && w < n) snprintf(out + w, n - w, "%s%d-%d", w ? ", " : "", cmin, cmax);
}

/* ---------------------------------------------------------------- identity */
static inline int uad_key(int card, char *key, size_t n)
{
    char p[PATH_MAX], t[64];
    key[0] = 0;
    if (card < 0) return 0;
    snprintf(p, sizeof p, "%s/proc/asound/card%d/usbid", uad_root_dir, card);
    unsigned v, d;
    if (uad_read_file(p, t, sizeof t) > 0 && sscanf(t, "%x:%x", &v, &d) == 2) {
        snprintf(key, n, "%04x:%04x", v, d);
        return 1;
    }
    snprintf(p, sizeof p, "%s/proc/asound/card%d/id", uad_root_dir, card);
    if (uad_read_file(p, t, sizeof t) <= 0) return 0;
    t[strcspn(t, "\r\n")] = 0;
    snprintf(key, n, "%.*s", (int)(n > 0 ? n - 1 : 0), t);
    return *key != 0;
}

/* a buffer the apps take: a power of two from 32 to 4096, or (0.7.2) whole USB packets at 48 kHz, 1.5 times one
 * (48, 96, 192 ... 3072). Here so that the Probe writes only what the apps will read (0.7.3) */
static inline int uad_valid_buffer(int b)
{
    int p2 = b > 0 && !(b & (b - 1)), q = b / 3;
    return b >= 32 && b <= 4096 && (p2 || (b % 3 == 0 && b >= 48 && !(q & (q - 1))));
}
/* the least buffer the apps take at f frames or more (4096 at most): 45 (a packet at 44.1 kHz) -> 48, 90 -> 96 */
static inline int uad_buffer_at_least(int f)
{
    for (int b = 32; b <= 4096; b++)
        if (b >= f && uad_valid_buffer(b)) return b;
    return 4096;
}

/* 1 if one of card's streams has packets more often than every millisecond (a high-speed interface's 125 us: the
 * kernel's stream files say "Data packet interval: 125 us"), 0 if not or not said. New in 0.7.2 */
static inline int uad_packets_under_ms(int card)
{
    char p[PATH_MAX], t[4096];
    if (card < 0) return 0;
    for (int s = 0; s < 4; s++) {
        snprintf(p, sizeof p, "%s/proc/asound/card%d/stream%d", uad_root_dir, card, s);
        if (uad_read_file(p, t, sizeof t) <= 0) break;
        for (const char *q = t; (q = strstr(q, "Data packet interval: ")); q++) {
            int us = atoi(q + 22);
            if (us > 0 && us < 1000) return 1;
        }
    }
    return 0;
}

static inline int uad_usbdir(int card, char *dir, size_t n)
{
    char p[PATH_MAX + 64], r[PATH_MAX];
    dir[0] = 0;
    /* the card's device is a USB interface (1-1.2:1.0); its parent, the USB device */
    snprintf(p, sizeof p, "%s/sys/class/sound/card%d/device/..", uad_root_dir, card);
    if (!realpath(p, r)) return 0;
    char t[16];
    snprintf(p, sizeof p, "%s/idVendor", r);
    if (uad_read_file(p, t, sizeof t) <= 0) return 0;
    snprintf(dir, n, "%s", r);
    return 1;
}

/* 1 if raw descriptors are of an interface whose output takes its clock from its input, Roland's way: a vendor-specific
 * streaming interface with an isochronous input marked implicit feedback. Linux 4.9's own driver starts the output
 * only once the input sends, and these send only once the output plays: neither ever starts, and the input can't be
 * set up beside the output (EBUSY). 5.15's driver sends first (playback_first). vendor: the USB vendor. New in 0.9.10 */
static inline int uad_roland_clock_raw(const uint8_t *raw, size_t len, unsigned vendor)
{
    if (!raw || vendor != 0x0582) return 0;
    int in = 0;
    for (size_t p = 0; p + 2 <= len && raw[p] >= 2 && p + raw[p] <= len; p += raw[p]) {
        const uint8_t *q = raw + p;
        if (q[1] == 4 && q[0] >= 9) in = q[5] == 0xff && (q[6] == 2 || q[7] == 2);
        else if (in && q[1] == 5 && q[0] >= 7 && (q[2] & 0x80) && (q[3] & 3) == 1 && (q[3] & 0x30) == 0x20) return 1;
    }
    return 0;
}

static inline int uad_roland_clock(int card)
{
    char dir[PATH_MAX], p[PATH_MAX + 16], t[16];
    if (!uad_usbdir(card, dir, sizeof dir)) return 0;
    snprintf(p, sizeof p, "%s/idVendor", dir);
    if (uad_read_file(p, t, sizeof t) <= 0) return 0;
    unsigned v = (unsigned)strtoul(t, NULL, 16);
    snprintf(p, sizeof p, "%s/descriptors", dir);
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    uint8_t raw[4096];
    size_t n = fread(raw, 1, sizeof raw, f);
    fclose(f);
    return uad_roland_clock_raw(raw, n, v);
}

/* ---------------------------------------------------------------- USB configurations */
static inline int uad_parse_configs(const uint8_t *raw, size_t len, UadCfg *c, int max)
{
    int nc = 0;
    size_t off = raw && len >= 18 && raw[1] == 1 ? raw[0] : 0; /* past the device descriptor */
    if (!off) return 0;
    while (off + 9 <= len && nc < max) {
        if (raw[off + 1] != 2 || raw[off] < 9) break; /* a configuration descriptor */
        size_t total = (size_t)raw[off + 2] | (size_t)raw[off + 3] << 8, end = off + total;
        if (total < 9 || end > len) end = len;
        UadCfg *k = c + nc++;
        memset(k, 0, sizeof *k);
        k->value = raw[off + 5];
        int as = 0, uac = 0, pend = 0, ep_seen = 0;
        for (size_t p = off + raw[off]; p + 2 <= end && raw[p] >= 2; p += raw[p]) {
            const uint8_t *q = raw + p;
            if (q[1] == 4 && q[0] >= 9) { /* an interface (an alternate setting) */
                as = q[5] == 1 && q[6] == 2;
                uac = q[7] == 0x20 ? 2 : q[7] == 0x30 ? 3 : 1;
                pend = 0, ep_seen = 0;
                if (as && uac > k->uac) k->uac = uac;
            } else if (as && q[1] == 0x24) { /* class-specific: where the channels are */
                if (uac == 1 && q[2] == 0x02 && q[0] >= 5) pend = q[4];         /* FORMAT_TYPE: bNrChannels */
                else if (uac == 2 && q[2] == 0x01 && q[0] >= 11) pend = q[10];  /* AS_GENERAL: bNrChannels */
            } else if (as && q[1] == 5 && q[0] >= 7 && !ep_seen && (q[3] & 3) == 1) { /* its data endpoint */
                ep_seen = 1;
                if (q[2] & 0x80) { if (pend > k->ch_in) k->ch_in = pend; }
                else if (pend > k->ch_out) k->ch_out = pend;
            }
        }
        off = end;
    }
    return nc;
}

static inline int uad_configs(const char *dir, UadCfg *c, int max, int *active)
{
    char p[PATH_MAX + 64], t[16];
    static uint8_t raw[65536];
    if (active) {
        *active = 0;
        snprintf(p, sizeof p, "%s/bConfigurationValue", dir);
        if (uad_read_file(p, t, sizeof t) > 0) *active = atoi(t);
    }
    snprintf(p, sizeof p, "%s/descriptors", dir);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t r = read(fd, raw, sizeof raw);
    close(fd);
    return r > 0 ? uad_parse_configs(raw, (size_t)r, c, max) : 0;
}

static inline int uad_better_config(const UadCfg *c, int n, int active)
{
    int best = -1, now = -1;
    for (int i = 0; i < n; i++) {
        if (c[i].value == active) now = i;
        if (!c[i].uac || c[i].uac > 2) continue; /* (USB Audio 3.0: the Brick's driver may not run it) */
        if (best < 0 || c[i].ch_out + c[i].ch_in > c[best].ch_out + c[best].ch_in) best = i;
    }
    if (best < 0 || c[best].value == active) return 0;
    if (now >= 0 && c[now].ch_out + c[now].ch_in >= c[best].ch_out + c[best].ch_in) return 0;
    return c[best].value;
}

static inline int uad_set_config(const char *dir, int value)
{
    char p[PATH_MAX + 64], v[16];
    snprintf(p, sizeof p, "%s/bConfigurationValue", dir);
    int fd = open(p, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int k = snprintf(v, sizeof v, "%d", value);
    int ok = write(fd, v, (size_t)k) == k;
    int e = errno;
    close(fd);
    if (!ok) errno = e;
    return ok ? 0 : -1;
}
