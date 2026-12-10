/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A beat position for the musical clock to follow: see mcbeat.h. */
#include "mcbeat.h"

#include <stdatomic.h>

static _Atomic double pos, trim = 1.0;
static _Atomic float bpm = 120.f, lat_s = 0.02f;
static atomic_int playing, bpm_new;

static float h_bpm(void) { return atomic_load(&bpm); }
static void h_set_bpm(float b)
{
    atomic_store(&bpm, b);
    atomic_store(&bpm_new, 1);
}
static double h_position(void) { return atomic_load(&pos); }
static void h_set_position(double s) { atomic_store(&pos, s); }
static void h_set_rate(double r) { atomic_store(&trim, r); }
static int h_playing(void) { return atomic_load(&playing); }
static void h_set_playing(int on)
{
    /* the clock's START: the downbeat is heard a latency after it, so the position starts that far on */
    if (on && !atomic_load(&playing)) atomic_store(&pos, atomic_load(&lat_s) * atomic_load(&bpm) / 15.0);
    if (!on) atomic_store(&trim, 1.0);
    atomic_store(&playing, on != 0);
}
static const ClockHost host = {h_bpm, h_set_bpm, h_position, h_set_position, h_set_rate, h_playing, h_set_playing};

void mcb_init(float b, float latency_s)
{
    atomic_store(&bpm, b > 0.f ? b : 120.f);
    atomic_store(&lat_s, latency_s < 0.f ? 0.f : latency_s);
    atomic_store(&pos, 0.0), atomic_store(&trim, 1.0);
    atomic_store(&playing, 0), atomic_store(&bpm_new, 0);
}

const ClockHost *mcb_host(void) { return &host; }
void mcb_set_bpm(float b) { if (b > 0.f) atomic_store(&bpm, b); }
float mcb_bpm(void) { return atomic_load(&bpm); }
void mcb_set_latency(float s) { atomic_store(&lat_s, s < 0.f ? 0.f : s); }

int mcb_bpm_from_clock(float *b)
{
    if (!atomic_exchange(&bpm_new, 0)) return 0;
    if (b) *b = atomic_load(&bpm);
    return 1;
}

int mcb_running(void) { return atomic_load(&playing) && mclock_following(); }

double mcb_block(int frames, int rate)
{
    if (!mcb_running() || rate <= 0) return -1.0;
    double step = (double)frames / rate * atomic_load(&bpm) / 15.0 * atomic_load(&trim);
    double was = atomic_load(&pos);
    /* a jump from the MIDI thread between the load and the store: take that one, and step from it */
    while (!atomic_compare_exchange_weak(&pos, &was, was + step)) {}
    return was;
}
