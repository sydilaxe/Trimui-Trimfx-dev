/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "spectra.h"

#include <stddef.h>

#include "dsp.h"

#define N SPECTRA_LATE
#define HOP (N / 4)
#define BINS (N / 2)

struct Spectra {
    float cs[N / 2], sn[N / 2];         /* half a turn, for the transform */
    unsigned short rev[N];              /* its order */
    float win[N];                       /* Hann, going in and coming out */
    float oct[BINS];                    /* each band's place in octaves */
    /* what sounds, from here on (spectra_clear) */
    float in[2][N], out[2][N];
    int pos;                            /* 0 .. HOP: samples into this hop */
    float lev[2][BINS];                 /* each band's level now */
    float ur[2][BINS], ui[2][BINS];     /* its phase, as a unit vector */
    float ar[2][BINS], ai[2][BINS];     /* how far that turns in a hop, as last heard */
    float pr[2][BINS], pi[2][BINS];     /* the sound's own phase in the frame before */
    float re[N], im[N];
    Rng rng;
};

Spectra *spectra_new(void)
{
    Spectra *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    int bits = 0;
    while ((1 << bits) < N) bits++;
    for (int i = 0; i < N; i++) {
        int r = 0;
        for (int b = 0; b < bits; b++) r |= (i >> b & 1) << (bits - 1 - b);
        s->rev[i] = (unsigned short)r;
        s->win[i] = 0.5f - 0.5f * cosf(TFX_2PI * (float)i / N);
    }
    for (int i = 0; i < N / 2; i++) s->cs[i] = cosf(TFX_2PI * (float)i / N), s->sn[i] = -sinf(TFX_2PI * (float)i / N);
    for (int k = 1; k < BINS; k++) s->oct[k] = log2f((float)k);
    spectra_clear(s);
    return s;
}

void spectra_free(Spectra *s) { free(s); }

void spectra_clear(Spectra *s)
{
    memset(s->in, 0, sizeof *s - offsetof(Spectra, in));
    for (int c = 0; c < 2; c++)
        for (int k = 0; k < BINS; k++) s->ur[c][k] = s->ar[c][k] = s->pr[c][k] = 1.f;
    s->rng.s = 0x5bec7a11u;
}

/* in place, radix 2 */
static void fft(Spectra *s)
{
    float *re = s->re, *im = s->im;
    for (int i = 0; i < N; i++) {
        int j = s->rev[i];
        if (i >= j) continue;
        float t = re[i]; re[i] = re[j], re[j] = t;
        t = im[i]; im[i] = im[j], im[j] = t;
    }
    for (int half = 1, step = N / 2; half < N; half <<= 1, step >>= 1)
        for (int k = 0; k < half; k++) {
            float c = s->cs[k * step], w = s->sn[k * step];
            for (int p = k; p < N; p += 2 * half) {
                int q = p + half;
                float xr = re[q] * c - im[q] * w, xi = re[q] * w + im[q] * c;
                re[q] = re[p] - xr, im[q] = im[p] - xi;
                re[p] += xr, im[p] += xi;
            }
        }
}

/* one side's bands: xr, xi in, what they become out */
static void bands(Spectra *s, const SpectraSet *set, int c, float *xr, float *xi)
{
    float *lev = s->lev[c], *ur = s->ur[c], *ui = s->ui[c], *ar = s->ar[c], *ai = s->ai[c], *pr = s->pr[c], *pi = s->pi[c];
    const float hop_s = (float)HOP / TFX_SR;
    float fall = set->blur > 0.005f ? 1.f - expf(-hop_s / expmap(set->blur, 0.02f, 5.f)) : 1.f, rise = 1.f - 0.9f * set->blur;
    float skip = set->scatter * 0.95f;
    for (int k = 1; k < BINS; k++) {
        float m = sqrtf(xr[k] * xr[k] + xi[k] * xi[k]) + 1e-12f, nr = xr[k] / m, ni = xi[k] / m;
        float v = lev[k];
        if (skip <= 0.f || rng_uni(&s->rng) >= skip) v += (m - v) * (m > v ? rise : fall);
        else v += (0.f - v) * fall * 0.25f;
        v = v < 1e-9f ? 1e-9f : v;
        lev[k] = v;
        /* the phase: the sound's own while it is there; where a band outlasts it, on at the pitch it had */
        float w = m < v ? m / v : 1.f;
        w *= w;
        if (w > 0.8f) ar[k] = nr * pr[k] + ni * pi[k], ai[k] = ni * pr[k] - nr * pi[k];
        pr[k] = nr, pi[k] = ni;
        float gr = ur[k] * ar[k] - ui[k] * ai[k], gi = ur[k] * ai[k] + ui[k] * ar[k];
        gr += (nr - gr) * w, gi += (ni - gi) * w;
        float g = gr * gr + gi * gi;
        if (g > 1e-6f) g = 1.f / sqrtf(g), ur[k] = gr * g, ui[k] = gi * g;
        else ur[k] = nr, ui[k] = ni;
    }
    /* THIN: a band against the ones round it (eight either way): a tone stands out, noise doesn't */
    float thin = fabsf(set->thin), sum = 0.f;
    for (int k = 1; k < 9; k++) sum += lev[k];
    /* RIPPLE: a raised cosine along the octaves, narrower with SHARP */
    float depth = set->ripple, off = -set->phase + (c ? 0.5f * set->stereo : 0.f), sharp = set->sharp * 0.85f;
    float up = (1.f + depth * (0.5f + sharp)) * (1.f + 0.4f * thin); /* (what is cut away, made up for in part) */
    for (int k = 1; k < BINS; k++) {
        if (k + 8 < BINS) sum += lev[k + 8];
        if (k - 9 >= 1) sum -= lev[k - 9];
        float g = up;
        if (thin > 0.01f) {
            float x = lev[k] * 17.f / (sum * 1.6f + 1e-9f);
            x *= x, x *= x;
            g *= 1.f - thin + thin * (set->thin > 0.f ? x : 1.f) / (1.f + x);
        }
        if (depth > 0.001f) {
            float y = 0.5f + 0.5f * lfo_sin(s->oct[k] * set->bands + off);
            y = y > sharp ? (y - sharp) / (1.f - sharp) : 0.f;
            g *= 1.f - depth + depth * y;
        }
        g *= lev[k];
        xr[k] = ur[k] * g, xi[k] = ui[k] * g;
    }
}

static void frame(Spectra *s, const SpectraSet *set)
{
    for (int i = 0; i < N; i++) s->re[i] = s->in[0][i] * s->win[i], s->im[i] = s->in[1][i] * s->win[i];
    fft(s);
    /* the two sides out of the one transform */
    float lr[BINS], li[BINS], rr[BINS], ri[BINS];
    for (int k = 1; k < BINS; k++) {
        int m = N - k;
        lr[k] = 0.5f * (s->re[k] + s->re[m]), li[k] = 0.5f * (s->im[k] - s->im[m]);
        rr[k] = 0.5f * (s->im[k] + s->im[m]), ri[k] = 0.5f * (s->re[m] - s->re[k]);
    }
    bands(s, set, 0, lr, li);
    bands(s, set, 1, rr, ri);
    /* and back into it: the way back is the same transform with the imaginary part turned over */
    s->re[0] = s->im[0] = s->re[BINS] = s->im[BINS] = 0.f;
    for (int k = 1; k < BINS; k++) {
        int m = N - k;
        s->re[k] = lr[k] - ri[k], s->im[k] = -(li[k] + rr[k]);
        s->re[m] = lr[k] + ri[k], s->im[m] = -(rr[k] - li[k]);
    }
    fft(s);
    const float g = 1.f / (1.5f * N); /* the transform's, and the windows' four overlaps */
    for (int c = 0; c < 2; c++) {
        memmove(s->out[c], s->out[c] + HOP, sizeof(float) * (N - HOP));
        memset(s->out[c] + N - HOP, 0, sizeof(float) * HOP);
        memmove(s->in[c], s->in[c] + HOP, sizeof(float) * (N - HOP));
    }
    for (int i = 0; i < N; i++) s->out[0][i] += s->re[i] * s->win[i] * g, s->out[1][i] -= s->im[i] * s->win[i] * g;
}

void spectra_run(Spectra *s, const SpectraSet *set, float *l, float *r, int n)
{
    for (int i = 0; i < n; i++) {
        s->in[0][N - HOP + s->pos] = l[i], s->in[1][N - HOP + s->pos] = r[i];
        l[i] = s->out[0][s->pos], r[i] = s->out[1][s->pos];
        if (++s->pos == HOP) frame(s, set), s->pos = 0;
    }
}
