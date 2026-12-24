/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "motion.h"

#include <stdio.h>
#include "dsp.h"

const char *const SHAPE_NAME[NSHAPE] = {"SINE", "TRIANGLE", "RISE", "FALL", "SQUARE", "RANDOM", "DRIFT", "PATTERN", "FOLLOW INPUT"};
static const float FREE_HZ[NRATE - (NSYNC - 1)] = {0.05f, 0.1f, 0.2f, 0.5f, 1.f, 2.f, 4.f, 8.f};

/* ---------------------------------------------------------------- targets */
Target target_of(int i)
{
    if (i <= 0) return (Target){-1, 0, 0.f};
    if (i == 1) return (Target){TGT_MORPH, 0, 0.f};
    if (i == 2) return (Target){TGT_LOOP, 0, 0.f};
    i -= 3;
    return (Target){i / (1 + NPARAM), i % (1 + NPARAM) - 1, 0.f};
}
int index_of(Target t)
{
    if (t.mod < 0) return 0;
    if (t.mod >= TGT_MORPH) return t.mod == TGT_LOOP ? 2 : 1;
    return 3 + t.mod * (1 + NPARAM) + t.param + 1;
}
int target_ok(Target t) { return t.mod >= -1 && t.mod <= TGT_LOOP && t.param >= -1 && t.param < NPARAM; }
float *target_ptr(Patch *p, Target t)
{
    if (t.mod == TGT_LOOP) return &p->loop;
    if (t.mod < 0 || t.mod >= NMOD) return NULL;
    ModState *m = &p->m[t.mod];
    return t.param < 0 ? &m->mix : &m->p[m->algo][t.param];
}

/* ---------------------------------------------------------------- the modulators */
void motion_default(Motion m[NMOTION])
{
    for (int k = 0; k < NMOTION; k++) {
        m[k] = (Motion){SH_SINE, 2, 1u + (unsigned)k, {{-1, 0, 0.5f}, {-1, 0, 0.5f}}};
    }
}

void rate_name(const Motion *m, char *o, int n)
{
    if (m->shape == SH_FOLLOW) snprintf(o, (size_t)n, "%.0f ms", 1000.f * 0.03f * powf(2.f, 0.5f * (float)m->rate));
    else if (m->rate < NSYNC - 1) snprintf(o, (size_t)n, "%s", sync_name(((float)m->rate + 1.5f) / NSYNC));
    else snprintf(o, (size_t)n, "%g Hz", FREE_HZ[m->rate - (NSYNC - 1)]);
}

/* the same number for the same seed and step, always: -1..1 */
static float rnd(unsigned seed, unsigned step)
{
    unsigned h = (seed * 0x9e3779b1u) ^ (step * 0x85ebca77u);
    h = (h ^ (h >> 15)) * 0x2c1b3c6du;
    h = (h ^ (h >> 12)) * 0x297a2d39u;
    h ^= h >> 15;
    return (float)(h >> 8) * (2.f / 16777215.f) - 1.f;
}

float motion_shape(const Motion *m, double pos)
{
    double fl = floor(pos);
    float x = (float)(pos - fl);
    unsigned n = (unsigned)(long long)fl;
    switch (m->shape) {
    case SH_SINE: return sinf(6.2831853f * x);
    case SH_TRIANGLE: return x < 0.25f ? 4.f * x : x < 0.75f ? 2.f - 4.f * x : 4.f * x - 4.f;
    case SH_RISE: return 2.f * x - 1.f;
    case SH_FALL: return 1.f - 2.f * x;
    case SH_SQUARE: return x < 0.5f ? 1.f : -1.f;
    case SH_RANDOM: return rnd(m->seed, n);
    case SH_DRIFT: {
        float a = rnd(m->seed, n), b = rnd(m->seed, n + 1u);
        return a + (b - a) * (0.5f - 0.5f * cosf(3.1415927f * x));
    }
    case SH_PATTERN: return rnd(m->seed, (unsigned)(x * 8.f) & 7u);
    default: return 0.f;
    }
}

void motion_step(MotionState *st, const Sound *s, const float *in, int ch, int n)
{
    float bpm = s->a.bpm > 1.f ? s->a.bpm : 120.f, dt = (float)n / TFX_SR, pk = -1.f;
    /* the steps of a square or a random one are rounded off over a few ms */
    float slew = 1.f - expf(-dt / 0.004f);
    for (int k = 0; k < NMOTION; k++) {
        const Motion *m = &s->mo[k];
        float v;
        if (m->shape == SH_FOLLOW) {
            if (pk < 0.f) {
                pk = 0.f;
                if (in)
                    for (int i = 0; i < n * ch; i++) pk = fmaxf(pk, fabsf(in[i]));
            }
            float rel = 0.03f * powf(2.f, 0.5f * (float)m->rate);
            st->env[k] = pk > st->env[k] ? pk : pk + (st->env[k] - pk) * expf(-dt / rel);
            v = clampf(1.f + 20.f * log10f(st->env[k] + 1e-6f) / 48.f, 0.f, 1.f); /* -48 dB .. full scale */
        } else {
            int synced = m->rate < NSYNC - 1;
            if (synced && s->a.pos16 >= 0.0) st->pos[k] = s->a.pos16 / (4.0 * SYNC_BEATS[m->rate + 1]);
            else st->pos[k] += dt * (synced ? bpm / 60.f / SYNC_BEATS[m->rate + 1] : FREE_HZ[m->rate - (NSYNC - 1)]);
            v = motion_shape(m, st->pos[k]);
        }
        st->out[k] += (v - st->out[k]) * slew;
    }
}

/* ---------------------------------------------------------------- the patch to play */
static float mixf(float a, float b, float t) { return a + (b - a) * t; }

static void morph(Patch *o, const Patch *b, float t)
{
    if (t <= 0.f) return;
    int half = t >= 0.5f;
    for (int m = 0; m < NMOD; m++) {
        ModState *x = &o->m[m];
        const ModState *y = &b->m[m];
        x->mix = mixf(x->mix, y->mix, t);
        if (x->algo == y->algo)
            for (int k = 0; k < NPARAM; k++) x->p[x->algo][k] = mixf(x->p[x->algo][k], y->p[y->algo][k], t);
        else if (half) {
            x->algo = y->algo;
            memcpy(x->p[y->algo], y->p[y->algo], sizeof x->p[0]);
        }
        if (half) x->bypass = y->bypass;
    }
    o->in_db = mixf(o->in_db, b->in_db, t);
    o->out_db = mixf(o->out_db, b->out_db, t);
    o->dry = mixf(o->dry, b->dry, t);
    o->loop = mixf(o->loop, b->loop, t);
    if (half) o->order = b->order, o->route = b->route;
}

float motion_render(Patch *out, const Sound *s, const float v[NMOTION])
{
    float mph = s->morph;
    *out = s->a;
    for (int k = 0; k < NMOTION; k++)
        for (int j = 0; j < 2; j++)
            if (s->mo[k].to[j].mod == TGT_MORPH) mph += v[k] * s->mo[k].to[j].depth;
    mph = s->has_b ? clampf(mph, 0.f, 1.f) : 0.f;
    if (s->has_b) morph(out, &s->b, mph);
    for (int k = 0; k < NMOTION; k++)
        for (int j = 0; j < 2; j++) {
            float *p = target_ptr(out, s->mo[k].to[j]);
            if (p) *p = clampf(*p + v[k] * s->mo[k].to[j].depth, 0.f, 1.f);
        }
    return mph;
}
