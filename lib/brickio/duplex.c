/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Full duplex on one USB interface: see duplex.h. */
#define _GNU_SOURCE
#include "duplex.h"

#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "dxlog.h"

/* the input's buffer, in periods: how long the app can be late before the input overruns (21 ms at 64 frames) */
#define IN_PERIODS 16

/* ---------------------------------------------------------------- libasound, loaded at run time */
typedef struct snd_pcm snd_pcm_t;
typedef struct snd_hw snd_pcm_hw_params_t;
typedef struct snd_sw snd_pcm_sw_params_t;
typedef unsigned long uframes;
typedef long sframes;
enum { ST_PLAYBACK = 0, ST_CAPTURE = 1, ACCESS_RW_INTERLEAVED = 3 };
enum { FORMAT_S16_LE = 2, FORMAT_S24_LE = 6, FORMAT_S32_LE = 10, FORMAT_FLOAT_LE = 14, FORMAT_S24_3LE = 32 };

static struct {
    void *lib;
    int (*open)(snd_pcm_t **, const char *, int, int);
    int (*close)(snd_pcm_t *);
    int (*hw_malloc)(snd_pcm_hw_params_t **);
    void (*hw_free)(snd_pcm_hw_params_t *);
    int (*hw_any)(snd_pcm_t *, snd_pcm_hw_params_t *);
    int (*hw_access)(snd_pcm_t *, snd_pcm_hw_params_t *, int);
    int (*hw_format)(snd_pcm_t *, snd_pcm_hw_params_t *, int);
    int (*hw_channels)(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned);
    int (*hw_resample)(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned);
    int (*hw_rate)(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned *, int *);
    int (*hw_period)(snd_pcm_t *, snd_pcm_hw_params_t *, uframes *, int *);
    int (*hw_buffer)(snd_pcm_t *, snd_pcm_hw_params_t *, uframes *);
    int (*hw_periods)(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned *, int *);
    int (*hw_apply)(snd_pcm_t *, snd_pcm_hw_params_t *);
    int (*hw_get_period)(const snd_pcm_hw_params_t *, uframes *, int *);
    int (*hw_get_buffer)(const snd_pcm_hw_params_t *, uframes *);
    int (*sw_malloc)(snd_pcm_sw_params_t **);
    void (*sw_free)(snd_pcm_sw_params_t *);
    int (*sw_current)(snd_pcm_t *, snd_pcm_sw_params_t *);
    int (*sw_start)(snd_pcm_t *, snd_pcm_sw_params_t *, uframes);
    int (*sw_avail)(snd_pcm_t *, snd_pcm_sw_params_t *, uframes);
    int (*sw_apply)(snd_pcm_t *, snd_pcm_sw_params_t *);
    int (*sw_boundary)(const snd_pcm_sw_params_t *, uframes *);
    int (*sw_stop)(snd_pcm_t *, snd_pcm_sw_params_t *, uframes);
    int (*sw_silence_thr)(snd_pcm_t *, snd_pcm_sw_params_t *, uframes);
    int (*sw_silence)(snd_pcm_t *, snd_pcm_sw_params_t *, uframes);
    int (*prepare)(snd_pcm_t *);
    int (*start)(snd_pcm_t *);
    int (*drop)(snd_pcm_t *);
    int (*link)(snd_pcm_t *, snd_pcm_t *);
    int (*unlink)(snd_pcm_t *);
    sframes (*readi)(snd_pcm_t *, void *, uframes);
    sframes (*writei)(snd_pcm_t *, const void *, uframes);
    sframes (*avail)(snd_pcm_t *);
    int (*delay)(snd_pcm_t *, sframes *);
    sframes (*forward)(snd_pcm_t *, uframes);
    int (*wait)(snd_pcm_t *, int);
    const char *(*strerror)(int);
} A;

static int load(char *err, int n)
{
    if (A.lib) return 0;
    void *l = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!l) { snprintf(err, (size_t)n, "no libasound (%s)", dlerror()); return -1; }
#define SYM(f, name) if (!(*(void **)&A.f = dlsym(l, name))) { snprintf(err, (size_t)n, "libasound lacks %s", name); dlclose(l); return -1; }
    SYM(open, "snd_pcm_open") SYM(close, "snd_pcm_close")
    SYM(hw_malloc, "snd_pcm_hw_params_malloc") SYM(hw_free, "snd_pcm_hw_params_free") SYM(hw_any, "snd_pcm_hw_params_any")
    SYM(hw_access, "snd_pcm_hw_params_set_access") SYM(hw_format, "snd_pcm_hw_params_set_format")
    SYM(hw_channels, "snd_pcm_hw_params_set_channels") SYM(hw_resample, "snd_pcm_hw_params_set_rate_resample")
    SYM(hw_rate, "snd_pcm_hw_params_set_rate_near") SYM(hw_period, "snd_pcm_hw_params_set_period_size_near")
    SYM(hw_buffer, "snd_pcm_hw_params_set_buffer_size_near") SYM(hw_apply, "snd_pcm_hw_params")
    SYM(hw_periods, "snd_pcm_hw_params_set_periods_near")
    SYM(hw_get_period, "snd_pcm_hw_params_get_period_size") SYM(hw_get_buffer, "snd_pcm_hw_params_get_buffer_size")
    SYM(sw_malloc, "snd_pcm_sw_params_malloc") SYM(sw_free, "snd_pcm_sw_params_free") SYM(sw_current, "snd_pcm_sw_params_current")
    SYM(sw_start, "snd_pcm_sw_params_set_start_threshold") SYM(sw_avail, "snd_pcm_sw_params_set_avail_min")
    SYM(sw_apply, "snd_pcm_sw_params")
    SYM(sw_boundary, "snd_pcm_sw_params_get_boundary") SYM(sw_stop, "snd_pcm_sw_params_set_stop_threshold")
    SYM(sw_silence_thr, "snd_pcm_sw_params_set_silence_threshold") SYM(sw_silence, "snd_pcm_sw_params_set_silence_size")
    SYM(prepare, "snd_pcm_prepare") SYM(start, "snd_pcm_start") SYM(drop, "snd_pcm_drop")
    SYM(link, "snd_pcm_link") SYM(unlink, "snd_pcm_unlink")
    SYM(readi, "snd_pcm_readi") SYM(writei, "snd_pcm_writei") SYM(strerror, "snd_strerror")
    SYM(avail, "snd_pcm_avail") SYM(delay, "snd_pcm_delay") SYM(forward, "snd_pcm_forward") SYM(wait, "snd_pcm_wait")
#undef SYM
    A.lib = l;
    return 0;
}

/* ---------------------------------------------------------------- the streams */
static DxConfig cfg;
static snd_pcm_t *cap, *play;
static int frames, periods, linked;
static float *cbuf, *pbuf, *silence;
static pthread_t thr;
static int thr_on;
static atomic_int run, alive;
static atomic_uint xruns, done;
static atomic_int out_held = -1, in_held = -1; /* frames waiting in each direction, the driver's included */
static uframes out_size;                     /* the output's buffer as the interface gave it */
static int ride;                             /* the output runs on through a late moment (ride_wanted) */
static atomic_uint rides, ride_worst;        /* ... how often it has, and the most it was behind by, in frames */
static int prime_on;                         /* after a start: the output kept fed until the input comes */
static int native_on, resampling;            /* hw: in the interface's format; ALSA converting the rate */
static char devname[96], devname_in[96];

/* the step that failed last, for the log ("buffer", "start"...) */
static const char *step;

/* a fresh configuration space: access, format, channels and the rate (rs: ALSA may convert it). *rate in:
 * what is wanted, out: what was set (the interface's nearest, with rs 0) */
static int hw_base(snd_pcm_t *p, int ch, int native, int rs, unsigned *rate, int *fmt, snd_pcm_hw_params_t **out)
{
    static const int NATIVE[] = {FORMAT_S32_LE, FORMAT_S24_3LE, FORMAT_S24_LE, FORMAT_S16_LE};
    snd_pcm_hw_params_t *hw = NULL;
    int e, dir = 0;
    step = "memory";
    if ((e = A.hw_malloc(&hw)) < 0) return e;
    step = "access";
    if ((e = A.hw_any(p, hw)) < 0 || (e = A.hw_access(p, hw, ACCESS_RW_INTERLEAVED)) < 0) goto fail;
    step = "format";
    if (native) {
        e = -EINVAL;
        for (unsigned i = 0; i < sizeof NATIVE / sizeof NATIVE[0] && e < 0; i++)
            if ((e = A.hw_format(p, hw, NATIVE[i])) == 0) *fmt = NATIVE[i];
        if (e < 0) goto fail;
    } else if ((e = A.hw_format(p, hw, FORMAT_FLOAT_LE)) < 0) goto fail;
    else *fmt = FORMAT_FLOAT_LE;
    step = "channels";
    if ((e = A.hw_channels(p, hw, (unsigned)ch)) < 0) goto fail;
    step = "rate";
    if ((e = A.hw_resample(p, hw, (unsigned)rs)) < 0 || (e = A.hw_rate(p, hw, rate, &dir)) < 0) goto fail;
    *out = hw;
    return 0;
fail:
    A.hw_free(hw);
    return e;
}

static unsigned gcd_u(unsigned a, unsigned b)
{
    while (b) { unsigned t = a % b; a = b, b = t; }
    return a;
}

/* converting the rate: a period that is whole frames on both sides (44100 on a 48000 Hz interface: 147
 * frames are exactly 160 there), the least of them at or above the one asked for. Otherwise the interface's
 * period is rounded (128 frames: 139.3, made 140) and the two sides tick at different rates: the app falls
 * a little behind every period, and ALSA's plug may refuse the period outright (EINVAL) */
uframes dx_whole_period(uframes want, unsigned app_rate, unsigned hw_rate)
{
    if (!app_rate || !hw_rate || app_rate == hw_rate) return want;
    unsigned unit = app_rate / gcd_u(app_rate, hw_rate);
    if (unit > 1024) return want; /* no whole period near: as asked */
    uframes k = (want + unit - 1) / unit;
    return (k ? k : 1) * unit;
}

/* one direction: the format (float through plughw; native: the interface's own integer format on hw:),
 * the interface's channels, the rate, the period. The rate exactly if the interface runs it; if not, and
 * resampling is allowed (plughw only), ALSA's rate plugin converts it here, on the direct path, rather
 * than the app falling back to two streams (which convert it with the same plugin, and add a cushion),
 * with a whole period each side (dx_whole_period). The buffer: mult periods (the output's kept to what it
 * queues, the input's roomier: it costs no latency, each period is read the moment it is in); an interface
 * that won't take that buffer size is asked for the number of periods instead. run_on (the output): it isn't
 * stopped when it runs dry, and plays silence until it's written again (ride_out). *fmt: what was set;
 * *resampled: 1 if converting; on failure err says which direction, which step and why */
static int setup(snd_pcm_t *p, int ch, unsigned want_rate, int native, int allow_resample, int *fmt, int *resampled, uframes *period,
                 unsigned mult, uframes *got_buffer, int run_on, char *err, int n, const char *what)
{
    snd_pcm_hw_params_t *hw = NULL;
    snd_pcm_sw_params_t *sw = NULL;
    unsigned hw_rate = want_rate, rate;
    int dir = 0, e = 0;
    *resampled = 0;
    if ((e = hw_base(p, ch, native, 0, &hw_rate, fmt, &hw)) < 0) goto fail;
    rate = hw_rate;
    if (rate != want_rate && allow_resample && !native) {
        A.hw_free(hw), hw = NULL;
        rate = want_rate;
        if ((e = hw_base(p, ch, native, 1, &rate, fmt, &hw)) < 0) goto fail;
        *resampled = rate == want_rate;
    }
    if (rate != want_rate) { snprintf(err, (size_t)n, "%s: the interface runs %u Hz, not %u", what, hw_rate, want_rate); A.hw_free(hw); return -1; }
    const uframes ask = *resampled ? dx_whole_period(*period, want_rate, hw_rate) : *period;
    for (int pass = 0;; pass++) { /* 0: the buffer's size; 1: the number of periods */
        uframes pr = ask, buf = ask * mult;
        unsigned np = mult;
        dir = 0;
        step = "period";
        e = A.hw_period(p, hw, &pr, &dir);
        if (e >= 0) step = pass ? "periods" : "buffer", e = pass ? A.hw_periods(p, hw, &np, &dir) : A.hw_buffer(p, hw, &buf);
        if (e >= 0) step = "hw params", e = A.hw_apply(p, hw);
        if (e >= 0) break;
        if (pass) goto fail;
        /* the space as it was before the refusal, and the other way */
        A.hw_free(hw), hw = NULL;
        unsigned r2 = *resampled ? want_rate : hw_rate;
        if ((e = hw_base(p, ch, native, *resampled, &r2, fmt, &hw)) < 0) goto fail;
    }
    A.hw_get_period(hw, period, &dir);
    if (got_buffer) A.hw_get_buffer(hw, got_buffer);
    A.hw_free(hw), hw = NULL;
    step = "sw params";
    if ((e = A.sw_malloc(&sw)) < 0 || (e = A.sw_current(p, sw)) < 0) goto fail;
    A.sw_start(p, sw, (uframes)1 << 30); /* never by itself: dx starts both together */
    A.sw_avail(p, sw, *period);
    if (run_on && !*resampled) {
        uframes end = 0; /* a stop threshold of the whole pointer range: never; what's been played is made silence */
        if ((e = A.sw_boundary(sw, &end)) < 0 || (e = A.sw_stop(p, sw, end)) < 0 || (e = A.sw_silence_thr(p, sw, 0)) < 0 ||
            (e = A.sw_silence(p, sw, end)) < 0) goto fail;
    }
    if ((e = A.sw_apply(p, sw)) < 0) goto fail;
    A.sw_free(sw);
    return 0;
fail:
    snprintf(err, (size_t)n, "%s: %s: %s", what, step, A.strerror(e));
    if (hw) A.hw_free(hw);
    if (sw) A.sw_free(sw);
    return -1;
}

/* ---------------------------------------------------------------- native: the interface's own format
 * On hw: (no plug layer) the samples are converted here, float to and from the interface's integers */
static int fmt_in, fmt_out;         /* FORMAT_* each way */
static void *craw, *praw;           /* native: the samples as the interface has them */

static int bytes_of(int fmt) { return fmt == FORMAT_S16_LE ? 2 : fmt == FORMAT_S24_3LE ? 3 : 4; }

/* Each format its own loop (the switch once a buffer, not once a sample), and rounding inline: lrintf is a
 * library call on the Brick (math-errno), once for every sample of every channel */
static void to_float(const void *src, int fmt, float *dst, size_t n)
{
    const uint8_t *b = src;
    switch (fmt) {
    case FORMAT_S16_LE:
        for (size_t i = 0; i < n; i++) dst[i] = (float)(int16_t)(b[2 * i] | b[2 * i + 1] << 8) * (1.f / 32768.f);
        break;
    case FORMAT_S24_3LE:
    case FORMAT_S24_LE: {
        const size_t st = fmt == FORMAT_S24_3LE ? 3 : 4;
        for (size_t i = 0; i < n; i++, b += st)
            dst[i] = (float)((int32_t)((uint32_t)b[0] << 8 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 24) >> 8) * (1.f / 8388608.f);
    } break;
    default:
        for (size_t i = 0; i < n; i++, b += 4) {
            int32_t v;
            memcpy(&v, b, 4); /* (little-endian, as the Brick) */
            dst[i] = (float)v * (1.f / 2147483648.f);
        }
        break;
    }
}

/* the same full scale both ways (2^15, 2^23, 2^31), +1 clipped a step short; a NaN is -1 */
static inline float clip1(float x) { return !(x > -1.f) ? -1.f : x > 1.f ? 1.f : x; }
static inline int32_t round_i(float y) { return (int32_t)(y + (y < 0 ? -0.5f : 0.5f)); }

static void from_float(const float *src, int fmt, void *dst, size_t n)
{
    uint8_t *b = dst;
    switch (fmt) {
    case FORMAT_S16_LE:
        for (size_t i = 0; i < n; i++, b += 2) {
            int32_t v = round_i(clip1(src[i]) * 32768.f);
            if (v > 32767) v = 32767;
            b[0] = (uint8_t)v, b[1] = (uint8_t)(v >> 8);
        }
        break;
    case FORMAT_S24_3LE:
    case FORMAT_S24_LE: {
        const int four = fmt == FORMAT_S24_LE;
        for (size_t i = 0; i < n; i++, b += 3 + four) {
            int32_t v = round_i(clip1(src[i]) * 8388608.f);
            if (v > 8388607) v = 8388607;
            b[0] = (uint8_t)v, b[1] = (uint8_t)(v >> 8), b[2] = (uint8_t)(v >> 16);
            if (four) b[3] = (uint8_t)(v < 0 ? 0xff : 0);
        }
    } break;
    default:
        for (size_t i = 0; i < n; i++, b += 4) {
            float y = clip1(src[i]) * 2147483648.f; /* (exact: a power of two) */
            int32_t v = y >= 2147483648.f ? INT32_MAX : round_i(y);
            memcpy(b, &v, 4);
        }
        break;
    }
}

/* The output taken faster than the input comes, by an app that is on time: an interface that asks for more than it
 * sends (the 1010music bluebox: 20 to 100 frames a second more, seconds at a time) takes what the output holds, a
 * frame here and there, until there is nothing left. Nothing is waiting to be caught up with, so riding it out
 * left a hole in every period, and a restart only puts back what is taken again. So what the output holds before
 * each write is watched: its least over 8 periods below a quarter of a period, and every two periods are played one
 * frame longer (stretch) until it's half a period again, what a start leaves
 * (prime). The newer driver takes what is written into its own transfers at once, up to all of them (4 to 6 ms at 96
 * frames), so its buffer is empty before most writes and that is no danger: there it's the time until the sound
 * ends, transfers included, that is kept above 2.5 ms (and brought to 3.5). Gone all at once, it's put back in one go, in silence: a gap of that length, once.
 * An app that is late has the input it hasn't read yet to come: that is counted in, so lateness alone adds nothing
 * (it would be latency, for good). Some is there after most reads anyway, by where the packets fall (a period of 64
 * from packets of 48: none, 16 or 32), and the output holds that much less then, on time or not: the most there was
 * over the last 8 periods is left out. A whole period waiting is an app catching up, not the packets' doing.
 * A quarter of a period is less than one USB transfer at 64 frames: the built-in driver takes up to 1 ms at once, and
 * when the drift brought that from just after the write to just before it, the output was dry in one step (an
 * MCHStreamer, five minutes in). So where the least has been seen to fall by a quarter of a period from the most it
 * was, 1 ms is kept, and a quarter of a period more is put back (0.9.9). One that holds steady is left as it is, low
 * or not: that would be latency for nothing.
 * With an input only: without one, the output's own pace is the loop's */
#define LEAST_N 8
static int least_n, spare_n, topping;
static sframes least, spare, spare_now; /* the hold's least; the input there after a read on time, at most, and this window's */
static float *sbuf;                   /* a period and a frame */
static float *last2;                  /* the last two frames before it */
static int half, longer;              /* the first of two is played, the second to come; this period: the first (1), the second (2) */
static int queued;                     /* the driver's transfers count as held: the newer one's low-latency playback (queue_counts) */
static int low, enough;                /* lengthen below the one, until the other */
static int tlow, tenough;              /* ... on one that has been seen to take more than it sends */
static int taker;
static sframes most;                   /* the most the hold's least has been, over 8 periods */
static atomic_uint added;             /* frames put in, all told */
static void hold_reset(void)
{
    const int rate = cfg.rate ? (int)cfg.rate : 48000;
    low = queued ? rate / 400 : frames / 4, enough = queued ? rate * 7 / 2000 : frames / 2;
    /* (a write needs room for the period: never more than half of what's left beside it) */
    const int room = (periods - 1) * frames;
    tlow = rate / 1000 < room / 2 ? rate / 1000 : room / 2, tenough = tlow + frames / 4;
    if (queued || tlow < low) tlow = low;
    if (queued || tenough < enough) tenough = enough;
    least_n = 0, spare_n = 0, topping = 0, half = 0, spare = 0, taker = 0, most = 0;
}

/* the output's hold before this write (left), with the input waiting (more): what the hold comes to, 0 or less when it's
 * drained. topping is whether to play periods longer */
static sframes hold_watch(sframes left, sframes more)
{
    const sframes held = left, was = spare;
    if (more < frames) { /* (for the periods after these: a late one isn't measured by itself) */
        if (!spare_n || more > spare_now) spare_now = more;
        if (++spare_n >= LEAST_N) spare = spare_now, spare_n = 0;
    }
    if (left < 0) least_n = 0;
    if (more - was >= frames) return left > 0 ? left : 1; /* a period waiting and more: catching up, judged after it */
    left += more > was ? more - was : 0;
    if (!least_n || left < least) least = left;
    if (left < tlow && most - left >= frames / 4) taker = 1;
    if (left < (taker ? tlow : low)) topping = 1; /* (at once: it can go in a few periods) */
    if (held >= 0 && ++least_n >= LEAST_N) {
        if (least >= (taker ? tenough : enough)) topping = 0;
        if (least > most) most = least;
        least_n = 0;
    }
    return left;
}

/* two periods of n frames as 2n + 1, a little slower all through (a half of a percent at 96: 9 cents), so nothing of
 * the periods is heard in it: the first (half 0) as n frames, the second (1) as n + 1. On a curve through the
 * samples; before: the two frames before in, and those after its end carried on in a line */
static void stretch(const float *in, const float *before, float *out, int n, int ch, int second)
{
    for (int j = 0; j < n + second; j++) {
        const long at = (long)(j + (second ? n : 0)) * 2 * n; /* (in 1 / (2n + 1) of a frame) */
        const int i = (int)(at / (2 * n + 1)) - (second ? n : 0);
        const float t = (float)(at % (2 * n + 1)) / (float)(2 * n + 1);
        for (int k = 0; k < ch; k++) {
#define AT(x) ((x) < 0 ? before[((x) + 2) * ch + k] : in[(x) * ch + k])
            const float a = i > -2 ? AT(i - 1) : AT(i), b = AT(i), c = i + 1 < n ? AT(i + 1) : 2.f * b - a, d = i + 2 < n ? AT(i + 2) : 2.f * c - b;
#undef AT
            out[j * ch + k] = b + 0.5f * t * (c - a + t * (2.f * a - 5.f * b + 4.f * c - d + t * (3.f * (b - c) + d - a)));
        }
    }
}

/* both from the top: the output's buffer filled with silence, then both started together.
 *
 * With an input, prime() then keeps the output full until the input's first period comes in: a USB
 * interface's input can take longer than the output's buffer to start (the 1010music bluebox: tens of
 * ms), and before, the output ran dry waiting for it, which restarted both, which ran dry again: an
 * endless string of restarts. The output starts full, as it always did (starting it lower, to save a
 * period, left a full-speed interface's driver short at 128 frames and made it worse). */
static int restart(void)
{
    int e;
    if (cap && linked) A.drop(cap);
    else {
        if (cap) A.drop(cap);
        A.drop(play);
    }
    step = "prepare";
    if ((e = A.prepare(play)) < 0 || (cap && (e = A.prepare(cap)) < 0)) return e;
    step = "fill";
    for (int k = 0; k < periods; k++)
        if ((e = (int)A.writei(play, silence, (uframes)frames)) < 0) return e;
    prime_on = cap != NULL, hold_reset();
    step = "start";
    if (cap && linked) return A.start(cap);
    if ((e = A.start(play)) < 0) return e;
    return cap ? A.start(cap) : 0;
}

static uint64_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/* until the input's first period is in: the output kept from running dry, a quarter period of
 * silence each time it falls below half a period. Only then: a start whose input comes in time runs
 * exactly as before (each quarter added is a quarter period more latency, for good: both directions
 * run on one clock). 0 once the input is in, <0 an error (an xrun: restart, as is a second with no
 * input at all) */
static int prime(void)
{
    const sframes want = frames / 2, step = frames >= 64 ? frames / 4 : frames;
    const uint64_t t0 = mono_ms();
    for (;;) {
        sframes ca = A.avail(cap);
        if (ca < 0) return (int)ca;
        if (ca >= frames) return 0;
        sframes pa = A.avail(play);
        if (pa < 0) return (int)pa;
        if (pa >= step && (sframes)out_size - pa < want) {
            sframes w = A.writei(play, silence, (uframes)step);
            if (w < 0) return (int)w;
            continue;
        }
        if (!atomic_load_explicit(&run, memory_order_relaxed)) return -EINTR; /* dx_stop */
        if (mono_ms() - t0 > 1000) return -EPIPE;
        A.wait(cap, 1);
    }
}

/* a reading folded into the average: an eighth of the way (the first as it is; -1: none yet) */
static int held_avg(int was, int now) { return was < 0 ? now : was + (now - was + (now > was ? 4 : -4)) / 8; }

static int gone(int e) { return e == -ENODEV || e == -EBADFD || e == -EIO || e == -ENOENT; }

/* a period ready on p (to read, or room to write), waited for a tenth of a second at a time: a stop is seen
 * within that, never behind a read or a write the interface has stopped answering (ALSA's own wait is ten
 * seconds, which held the app's main thread in dx_stop as long). 0 ready; -EINTR stopping; -EIO nothing in
 * two seconds (the interface stopped: as if gone); <0 ALSA's error (an xrun: restart) */
static int ready(snd_pcm_t *p)
{
    for (int waited = 0;; waited += 100) {
        if (!atomic_load_explicit(&run, memory_order_relaxed)) return -EINTR;
        int r = A.wait(p, 100);
        if (r > 0) return 0;
        if (r < 0) return r;
        if (waited >= 2000) return -EIO;
    }
}

/* The app late: the output has played all it had. Stopping there and starting both again (restart) turned a
 * moment of a few milliseconds into a gap of 55 to 80 on a bluebox, most of it the interface's streams being
 * stopped and started. With ride the output runs on, in silence, and so does the input: the periods that
 * waited are read and written at once, those whose time has passed are lost, and both directions are then
 * where they were (the same latency: neither lost its place). Called before each write; each time it happens
 * is counted once, as a missed period. 0: write it; 1: the whole period's time has gone by, and its place in
 * the output is passed over (written, it would be a place that's played next: old sound, once more); -EPIPE
 * the restart after all: a quarter of a second and still behind */
static int late;
static uint64_t late_at;
static sframes held_was; /* what was held before the last write */

static int ride_out(void)
{
    const sframes pa = A.avail(play);
    longer = 0;
    if (pa < 0) return (int)pa;
    const sframes behind = pa - (sframes)out_size;
    dl_left(-behind);
    sframes hold = 1;
    if (cap) {
        const sframes ca = A.avail(cap);
        if (ca < 0) return (int)ca;
        sframes d = -behind;
        if (queued && behind <= 0 && A.delay(play, &d) < 0) d = -behind;
        const int wrong = queued && behind > 0 && ca < frames && held_was >= low; /* (gone, with that much held: it isn't held) */
        if (wrong) queued = 0, hold_reset();
        held_was = d;
        hold = hold_watch(d, ca), longer = half ? 2 : topping, half = longer == 1;
        if (wrong) hold = 0;
    }
    if (behind <= 0) { late = 0; return 0; }
    if (!late) {
        late = 1, late_at = mono_ms();
        atomic_fetch_add(&xruns, 1), atomic_fetch_add(&rides, 1);
        dl_moment(0);
    }
    if ((unsigned)behind > atomic_load_explicit(&ride_worst, memory_order_relaxed)) atomic_store(&ride_worst, (unsigned)behind);
    if (mono_ms() - late_at > 250) return -EPIPE;
    if (hold <= 0) { /* on time, and behind: what's gone passed over, and half a period of silence before this one */
        sframes f = A.forward(play, (uframes)behind);
        if (f >= 0) f = A.writei(play, silence, (uframes)(frames / 2));
        if (f < 0) return (int)f;
        atomic_fetch_add_explicit(&added, (unsigned)behind + (unsigned)frames / 2, memory_order_relaxed);
        late = 0, longer = 0, half = 0, least_n = 0, topping = 0;
        return 0;
    }
    longer = 0, half = 0;
    if (behind < frames) return 0;
    const sframes f = A.forward(play, (uframes)frames);
    return f < 0 ? (int)f : f == frames;
}

static void *loop(void *arg)
{
    (void)arg;
    if (cfg.on_thread) cfg.on_thread();
    unsigned n = 0;
    while (atomic_load_explicit(&run, memory_order_relaxed)) {
        int got = 0, e = 0;
        if (prime_on) {
            prime_on = 0;
            e = prime();
            if (e == -EINTR || e == -EAGAIN) prime_on = 1; /* again, unless stopping */
        }
        dl_wait();
        /* a whole period in (playback only: none; the output's own pace times the loop) */
        const size_t in_fb = (size_t)cfg.ch_in * (size_t)bytes_of(fmt_in), out_fb = (size_t)cfg.ch_out * (size_t)bytes_of(fmt_out);
        while (!e && cap && got < frames) {
            if ((e = ready(cap)) < 0) break;
            if (!got) dl_woke(dl.on ? A.avail(cap) : 0);
            void *at = native_on ? (void *)((uint8_t *)craw + (size_t)got * in_fb) : (void *)(cbuf + (size_t)got * (size_t)cfg.ch_in);
            sframes r = A.readi(cap, at, (uframes)(frames - got));
            if (r < 0) { e = (int)r; break; }
            got += (int)r;
        }
        if (!e) {
            if (!cap) dl_woke(frames);
            dl_work();
            if (native_on && cap) to_float(craw, fmt_in, cbuf, (size_t)frames * (size_t)cfg.ch_in);
            cfg.period(cbuf, pbuf, frames, cfg.ud);
            int put = 0, all = frames;
            const float *from = pbuf;
            dl_worked();
            longer = 0;
            if (ride && (e = ride_out()) > 0) e = 0, put = all;
            if (longer) {
                stretch(pbuf, last2, sbuf, frames, cfg.ch_out, longer - 1), from = sbuf;
                if (longer == 2) all++, atomic_fetch_add_explicit(&added, 1, memory_order_relaxed);
            }
            memcpy(last2, pbuf + (size_t)(frames - 2) * (size_t)cfg.ch_out, 2 * sizeof(float) * (size_t)cfg.ch_out);
            if (native_on && put < all) from_float(from, fmt_out, praw, (size_t)all * (size_t)cfg.ch_out);
            while (!e && put < all) {
                if ((e = ready(play)) < 0) break;
                const void *at = native_on ? (const void *)((const uint8_t *)praw + (size_t)put * out_fb) : (const void *)(from + (size_t)put * (size_t)cfg.ch_out);
                sframes w = A.writei(play, at, (uframes)(all - put));
                if (w < 0) { e = (int)w; break; }
                put += (int)w;
            }
        }
        if (e == -EINTR || e == -EAGAIN) continue;
        if (e) {
            if (gone(e) || !atomic_load(&run)) break;
            dl_moment(1), dl_broke();
            if (!late) atomic_fetch_add(&xruns, 1); /* -EPIPE / -ESTRPIPE: a period missed */
            late = 0;
            if (restart() < 0) break;
            continue;
        }
        dl_wrote();
        atomic_fetch_add_explicit(&done, 1, memory_order_relaxed);
        if ((n++ & 63) == 0) { /* now and then: what each direction holds, averaged (USB's packets move each
                                * reading by up to a millisecond; the latency it gives shouldn't move with them) */
            sframes d;
            if (A.delay(play, &d) == 0) atomic_store_explicit(&out_held, held_avg(atomic_load_explicit(&out_held, memory_order_relaxed), (int)d), memory_order_relaxed);
            if (cap && A.delay(cap, &d) == 0) atomic_store_explicit(&in_held, held_avg(atomic_load_explicit(&in_held, memory_order_relaxed), (int)d), memory_order_relaxed);
        }
    }
    atomic_store(&alive, 0);
    return NULL;
}

static void close_streams(void)
{
    if (cap && linked) A.unlink(cap);
    if (cap) A.close(cap), cap = NULL;
    if (play) A.close(play), play = NULL;
    linked = 0;
}

static void close_all(void)
{
    close_streams();
    free(cbuf), free(pbuf), free(sbuf), free(last2), free(silence), free(craw), free(praw);
    cbuf = pbuf = sbuf = last2 = silence = NULL, craw = praw = NULL;
}

/* both streams opened and set up on dev; 0, or -1 with the streams closed and err set */
static int open_streams(const char *dev, const char *dev_in, int native, unsigned rate, uframes *pp, uframes *cp, char *err, int n)
{
    int e;
    if ((e = A.open(&play, dev, ST_PLAYBACK, 0)) < 0) { snprintf(err, (size_t)n, "output: open: %s", A.strerror(e)); play = NULL; return -1; }
    if (cfg.ch_in > 0 && (e = A.open(&cap, dev_in, ST_CAPTURE, 0)) < 0) {
        snprintf(err, (size_t)n, "input: open: %s", A.strerror(e));
        cap = NULL, close_streams();
        return -1;
    }
    int rs_out = 0, rs_in = 0;
    out_size = 0, fmt_in = fmt_out = FORMAT_FLOAT_LE;
    if (setup(play, cfg.ch_out, rate, native, cfg.resample, &fmt_out, &rs_out, pp, (unsigned)periods, &out_size, ride, err, n, "output") < 0 ||
        (cap && setup(cap, cfg.ch_in, rate, native, cfg.resample, &fmt_in, &rs_in, cp, IN_PERIODS, NULL, 0, err, n, "input") < 0)) {
        close_streams();
        return -1;
    }
    resampling = rs_out || rs_in;
    if (rs_out) ride = 0;
    return 0;
}

/* whether the card is on the newer driver; -1 not known */
static int on_newer(const char *card)
{
    char p[128], l[256];
    snprintf(p, sizeof p, "/proc/asound/%s", card); /* -> cardN */
    ssize_t k = readlink(p, l, sizeof l - 1);
    if (k <= 0) return -1;
    l[k] = 0;
    snprintf(p, sizeof p, "/sys/class/sound/%.32s/device/driver", l);
    if ((k = readlink(p, l, sizeof l - 1)) <= 0) return -1;
    l[k] = 0;
    const char *d = strrchr(l, '/');
    return strcmp(d ? d + 1 : l, "snd-usb-audio-bk") == 0;
}

/* whether the output may run on through a late moment. On the built-in driver and ALSA's own devices, yes. The
 * newer driver has to know of it (its ride_out parameter, brickio 0.9.3): an older one still loaded would
 * leave its low-latency playback for it, ~6 ms more. Not with ALSA converting the rate: its pointers are
 * the converter's, not the interface's */
static int ride_wanted(const DxConfig *c)
{
    if (c->stop_dry) return 0;
    if (!strncmp(c->card, "pcm:", 4)) return 1;
    const int newer = on_newer(c->card);
    return newer == 0 || (newer > 0 && access("/sys/module/snd_usb_audio_bk/parameters/ride_out", F_OK) == 0);
}

/* whether what the driver has taken from the output's buffer is still to be heard, and enough by itself: the newer
 * driver's low-latency playback, which waits for the next write when its buffer is empty. The built-in one sends
 * the buffer whatever is in it. (Low latency can be off for one interface: seen when it runs dry, ride_out) */
static int queue_counts(const DxConfig *c)
{
    if (!strncmp(c->card, "pcm:", 4)) return getenv("DX_QUEUED") != NULL; /* (the tests' stand-in) */
    if (on_newer(c->card) != 1) return 0;
    FILE *f = fopen("/sys/module/snd_usb_audio_bk/parameters/lowlatency", "r");
    const int on = f && fgetc(f) == 'Y';
    if (f) fclose(f);
    return on;
}

/* a card whose native way (hw:) got as far as starting and failed there: not tried again on it in this
 * process (the bluebox refuses it every time, "start: Broken pipe", and each try opens and starts the
 * interface once more, on the newer driver's least-travelled path) */
static char hw_refused[48];
static int way_on;    /* DX_WAY_* running */
static int start_failed; /* attempt(): the failure came at the start (prepare, fill, start), not in the setup */

/* one way of running both: native (hw:) or plughw, the two streams linked (one start) or not. 0, or -1
 * with everything closed and err saying what failed */
static int attempt(const DxConfig *c, int native, int want_link, unsigned rate, char *err, int n)
{
    const size_t dn = sizeof devname;
    if (!strncmp(c->card, "pcm:", 4)) snprintf(devname, dn, "%s", c->card + 4), snprintf(devname_in, dn, "%s", c->card + 4); /* (tests: any PCM, e.g. "pcm:null") */
    else {
        snprintf(devname, dn, "%s:CARD=%s,DEV=%d", native ? "hw" : "plughw", c->card, c->dev_out > 0 ? c->dev_out : 0);
        snprintf(devname_in, dn, "%s:CARD=%s,DEV=%d", native ? "hw" : "plughw", c->card, c->dev_in > 0 ? c->dev_in : 0);
    }
    uframes pp = (uframes)c->frames, cp = (uframes)c->frames;
    native_on = native, start_failed = 0;
    if (open_streams(devname, devname_in, native, rate, &pp, &cp, err, n) < 0) { native_on = 0; return -1; }
    if (!cap) cp = pp;
    if (pp != cp) { snprintf(err, (size_t)n, "the periods differ (output %lu, input %lu)", pp, cp); close_all(); native_on = 0; return -1; }
    frames = (int)pp;
    if (!out_size) out_size = pp * (uframes)periods;
    cbuf = calloc((size_t)frames * (size_t)(c->ch_in > 0 ? c->ch_in : 1), sizeof(float));
    pbuf = calloc((size_t)frames * (size_t)c->ch_out, sizeof(float));
    sbuf = calloc((size_t)(frames + 1) * (size_t)c->ch_out, sizeof(float));
    last2 = calloc((size_t)2 * (size_t)c->ch_out, sizeof(float));
    silence = calloc((size_t)frames * (size_t)c->ch_out, 4); /* (zero in every format; 4 bytes a sample at most) */
    if (native) {
        craw = calloc((size_t)frames * (size_t)(c->ch_in > 0 ? c->ch_in : 1), 4);
        praw = calloc((size_t)(frames + 1) * (size_t)c->ch_out, 4);
    }
    if (!cbuf || !pbuf || !sbuf || !last2 || !silence || (native && (!craw || !praw))) { snprintf(err, (size_t)n, "out of memory"); close_all(); native_on = 0; return -1; }
    linked = want_link && cap && A.link(cap, play) == 0;
    atomic_store(&xruns, 0), atomic_store(&done, 0), atomic_store(&out_held, -1), atomic_store(&in_held, -1);
    atomic_store(&rides, 0), atomic_store(&ride_worst, 0), atomic_store(&added, 0), late = 0, held_was = 0;
    int e = restart();
    if (e < 0) {
        snprintf(err, (size_t)n, "%s: %s", step, A.strerror(e));
        start_failed = 1;
        close_all(), native_on = 0;
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- full-speed interfaces
 * A USB 1.1 (full-speed) interface moves its sound in one packet a millisecond (48 frames at 48 kHz). A
 * period shorter than that (32 frames: 0.67 ms) is less than one packet: the driver can't end each period
 * on its own packet, and the 1010music bluebox at 32 frames stopped the sound and froze the Brick as it
 * opened. So on such an interface the period is at least a packet: 64 frames at 44.1 / 48 kHz, 128 at 96 */
int dx_full_speed_in(const char *cards, const char *card)
{
    if (!cards || !card || !*card) return 0;
    const size_t cl = strlen(card);
    for (const char *l = cards; l && *l;) {
        const char *b = strchr(l, '['), *eol = strchr(l, '\n');
        if (b && (!eol || b < eol) && !strncmp(b + 1, card, cl)) {
            const char *q = b + 1 + cl;
            while (*q == ' ') q++;
            if (*q == ']' && eol) { /* the next line: "... at usb-..., full speed" */
                const char *n2 = strchr(eol + 1, '\n');
                size_t len = n2 ? (size_t)(n2 - eol - 1) : strlen(eol + 1);
                char line[256];
                snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), eol + 1);
                return strstr(line, "full speed") != NULL || strstr(line, "low speed") != NULL;
            }
        }
        l = eol ? eol + 1 : NULL;
    }
    return 0;
}

static int full_speed(const char *card)
{
    char buf[8192];
    FILE *f = fopen("/proc/asound/cards", "r");
    if (!f) return 0;
    size_t r = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[r] = 0;
    return dx_full_speed_in(buf, card);
}

int dx_packet_frames(unsigned rate)
{
    unsigned need = (rate + 999) / 1000, p = 1;
    while (p < need) p <<= 1;
    return (int)p;
}

int dx_start(const DxConfig *c, char *err, int n)
{
    dx_stop();
    if (load(err, n) < 0) return -1;
    cfg = *c;
    periods = c->periods >= 3 ? 3 : 2;
    unsigned rate = c->rate > 0 ? (unsigned)c->rate : 48000u;
    ride = ride_wanted(c), queued = ride && queue_counts(c);
    const int real = strncmp(c->card, "pcm:", 4) != 0;
    if (real && !c->any_period && full_speed(c->card) && cfg.frames < dx_packet_frames(rate)) {
        if (cfg.log) cfg.log("AUDIO", "DUPLEX: %s is a full-speed USB interface (a packet a millisecond): %d frames a period, not %d",
                             c->card, dx_packet_frames(rate), cfg.frames);
        cfg.frames = dx_packet_frames(rate);
    }
    /* the least latency first: native (hw:, the interface's own format, no plug layer), then plughw; each
     * linked (both started at once, on the interface's one clock), then not (some interfaces won't start a
     * linked pair: the 1010music bluebox's input starts tens of ms after its output). The first that starts
     * is kept, and what the others said goes to the log */
    static const struct { int native, link, way; } ways[] = {{1, 1, DX_WAY_HW_LINKED}, {0, 1, DX_WAY_PLUG_LINKED}, {0, 0, DX_WAY_PLUG}, {1, 0, DX_WAY_HW}};
    const unsigned nways = c->way ? 4 : 3; /* hw: not linked only when asked for */
    char why[400] = "";
    size_t wl = 0;
    int ok = 0;
    const int skip_hw = real && !c->way && *hw_refused && !strcmp(hw_refused, c->card);
    if (c->native && skip_hw && cfg.log) cfg.log("AUDIO", "DUPLEX: hw: not tried on %s again (it wouldn't start earlier)", c->card);
    for (unsigned k = c->way || (c->native && !skip_hw) ? 0 : 1; k < nways && !ok; k++) {
        char e1[200] = "";
        if (c->way && ways[k].way != c->way) continue; /* only the one asked for, native or not */
        if (attempt(&cfg, ways[k].native, ways[k].link, rate, e1, sizeof e1) == 0) { ok = 1, way_on = ways[k].way; break; }
        if (real && ways[k].native && start_failed) snprintf(hw_refused, sizeof hw_refused, "%s", c->card);
        if (wl < sizeof why)
            wl += (size_t)snprintf(why + wl, sizeof why - wl, "%s%s%s: %s", wl ? "; " : "", ways[k].native ? "hw" : "plughw",
                                   ways[k].link ? "" : " not linked", e1);
    }
    if (!ok) { snprintf(err, (size_t)n, "%s", *why ? why : "no such way"); return -1; }
    if (*why && cfg.log) cfg.log("AUDIO", "DUPLEX: before this way, %s", why);
    if (cfg.late_log && *cfg.late_log) {
        char what[260];
        snprintf(what, sizeof what, "%s, %d queued out, %s", devname, periods, ride ? "a late moment ridden out" : "a late moment restarts both");
        if (dl_begin(cfg.late_log, c->card, what, frames, (int)rate) == 0) { if (cfg.log) cfg.log("AUDIO", "late moments: written to %s", cfg.late_log); }
        else if (cfg.log) cfg.log("AUDIO", "late moments: couldn't write %s", cfg.late_log);
    }
    atomic_store(&run, 1), atomic_store(&alive, 1);
    if (pthread_create(&thr, NULL, loop, NULL) == 0) thr_on = 1;
    else {
        atomic_store(&run, 0), atomic_store(&alive, 0);
        snprintf(err, (size_t)n, "no thread");
        dl_end(NULL, 0);
        close_all();
        return -1;
    }
    char dev[200];
    if (cap && strcmp(devname, devname_in)) snprintf(dev, sizeof dev, "%s (in: %s)", devname, devname_in);
    else snprintf(dev, sizeof dev, "%s", devname);
    if (cfg.log)
    {
        if (cap)
            cfg.log("AUDIO", "DUPLEX on %s: %u Hz%s, %d frames a period, %d queued out, %s%s; round trip ~%.1f ms + the interface", dev, rate,
                    resampling ? " (converted by ALSA: the interface can't run it)" : "", frames, periods, linked ? "linked (one start)" : "not linked",
                    native_on ? ", the interface's own format" : "", (double)frames * (1 + periods) * 1000.0 / rate);
        else
            cfg.log("AUDIO", "PLAYBACK on %s: %u Hz%s, %d frames a period, %d queued%s; out in ~%.1f ms + the interface", dev, rate,
                    resampling ? " (converted by ALSA: the interface can't run it)" : "", frames, periods, native_on ? ", the interface's own format" : "",
                    (double)frames * periods * 1000.0 / rate);
    }
    return 0;
}

void dx_stop(void)
{
    if (!cap && !play) return;
    /* the thread sees run 0 within a tenth of a second (ready(): it never waits longer than that at once) */
    atomic_store(&run, 0);
    if (thr_on) pthread_join(thr, NULL), thr_on = 0;
    atomic_store(&alive, 0);
    char sum[200];
    dl_end(sum, sizeof sum);
    if (*sum && cfg.log) cfg.log("AUDIO", "late moments: %s", sum);
    close_all();
}

void dx_mark(const char *step) { dl_step(step); }
void dx_waited(int tid, const void *at) { dl_holder(tid, at); }

int dx_alive(void) { return atomic_load(&alive); }
int dx_native(void) { return native_on; }
int dx_resampling(void) { return resampling; }
int dx_frames(void) { return frames; }
int dx_linked(void) { return linked; }
int dx_way(void) { return way_on; }
const char *dx_way_name(int way)
{
    switch (way) {
    case DX_WAY_HW_LINKED: return "hw: linked";
    case DX_WAY_PLUG_LINKED: return "plughw linked";
    case DX_WAY_PLUG: return "plughw";
    case DX_WAY_HW: return "hw:";
    default: return "auto";
    }
}
unsigned dx_xruns(void) { return atomic_load(&xruns); }
int dx_rides_out(void) { return ride; }
unsigned dx_rides(unsigned *worst)
{
    if (worst) *worst = atomic_load(&ride_worst);
    return atomic_load(&rides);
}
unsigned dx_added(void) { return atomic_load_explicit(&added, memory_order_relaxed); }
unsigned dx_periods_done(void) { return atomic_load_explicit(&done, memory_order_relaxed); }
int dx_held(int *out, int *in)
{
    int o = atomic_load_explicit(&out_held, memory_order_relaxed), i = atomic_load_explicit(&in_held, memory_order_relaxed);
    if (out) *out = o;
    if (in) *in = i;
    return o >= 0;
}
