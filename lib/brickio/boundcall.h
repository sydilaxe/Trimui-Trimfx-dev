/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A call that may never come back, made on a thread of its own and waited for so long and no longer. Header only.
 *
 * SDL_CloseAudioDevice waits for the device's audio thread, and that thread can be waiting for an interface that has
 * stopped taking sound: for ever, with the app's main thread behind it (the Roland E-4 on the built-in driver froze
 * Conduit until it was unplugged).
 *
 *   BcCall *c = bc_start(fn, arg);         arg must outlive the call, not just the wait
 *   if (!bc_wait(c, 1000)) ...             1 done, 0 not yet; may be asked again
 *   bc_end(c);                             let go of it: a call still running goes on by itself
 *
 * With no memory or no thread for it, bc_start makes the call itself and returns NULL: bc_wait(NULL) is 1.
 * New in 0.9.10 */
#ifndef BRICKIO_BOUNDCALL_H
#define BRICKIO_BOUNDCALL_H

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

typedef struct {
    pthread_mutex_t m;
    pthread_cond_t c;
    int done, refs; /* (the caller's and the thread's) */
    void (*fn)(void *);
    void *arg;
} BcCall;

static inline void bc_end(BcCall *b)
{
    if (!b) return;
    pthread_mutex_lock(&b->m);
    const int left = --b->refs;
    pthread_mutex_unlock(&b->m);
    if (left) return;
    pthread_cond_destroy(&b->c), pthread_mutex_destroy(&b->m);
    free(b);
}

static inline void *bc_thread(void *p)
{
    BcCall *b = p;
    b->fn(b->arg);
    pthread_mutex_lock(&b->m);
    b->done = 1;
    pthread_cond_signal(&b->c);
    pthread_mutex_unlock(&b->m);
    bc_end(b);
    return NULL;
}

static inline BcCall *bc_start(void (*fn)(void *), void *arg)
{
    BcCall *b = calloc(1, sizeof *b);
    if (!b) { fn(arg); return NULL; }
    b->fn = fn, b->arg = arg, b->refs = 2;
    pthread_mutex_init(&b->m, NULL);
    pthread_condattr_t a;
    pthread_condattr_init(&a), pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&b->c, &a);
    pthread_condattr_destroy(&a);
    pthread_t t;
    if (pthread_create(&t, NULL, bc_thread, b) != 0) {
        b->refs = 1, bc_end(b);
        fn(arg);
        return NULL;
    }
    pthread_detach(t);
    return b;
}

static inline int bc_wait(BcCall *b, int ms)
{
    if (!b) return 1;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += ms / 1000, t.tv_nsec += (long)(ms % 1000) * 1000000;
    if (t.tv_nsec >= 1000000000) t.tv_sec++, t.tv_nsec -= 1000000000;
    pthread_mutex_lock(&b->m);
    while (!b->done && pthread_cond_timedwait(&b->c, &b->m, &t) == 0) {}
    const int d = b->done;
    pthread_mutex_unlock(&b->m);
    return d;
}

#endif
