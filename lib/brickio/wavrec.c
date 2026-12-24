/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wavrec.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RING (1u << 18)             /* frames, over 5 s: a card can stop to think */
#define MOST (0xf0000000u / 4u)     /* frames a WAV's lengths can say */
#define HEAD 44

static int16_t ring[RING * 2];
static atomic_uint rw, rr;          /* frames written (the audio thread) and read */
static atomic_int state;
static atomic_uint taken, lost;     /* frames kept, and those there was no room for */
static atomic_int file_rate;

static pthread_t th;
static int fd = -1, running, err;   /* err: the writer's, read once it is done */
static atomic_int done;
static char path[512];
static double bar;                  /* begin on a line of these, 0: at once */

int wr_state(void) { return atomic_load(&state); }
int wr_seconds(void)
{
    int r = atomic_load(&file_rate);
    return r ? (int)(atomic_load(&taken) / (unsigned)r) : 0;
}

void wr_push(const int16_t *pcm, int frames, int rate, double pos, double per_frame)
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
    atomic_store_explicit(&rw, w + n, memory_order_release);
    atomic_fetch_add(&taken, n);
}

static int write_all(const void *p, size_t n)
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
static int head(uint32_t frames)
{
    uint8_t h[HEAD] = "RIFF....WAVEfmt ";
    uint32_t rate = (uint32_t)atomic_load(&file_rate);
    put(h + 4, 36 + 4 * frames, 4), put(h + 16, 16, 4), put(h + 20, 1, 2), put(h + 22, 2, 2);
    put(h + 24, rate, 4), put(h + 28, 4 * rate, 4), put(h + 32, 4, 2), put(h + 34, 16, 2);
    memcpy(h + 36, "data", 4), put(h + 40, 4 * frames, 4);
    if (pwrite(fd, h, HEAD, 0) == HEAD)
        return 1;
    err = err ? err : errno;
    return 0;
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
            ok = write_all(ring + 2 * at, n * 4);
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
            if ((ok = head(kept)) && fdatasync(fd)) /* (the kernel says so once: the fsync at the end may not) */
                ok = 0, err = errno;
    }
    atomic_store(&state, WR_ENDING);
    if (kept)
        head(kept); /* a full card too: what fitted plays */
    if (fsync(fd) && !err)
        err = errno;
    if (close(fd) && !err)
        err = errno;
    fd = -1;
    atomic_store(&taken, kept);
    if (!kept)
        unlink(path); /* nothing in it */
    atomic_store(&done, 1);
    return NULL;
}

int wr_start(const char *dir, const char *name, double bar_len)
{
    if (running) {
        errno = EBUSY;
        return 0;
    }
    if (mkdir(dir, 0755) && errno != EEXIST)
        return 0;
    for (int i = 1; i < 1000 && fd < 0; i++) { /* the first name that is free: none is ever written over */
        snprintf(path, sizeof path, "%s/%s_%03d.wav", dir, name, i);
        fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0 && errno != EEXIST)
            return 0;
    }
    if (fd < 0)
        return 0;
    atomic_store(&rw, 0), atomic_store(&rr, 0), atomic_store(&taken, 0), atomic_store(&lost, 0);
    atomic_store(&file_rate, 0), atomic_store(&done, 0);
    err = 0, bar = bar_len;
    static const uint8_t room[HEAD];
    if (write_all(room, HEAD)) {
        atomic_store_explicit(&state, WR_ARMED, memory_order_release);
        err = pthread_create(&th, NULL, writer, NULL);
    }
    if (err) {
        atomic_store(&state, WR_OFF);
        close(fd), fd = -1;
        unlink(path);
        errno = err;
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
        snprintf(msg, n, "%s  %d:%02d, WITH GAPS: A SLOW CARD", path, s / 60, s % 60);
    else
        snprintf(msg, n, "SAVED %s  %d:%02d", path, s / 60, s % 60);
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
