/* SPDX-License-Identifier: GPL-3.0-or-later */
/* USB MIDI: see midi.h. */
#define _GNU_SOURCE
#include "midi.h"
#include "monotime.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <libgen.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <sound/asound.h>

#include "rtsys.h"

#define MAXDEV 16  /* ports: a multi-port interface is one per cable */
#define MAXSUB 16  /* the most ports taken from one ALSA raw MIDI device */
#define QSIZE 1024 /* a power of two */
#define TXQ 4096   /* bytes waiting for a port that couldn't take them at once */

#define SXMAX 64 /* the longest SysEx kept (the link position is 14 bytes; longer ones are passed by) */

typedef struct {
    int fd, in, out; /* in / out: opened for reading / writing */
    int card, sub;   /* the ALSA card (-1: not an ALSA port), the port (subdevice) on the device */
    int nsub;        /* how many ports its device has */
    char path[256], name[48];
    uint8_t status, d[2];
    int nd, sysex;
    uint8_t sx[SXMAX];
    uint8_t common, cd[2]; /* a system common message being read (F1 F2 F3): its data */
    int cn;
    int sxn; /* -1: too long, being skipped */
    int txn; /* tx: bytes the port hasn't taken yet, in order (the reader writes them as it can) */
    uint8_t tx[TXQ];
} Dev;

/* Two locks. lock: the table of ports and their output (the senders, the reader when it adds, drops or
 * flushes a port), held only for a moment: never while the reader waits, reads or runs a hook, so a send
 * (the clock out) never waits behind incoming MIDI. cb_lock: the hooks, held by the reader while it runs
 * them, so a hook cleared is never called afterwards (recursive: a hook may set another). Only the reader
 * thread adds or drops ports, so it reads the table without the lock. */
static Dev dev[MAXDEV];
static int ndev;
static pthread_mutex_t lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static pthread_mutex_t cb_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static pthread_t thr;
static atomic_int running;
static char pat[256];
static void (*wake_fn)(void);
static MidiEv q[QSIZE];
static atomic_uint qw, qr;
static void (*raw_fn)(int, const uint8_t *, int, uint64_t, void *);
static void *raw_ud;
static int kick_fd = -1; /* eventfd: wakes the reader (output waiting, stopping) */
static atomic_uint tx_dropped;
static atomic_uint port_gen; /* moves on whenever a port is dropped (the last one takes its number) */

/* USB interfaces whose MIDI is left alone (midi_ignore): their identities ("368e:0018"), and a count that moves on
 * each change, so the reader lets go of ports it holds on one */
#define MAXIGN 8
static char ign[MAXIGN][24];
static atomic_uint ign_gen;
static unsigned ign_seen;



static void kick(void)
{
    if (kick_fd >= 0) {
        uint64_t one = 1;
        ssize_t w = write(kick_fd, &one, sizeof one);
        (void)w;
    }
}

static void card_name(int card, int sub, char *out, int n)
{
    snprintf(out, (size_t)n, "MIDI");
    if (card < 0) return;
    char p[64];
    snprintf(p, sizeof p, "/proc/asound/card%d/id", card);
    FILE *f = fopen(p, "r");
    if (!f) return;
    if (fgets(out, n, f)) out[strcspn(out, "\r\n")] = 0;
    fclose(f);
    if (sub > 0) { /* the second port on: "<id> 2" ... */
        size_t l = strlen(out);
        if ((int)l + 4 < n) snprintf(out + l, (size_t)n - l, " %d", sub + 1);
    }
}

/* how many ports (subdevices) a raw MIDI device has, either way: a USB interface with four MIDI cables
 * is one device of four. Asked of the card's control file (what libasound does), 1 if it won't say */
static int ports_of(int card, int device)
{
    char p[64];
    snprintf(p, sizeof p, "/dev/snd/controlC%d", card);
    int fd = open(p, O_RDONLY | O_CLOEXEC), best = 1;
    if (fd < 0) return 1;
    for (int st = 0; st < 2; st++) {
        struct snd_rawmidi_info info;
        memset(&info, 0, sizeof info);
        info.device = (unsigned)device, info.subdevice = 0;
        info.stream = st ? SNDRV_RAWMIDI_STREAM_INPUT : SNDRV_RAWMIDI_STREAM_OUTPUT;
        if (ioctl(fd, SNDRV_CTL_IOCTL_RAWMIDI_INFO, &info) == 0 && (int)info.subdevices_count > best) best = (int)info.subdevices_count;
    }
    close(fd);
    return best > MAXSUB ? MAXSUB : best;
}

/* one port of a device: the kernel opens the subdevice this thread asked for on the card's control file
 * (it matches the two by the thread), as libasound does. Port 0 of an ALSA device, or any other file,
 * is opened as it is */
static int open_port(const char *path, int card, int sub, int flags)
{
    if (card < 0 || sub == 0) return open(path, flags);
    char p[64];
    snprintf(p, sizeof p, "/dev/snd/controlC%d", card);
    int ctl = open(p, O_RDONLY | O_CLOEXEC);
    if (ctl < 0) return -1;
    int s = sub, fd = -1;
    if (ioctl(ctl, SNDRV_CTL_IOCTL_RAWMIDI_PREFER_SUBDEVICE, &s) == 0) fd = open(path, flags);
    close(ctl);
    return fd;
}

/* a card's USB identity, "vvvv:pppp" ("" not USB) */
static void card_key(int card, char *out, size_t n)
{
    out[0] = 0;
    if (card < 0) return;
    char p[64], t[32];
    snprintf(p, sizeof p, "/proc/asound/card%d/usbid", card);
    FILE *f = fopen(p, "r");
    if (!f) return;
    if (fgets(t, sizeof t, f)) t[strcspn(t, "\r\n")] = 0, snprintf(out, n, "%s", t);
    fclose(f);
}

static int ignored_card(int card)
{
    char k[24];
    card_key(card, k, sizeof k);
    return midi_ignored(k);
}

void midi_ignore(const char *key, int on)
{
    if (!key || !*key) return;
    pthread_mutex_lock(&lock);
    int at = -1, free_ = -1;
    for (int i = 0; i < MAXIGN; i++) {
        if (ign[i][0] && !strcasecmp(ign[i], key)) at = i;
        if (!ign[i][0] && free_ < 0) free_ = i;
    }
    int changed = 0;
    if (on && at < 0 && free_ >= 0) snprintf(ign[free_], sizeof ign[free_], "%s", key), changed = 1;
    if (!on && at >= 0) ign[at][0] = 0, changed = 1;
    pthread_mutex_unlock(&lock);
    if (changed) atomic_fetch_add(&ign_gen, 1), kick();
}

int midi_ignored(const char *key)
{
    if (!key || !*key) return 0;
    pthread_mutex_lock(&lock);
    int hit = 0;
    for (int i = 0; i < MAXIGN && !hit; i++) hit = ign[i][0] && !strcasecmp(ign[i], key);
    pthread_mutex_unlock(&lock);
    return hit;
}

/* (the reader thread; it takes the lock to add) */
static void scan(void)
{
    glob_t g;
    if (glob(*pat ? pat : "/dev/snd/midiC*D*", 0, NULL, &g) != 0) return;
    for (size_t i = 0; i < g.gl_pathc && ndev < MAXDEV; i++) {
        int card = -1, device = 0;
        char tail = 0;
        int open_ = 0, nsub = 0; /* every port of it open already: nothing to ask of the card (every two seconds) */
        for (int k = 0; k < ndev; k++)
            if (!strcmp(dev[k].path, g.gl_pathv[i])) open_++, nsub = dev[k].nsub;
        if (open_ && open_ >= nsub) continue;
        if (sscanf(g.gl_pathv[i], "/dev/snd/midiC%dD%d%c", &card, &device, &tail) != 2) card = -1;
        if (card >= 0 && ignored_card(card)) continue; /* (its MIDI left alone: midi_ignore) */
        nsub = card >= 0 ? ports_of(card, device) : 1;
        for (int sub = 0; sub < nsub && ndev < MAXDEV; sub++) {
            int have = 0;
            for (int k = 0; k < ndev; k++)
                if (!strcmp(dev[k].path, g.gl_pathv[i]) && dev[k].sub == sub) have = 1;
            if (have) continue;
            /* both ways if it can; else in only, else out only (a port with more cables one way) */
            int in = 1, out = 1, fd = open_port(g.gl_pathv[i], card, sub, O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) out = 0, fd = open_port(g.gl_pathv[i], card, sub, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) in = 0, out = 1, fd = open_port(g.gl_pathv[i], card, sub, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) continue;
            pthread_mutex_lock(&lock);
            Dev *d = &dev[ndev];
            memset(d, 0, sizeof *d);
            d->fd = fd, d->in = in, d->out = out, d->card = card, d->sub = sub, d->nsub = nsub;
            snprintf(d->path, sizeof d->path, "%s", g.gl_pathv[i]);
            card_name(card, sub, d->name, sizeof d->name);
            ndev++;
            pthread_mutex_unlock(&lock);
            int awake = rts_usb_awake(card); /* (the kernel holds it awake while open; this keeps it so between) */
            fprintf(stderr, "midi: opened %s port %d (%s)%s%s\n", d->path, sub + 1, d->name, in && out ? ", in and out" : in ? ", in" : ", out",
                    awake > 0 ? ", USB autosuspend off" : "");
        }
    }
    globfree(&g);
}

/* (the reader thread) */
static void drop(int k)
{
    pthread_mutex_lock(&lock);
    fprintf(stderr, "midi: %s port %d gone\n", dev[k].path, dev[k].sub + 1);
    close(dev[k].fd);
    if (dev[k].txn) atomic_fetch_add(&tx_dropped, 1);
    if (k != ndev - 1) memcpy(&dev[k], &dev[ndev - 1], sizeof dev[k]);
    ndev--;
    atomic_fetch_add(&port_gen, 1);
    pthread_mutex_unlock(&lock);
}

/* ---------------------------------------------------------------- output
 * A port takes what it can (a 5-pin port drains at 3125 bytes a second); what it couldn't take waits in
 * its tx, in order, and the reader writes it as the port frees up. A message is taken whole or not at all
 * (never half a message, which would garble the next). A real-time byte (clock, start, stop) goes ahead of
 * anything waiting: MIDI lets it go between any two bytes, and a clock must not wait behind a SysEx. */

/* (the lock held) as much of tx as the port takes now; -1 the port failed */
static int flush(Dev *d)
{
    int put = 0;
    while (put < d->txn) {
        ssize_t w = write(d->fd, d->tx + put, (size_t)(d->txn - put));
        if (w > 0) { put += (int)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { d->txn = 0; return -1; }
        break;
    }
    if (put) memmove(d->tx, d->tx + put, (size_t)(d->txn - put)), d->txn -= put;
    return 0;
}

/* (the lock held) 1 if sent or waiting to be, 0 if dropped (or the port takes nothing) */
static int send_one(Dev *d, const uint8_t *b, int n)
{
    if (!d->out || n <= 0) return 0;
    int rt = n == 1 && b[0] >= 0xf8;
    if (d->txn && flush(d) < 0) return 0;
    if (!d->txn) {
        ssize_t w = write(d->fd, b, (size_t)n);
        if (w == n) return 1;
        if (w < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return 0;
            w = 0;
        }
        b += w, n -= (int)w;
        if (w > 0) { /* the start went: the rest must follow, or the message is broken */
            if (n > TXQ) { /* (a SysEx longer than the queue: ended here, so the stream goes on clean) */
                atomic_fetch_add(&tx_dropped, 1);
                if (b[-w] == 0xf0) d->tx[d->txn++] = 0xf7, kick();
                return 0;
            }
            memcpy(d->tx, b, (size_t)n), d->txn = n;
            kick();
            return 1;
        }
    }
    if (d->txn + n > TXQ) { atomic_fetch_add(&tx_dropped, 1); return 0; }
    if (rt) memmove(d->tx + 1, d->tx, (size_t)d->txn), d->tx[0] = b[0]; /* ahead of what waits */
    else memcpy(d->tx + d->txn, b, (size_t)n);
    d->txn += n;
    kick();
    return 1;
}

/* one byte through the parser; 1 when a message is complete */
static int parse(Dev *d, uint8_t b, MidiEv *e)
{
    if (b >= 0xf8) { /* real-time: between any bytes, running status kept */
        e->ch = 0, e->note = 0, e->num = 0, e->val = 0;
        switch (b) {
        case 0xf8: e->type = MIDI_CLOCK; return 1;
        case 0xfa: e->type = MIDI_START; return 1;
        case 0xfb: e->type = MIDI_CONTINUE; return 1;
        case 0xfc: e->type = MIDI_STOP; return 1;
        default: return 0;
        }
    }
    if (b == 0xf0) { d->sysex = 1, d->sx[0] = 0xf0, d->sxn = 1; return 0; }
    if (b == 0xf7 && d->sysex) { /* a SysEx complete: 2 */
        d->sysex = 0, d->status = 0;
        if (d->sxn < 0 || d->sxn >= SXMAX) return 0;
        d->sx[d->sxn++] = 0xf7;
        return 2;
    }
    /* system common: F2 song position (two data bytes; 3 when complete), F1 and F3 (one, passed by), the
     * others none. They cancel running status (MIDI 1.0), so their data never reads as a channel message's */
    if (b >= 0xf0) { d->sysex = 0; d->status = 0; d->common = b == 0xf1 || b == 0xf2 || b == 0xf3 ? b : 0; d->cn = 0; return 0; }
    if (b & 0x80) { d->sysex = 0; d->common = 0; d->status = b; d->nd = 0; return 0; }
    if (d->common) {
        d->cd[d->cn++] = b;
        if (d->cn < (d->common == 0xf2 ? 2 : 1)) return 0;
        int songpos = d->common == 0xf2;
        d->common = 0;
        return songpos ? 3 : 0;
    }
    if (d->sysex) {
        if (d->sxn >= 0 && d->sxn < SXMAX - 1) d->sx[d->sxn++] = b;
        else d->sxn = -1;
        return 0;
    }
    if (!d->status) return 0;
    int hi = d->status & 0xf0, need = (hi == 0xc0 || hi == 0xd0) ? 1 : 2;
    d->d[d->nd++] = b;
    if (d->nd < need) return 0;
    d->nd = 0;
    e->ch = d->status & 15, e->note = 0, e->num = d->d[0], e->val = need > 1 ? d->d[1] : 0;
    switch (hi) {
    case 0xb0: e->type = MIDI_CC; return 1;
    case 0x90: e->type = MIDI_NOTE, e->note = 1; return 1;
    case 0x80: e->type = MIDI_NOTE, e->note = 1, e->val = 0; return 1;
    case 0xc0: e->type = MIDI_PROGRAM; return 1;
    case 0xe0: e->type = MIDI_BEND; return 1;
    case 0xd0: case 0xa0: e->type = MIDI_TOUCH; if (hi == 0xd0) e->val = e->num, e->num = 0; return 1;
    }
    return 0;
}

static void (*sysex_fn)(int, const uint8_t *, int, uint64_t, void *);
static void *sysex_ud;
static void (*clock_fn)(int, uint8_t, int, uint64_t, void *);
static void *clock_ud;

void midi_set_clock(void (*fn)(int dev, uint8_t b, int songpos, uint64_t t_ns, void *ud), void *ud)
{
    pthread_mutex_lock(&cb_lock);
    clock_fn = fn, clock_ud = ud;
    pthread_mutex_unlock(&cb_lock);
}

void midi_set_sysex(void (*fn)(int dev, const uint8_t *msg, int n, uint64_t t_ns, void *ud), void *ud)
{
    pthread_mutex_lock(&cb_lock);
    sysex_fn = fn, sysex_ud = ud;
    pthread_mutex_unlock(&cb_lock);
}

void midi_set_raw(void (*fn)(int dev, const uint8_t *bytes, int n, uint64_t t_ns, void *ud), void *ud)
{
    pthread_mutex_lock(&cb_lock);
    raw_fn = fn, raw_ud = ud;
    pthread_mutex_unlock(&cb_lock);
}

static atomic_int prio_want = 70; /* real time by default: below the audio threads (80-82), above the clock out (60) */
void midi_set_priority(int prio) { atomic_store(&prio_want, prio < 0 ? 0 : prio > 99 ? 99 : prio); }

/* the directory the ports appear in, watched so a port plugged in is opened at once (the two-second look
 * stays, for what the watch misses); -1 if it can't be watched */
static int watch_ports(void)
{
    char dir[256];
    snprintf(dir, sizeof dir, "%s", *pat ? pat : "/dev/snd/midiC*D*");
    char *d = dirname(dir);
    if (strpbrk(d, "*?[")) return -1;
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) return -1;
    if (inotify_add_watch(fd, d, IN_CREATE | IN_ATTRIB | IN_MOVED_TO) < 0) { close(fd); return -1; }
    return fd;
}

static void *reader(void *arg)
{
    (void)arg;
    int prio = rts_prio(atomic_load(&prio_want)); /* (89 under the audio mode) */
    if (prio > 0) {
        struct sched_param sp = {.sched_priority = prio};
        int e = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        fprintf(stderr, "midi: reader %s\n", e ? "at normal priority (real time refused)" : "at real-time priority");
    }
    int ino = watch_ports();
    uint64_t next_scan = 0, again = 0;
    while (atomic_load(&running)) {
        struct pollfd pf[MAXDEV + 2];
        uint64_t now = mono_ns();
        unsigned g = atomic_load(&ign_gen);
        if (g != ign_seen) { /* a change in what's left alone: let go of those ports now, take back the others */
            ign_seen = g;
            for (int k = ndev - 1; k >= 0; k--)
                if (dev[k].card >= 0 && ignored_card(dev[k].card)) {
                    fprintf(stderr, "midi: %s port %d left alone (its MIDI is off for this interface)\n", dev[k].path, dev[k].sub + 1);
                    drop(k);
                }
            next_scan = 0;
        }
        if (now >= next_scan || (again && now >= again)) {
            scan();
            next_scan = mono_ns() + 2000000000ull;
            again = 0;
        }
        int n = ndev; /* (only this thread changes the table) */
        pthread_mutex_lock(&lock);
        for (int k = 0; k < n; k++)
            pf[k].fd = dev[k].fd, pf[k].events = (short)((dev[k].in ? POLLIN : 0) | (dev[k].txn ? POLLOUT : 0)), pf[k].revents = 0;
        pthread_mutex_unlock(&lock);
        int nf = n;
        if (kick_fd >= 0) pf[nf].fd = kick_fd, pf[nf].events = POLLIN, pf[nf].revents = 0, nf++;
        if (ino >= 0) pf[nf].fd = ino, pf[nf].events = POLLIN, pf[nf].revents = 0, nf++;
        if (poll(pf, (nfds_t)nf, n ? 200 : again ? 50 : 200) <= 0) continue;
        for (int k = n; k < nf; k++) {
            if (!pf[k].revents) continue;
            uint8_t drain[512];
            while (read(pf[k].fd, drain, sizeof drain) > 0) {}
            if (pf[k].fd == ino) next_scan = 0, again = mono_ns() + 300000000ull; /* now, and once more when udev has set its mode */
        }
        int queued = 0;
        for (int k = n - 1; k >= 0; k--) {
            if (k >= ndev || dev[k].fd != pf[k].fd || !pf[k].revents) continue;
            if (pf[k].revents & POLLOUT) {
                pthread_mutex_lock(&lock);
                int bad = flush(&dev[k]) < 0;
                pthread_mutex_unlock(&lock);
                if (bad) { drop(k); continue; }
            }
            if (!dev[k].in) {
                if (pf[k].revents & (POLLERR | POLLHUP | POLLNVAL)) drop(k);
                continue;
            }
            if (!(pf[k].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) continue;
            uint8_t buf[256];
            ssize_t got = read(dev[k].fd, buf, sizeof buf);
            if (got < 0 && errno != EAGAIN && errno != EINTR) { drop(k); continue; }
            if ((pf[k].revents & (POLLERR | POLLHUP | POLLNVAL)) && got <= 0) { drop(k); continue; }
            uint64_t t = mono_ns();
            pthread_mutex_lock(&cb_lock);
            if (got > 0 && raw_fn) raw_fn(k, buf, (int)got, t, raw_ud);
            for (ssize_t i = 0; i < got; i++) {
                MidiEv e;
                int r = parse(&dev[k], buf[i], &e);
                if (r == 2) { if (sysex_fn) sysex_fn(k, dev[k].sx, dev[k].sxn, t, sysex_ud); continue; }
                if (r == 3) { if (clock_fn) clock_fn(k, 0xf2, dev[k].cd[0] | dev[k].cd[1] << 7, t, clock_ud); continue; }
                if (!r) continue;
                if (e.type >= MIDI_CLOCK && clock_fn) clock_fn(k, buf[i], -1, t, clock_ud);
                e.t_ns = t;
                unsigned w = atomic_load_explicit(&qw, memory_order_relaxed);
                if (w - atomic_load_explicit(&qr, memory_order_acquire) >= QSIZE) continue; /* full: dropped */
                q[w & (QSIZE - 1)] = e;
                atomic_store_explicit(&qw, w + 1, memory_order_release);
                queued = 1;
            }
            pthread_mutex_unlock(&cb_lock);
        }
        if (queued && wake_fn) wake_fn();
    }
    if (ino >= 0) close(ino);
    return NULL;
}

int midi_start(const char *pattern, void (*wake)(void))
{
    if (atomic_load(&running)) return 0;
    snprintf(pat, sizeof pat, "%s", pattern ? pattern : "");
    wake_fn = wake;
    if (kick_fd < 0) kick_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    atomic_store(&running, 1);
    if (pthread_create(&thr, NULL, reader, NULL) != 0) { atomic_store(&running, 0); return -1; }
    return 0;
}

int midi_poll(MidiEv *out, int max)
{
    unsigned r = atomic_load_explicit(&qr, memory_order_relaxed), w = atomic_load_explicit(&qw, memory_order_acquire);
    int n = 0;
    while (r != w && n < max) out[n++] = q[r & (QSIZE - 1)], r++;
    atomic_store_explicit(&qr, r, memory_order_release);
    return n;
}

int midi_poll_block(MidiEv *out, int *frame, int max, uint64_t t0, double ns_per_frame, int frames)
{
    if (frames <= 0 || ns_per_frame <= 0) return 0;
    uint64_t until = t0 + (uint64_t)((double)frames * ns_per_frame + 0.5);
    unsigned r = atomic_load_explicit(&qr, memory_order_relaxed), w = atomic_load_explicit(&qw, memory_order_acquire);
    int n = 0;
    while (r != w && n < max) {
        const MidiEv *e = &q[r & (QSIZE - 1)];
        if (e->t_ns >= until) break; /* this block's stretch ends here: the rest are the next's */
        double f = e->t_ns <= t0 ? 0.0 : (double)(e->t_ns - t0) / ns_per_frame;
        if (frame) frame[n] = f >= (double)(frames - 1) ? frames - 1 : (int)f;
        out[n++] = *e, r++;
    }
    atomic_store_explicit(&qr, r, memory_order_release);
    return n;
}

int midi_send(const uint8_t *bytes, int n) { return midi_send_except(-1, bytes, n); }

int midi_send_except(int skip, const uint8_t *bytes, int n)
{
    int took = 0;
    pthread_mutex_lock(&lock);
    for (int k = 0; k < ndev; k++)
        if (k != skip) took += send_one(&dev[k], bytes, n);
    pthread_mutex_unlock(&lock);
    return took;
}

int midi_send_to(int k, const uint8_t *bytes, int n)
{
    int took = 0;
    pthread_mutex_lock(&lock);
    if (k >= 0 && k < ndev) took = send_one(&dev[k], bytes, n);
    pthread_mutex_unlock(&lock);
    return took;
}

unsigned midi_dropped(void) { return atomic_load(&tx_dropped); }
unsigned midi_ports_gen(void) { return atomic_load(&port_gen); }

int midi_count(void)
{
    pthread_mutex_lock(&lock);
    int n = ndev;
    pthread_mutex_unlock(&lock);
    return n;
}

const char *midi_name(void)
{
    static char name[48];
    pthread_mutex_lock(&lock);
    snprintf(name, sizeof name, "%s", ndev ? dev[0].name : "");
    pthread_mutex_unlock(&lock);
    return name;
}

int midi_port_name(int k, char *out, int n)
{
    pthread_mutex_lock(&lock);
    int ok = k >= 0 && k < ndev;
    snprintf(out, (size_t)n, "%s", ok ? dev[k].name : "");
    pthread_mutex_unlock(&lock);
    return ok;
}

/* ---------------------------------------------------------------- clock out
 * A thread of its own sends the 24-a-beat clock on an absolute timetable (each tick from the first,
 * never from the last: no drift), at a real-time priority below the audio threads'. Start (FA) as it
 * begins, stop (FC) as it ends. */
static pthread_t ck_thr;
static atomic_int ck_on;          /* the thread runs */
static _Atomic float ck_bpm;      /* 0: stopped */
static pthread_mutex_t ck_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ck_cond = PTHREAD_COND_INITIALIZER;

static void *clock_thread(void *arg)
{
    (void)arg;
    struct sched_param sp = {.sched_priority = rts_prio(60)};
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    int sending = 0;
    uint64_t next = 0;
    while (atomic_load(&ck_on)) {
        float bpm = atomic_load(&ck_bpm);
        if (bpm <= 0.f) {
            if (sending) { const uint8_t stop = 0xFC; midi_send(&stop, 1); sending = 0; }
            pthread_mutex_lock(&ck_lock);
            while (atomic_load(&ck_on) && atomic_load(&ck_bpm) <= 0.f) pthread_cond_wait(&ck_cond, &ck_lock);
            pthread_mutex_unlock(&ck_lock);
            continue;
        }
        if (!sending) { const uint8_t start = 0xFA; midi_send(&start, 1); sending = 1, next = mono_ns(); }
        const uint8_t tick = 0xF8;
        midi_send(&tick, 1);
        next += (uint64_t)(60e9 / (bpm * 24.0)); /* (a new tempo from the next tick on) */
        struct timespec ts = {(time_t)(next / 1000000000ull), (long)(next % 1000000000ull)};
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
        uint64_t now = mono_ns();
        if (now > next + 100000000ull) next = now; /* held up badly (100 ms): carry on from now */
    }
    if (sending) { const uint8_t stop = 0xFC; midi_send(&stop, 1); }
    return NULL;
}

void midi_clock_out(float bpm)
{
    if (bpm > 0.f && (bpm < 20.f || bpm > 300.f)) return;
    atomic_store(&ck_bpm, bpm);
    if (bpm > 0.f && !atomic_load(&ck_on)) {
        atomic_store(&ck_on, 1);
        if (pthread_create(&ck_thr, NULL, clock_thread, NULL) != 0) { atomic_store(&ck_on, 0); return; }
    }
    pthread_mutex_lock(&ck_lock);
    pthread_cond_signal(&ck_cond);
    pthread_mutex_unlock(&ck_lock);
}

void midi_stop(void)
{
    if (atomic_exchange(&ck_on, 0)) {
        pthread_mutex_lock(&ck_lock);
        pthread_cond_signal(&ck_cond);
        pthread_mutex_unlock(&ck_lock);
        pthread_join(ck_thr, NULL);
    }
    if (atomic_exchange(&running, 0)) kick(), pthread_join(thr, NULL);
    pthread_mutex_lock(&lock);
    while (ndev) close(dev[ndev - 1].fd), ndev--;
    pthread_mutex_unlock(&lock);
    if (kick_fd >= 0) close(kick_fd), kick_fd = -1;
}
