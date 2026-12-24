/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "engine.h"

#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "modules.h"

#define TONE_LAT 64 /* >= tone_latency() */
#define LOOP_LEN (2 * MOD_BLOCK) /* what goes round is MOD_BLOCK samples late, whatever the block */
#define PARAM_STEP 32 /* frames: how often the modules see the gliding parameters move */

typedef struct {
    int cur;            /* the algorithm running */
    float env;          /* its level: dips to 0 to change algorithm */
    float act;          /* 1 active .. 0 bypassed */
    float gate;         /* DELAY / REVERB: their input, 1 open .. 0 closed (trails) */
    float mix;
    float ps[NPARAM];   /* the running algorithm's parameters, glided */
    float pk, lpk;      /* the output's peak: for the meters, for the log */
    int clearing;       /* the new algorithm is being made ready off the audio thread */
    float fz;           /* DELAY / REVERB: their input under FREEZE, 1 open .. 0 closed */
    int fz_on;          /* the module told to freeze: only once its input has faded out */
    float held[NPARAM]; /* the raw values the module is given: a stepped choice waits here for a dip */
    int held_for;       /* the algorithm held[] belongs to, + 1 */
    float dip;          /* the wet's level around a stepped choice: 1 .. 0 */
    float inr;          /* the input into a new algorithm, 0 .. 1: its memory starts empty, so the sound
                         * going in fades in too (else its first echo starts on a hard edge: a click) */
} Slot;

/* a way through the engine, from an input pair to an output pair: the whole chain (lane 0), or under
 * PER EFFECT one module's own (lane m for module m). MASTER's IN, OUT and DRY and the safety limiter are
 * each lane's own */
typedef struct {
    float in_g, out_g, dry;
    float xdry[2][TONE_LAT]; /* MASTER > DRY: the input, as late as the lane (TONE's look-ahead, where TONE is in it) */
    int xdw;
    float lim;          /* the safety limiter's gain */
    int fresh;          /* not run yet (or reset): its levels start where the patch has them */
} Lane;

struct Engine {
    Tone tone;
    Modu mo;
    Delay dl;
    Verb vb;
    Slot s[NMOD];
    float tdry[2][TONE_LAT];
    int tdw;
    Lane ln[NMOD + 1];  /* each module's own (when it has an input or an output of its own), and the main one */
    int split;          /* the block running is routed (engine_process_routed): ROUTE not used */
    int route;          /* the ROUTE running */
    /* LOOP: the effects' sound on its way back into TONE */
    float loop[2][LOOP_LEN], loop_g, loop_hp[2], loop_lp[2], loop_env;
    unsigned loop_w;
    int looping;
    float rdip;         /* the effects' level around a ROUTE change: 1 .. 0 */
    float in_pk[2], out_pk[2];
    float lane_in_pk[NMOD], lane_out_pk[NMOD];
    float lg_in, lg_pre, lg_lim_min; /* the log's (engine_levels) */
    unsigned lg_hits;
    int fresh;
    /* async: a helper thread makes a new algorithm ready (clears its delay memory, megabytes)
     * so the audio thread never does it inside one buffer */
    int async;
    pthread_t helper;
    sem_t wake;
    atomic_int job[NMOD];  /* the algorithm to make ready, + 1 (0: none) */
    atomic_int ready[NMOD];/* the algorithm made ready, + 1 (0: not yet) */
    atomic_int quit;
    unsigned audio_clears; /* algorithms made ready on the audio thread (after the first block): the tests check */
};

static const int ORDERS[NORDER][3] = {
    {M_MOD, M_DELAY, M_VERB}, {M_MOD, M_VERB, M_DELAY}, {M_DELAY, M_MOD, M_VERB},
    {M_DELAY, M_VERB, M_MOD}, {M_VERB, M_MOD, M_DELAY}, {M_VERB, M_DELAY, M_MOD},
};
/* the stepped choices that rebuild part of an algorithm (how many heads, voices, stages, which
 * pattern or mode): changed while sounding, the output jumps. The engine dips the wet for a few
 * ms and makes the change while it is silent. {module, algorithm, parameter, steps} */
static const struct { signed char m, a, k, n; } STEPPED[] = {
    {M_TONE, TN_SAMPLER, 8, 3},
    {M_MOD, MO_TRIPLE, 7, 5}, {M_MOD, MO_TRIPLE, 14, 3}, {M_MOD, MO_BARBER, 4, 4}, {M_MOD, MO_DRIFT, 2, 5},
    {M_MOD, MO_TIDE, 10, 2}, {M_MOD, MO_STRINGS, 9, 3},
    {M_DELAY, DL_RHYTHM, 2, 8}, {M_DELAY, DL_TAPE, 2, 7}, {M_DELAY, DL_STUTTER, 9, 4},
    {M_VERB, RV_CHAMBER, 7, 4}, {M_VERB, RV_SPACE, 6, 4}, {M_VERB, RV_BLOOM, 7, 2}, {M_VERB, RV_MIDIVERB, 0, 2},
    {M_VERB, RV_TEMPLE, 7, 8},
};
#define NSTEPPED (int)(sizeof STEPPED / sizeof STEPPED[0])

static const char *const ORDER_N[NORDER] = {"MOD>DLY>VERB", "MOD>VERB>DLY", "DLY>MOD>VERB",
                                            "DLY>VERB>MOD", "VERB>MOD>DLY", "VERB>DLY>MOD"};

const char *eng_route_name(int r) { return r == ROUTE_SEND ? "SEND" : "SERIES"; }

const char *eng_order_name(int o) { return ORDER_N[o < 0 || o >= NORDER ? 0 : o]; }
void eng_order(int o, int out[3])
{
    if (o < 0 || o >= NORDER) o = 0;
    memcpy(out, ORDERS[o], sizeof ORDERS[o]);
}

const ModInfo *eng_info(int m)
{
    static const ModInfo *const I[NMOD] = {&tone_info, &modu_info, &delay_info, &verb_info};
    return I[m < 0 || m >= NMOD ? 0 : m];
}

/* ------------------------------------------------------------------ patches */
void patch_default(Patch *p)
{
    memset(p, 0, sizeof *p);
    p->pos16 = -1.0;
    for (int m = 0; m < NMOD; m++) {
        const ModInfo *in = eng_info(m);
        for (int a = 0; a < in->nalgo; a++)
            for (int k = 0; k < NPARAM; k++) p->m[m].p[a][k] = in->pdef[a][k];
        p->m[m].mix = in->mixdef;
    }
    p->bpm = 100.f;
    p->dry = 0.f;
    p->route = ROUTE_SERIES;
}

/* (the presets run every module at unity: a module's LEVEL, with no dry) */
static void setp(Patch *p, int m, int algo, float mix, const float *v)
{
    p->m[m].algo = algo;
    p->m[m].mix = mix;
    if (v)
        for (int k = 0; k < NBOARD; k++) /* the presets set the board's eight; DEEP stays at its defaults */
            if (v[k] >= 0.f) p->m[m].p[algo][k] = v[k];
}

const char *patch_factory(Patch *p, int i)
{
    patch_default(p);
    switch (i) {
    case 0: /* the default chain, voiced for a dreamy send */
        setp(p, M_TONE, 0, 1.f, NULL);
        setp(p, M_MOD, 0, 1.f, NULL);
        setp(p, M_DELAY, 2, 1.f, NULL);
        setp(p, M_VERB, 0, 1.f, NULL);
        return "DREAM SEND";
    case 1:
        setp(p, M_TONE, 2, 1.f, (float[]){0.42f, 0.38f, 0.3f, -1, -1, -1, -1, 0.8f});
        setp(p, M_MOD, 1, 1.f, (float[]){0.6f, 0.75f, 0.55f, 0.8f, -1, -1, -1, -1});
        setp(p, M_DELAY, 0, 1.f, (float[]){0.62f, 0.6f, 0.85f, 0.65f, 0.65f, 0.6f, 0.4f, 0.6f});
        setp(p, M_VERB, 7, 1.f, (float[]){0.8f, 0.75f, 0.45f, 0.5f, 0.1f, 0.9f, 0.55f, 0.f});
        return "ASCENSION";
    case 2:
        setp(p, M_TONE, 3, 1.f, (float[]){0.35f, -1, 0.5f, 0.15f, -1, -1, -1, -1});
        setp(p, M_MOD, 0, 1.f, (float[]){0.2f, 0.42f, 0.66f, 0.75f, 0.2f, 0.55f, 0.95f, 0.75f});
        setp(p, M_DELAY, 1, 1.f, (float[]){0.7f, 0.5f, 0.5f, 0.3f, 0.25f, 0.9f, 0.3f, 0.5f});
        setp(p, M_VERB, 4, 1.f, NULL);
        p->bpm = 92.f;
        return "PS RITUAL";
    case 3:
        setp(p, M_TONE, 0, 1.f, (float[]){0.6f, 0.25f, 0.6f, 0.f, -1, 0.45f, -1, -1});
        setp(p, M_MOD, 3, 1.f, (float[]){0.65f, 0.25f, 1.f, 1.f, 0.8f, 0.3f, 0.55f, 0.6f});
        setp(p, M_DELAY, 3, 1.f, (float[]){0.68f, 0.7f, 0.95f, 0.5f, 0.4f, 0.6f, 0.45f, 0.7f});
        setp(p, M_VERB, 8, 1.f, NULL);
        return "DUST TAPE";
    case 4:
        setp(p, M_TONE, 2, 1.f, (float[]){0.5f, 0.62f, -1, -1, -1, -1, -1, -1});
        setp(p, M_MOD, 4, 1.f, NULL);
        setp(p, M_DELAY, 2, 1.f, (float[]){0.75f, 0.65f, 1.f, 0.6f, 0.4f, 0.45f, 0.5f, 0.55f});
        setp(p, M_VERB, 5, 1.f, (float[]){0.85f, 0.9f, 0.55f, -1, 0.15f, 0.4f, 0.6f, 1.f});
        return "BLOOM CATHEDRAL";
    case 5:
        setp(p, M_TONE, 1, 1.f, (float[]){-1, -1, 0.5f, 0.4f, -1, 0.55f, 0.3f, -1});
        setp(p, M_MOD, 2, 1.f, NULL);
        setp(p, M_DELAY, 1, 1.f, (float[]){0.5f, 0.55f, 0.85f, 0.65f, 0.3f, 0.8f, 0.2f, 0.f});
        setp(p, M_VERB, 3, 1.f, NULL);
        p->bpm = 120.f;
        return "STATION CHANT";
    case 6:
        setp(p, M_TONE, 0, 1.f, NULL);
        setp(p, M_MOD, 5, 1.f, NULL);
        setp(p, M_DELAY, 0, 1.f, (float[]){0.8f, 0.7f, 0.4f, 0.8f, 0.8f, 0.9f, 0.5f, 0.6f});
        setp(p, M_VERB, 2, 1.f, (float[]){0.85f, 0.9f, 0.5f, 0.6f, 0.f, 0.9f, 0.3f, 0.65f});
        return "FULL WET CLOUD";
    default:
        setp(p, M_TONE, 3, 1.f, (float[]){-1, -1, -1, 0.35f, -1, -1, -1, -1});
        setp(p, M_MOD, 1, 1.f, (float[]){0.45f, 0.8f, 0.3f, 1.f, 0.6f, 0.5f, 0.5f, 0.3f});
        setp(p, M_DELAY, 2, 1.f, (float[]){0.5f, 0.55f, 0.55f, 0.7f, 0.6f, 0.5f, 0.7f, 0.4f});
        setp(p, M_VERB, 9, 1.f, NULL);
        return "MIRROR WORLD";
    }
}

/* ------------------------------------------------------------------ engine */
Engine *engine_new(void)
{
    Engine *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    if (tone_init(&e->tone) || modu_init(&e->mo) || delay_init(&e->dl) || verb_init(&e->vb)) {
        engine_free(e);
        return NULL;
    }
    engine_reset(e);
    return e;
}

static void reset_module(Engine *e, int m, int algo);

static void *helper_main(void *arg)
{
    Engine *e = arg;
    while (1) {
        sem_wait(&e->wake);
        if (atomic_load(&e->quit)) break;
        for (int m = 0; m < NMOD; m++) {
            int j = atomic_exchange_explicit(&e->job[m], 0, memory_order_acq_rel);
            if (!j) continue;
            reset_module(e, m, j - 1);
            atomic_store_explicit(&e->ready[m], j, memory_order_release);
        }
    }
    return NULL;
}

unsigned engine_audio_clears(const Engine *e) { return e->audio_clears; }

int engine_set_async(Engine *e, int on)
{
    if (!on || e->async) return 0;
    if (sem_init(&e->wake, 0, 0) != 0) return -1;
    if (pthread_create(&e->helper, NULL, helper_main, e) != 0) { sem_destroy(&e->wake); return -1; }
    e->async = 1;
    return 0;
}

void engine_free(Engine *e)
{
    if (!e) return;
    if (e->async) {
        atomic_store(&e->quit, 1);
        sem_post(&e->wake);
        pthread_join(e->helper, NULL);
        sem_destroy(&e->wake);
    }
    tone_free(&e->tone);
    modu_free(&e->mo);
    delay_free(&e->dl);
    verb_free(&e->vb);
    free(e);
}

void engine_reset(Engine *e)
{
    tone_reset(&e->tone, 0);
    modu_reset(&e->mo, 0);
    delay_reset(&e->dl, 0);
    verb_reset(&e->vb, 0);
    memset(e->s, 0, sizeof e->s);
    memset(e->tdry, 0, sizeof e->tdry);
    memset(e->ln, 0, sizeof e->ln);
    e->loop_g = 0.f, e->looping = 0;
    for (int k = 0; k <= NMOD; k++) e->ln[k].lim = 1.f, e->ln[k].fresh = 1;
    e->lg_lim_min = 1.f;
    e->fresh = 1;
}

static void run_module(Engine *e, int m, int algo, float *l, float *r, const float *p, const float *raw, const Patch *pt, int n)
{
    switch (m) {
    case M_TONE: tone_process(&e->tone, algo, p, raw, pt, l, r, n); break;
    case M_MOD: modu_process(&e->mo, algo, p, raw, pt, l, r, n); break;
    case M_DELAY: delay_process(&e->dl, algo, p, raw, pt, l, r, n); break;
    default: verb_process(&e->vb, algo, p, raw, pt, l, r, n); break;
    }
}

static void reset_module(Engine *e, int m, int algo)
{
    switch (m) {
    case M_TONE: tone_reset(&e->tone, algo); break;
    case M_MOD: modu_reset(&e->mo, algo); break;
    case M_DELAY: delay_reset(&e->dl, algo); break;
    default: verb_reset(&e->vb, algo); break;
    }
}

/* one module over a block: its level (no dry: see ROUTE in engine.h), bypass, algorithm change */
static void slot_block(Engine *e, int m, const Patch *pt, float *l, float *r, int n)
{
    Slot *s = &e->s[m];
    const ModState *ms = &pt->m[m];
    int want = ms->algo;
    if (want < 0 || want >= eng_info(m)->nalgo) want = 0;
    const float *raw = ms->p[want];
    int trails = m == M_DELAY || m == M_VERB;
    float sr = (float)TFX_SR;

    if (e->fresh) {
        s->cur = want;
        s->env = 1.f;
        s->act = s->gate = ms->bypass ? 0.f : 1.f;
        s->mix = ms->mix;
        s->inr = 1.f;
        s->fz_on = m == M_DELAY ? pt->freeze_dly : m == M_VERB ? pt->freeze_verb : 0;
        s->fz = s->fz_on ? 0.f : 1.f;
        memcpy(s->ps, raw, sizeof s->ps);
        reset_module(e, m, want);
    }
    /* changing algorithm: fade out, start the new one clean, fade in (TONE dips by itself) */
    float env0 = s->env, env1;
    if (m == M_TONE && want < TN_CASSETTE && s->cur < TN_CASSETTE) {
        s->cur = want; /* between mastering chains SP-1 Master dips by itself */
        env1 = fminf(1.f, s->env + (float)n / (0.02f * sr));
    } else if (want != s->cur || s->clearing) {
        /* the old algorithm fades all the way out first; the change itself comes on the next block,
         * once it is silent (changing on the block that reaches 0 cut the fade's end off: a click) */
        env1 = fmaxf(0.f, s->env - (float)n / (0.012f * sr));
        if (env0 <= 0.f) {
            env1 = 0.f;
            if (!e->async) {
                reset_module(e, m, want);
                e->audio_clears++;
                s->cur = want;
                s->inr = 0.f;
                memcpy(s->ps, raw, sizeof s->ps);
            } else if (!s->clearing) {
                /* silent now: hand the clearing to the helper, skip the module until it's done */
                atomic_store_explicit(&e->ready[m], 0, memory_order_relaxed);
                atomic_store_explicit(&e->job[m], want + 1, memory_order_release);
                sem_post(&e->wake);
                s->clearing = want + 1;
            } else {
                int r = atomic_load_explicit(&e->ready[m], memory_order_acquire);
                if (r == s->clearing) {
                    s->cur = r - 1;
                    s->clearing = 0;
                    s->inr = 0.f;
                    memcpy(s->ps, ms->p[s->cur], sizeof s->ps);
                }
            }
        }
    } else
        env1 = fminf(1.f, s->env + (float)n / (0.02f * sr));
    s->env = env1;

    const float *rawc = ms->p[s->cur];
    float k = 1.f - expf(-(float)n / (0.025f * sr));
    /* the stepped choices: held until the wet has dipped out, then changed, then back in */
    if (s->held_for != s->cur + 1) memcpy(s->held, rawc, sizeof s->held), s->held_for = s->cur + 1, s->dip = 1.f;
    int restep = 0;
    float stepped[NPARAM] = {0};
    for (int j = 0; j < NSTEPPED; j++)
        if (STEPPED[j].m == m && STEPPED[j].a == s->cur) {
            stepped[(int)STEPPED[j].k] = 1.f;
            if (pstep(s->held[(int)STEPPED[j].k], STEPPED[j].n) != pstep(rawc[(int)STEPPED[j].k], STEPPED[j].n)) restep = 1;
        }
    float dip0 = s->dip, dip1 = restep ? fmaxf(0.f, dip0 - (float)n / (0.008f * sr)) : fminf(1.f, dip0 + (float)n / (0.008f * sr));
    for (int i = 0; i < NPARAM; i++)
        if (!stepped[i] || !restep || dip0 <= 0.f) s->held[i] = rawc[i]; /* (a pending step waits for silence) */
    s->dip = dip1;
    float mix0 = s->mix;
    s->mix += (ms->mix - s->mix) * k;
    float act0 = s->act, act1 = clampf(s->act + (ms->bypass ? -1.f : 1.f) * (float)n / (0.02f * sr), 0.f, 1.f);
    s->act = act1;
    float gate0 = s->gate, gate1 = clampf(s->gate + (ms->bypass ? -1.f : 1.f) * (float)n / (0.01f * sr), 0.f, 1.f);
    s->gate = gate1;

    /* fully bypassed and nothing ringing: TONE and MOD need not run at all */
    if (!trails && act0 == 0.f && act1 == 0.f && !s->clearing) {
        for (int i = 0; i < NPARAM; i++) s->ps[i] += (rawc[i] - s->ps[i]) * k;
        if (m == M_TONE) { /* the dry, still as late as when TONE runs: a jump in time is a click */
            int lat = tone_latency();
            for (int i = 0; i < n; i++) {
                e->tdry[0][e->tdw] = l[i]; e->tdry[1][e->tdw] = r[i];
                int rd = (e->tdw - lat + TONE_LAT) % TONE_LAT;
                l[i] = e->tdry[0][rd]; r[i] = e->tdry[1][rd];
                e->tdw = (e->tdw + 1) % TONE_LAT;
            }
        }
        return;
    }

    float wl[MOD_BLOCK], wr[MOD_BLOCK], dl[MOD_BLOCK], dr[MOD_BLOCK];
    if (m == M_TONE) {
        int lat = tone_latency();
        for (int i = 0; i < n; i++) {
            e->tdry[0][e->tdw] = l[i]; e->tdry[1][e->tdw] = r[i];
            int rd = (e->tdw - lat + TONE_LAT) % TONE_LAT;
            dl[i] = e->tdry[0][rd]; dr[i] = e->tdry[1][rd];
            e->tdw = (e->tdw + 1) % TONE_LAT;
        }
    } else {
        memcpy(dl, l, sizeof(float) * n);
        memcpy(dr, r, sizeof(float) * n);
    }
    memcpy(wl, l, sizeof(float) * n);
    memcpy(wr, r, sizeof(float) * n);
    /* FREEZE: the input fades out first, then the module holds what it has (closing it at once
     * left a hard edge in the memory it then held, and repeated); thawing opens it again gently */
    int fwant = m == M_DELAY ? pt->freeze_dly : m == M_VERB ? pt->freeze_verb : 0;
    float fz0 = s->fz, fz1 = fwant ? fmaxf(0.f, fz0 - (float)n / (0.01f * sr)) : fminf(1.f, fz0 + (float)n / (0.01f * sr));
    s->fz = fz1;
    s->fz_on = fwant && fz0 <= 0.f;
    Patch fq;
    if (trails && s->fz_on != fwant) {
        fq = *pt;
        if (m == M_DELAY) fq.freeze_dly = s->fz_on;
        else fq.freeze_verb = s->fz_on;
        pt = &fq;
    }
    float inr0 = s->inr, inr1 = s->clearing ? 0.f : fminf(1.f, s->inr + (float)n / (0.01f * sr));
    s->inr = inr1;
    if (trails || inr0 < 1.f)
        for (int i = 0; i < n; i++) {
            float t = (float)i / (float)n;
            float g = (trails ? (gate0 + (gate1 - gate0) * t) * (fz0 + (fz1 - fz0) * t) : 1.f) * (inr0 + (inr1 - inr0) * t);
            wl[i] *= g; wr[i] *= g;
        }
    if (s->clearing) { /* the new algorithm is still being made ready: its wet is silent (env 0) */
        for (int i = 0; i < NPARAM; i++) s->ps[i] += (rawc[i] - s->ps[i]) * k;
        memset(wl, 0, sizeof(float) * n);
        memset(wr, 0, sizeof(float) * n);
    } else
        /* in short steps, the parameters gliding between them: a knob or a stick moved across a
         * whole block at once steps a filter or a gain hard enough to be heard (zipper clicks) */
        for (int o = 0; o < n; o += PARAM_STEP) {
            int c = n - o < PARAM_STEP ? n - o : PARAM_STEP;
            float kc = 1.f - expf(-(float)c / (0.025f * sr));
            for (int i = 0; i < NPARAM; i++) s->ps[i] += (rawc[i] - s->ps[i]) * kc;
            run_module(e, m, s->cur, wl + o, wr + o, s->ps, s->held, pt, c);
        }

    float wg0 = mix_level(mix0), wg1 = mix_level(s->mix), pk = 0.f;
    /* SEND: MOD, DELAY and REVERB pass on what they hear and add their wet to it */
    int send = m != M_TONE && !e->split && e->route == ROUTE_SEND;
    for (int i = 0; i < n; i++) {
        float t = (float)i / (float)n;
        float wg = (wg0 + (wg1 - wg0) * t) * (env0 + (env1 - env0) * t) * (dip0 + (dip1 - dip0) * t);
        float a = act0 + (act1 - act0) * t;
        float ol, orr;
        if (send) {
            /* (DELAY / REVERB: their input is already closed when bypassed, and the tail rings on) */
            float w = trails ? wg : wg * a;
            ol = dl[i] + wl[i] * w;
            orr = dr[i] + wr[i] * w;
        } else if (trails) {
            /* bypassed: what it hears passes on, and the tail rings on */
            ol = dl[i] * (1.f - a) + wl[i] * wg;
            orr = dr[i] * (1.f - a) + wr[i] * wg;
        } else {
            ol = dl[i] + (wl[i] * wg - dl[i]) * a;
            orr = dr[i] + (wr[i] * wg - dr[i]) * a;
        }
        /* a guard against a module gone wrong: NaN or Inf out becomes silence */
        if (!sane(ol)) ol = 0.f;
        if (!sane(orr)) orr = 0.f;
        l[i] = ol; r[i] = orr;
        float q = fabsf(ol) > fabsf(orr) ? fabsf(ol) : fabsf(orr);
        if (q > pk) pk = q;
    }
    if (pk > s->pk) s->pk = pk;
    if (pk > s->lpk) s->lpk = pk;
}

/* how much of the signal from TONE passes MOD, DELAY and REVERB as if they were not there: 1 all
 * three bypassed .. 0 any one on */
static float chain_pass(const Engine *e)
{
    return (1.f - e->s[M_MOD].act) * (1.f - e->s[M_DELAY].act) * (1.f - e->s[M_VERB].act);
}

/* a lane's input: MASTER > IN on it, the meters. in: interleaved stereo, or NULL (silence) */
static void lane_in(Engine *e, Lane *L, const Patch *p, const float *in, float *il, float *ir, float *l, float *r, int n)
{
    float ing = db2lin(clampf(p->in_db, -24.f, 24.f)) * (1.f - p->cut);
    if (L->fresh) L->in_g = ing;
    float ig0 = L->in_g, k = 1.f - expf(-(float)n / (0.03f * TFX_SR));
    L->in_g += (ing - L->in_g) * k;
    for (int i = 0; i < n; i++) {
        float t = (float)i / (float)n, g = ig0 + (L->in_g - ig0) * t;
        il[i] = in ? in[2 * i] : 0.f; ir[i] = in ? in[2 * i + 1] : 0.f;
        l[i] = il[i] * g; r[i] = ir[i] * g;
        float a = fabsf(il[i]), b = fabsf(ir[i]);
        if (a > e->in_pk[0]) e->in_pk[0] = a;
        if (b > e->in_pk[1]) e->in_pk[1] = b;
        if (fmaxf(a, b) > e->lg_in) e->lg_in = fmaxf(a, b);
    }
}

/* a lane's output: MASTER > OUT and DRY, the safety limiter. l, r: what the lane's modules made; il, ir: its
 * input (for DRY, delayed by lat). out: interleaved stereo, or NULL (made and thrown away). The chain's ROUTE
 * (xl, xr non-NULL: SEND takes the signal from TONE away again) and its dip around a change (rd0 .. rd1) */
static void lane_out(Engine *e, Lane *L, const Patch *p, const float *il, const float *ir, const float *l, const float *r,
                     int lat, const float *xl, const float *xr, float pass0, float pass1, float rd0, float rd1, float *out, int n)
{
    float outg = db2lin(clampf(p->out_db, -24.f, 24.f));
    if (L->fresh) L->out_g = outg, L->dry = clampf(p->dry, 0.f, 1.f) * (1.f - p->cut);
    L->fresh = 0;
    float og0 = L->out_g, dr0 = L->dry, k = 1.f - expf(-(float)n / (0.03f * TFX_SR));
    L->out_g += (outg - L->out_g) * k;
    L->dry += (clampf(p->dry, 0.f, 1.f) * (1.f - p->cut) - L->dry) * k;
    for (int i = 0; i < n; i++) {
        float t = (float)i / (float)n;
        float og = og0 + (L->out_g - og0) * t, dg = dr0 + (L->dry - dr0) * t;
        /* MASTER > DRY: the input, as late as the lane (else the two comb-filter) */
        L->xdry[0][L->xdw] = il[i]; L->xdry[1][L->xdw] = ir[i];
        int rd = (L->xdw - lat + TONE_LAT) % TONE_LAT;
        float dryl = L->xdry[0][rd], dryr = L->xdry[1][rd];
        L->xdw = (L->xdw + 1) % TONE_LAT;
        float wl = l[i], wr = r[i];
        if (xl) {
            /* only the effects: what came from TONE is taken away, unless MOD, DELAY and REVERB
             * are all bypassed (then TONE's own sound comes out, as in SERIES) */
            float keep = 1.f - (pass0 + (pass1 - pass0) * t);
            wl -= xl[i] * keep; wr -= xr[i] * keep;
        }
        float rg = rd0 + (rd1 - rd0) * t;
        float a = wl * rg * og + dryl * dg, b = wr * rg * og + dryr * dg;
        /* the safety limiter: instant down to keep the peak near -1 dBFS, back up over ~0.3 s,
         * then a soft clip for what slips past */
        float raw_pk = fmaxf(fabsf(a), fabsf(b)), pk = raw_pk * L->lim;
        if (raw_pk > e->lg_pre) e->lg_pre = raw_pk;
        if (pk > 0.89f) {
            if (L->lim > 0.999f) e->lg_hits++; /* a new cut, not one still recovering */
            L->lim *= 0.89f / pk;
            if (L->lim < e->lg_lim_min) e->lg_lim_min = L->lim;
        }
        else L->lim += (1.f - L->lim) * 0.00007f;
        a = softclip(a * L->lim); b = softclip(b * L->lim);
        if (out) out[2 * i] = a, out[2 * i + 1] = b;
        if (fabsf(a) > e->out_pk[0]) e->out_pk[0] = fabsf(a);
        if (fabsf(b) > e->out_pk[1]) e->out_pk[1] = fabsf(b);
    }
}

/* LOOP, coming back: what the effects made MOD_BLOCK samples ago, onto TONE's input. It is held to a level of its own,
 * so past the point where the chain would run away it sings on instead */
static void loop_back(Engine *e, float want, float *l, float *r, int n)
{
    float g0 = e->loop_g;
    e->loop_g += (want - g0) * (1.f - expf(-(float)n / (0.03f * TFX_SR)));
    if (want <= 0.f && e->loop_g < 1e-4f) { e->loop_g = 0.f, e->looping = 0; return; }
    if (!e->looping) { /* starting: nothing on its way yet */
        memset(e->loop, 0, sizeof e->loop);
        e->loop_hp[0] = e->loop_hp[1] = e->loop_lp[0] = e->loop_lp[1] = e->loop_env = 0.f;
        e->loop_w = 0, e->looping = 1;
    }
    const float hp = onepole_coef(70.f), lp = onepole_coef(7000.f);
    for (int i = 0; i < n; i++) {
        unsigned at = (e->loop_w + LOOP_LEN - MOD_BLOCK + (unsigned)i) % LOOP_LEN;
        float x[2] = {e->loop[0][at], e->loop[1][at]};
        float pk = fmaxf(fabsf(x[0]), fabsf(x[1]));
        e->loop_env += (pk - e->loop_env) * (pk > e->loop_env ? 0.02f : 0.0001f);
        float g = (g0 + (e->loop_g - g0) * (float)i / (float)n) * 1.4f / (1.f + e->loop_env * 2.5f);
        for (int c = 0; c < 2; c++) {
            e->loop_lp[c] += (x[c] - e->loop_lp[c]) * lp;
            e->loop_hp[c] += (e->loop_lp[c] - e->loop_hp[c]) * hp;
        }
        l[i] += softclip(e->loop_lp[0] - e->loop_hp[0]) * g;
        r[i] += softclip(e->loop_lp[1] - e->loop_hp[1]) * g;
    }
}
/* ... and setting off: the effects' sound (SEND: with what came from TONE, x, taken away), none while all three are off */
static void loop_send(Engine *e, const float *l, const float *r, const float *xl, const float *xr, float pass0, float pass1, int n)
{
    if (!e->looping) return;
    for (int i = 0; i < n; i++) {
        float on = 1.f - (pass0 + (pass1 - pass0) * (float)i / (float)n);
        unsigned at = (e->loop_w + (unsigned)i) % LOOP_LEN;
        e->loop[0][at] = (l[i] - (xl ? xl[i] : 0.f)) * on;
        e->loop[1][at] = (r[i] - (xr ? xr[i] : 0.f)) * on;
    }
    e->loop_w = (e->loop_w + (unsigned)n) % LOOP_LEN;
}

static void block(Engine *e, const Patch *p, const float *in, float *out, int n)
{
    float l[MOD_BLOCK], r[MOD_BLOCK], il[MOD_BLOCK], ir[MOD_BLOCK];
    Lane *L = &e->ln[NMOD];
    e->split = 0;
    lane_in(e, L, p, in, il, ir, l, r, n);
    /* ROUTE: changed while sounding, the effects dip out for 10 ms and it changes while silent */
    int want = p->route == ROUTE_SEND ? ROUTE_SEND : ROUTE_SERIES;
    if (e->fresh) e->route = want, e->rdip = 1.f;
    float rd0 = e->rdip, rd1;
    if (want != e->route) {
        rd1 = fmaxf(0.f, rd0 - (float)n / (0.01f * TFX_SR));
        if (rd0 <= 0.f) e->route = want, rd1 = 0.f;
    } else
        rd1 = fminf(1.f, rd0 + (float)n / (0.01f * TFX_SR));
    e->rdip = rd1;
    float pass0 = e->fresh ? -1.f : chain_pass(e);
    if (e->looping || p->loop > 0.f) loop_back(e, clampf(p->loop, 0.f, 1.f), l, r, n);
    slot_block(e, M_TONE, p, l, r, n);
    float xl[MOD_BLOCK], xr[MOD_BLOCK]; /* the signal from TONE: SEND takes it away again at the end */
    memcpy(xl, l, sizeof(float) * n);
    memcpy(xr, r, sizeof(float) * n);
    int ord[3];
    eng_order(p->order, ord);
    for (int j = 0; j < 3; j++) slot_block(e, ord[j], p, l, r, n);
    e->fresh = 0;
    float pass1 = chain_pass(e);
    if (pass0 < 0.f) pass0 = pass1;
    int send = e->route == ROUTE_SEND;
    loop_send(e, l, r, send ? xl : NULL, send ? xr : NULL, pass0, pass1, n);
    lane_out(e, L, p, il, ir, l, r, tone_latency(), send ? xl : NULL, send ? xr : NULL, pass0, pass1, rd0, rd1, out, n);
}

static float peak2(const float *l, const float *r, int n)
{
    float pk = 0.f;
    for (int i = 0; i < n; i++) pk = fmaxf(pk, fmaxf(fabsf(l[i]), fabsf(r[i])));
    return pk;
}

/* routed: the modules in ORDER (TONE first), each from the one before it or an input of its own, each on to the
 * next, into the main mix or out on its own. SERIES only */
static void block_routed(Engine *e, const Patch *p, const EngRoute *rt, const float *main_in, float *main_out,
                         const float *const in[NMOD], float *const out[NMOD], int n)
{
    float ml[MOD_BLOCK], mr[MOD_BLOCK], mil[MOD_BLOCK], mir[MOD_BLOCK]; /* the main input: with MASTER > IN, and as it came */
    float pl[MOD_BLOCK], pr[MOD_BLOCK];                                 /* what the module before made (the main input, first) */
    float xl[MOD_BLOCK] = {0}, xr[MOD_BLOCK] = {0};                     /* the main mix */
    e->split = 1;
    lane_in(e, &e->ln[NMOD], p, main_in, mil, mir, ml, mr, n);
    memcpy(pl, ml, sizeof(float) * n);
    memcpy(pr, mr, sizeof(float) * n);
    int O[NMOD] = {M_TONE};
    eng_order(p->order, O + 1);
    for (int j = 0; j < NMOD; j++) {
        int m = O[j];
        float l[MOD_BLOCK], r[MOD_BLOCK], il[MOD_BLOCK], ir[MOD_BLOCK];
        if (rt->from_prev[m]) {
            memcpy(l, pl, sizeof(float) * n), memcpy(r, pr, sizeof(float) * n);
            memcpy(il, pl, sizeof(float) * n), memcpy(ir, pr, sizeof(float) * n);
        } else
            lane_in(e, &e->ln[m], p, in[m], il, ir, l, r, n);
        e->lane_in_pk[m] = fmaxf(e->lane_in_pk[m], peak2(l, r, n));
        slot_block(e, m, p, l, r, n);
        if (rt->mono_out[m])
            for (int i = 0; i < n; i++) l[i] = r[i] = 0.5f * (l[i] + r[i]);
        e->lane_out_pk[m] = fmaxf(e->lane_out_pk[m], peak2(l, r, n));
        memcpy(pl, l, sizeof(float) * n), memcpy(pr, r, sizeof(float) * n);
        /* on to the next only if it takes it (else, and after the last, into the main mix) */
        if (rt->dest[m] == EDEST_NEXT && j + 1 < NMOD && rt->from_prev[O[j + 1]]) continue;
        int own = rt->dest[m] == EDEST_OWN && out[m];
        if (!own || rt->keep[m]) /* (an output the interface hasn't goes into the main mix too) */
            for (int i = 0; i < n; i++) xl[i] += l[i], xr[i] += r[i];
        if (own)
            lane_out(e, &e->ln[m], p, il, ir, l, r, m == M_TONE && !rt->from_prev[m] ? tone_latency() : 0, NULL, NULL, 0.f, 0.f, 1.f, 1.f,
                     out[m], n);
    }
    e->fresh = 0;
    lane_out(e, &e->ln[NMOD], p, mil, mir, xl, xr, rt->from_prev[M_TONE] ? tone_latency() : 0, NULL, NULL, 0.f, 0.f, 1.f, 1.f, main_out, n);
}

void engine_process(Engine *e, const Patch *p, const float *in, float *out, int n)
{
    while (n > 0) {
        int c = n > MOD_BLOCK ? MOD_BLOCK : n;
        block(e, p, in, out, c);
        in += 2 * c; out += 2 * c; n -= c;
    }
}

void engine_process_routed(Engine *e, const Patch *p, const EngRoute *rt, const float *main_in, float *main_out,
                           const float *const in[NMOD], float *const out[NMOD], int n)
{
    const float *i[NMOD];
    float *o[NMOD];
    memcpy(i, in, sizeof i);
    memcpy(o, out, sizeof o);
    while (n > 0) {
        int c = n > MOD_BLOCK ? MOD_BLOCK : n;
        block_routed(e, p, rt, main_in, main_out, i, o, c);
        for (int m = 0; m < NMOD; m++) {
            if (i[m]) i[m] += 2 * c;
            if (o[m]) o[m] += 2 * c;
        }
        if (main_in) main_in += 2 * c;
        if (main_out) main_out += 2 * c;
        n -= c;
    }
}

void engine_process_split(Engine *e, const Patch *p, const float *const in[NMOD], float *const out[NMOD], int n)
{
    EngRoute rt;
    eng_route_split(&rt);
    engine_process_routed(e, p, &rt, NULL, NULL, in, out, n);
}

void eng_route_chain(EngRoute *rt)
{
    for (int m = 0; m < NMOD; m++) rt->from_prev[m] = 1, rt->dest[m] = EDEST_NEXT, rt->mono_out[m] = 0, rt->keep[m] = 0;
}
void eng_route_split(EngRoute *rt)
{
    for (int m = 0; m < NMOD; m++) rt->from_prev[m] = 0, rt->dest[m] = EDEST_OWN, rt->mono_out[m] = 0, rt->keep[m] = 0;
}
int eng_route_is_chain(const EngRoute *rt)
{
    for (int m = 0; m < NMOD; m++)
        if (!rt->from_prev[m] || rt->mono_out[m] || rt->dest[m] != EDEST_NEXT) return 0;
    return 1;
}

void engine_levels(Engine *e, EngLevels *lv)
{
    lv->in_pk = e->lg_in, e->lg_in = 0.f;
    for (int k = 0; k < NMOD; k++) lv->mod_pk[k] = e->s[k].lpk, e->s[k].lpk = 0.f;
    lv->pre_lim = e->lg_pre, e->lg_pre = 0.f;
    lv->lim_hits = e->lg_hits, e->lg_hits = 0;
    lv->lim_min = e->lg_lim_min > 0.f ? e->lg_lim_min : 1.f, e->lg_lim_min = 1.f;
}

void engine_meters(Engine *e, EngMeters *m)
{
    for (int c = 0; c < 2; c++) {
        m->in_pk[c] = e->in_pk[c]; e->in_pk[c] = 0.f;
        m->out_pk[c] = e->out_pk[c]; e->out_pk[c] = 0.f;
    }
    for (int k = 0; k < NMOD; k++) {
        m->mod_pk[k] = e->s[k].pk; e->s[k].pk = 0.f;
        m->lane_in_pk[k] = e->lane_in_pk[k]; e->lane_in_pk[k] = 0.f;
        m->lane_out_pk[k] = e->lane_out_pk[k]; e->lane_out_pk[k] = 0.f;
        m->algo_now[k] = e->s[k].cur;
    }
    m->gr_db = tone_gr_db(&e->tone);
}
