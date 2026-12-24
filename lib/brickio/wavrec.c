/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wavrec.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RING (1u << 18)             /* frames, over 5 s: a card can stop to think */
#define MOST (0xf0000000u / 4u)     /* frames a WAV's lengths can say */
#define HEAD 44

static int16_t ring[RING * 2];
static int16_t *tring;              /* the tracks', ntrk to a frame, in step with the mix's: made when first asked for */
static atomic_uint rw, rr;          /* frames written (the audio thread) and read */
static atomic_int state;
static atomic_uint taken, lost;     /* frames kept, and those there was no room for */
static atomic_int file_rate;

static pthread_t th;
static struct { int fd, open; char path[512]; } file[1 + WR_TRACKS]; /* the mix, then each track */
static int running, err;            /* err: the writer's, read once it is done */
static atomic_int done;
static char want[WR_TRACKS][24];    /* the tracks the next one has */
static int nwant, ntrk;             /* and how many this one has */
static double bar;                  /* begin on a line of these, 0: at once */

int wr_state(void) { return atomic_load(&state); }
int wr_seconds(void)
{
    int r = atomic_load(&file_rate);
    return r ? (int)(atomic_load(&taken) / (unsigned)r) : 0;
}

void wr_tracks(const char *const *name, int n)
{
    nwant = n < 0 ? 0 : n > WR_TRACKS ? WR_TRACKS : n;
    for (int k = 0; k < nwant; k++)
        snprintf(want[k], sizeof want[k], "%s", name[k]);
}

int wr_track_count(void)
{
    int st = atomic_load_explicit(&state, memory_order_acquire);
    return st == WR_ARMED || st == WR_ON ? ntrk : 0;
}

void wr_push(const int16_t *pcm, int frames, int rate, double pos, double per_frame)
{
    wr_push_tracks(pcm, NULL, 0, frames, rate, pos, per_frame);
}

static int16_t pcm16(float x)
{
    x *= 32768.f;
    return (int16_t)(x > 32767.f ? 32767.f : x > -32768.f ? x : -32768.f); /* (no number: the bottom, not a crash) */
}

void wr_push_tracks(const int16_t *pcm, const float *trk, int stride, int frames, int rate, double pos, double per_frame)
{
    int st = atomic_load_explicit(&state, memory_order_acquire);
    if (st == WR_ARMED) {
        if (bar > 0.) {
            if (per_frame <= 0.)
                return;
            double from = pos - frames * per_frame, line = floor(pos / bar) * bar;
            if (from - bar / 1600. > line) /* (a hair late is on the line) */
                return;
            int skip = (int)lrint((line - from) / per_frame);
            skip = skip < 0 ? 0 : skip;
            if (skip >= frames)
                return;
            pcm += 2 * skip, frames -= skip;
            if (trk)
                trk += stride * skip;
        }
        atomic_store(&file_rate, rate);
        if (!atomic_compare_exchange_strong(&state, &st, WR_ON))
            return; /* called off meanwhile */
    }
    else if (st != WR_ON)
        return;
    unsigned w = atomic_load_explicit(&rw, memory_order_relaxed), n = (unsigned)frames;
    if (rate != atomic_load(&file_rate) || atomic_load(&taken) + n > MOST) { /* another rate, or full: that is the end of it */
        st = WR_ON;
        atomic_compare_exchange_strong(&state, &st, WR_ENDING);
        return;
    }
    if (w - atomic_load_explicit(&rr, memory_order_acquire) + n > RING) {
        atomic_fetch_add(&lost, n);
        return;
    }
    unsigned at = w & (RING - 1), a = RING - at < n ? RING - at : n;
    memcpy(ring + 2 * at, pcm, a * 4);
    memcpy(ring, pcm + 2 * a, (n - a) * 4);
    for (unsigned i = 0; i < (ntrk ? n : 0); i++) {
        int16_t *o = tring + (size_t)((w + i) & (RING - 1)) * (unsigned)ntrk;
        for (int k = 0; k < ntrk; k++)
            o[k] = trk && k < stride ? pcm16(trk[(size_t)i * (unsigned)stride + (unsigned)k]) : 0;
    }
    atomic_store_explicit(&rw, w + n, memory_order_release);
    atomic_fetch_add(&taken, n);
}

static int write_all(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t k = write(fd, c, n);
        if (k < 0 && errno == EINTR)
            continue;
        if (k <= 0) {
            err = k < 0 ? errno : ENOSPC;
            return 0;
        }
        c += k, n -= (size_t)k;
    }
    return 1;
}

static void put(uint8_t *p, uint32_t v, int n)
{
    for (int i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> 8 * i);
}
static int head(uint32_t frames) /* every file's: they are the same length */
{
    int ok = 1;
    for (int f = 0; f <= ntrk; f++) {
        uint32_t ch = f ? 1 : 2, rate = (uint32_t)atomic_load(&file_rate);
        uint8_t h[HEAD] = "RIFF....WAVEfmt ";
        put(h + 4, 36 + 2 * ch * frames, 4), put(h + 16, 16, 4), put(h + 20, 1, 2), put(h + 22, ch, 2);
        put(h + 24, rate, 4), put(h + 28, 2 * ch * rate, 4), put(h + 32, 2 * ch, 2), put(h + 34, 16, 2);
        memcpy(h + 36, "data", 4), put(h + 40, 2 * ch * frames, 4);
        if (pwrite(file[f].fd, h, HEAD, 0) != HEAD)
            err = err ? err : errno, ok = 0;
    }
    return ok;
}

/* n frames from `at` of the rings, to every file */
static int write_out(unsigned at, unsigned n)
{
    static int16_t one[RING / 32];
    if (!write_all(file[0].fd, ring + 2 * at, n * 4))
        return 0;
    for (int k = 0; k < ntrk; k++) {
        const int16_t *in = tring + (size_t)at * (unsigned)ntrk + k;
        for (unsigned i = 0; i < n; i++, in += ntrk)
            one[i] = *in;
        if (!write_all(file[1 + k].fd, one, n * 2))
            return 0;
    }
    return 1;
}

static int to_card(void)
{
    for (int f = 0; f <= ntrk; f++)
        if (fdatasync(file[f].fd)) /* (the kernel says so once: the fsync at the end may not) */
            return err = errno, 0;
    return 1;
}

/* every file open, closed; keep 0: and gone */
static void put_away(int keep)
{
    for (int f = 0; f <= WR_TRACKS; f++) {
        if (!file[f].open)
            continue;
        if (keep && fsync(file[f].fd) && !err)
            err = errno;
        if (close(file[f].fd) && !err)
            err = errno;
        file[f].open = 0;
        if (!keep)
            unlink(file[f].path);
    }
}

static void *writer(void *arg)
{
    (void)arg;
    uint32_t kept = 0;
    int ok = 1, idle = 0;
    while (ok) {
        int st = atomic_load(&state); /* before the ring: what was put in it until then is written */
        unsigned r = atomic_load_explicit(&rr, memory_order_relaxed), n = atomic_load_explicit(&rw, memory_order_acquire) - r;
        if (n >= RING / 32 || (n && st == WR_ENDING)) {
            unsigned at = r & (RING - 1);
            n = n > RING - at ? RING - at : n;
            n = n > RING / 32 ? RING / 32 : n; /* 32 KB at a time */
            ok = write_out(at, n);
            if (ok) {
                kept += n;
                atomic_store_explicit(&rr, r + n, memory_order_release);
            }
            continue;
        }
        if (st == WR_ENDING)
            break;
        struct timespec t = {0, 40000000};
        nanosleep(&t, NULL);
        if (kept && ++idle % 64 == 0) /* every few seconds: what is there so far is a whole file */
            ok = head(kept) && to_card();
    }
    atomic_store(&state, WR_ENDING);
    if (kept)
        head(kept); /* a full card too: what fitted plays */
    put_away(kept > 0); /* (nothing in them: no files) */
    atomic_store(&taken, kept);
    atomic_store(&done, 1);
    return NULL;
}

/* <dir>/<name>_nnn.wav, and each track's beside it: 1, or 0 where one of them is there already (or errno another) */
static int open_all(const char *dir, const char *name, int i)
{
    for (int f = 0; f <= nwant; f++) {
        if (f)
            snprintf(file[f].path, sizeof file[f].path, "%s/%s_%03d_%s.wav", dir, name, i, want[f - 1]);
        else
            snprintf(file[f].path, sizeof file[f].path, "%s/%s_%03d.wav", dir, name, i);
        int fd = open(file[f].path, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) {
            int e = errno;
            put_away(0);
            errno = e;
            return 0;
        }
        file[f].fd = fd, file[f].open = 1;
    }
    return 1;
}

int wr_start(const char *dir, const char *name, double bar_len)
{
    if (running) {
        errno = EBUSY;
        return 0;
    }
    if (nwant && !tring) {
        size_t n = (size_t)RING * WR_TRACKS * sizeof *tring;
        if (!(tring = malloc(n)))
            return 0;
        memset(tring, 0, n); /* (its pages are there before the audio thread writes in them) */
    }
    if (mkdir(dir, 0755) && errno != EEXIST)
        return 0;
    int i = 1; /* the first number that is free: nothing is ever written over */
    while (i < 1000 && !open_all(dir, name, i)) {
        if (errno != EEXIST)
            return 0;
        i++;
    }
    if (i == 1000)
        return 0;
    ntrk = nwant;
    atomic_store(&rw, 0), atomic_store(&rr, 0), atomic_store(&taken, 0), atomic_store(&lost, 0);
    atomic_store(&file_rate, 0), atomic_store(&done, 0);
    err = 0, bar = bar_len;
    static const uint8_t room[HEAD];
    int ok = 1;
    for (int f = 0; f <= ntrk && ok; f++)
        ok = write_all(file[f].fd, room, HEAD);
    if (ok) {
        atomic_store_explicit(&state, WR_ARMED, memory_order_release);
        err = pthread_create(&th, NULL, writer, NULL);
    }
    if (err) {
        int e = err;
        atomic_store(&state, WR_OFF);
        put_away(0);
        errno = e;
        return 0;
    }
    running = 1;
    return 1;
}

void wr_stop(void)
{
    if (running)
        atomic_store(&state, WR_ENDING);
}

int wr_poll(char *msg, int n)
{
    if (!running || !atomic_load(&done))
        return 0;
    pthread_join(th, NULL);
    running = 0;
    int s = wr_seconds(), kept = atomic_load(&taken) > 0;
    unsigned gone = atomic_load(&lost);
    atomic_store(&state, WR_OFF);
    if (err)
        snprintf(msg, n, err == ENOSPC ? "THE CARD IS FULL: %d:%02d KEPT" : "COULD NOT WRITE IT ALL: %d:%02d KEPT", s / 60, s % 60);
    else if (!kept)
        snprintf(msg, n, "RECORDING CALLED OFF");
    else if (gone)
        snprintf(msg, n, "%s  %d:%02d, WITH GAPS: A SLOW CARD", file[0].path, s / 60, s % 60);
    else if (ntrk)
        snprintf(msg, n, "SAVED %s + %d TRACK%s  %d:%02d", file[0].path, ntrk, ntrk > 1 ? "S" : "", s / 60, s % 60);
    else
        snprintf(msg, n, "SAVED %s  %d:%02d", file[0].path, s / 60, s % 60);
    return 1;
}

void wr_close(void)
{
    wr_stop();
    if (running) {
        pthread_join(th, NULL);
        running = 0;
        atomic_store(&state, WR_OFF);
    }
}
