/* SPDX-License-Identifier: GPL-3.0-or-later */
/* TrimFX engine tests, on the host: every algorithm of every module, fed a
 * noise burst then silence, and swept through its parameters:
 *   - the output stays finite and below full scale (no blow-ups)
 *   - silence in gives silence out once the tail has gone (except FREEZE)
 *   - each algorithm makes sound (its wet path is alive at full wet)
 *   - no module has a dry: at any MIX, in SERIES and in SEND, only its wet goes on
 *   - MASTER > DRY lines up with the chain (no comb filter); a ROUTE change doesn't click
 *   - FREEZE holds the reverb's and the delay's tail
 *   - the cost per second of audio (for the A53, divide the margin by ~6)
 * `test_engine -w dir` also writes a WAV of each algorithm for listening. */
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#include "../src/engine.h"
#include "../src/motion.h"
#include "../src/modules.h"

static int fails, checks;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        checks++;                                                                                                      \
        if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); }      \
    } while (0)

#define SR 48000
static uint32_t rs = 1;
static float noise(void)
{
    rs = rs * 1664525u + 1013904223u;
    return (float)((int32_t)rs) / 2147483648.f;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void write_wav(const char *path, const float *x, int frames)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    int bytes = frames * 4;
    unsigned char h[44] = "RIFF....WAVEfmt \x10\0\0\0\x01\0\x02\0....\0\0\0\0\x04\0\x10\0data....";
    int v = 36 + bytes; memcpy(h + 4, &v, 4);
    v = SR; memcpy(h + 24, &v, 4);
    v = SR * 4; memcpy(h + 28, &v, 4);
    memcpy(h + 40, &bytes, 4);
    fwrite(h, 1, 44, f);
    for (int i = 0; i < frames * 2; i++) {
        float s = x[i] > 1.f ? 1.f : x[i] < -1.f ? -1.f : x[i];
        short q = (short)(s * 32767.f);
        fwrite(&q, 2, 1, f);
    }
    fclose(f);
}

/* a test signal: plucked tones and noise bursts, so every effect has something to bite */
static void source(float *buf, int frames, int seed)
{
    rs = (uint32_t)seed * 2654435761u + 1;
    memset(buf, 0, sizeof(float) * 2 * frames);
    for (int i = 0; i < frames; i++) {
        float t = (float)i / SR;
        float env = expf(-fmodf(t, 0.5f) * 6.f);
        float f = 220.f * powf(2.f, (float)((int)(t * 2.f) % 5) * 3.f / 12.f);
        float s = 0.3f * env * sinf(6.2831853f * f * t) + (fmodf(t, 1.f) < 0.02f ? 0.3f * noise() : 0.f);
        buf[2 * i] = s;
        buf[2 * i + 1] = s * 0.9f + 0.02f * noise();
    }
}

static float rms(const float *x, int frames)
{
    double a = 0;
    for (int i = 0; i < 2 * frames; i++) a += (double)x[i] * x[i];
    return (float)sqrt(a / (2.0 * frames));
}

/* the modulators and the morph (motion.h) */
static void test_motion(void)
{
    static Sound s;
    static Patch o;
    patch_default(&s.a);
    patch_factory(&s.b, 2);
    motion_default(s.mo);
    float v[NMOTION] = {1.f, 1.f, 1.f};
    motion_render(&o, &s, v);
    CHECK(!memcmp(&o, &s.a, sizeof o), "nothing aimed: the board as it is");

    for (int i = 0; i < NTARGET; i++) CHECK(index_of(target_of(i)) == i && target_ok(target_of(i)), "target %d there and back", i);

    /* the shapes stay within -1..1, and the random ones say the same again */
    for (int sh = 0; sh < NSHAPE; sh++) {
        Motion m = {sh, 0, 42, {{-1, 0, 0}, {-1, 0, 0}}};
        float lo = 9, hi = -9;
        int same = 1;
        for (int i = 0; i < 4000; i++) {
            float x = motion_shape(&m, i * 0.0137);
            lo = fminf(lo, x), hi = fmaxf(hi, x);
            same &= x == motion_shape(&m, i * 0.0137);
        }
        CHECK(lo >= -1.0001f && hi <= 1.0001f && same, "%s within -1..1 (%.2f %.2f)", SHAPE_NAME[sh], lo, hi);
        if (sh != SH_FOLLOW) CHECK(hi - lo > 1.f, "%s moves", SHAPE_NAME[sh]);
    }
    Motion pat = {SH_PATTERN, 0, 9, {{-1, 0, 0}, {-1, 0, 0}}};
    CHECK(motion_shape(&pat, 0.3) == motion_shape(&pat, 5.3), "PATTERN loops");

    /* a target moves by its depth and stops at the ends */
    s.mo[0].to[0] = (Target){M_VERB, 0, 0.3f};
    s.mo[0].to[1] = (Target){M_VERB, -1, -5.f};
    float was = s.a.m[M_VERB].p[s.a.m[M_VERB].algo][0];
    motion_render(&o, &s, v);
    CHECK(fabsf(o.m[M_VERB].p[o.m[M_VERB].algo][0] - fminf(1.f, was + 0.3f)) < 1e-6f && o.m[M_VERB].mix == 0.f, "a target moved, within 0..1");

    /* the morph: A at 0, B at 1 but for the tempo; algorithms change half way */
    motion_default(s.mo);
    s.has_b = 1, s.morph = 1.f, s.a.bpm = 77.f;
    motion_render(&o, &s, v);
    int same = o.bpm == 77.f && o.order == s.b.order && o.out_db == s.b.out_db;
    for (int m = 0; m < NMOD; m++) {
        int a = s.b.m[m].algo;
        same &= o.m[m].algo == a && o.m[m].mix == s.b.m[m].mix && !memcmp(o.m[m].p[a], s.b.m[m].p[a], sizeof o.m[m].p[a]);
    }
    CHECK(same, "the morph at 1 is B");
    s.morph = 0.4f;
    motion_render(&o, &s, v);
    same = 1;
    for (int m = 0; m < NMOD; m++) same &= o.m[m].algo == s.a.m[m].algo;
    CHECK(same, "before half way: A's algorithms");
    s.mo[1].to[0] = (Target){TGT_MORPH, 0, 0.6f};
    CHECK(motion_render(&o, &s, v) == 1.f && o.m[M_VERB].algo == s.b.m[M_VERB].algo, "a modulator moves the morph");

    /* time: the block size makes no difference, and a followed clock's beat sets the phase */
    static MotionState st, st2;
    motion_default(s.mo);
    s.mo[0].rate = 13; /* 1 Hz */
    for (int i = 0; i < 48000 * 4; i += 64) motion_step(&st, &s, NULL, 0, 64);
    for (int i = 0; i < 48000 * 4; i += 480) motion_step(&st2, &s, NULL, 0, 480);
    CHECK(fabs(st.pos[0] - 4.0) < 0.01 && fabs(st2.pos[0] - 4.0) < 0.01, "1 Hz for 4 s: 4 cycles (%.3f, %.3f)", st.pos[0], st2.pos[0]);
    s.mo[0].rate = 4; /* 1/4 */
    s.a.pos16 = 6.0;  /* a beat and a half */
    motion_step(&st, &s, NULL, 0, 64);
    CHECK(st.pos[0] == 1.5, "on the clock's beat");
    s.a.pos16 = -1.0;

    /* FOLLOW: up at once with the input, down after it */
    static float loud[2 * 256];
    for (int i = 0; i < 512; i++) loud[i] = 0.5f;
    s.mo[2] = (Motion){SH_FOLLOW, 6, 1, {{-1, 0, 0}, {-1, 0, 0}}};
    for (int i = 0; i < 40; i++) motion_step(&st, &s, loud, 2, 256);
    float up = st.out[2];
    for (int i = 0; i < 400; i++) motion_step(&st, &s, NULL, 0, 256);
    CHECK(up > 0.8f && st.out[2] < 0.05f, "FOLLOW: %.2f while it plays, %.2f after", up, st.out[2]);
}

int main(int argc, char **argv)
{
    test_motion();
    const char *wavdir = argc > 2 && !strcmp(argv[1], "-w") ? argv[2] : NULL;
    Engine *e = engine_new();
    CHECK(e != NULL, "engine made");
    if (!e) return 1;
    const int play = 3 * SR, tail = 8 * SR, total = play + tail;
    float *in = malloc(sizeof(float) * 2 * total), *out = malloc(sizeof(float) * 2 * total);
    source(in, play, 1);
    memset(in + 2 * play, 0, sizeof(float) * 2 * tail);
    double cpu_total = 0, audio_total = 0, worst = 0;
    char worst_name[64] = "";

    for (int m = 0; m < NMOD; m++) {
        const ModInfo *mi = eng_info(m);
        for (int a = 0; a < mi->nalgo; a++) {
            Patch p;
            patch_default(&p);
            for (int k = 0; k < NMOD; k++) p.m[k].bypass = k != m;
            p.m[m].algo = a;
            p.m[m].mix = 1.f; /* all wet */
            engine_reset(e);
            double t0 = now();
            /* sweep the four stick parameters while it plays, as a player would */
            for (int i = 0; i < total; i += 256) {
                float t = (float)i / total;
                for (int k = 0; k < 4; k++)
                    p.m[m].p[a][k] = mi->pdef[a][k] + 0.35f * sinf(6.283f * t * (1.f + k * 0.37f) + k);
                for (int k = 0; k < 4; k++) p.m[m].p[a][k] = p.m[m].p[a][k] < 0 ? 0 : p.m[m].p[a][k] > 1 ? 1 : p.m[m].p[a][k];
                if (i > play) /* settle back to the defaults for the tail */
                    for (int k = 0; k < NPARAM; k++) p.m[m].p[a][k] = mi->pdef[a][k];
                int n = total - i < 256 ? total - i : 256;
                engine_process(e, &p, in + 2 * i, out + 2 * i, n);
            }
            double dt = now() - t0;
            cpu_total += dt; audio_total += (double)total / SR;
            if (dt / ((double)total / SR) > worst) worst = dt / ((double)total / SR), snprintf(worst_name, sizeof worst_name, "%s %s", mi->name, mi->algo[a]);
            float pk = 0.f;
            int finite = 1;
            for (int i = 0; i < 2 * total; i++) {
                if (!isfinite(out[i])) finite = 0;
                if (fabsf(out[i]) > pk) pk = fabsf(out[i]);
            }
            float live = rms(out, play), end = rms(out + 2 * (total - SR / 2), SR / 2);
            float mid = rms(out + 2 * (play + 3 * SR), SR / 2);
            printf("%-7s %-12s  rms %6.1f dB  peak %5.2f  end %7.1f dB  %5.1f%% of a core\n", mi->name, mi->algo[a],
                   20 * log10f(live + 1e-9f), pk, 20 * log10f(end + 1e-9f), 100.0 * dt / ((double)total / SR));
            CHECK(finite, "%s %s: finite", mi->name, mi->algo[a]);
            CHECK(pk <= 1.0f, "%s %s: peak %.2f", mi->name, mi->algo[a], pk);
            CHECK(live > 0.003f, "%s %s: makes sound (rms %.4f)", mi->name, mi->algo[a], live);
            /* gone after 8 s, or (long tails, long delays) at least clearly fading */
            CHECK(end < 0.002f || end < 0.5f * mid, "%s %s: dies away (rms %.4f at 3 s, %.4f at 8 s)", mi->name, mi->algo[a], mid, end);
            if (wavdir) {
                char path[512];
                snprintf(path, sizeof path, "%s/%d_%s_%d_%s.wav", wavdir, m, mi->name, a, mi->algo[a]);
                for (char *c = path + strlen(wavdir); *c; c++) if (*c == ' ') *c = '_';
                write_wav(path, out, total);
            }
        }
    }

    /* the DEEP parameters at their extremes (all down, all up, then alternating), every algorithm:
     * finite, in range, still sounding */
    for (int m = 0; m < NMOD; m++) {
        const ModInfo *mi = eng_info(m);
        for (int a = 0; a < mi->nalgo; a++)
            for (int corner = 0; corner < 3; corner++) {
                Patch p;
                patch_default(&p);
                for (int k = 0; k < NMOD; k++) p.m[k].bypass = k != m;
                p.m[m].algo = a;
                p.m[m].mix = 1.f;
                for (int k = NBOARD; k < NPARAM; k++) p.m[m].p[a][k] = corner == 2 ? (float)(k & 1) : (float)corner;
                engine_reset(e);
                for (int i = 0; i < play; i += 256) engine_process(e, &p, in + 2 * i, out + 2 * i, play - i < 256 ? play - i : 256);
                float pk = 0.f;
                int finite = 1;
                for (int i = 0; i < 2 * play; i++) {
                    if (!isfinite(out[i])) finite = 0;
                    if (fabsf(out[i]) > pk) pk = fabsf(out[i]);
                }
                float live = rms(out, play);
                CHECK(finite && pk <= 1.f, "%s %s deep %s: finite, peak %.2f", mi->name, mi->algo[a], corner == 2 ? "mixed" : corner ? "up" : "down", pk);
                CHECK(live > 0.001f, "%s %s deep %s: still sounds (rms %.4f)", mi->name, mi->algo[a], corner == 2 ? "mixed" : corner ? "up" : "down", live);
            }
    }

    /* every factory preset: finite, sounding, every parameter in range */
    for (int f = 0; f < NFACTORY; f++) {
        Patch p;
        const char *nm = patch_factory(&p, f);
        int inrange = 1;
        for (int m = 0; m < NMOD; m++)
            for (int a = 0; a < MAXALGO; a++)
                for (int k = 0; k < NPARAM; k++)
                    if (!(p.m[m].p[a][k] >= 0.f && p.m[m].p[a][k] <= 1.f)) inrange = 0;
        CHECK(inrange, "factory %s: parameters in range", nm);
        engine_reset(e);
        for (int i = 0; i < play; i += 256) engine_process(e, &p, in + 2 * i, out + 2 * i, play - i < 256 ? play - i : 256);
        int finite = 1;
        for (int i = 0; i < 2 * play; i++) if (!isfinite(out[i])) finite = 0;
        CHECK(finite && rms(out, play) > 0.003f, "factory %s: finite, sounding (rms %.4f)", nm, rms(out, play));
    }

    /* switching algorithms: inline (the tests' default) clears megabytes in one block; with the
     * helper thread (as the app runs) the audio thread spends next to nothing extra around a change,
     * and the sound comes back after each change. Measured as the time the blocks around each change
     * take beyond an ordinary block (the worst block alone mixes in ordinary processing peaks and the
     * machine's noise) */
    {
        double worst[2] = {1e9, 1e9}, extra[2] = {1e9, 1e9};
        unsigned clears[2] = {0, 0};
        int back[2] = {0, 0}, finite[2] = {1, 1};
        for (int run = 0; run < 6; run++) { /* three runs each: the best of three, as this machine's scheduler adds noise */
            int mode = run & 1;
            double w = 0, ext = 0;
            static double steady[1024];
            int nsteady = 0, nswitch = 0, nwin[12] = {0};
            double win[12] = {0};
            back[mode] = 0;
            Engine *ea = engine_new();
            if (mode) engine_set_async(ea, 1);
            Patch p;
            patch_default(&p);
            p.m[M_TONE].bypass = p.m[M_MOD].bypass = 1;
            p.m[M_DELAY].mix = p.m[M_VERB].mix = 1.f;
            int blk = 256, total_blocks = 3 * SR / blk;
            float o[2 * 256];
            int since_switch = 0, heard = 1;
            for (int b = 0; b < total_blocks; b++) {
                if (b % 40 == 20) { /* every 213 ms a new algorithm on both */
                    back[mode] += heard;
                    nswitch++;
                    p.m[M_DELAY].algo = (p.m[M_DELAY].algo + 1) % DL_N;
                    p.m[M_VERB].algo = (p.m[M_VERB].algo + 1) % RV_N;
                    since_switch = 0, heard = 0;
                }
                double t0 = now();
                engine_process(ea, &p, in + 2 * ((b * blk) % play), o, blk);
                double dt = now() - t0;
                if (since_switch < 12 && nswitch) win[since_switch] += dt, nwin[since_switch]++;
                if (b > 2 && dt > w) w = dt;
                since_switch++;
                if (since_switch > 20 && nsteady < 1024) steady[nsteady++] = dt;
                if (mode && since_switch < 12) usleep(5333); /* the blocks around a change at the real pace (5.3 ms each) */
                for (int i = 0; i < 2 * blk; i++) if (fabsf(o[i]) > 1e-3f && since_switch > 3) heard = 1;
                for (int i = 0; i < 2 * blk; i++) if (!isfinite(o[i])) finite[mode] = 0;
            }
            clears[mode] = engine_audio_clears(ea);
            engine_free(ea);
            /* an ordinary block: the median of the steady ones; the extra: what the blocks just after
             * a change take beyond that, on average a change */
            for (int i = 1; i < nsteady; i++)
                for (int j = i; j > 0 && steady[j] < steady[j - 1]; j--) { double t = steady[j]; steady[j] = steady[j - 1]; steady[j - 1] = t; }
            double ord = nsteady ? steady[nsteady / 2] : 0;
            for (int k = 0; k < 12; k++)
                if (nwin[k]) ext += fmax(0.0, win[k] / nwin[k] - ord);
            if (w < worst[mode]) worst[mode] = w;
            if (ext < extra[mode]) extra[mode] = ext;
        }
        printf("algorithm changes: %.2f ms extra in the audio thread per change inline, %.2f ms with the helper thread "
               "(worst block %.2f / %.2f ms); sound back after %d / %d changes\n",
               extra[0] * 1e3, extra[1] * 1e3, worst[0] * 1e3, worst[1] * 1e3, back[1], back[0]);
        CHECK(finite[0] && finite[1], "algorithm changes: finite output");
        CHECK(back[1] >= back[0] - 1 && back[1] > 0, "the sound comes back after a change as it does inline (%d / %d)", back[1], back[0]);
        /* the property itself, exactly (the timings above are for reading: this machine's scheduler and
         * the CPU idling between paced blocks make them too noisy to pass or fail on) */
        CHECK(clears[1] == 0 && clears[0] > 0, "with the helper thread, no algorithm change clears on the audio thread (%u, inline %u)", clears[1], clears[0]);
    }

    /* full wet passes no dry: a delay at 100 % with a long time is silent at first */
    {
        Patch p;
        patch_default(&p);
        for (int k = 0; k < NMOD; k++) p.m[k].bypass = k != M_DELAY;
        p.m[M_DELAY].algo = DL_TAPE;
        p.m[M_DELAY].mix = 1.f;
        p.m[M_DELAY].p[DL_TAPE][0] = 1.f;  /* 1.2 s */
        p.m[M_DELAY].p[DL_TAPE][2] = 0.f;  /* head 1: 0.4 s */
        engine_reset(e);
        engine_process(e, &p, in, out, SR / 4);
        CHECK(rms(out, SR / 4) < 1e-4f, "full wet: no dry (rms %.5f)", rms(out, SR / 4));
    }
    /* freeze holds the reverb */
    {
        Patch p;
        patch_default(&p);
        for (int k = 0; k < NMOD; k++) p.m[k].bypass = k != M_VERB;
        p.m[M_VERB].algo = RV_CONCERT;
        p.m[M_VERB].mix = 1.f;
        engine_reset(e);
        engine_process(e, &p, in, out, SR);
        p.freeze_verb = 1;
        engine_process(e, &p, in + 2 * play, out, 10 * SR > total - play ? total - play : 10 * SR);
        float held = rms(out + 2 * (6 * SR), SR);
        CHECK(held > 0.005f, "freeze holds the reverb (rms %.4f after 7 s)", held);
    }
    /* bypass with trails: the tail rings on after the reverb is switched off */
    {
        Patch p;
        patch_default(&p);
        for (int k = 0; k < NMOD; k++) p.m[k].bypass = k != M_VERB;
        p.m[M_VERB].mix = 1.f;
        engine_reset(e);
        engine_process(e, &p, in, out, SR);
        p.m[M_VERB].bypass = 1;
        float z[2 * 4800] = {0};
        engine_process(e, &p, z, out, 4800);
        CHECK(rms(out + 2 * 2400, 2400) > 0.003f, "trails after bypass");
    }

    /* no dry at any MIX, in either ROUTE: a delay at half its level, long time, is silent at first */
    for (int route = 0; route < NROUTE; route++) {
        Patch p;
        patch_default(&p);
        p.route = route;
        for (int k = 0; k < NMOD; k++) p.m[k].bypass = k != M_DELAY;
        p.m[M_DELAY].algo = DL_TAPE;
        p.m[M_DELAY].mix = 0.5f;
        p.m[M_DELAY].p[DL_TAPE][0] = 1.f;
        p.m[M_DELAY].p[DL_TAPE][2] = 0.f;
        engine_reset(e);
        engine_process(e, &p, in, out, SR / 4);
        CHECK(rms(out, SR / 4) < 1e-4f, "%s, MIX 50 %%: no dry (rms %.6f)", eng_route_name(route), rms(out, SR / 4));
        /* and with MOD on in front of it (SEND: the signal from TONE passes MOD and DELAY, and is taken away at the end) */
        p.m[M_MOD].bypass = 0;
        p.m[M_MOD].mix = 0.f; /* MOD at level 0: SERIES is then silent, SEND still only the delay's (none yet) */
        engine_reset(e);
        engine_process(e, &p, in, out, SR / 4);
        CHECK(rms(out, SR / 4) < 1e-5f, "%s, MOD at 0 then DELAY: no dry (rms %.7f)", eng_route_name(route), rms(out, SR / 4));
    }
    /* SEND: the signal from TONE is taken away exactly, MOD on at unity: the output is MOD's wet only.
     * The same patch in SERIES gives MOD's wet only too (DELAY and REVERB bypassed): the two match */
    {
        float *o2 = malloc(sizeof(float) * 2 * SR);
        Patch p;
        patch_default(&p);
        for (int k = 0; k < NMOD; k++) p.m[k].bypass = k != M_MOD;
        p.route = ROUTE_SERIES;
        engine_reset(e);
        engine_process(e, &p, in, out, SR);
        p.route = ROUTE_SEND;
        engine_reset(e);
        engine_process(e, &p, in, o2, SR);
        for (int i = 0; i < 2 * SR; i++) o2[i] -= out[i];
        CHECK(rms(o2, SR) < 1e-5f * (rms(out, SR) + 1e-9f) * 100.f, "SEND takes the dry away exactly (left over %.2e of %.2e)", rms(o2, SR), rms(out, SR));
        free(o2);
    }
    /* MASTER > DRY lines up with the chain: everything bypassed, DRY at full, the output is twice
     * the input (a quiet input: the soft clip is straight there), not a comb filter */
    {
        Patch p;
        patch_default(&p);
        for (int k = 0; k < NMOD; k++) p.m[k].bypass = 1;
        p.dry = 1.f;
        float *q = malloc(sizeof(float) * 2 * SR), *d = malloc(sizeof(float) * 2 * SR);
        for (int i = 0; i < 2 * SR; i++) q[i] = in[i] * 0.03f;
        engine_reset(e);
        engine_process(e, &p, q, out, SR);
        int lat = 0;
        float best = 1e9f;
        for (int L = 0; L < 128; L++) {
            for (int i = 0; i < 2 * SR; i++) d[i] = out[i] - (i >= 2 * L ? 2.f * q[i - 2 * L] : 0.f);
            float r = rms(d + 2 * 256, SR - 256);
            if (r < best) best = r, lat = L;
        }
        CHECK(best < 1e-3f * rms(out + 2 * 256, SR - 256), "MASTER > DRY lines up with the chain (%d frames late, left over %.2e)", lat, best);
        free(q); free(d);
    }
    /* a ROUTE change while it sounds: no step bigger than the sound's own */
    {
        Patch p;
        patch_default(&p);
        p.m[M_TONE].bypass = p.m[M_MOD].bypass = 1; /* DELAY into REVERB: smooth in both ROUTEs */
        float *q = malloc(sizeof(float) * 2 * 2 * SR);
        for (int i = 0; i < 2 * SR; i++) q[2 * i] = q[2 * i + 1] = 0.3f * sinf(6.2831853f * 110.f * (float)i / SR);
        engine_reset(e);
        engine_process(e, &p, q, out, SR);
        p.route = ROUTE_SEND;
        engine_process(e, &p, q + 2 * SR, out + 2 * SR, SR);
        float before = 0.f, at = 0.f, after = 0.f;
        for (int i = SR / 2; i < 2 * SR; i++) {
            float st = fabsf(out[2 * i] - out[2 * (i - 1)]);
            float *w = i < SR ? &before : i < SR + SR / 20 ? &at : i > SR + SR / 2 ? &after : NULL;
            if (w && st > *w) *w = st;
        }
        CHECK(at < 1.2f * fmaxf(before, after) + 1e-3f, "ROUTE change: no click (step %.4f; SERIES %.4f, SEND %.4f)", at, before, after);
        free(q);
    }

    /* PER EFFECT: four lanes side by side. A bypassed module passes its own input straight on, and what goes
     * into one lane comes out of that lane only */
    {
        Patch p;
        patch_default(&p);
        for (int m = 0; m < NMOD; m++) p.m[m].bypass = 1;
        float *li[NMOD], *lo[NMOD];
        for (int m = 0; m < NMOD; m++) {
            li[m] = calloc(2 * (size_t)SR, sizeof(float)), lo[m] = calloc(2 * (size_t)SR, sizeof(float));
            for (int i = 0; i < 2 * SR; i++) li[m][i] = 0.05f * sinf(6.2831853f * (110.f + 50.f * m) * (float)(i / 2) / SR + (float)(i & 1));
        }
        engine_reset(e);
        engine_process_split(e, &p, (const float *const *)li, lo, SR);
        int lat = tone_latency();
        for (int m = 0; m < NMOD; m++) {
            int d = m == M_TONE ? lat : 0;
            float worst = 0.f;
            for (int i = 2 * (d + 64); i < 2 * SR; i++) worst = fmaxf(worst, fabsf(lo[m][i] - li[m][i - 2 * d]));
            CHECK(worst < 1e-3f, "PER EFFECT, %s bypassed: its own input comes out (off by %.5f)", eng_info(m)->name, worst);
        }
        /* DELAY alone gets sound, on: the others stay silent */
        p.m[M_DELAY].bypass = 0;
        for (int m = 0; m < NMOD; m++)
            if (m != M_DELAY) memset(li[m], 0, sizeof(float) * 2 * SR);
        engine_reset(e);
        EngMeters mt;
        engine_meters(e, &mt); /* (read and cleared: the meters count from here) */
        float *nul[NMOD] = {lo[0], lo[1], lo[2], NULL}; /* REVERB's lane has no pair: made and thrown away */
        engine_process_split(e, &p, (const float *const *)li, nul, SR);
        CHECK(rms(lo[M_DELAY], SR) > 0.005f, "PER EFFECT: DELAY's lane sounds (rms %.4f)", rms(lo[M_DELAY], SR));
        CHECK(rms(lo[M_TONE], SR) < 1e-5f && rms(lo[M_MOD], SR) < 1e-5f, "PER EFFECT: the other lanes stay silent (%.2e, %.2e)",
              rms(lo[M_TONE], SR), rms(lo[M_MOD], SR));
        engine_meters(e, &mt);
        CHECK(mt.lane_in_pk[M_DELAY] > 0.04f && mt.lane_out_pk[M_DELAY] > 0.01f && mt.lane_in_pk[M_TONE] == 0.f && mt.lane_out_pk[M_MOD] < 1e-4f,
              "PER EFFECT meters: DELAY's lane in %.3f out %.3f, the others quiet", mt.lane_in_pk[M_DELAY], mt.lane_out_pk[M_DELAY]);
        /* back to the chain: no NaN, still sounds */
        for (int i = 0; i < 2 * SR; i++) li[0][i] = 0.05f * sinf(6.2831853f * 220.f * (float)(i / 2) / SR);
        engine_process(e, &p, li[0], lo[0], SR);
        int finite = 1;
        for (int i = 0; i < 2 * SR; i++) finite &= isfinite(lo[0][i]);
        CHECK(finite && rms(lo[0], SR) > 0.005f, "PER EFFECT, then the chain: sounds (rms %.4f)", rms(lo[0], SR));
        for (int m = 0; m < NMOD; m++) free(li[m]), free(lo[m]);
    }

    /* a followed MIDI clock (Patch.pos16, from brickio's mcbeat): each tempo-synced LFO, and the stutter's grid,
     * sits on the clock's beat. Two of each, one having run on its own for a while first: given the same
     * clock positions they agree (and without a clock they don't) */
    {
        static const struct { int algo, sync; size_t ph; const char *name; } L[] = {
            {MO_TRIPLE, 9, offsetof(Modu, rph), "TRIPLE"},   {MO_BARBER, 8, offsetof(Modu, bph), "BARBERPOLE"},
            {MO_SPIRAL, 8, offsetof(Modu, slfo), "SPIRAL"},  {MO_CHOIR, 8, offsetof(Modu, fph), "CHOIR"},
            {MO_ORBIT, 8, offsetof(Modu, oph), "ORBIT"},     {MO_LIQUID, 8, offsetof(Modu, vph), "LIQUID"},
            {MO_TIDE, 8, offsetof(Modu, tph), "TIDE"},       {MO_STRINGS, 8, offsetof(Modu, sscan), "STRINGS"},
            {MO_SPECTRAL, 8, offsetof(Modu, xph), "SPECTRAL"},
        };
        enum { B = 256 };
        static float bl[2][B], br[2][B];
        const double per_frame = 120.0 / 15.0 / SR; /* 16ths a frame at 120 BPM */
        int locked = 0, free_differ = 0;
        for (size_t k = 0; k < sizeof L / sizeof L[0]; k++) {
            Modu *mm[2] = {malloc(sizeof(Modu)), malloc(sizeof(Modu))};
            float pp[NPARAM];
            for (int j = 0; j < NPARAM; j++) pp[j] = modu_info.pdef[L[k].algo][j];
            pp[L[k].sync] = 0.55f; /* SYNC 1/4: a cycle a beat */
            if (L[k].algo == MO_TIDE) pp[2] = 0.5f; /* ENV>RATE centred: the playing doesn't move the rate */
            Patch pt;
            patch_default(&pt);
            pt.bpm = 120.f;
            for (int c = 0; c < 2; c++) modu_init(mm[c]), modu_reset(mm[c], L[k].algo);
            /* the second has run on its own first */
            for (int i = 0; i < 31; i++) {
                for (int j = 0; j < B; j++) bl[1][j] = br[1][j] = 0.1f * noise();
                modu_process(mm[1], L[k].algo, pp, pp, &pt, bl[1], br[1], B);
            }
            float d_free = fabsf(*(float *)((char *)mm[0] + L[k].ph) - *(float *)((char *)mm[1] + L[k].ph));
            double pos = 0.0;
            float worst = 0.f;
            for (int i = 0; i < 40; i++, pos += B * per_frame) {
                pt.pos16 = pos;
                for (int j = 0; j < B; j++) bl[0][j] = bl[1][j] = br[0][j] = br[1][j] = 0.1f * noise();
                for (int c = 0; c < 2; c++) modu_process(mm[c], L[k].algo, pp, pp, &pt, bl[c], br[c], B);
                float d = fabsf(*(float *)((char *)mm[0] + L[k].ph) - *(float *)((char *)mm[1] + L[k].ph));
                d = fminf(d, 1.f - d);
                worst = fmaxf(worst, d);
            }
            locked += worst < 1e-3f;
            free_differ += d_free > 1e-3f;
            if (worst >= 1e-3f) printf("  %s: %.5f of a cycle apart on the clock\n", L[k].name, worst);
            for (int c = 0; c < 2; c++) modu_free(mm[c]), free(mm[c]);
        }
        int nl = (int)(sizeof L / sizeof L[0]);
        printf("a followed clock: %d of %d synced MOD LFOs on its beat (%d apart without it)\n", locked, nl, free_differ);
        CHECK(locked == nl, "every synced LFO on the clock's beat (%d of %d)", locked, nl);
        CHECK(free_differ == nl, "without a clock they run free (%d of %d apart)", free_differ, nl);

        /* STUTTER's grid: the same, and its boundaries come on the clock's 16ths */
        Delay *dd[2] = {malloc(sizeof(Delay)), malloc(sizeof(Delay))};
        float pp[NPARAM];
        for (int j = 0; j < NPARAM; j++) pp[j] = delay_info.pdef[DL_STUTTER][j];
        pp[0] = 2.5f / 12.f; /* 1/16 */
        Patch pt;
        patch_default(&pt);
        pt.bpm = 120.f;
        for (int c = 0; c < 2; c++) delay_init(dd[c]), delay_reset(dd[c], DL_STUTTER);
        for (int i = 0; i < 17; i++) {
            for (int j = 0; j < B; j++) bl[1][j] = br[1][j] = 0.1f * noise();
            delay_process(dd[1], DL_STUTTER, pp, pp, &pt, bl[1], br[1], B);
        }
        double pos = 0.0;
        float worst = 0.f, slice = 0.25f * 60.f / 120.f * SR; /* a 16th, in frames */
        for (int i = 0; i < 40; i++, pos += B * per_frame) {
            pt.pos16 = pos;
            for (int j = 0; j < B; j++) bl[0][j] = bl[1][j] = br[0][j] = br[1][j] = 0.1f * noise();
            for (int c = 0; c < 2; c++) delay_process(dd[c], DL_STUTTER, pp, pp, &pt, bl[c], br[c], B);
            /* where the clock is in its 16th now, in frames */
            double end = pos + B * per_frame, want = (end - floor(end)) * slice;
            for (int c = 0; c < 2; c++) {
                float d = fabsf(dd[c]->st_clock - (float)want);
                worst = fmaxf(worst, fminf(d, slice - d));
            }
        }
        printf("a followed clock: STUTTER's grid within %.2f frames of its 16ths\n", worst);
        CHECK(worst < 2.f, "STUTTER's grid on the clock's 16ths (%.2f frames off)", worst);
        for (int c = 0; c < 2; c++) delay_free(dd[c]), free(dd[c]);
    }

    /* routed: TONE from the main input on to MOD, MOD into the main mix, DELAY from its own input out on its own,
     * REVERB from its own input (summed to mono) into the main mix because its output isn't there. All bypassed, so
     * what goes where can be checked sample for sample (TONE's look-ahead apart) */
    {
        Patch p;
        patch_default(&p);
        for (int m = 0; m < NMOD; m++) p.m[m].bypass = 1;
        float *A = calloc(2 * (size_t)SR, sizeof(float)), *B = calloc(2 * (size_t)SR, sizeof(float)), *C = calloc(2 * (size_t)SR, sizeof(float));
        float *mo = calloc(2 * (size_t)SR, sizeof(float)), *dout = calloc(2 * (size_t)SR, sizeof(float));
        for (int i = 0; i < SR; i++) {
            A[2 * i] = A[2 * i + 1] = 0.04f * sinf(6.2831853f * 220.f * i / SR);
            B[2 * i] = 0.04f * sinf(6.2831853f * 330.f * i / SR), B[2 * i + 1] = -B[2 * i];
            C[2 * i] = 0.04f * sinf(6.2831853f * 550.f * i / SR), C[2 * i + 1] = 0.02f * sinf(6.2831853f * 770.f * i / SR);
        }
        EngRoute rt;
        eng_route_chain(&rt);
        CHECK(eng_route_is_chain(&rt), "the chain routing is the chain");
        rt.dest[M_MOD] = EDEST_MAIN;
        rt.from_prev[M_DELAY] = 0, rt.dest[M_DELAY] = EDEST_OWN;
        rt.from_prev[M_VERB] = 0, rt.dest[M_VERB] = EDEST_OWN, rt.mono_out[M_VERB] = 1;
        CHECK(!eng_route_is_chain(&rt), "a routing that isn't the chain");
        const float *ins[NMOD] = {NULL, NULL, B, C};
        float *outs[NMOD] = {NULL, NULL, dout, NULL};
        engine_reset(e);
        engine_process_routed(e, &p, &rt, A, mo, ins, outs, SR);
        int lat = tone_latency();
        float wm = 0.f, wd = 0.f;
        for (int i = lat + 64; i < SR; i++) {
            float cm = 0.5f * (C[2 * i] + C[2 * i + 1]);
            wm = fmaxf(wm, fmaxf(fabsf(mo[2 * i] - A[2 * (i - lat)] - cm), fabsf(mo[2 * i + 1] - A[2 * (i - lat) + 1] - cm)));
            wd = fmaxf(wd, fmaxf(fabsf(dout[2 * i] - B[2 * i]), fabsf(dout[2 * i + 1] - B[2 * i + 1])));
        }
        CHECK(wm < 2e-3f, "routed: the main out is TONE > MOD plus REVERB in mono (off by %.5f)", wm);
        CHECK(wd < 1e-3f, "routed: DELAY's own out is its own input (off by %.5f)", wd);
        /* keep: DELAY out on its own and in the main mix too */
        rt.keep[M_DELAY] = 1;
        engine_reset(e);
        engine_process_routed(e, &p, &rt, A, mo, ins, outs, SR);
        wm = wd = 0.f;
        for (int i = lat + 64; i < SR; i++) {
            float cm = 0.5f * (C[2 * i] + C[2 * i + 1]);
            wm = fmaxf(wm, fmaxf(fabsf(mo[2 * i] - A[2 * (i - lat)] - cm - B[2 * i]), fabsf(mo[2 * i + 1] - A[2 * (i - lat) + 1] - cm - B[2 * i + 1])));
            wd = fmaxf(wd, fmaxf(fabsf(dout[2 * i] - B[2 * i]), fabsf(dout[2 * i + 1] - B[2 * i + 1])));
        }
        CHECK(wm < 2e-3f, "routed, keep: DELAY in the main mix too (off by %.5f)", wm);
        CHECK(wd < 1e-3f, "routed, keep: and still on its own out (off by %.5f)", wd);
        rt.keep[M_DELAY] = 0;
        /* MOD takes an input of its own: TONE, set to go on to it, goes into the main mix instead */
        rt.from_prev[M_MOD] = 0;
        const float *ins2[NMOD] = {NULL, NULL, NULL, NULL};
        float *outs2[NMOD] = {NULL, NULL, NULL, NULL};
        engine_reset(e);
        engine_process_routed(e, &p, &rt, A, mo, ins2, outs2, SR);
        float r = rms(mo + 2 * (lat + 64), SR - lat - 64);
        CHECK(fabsf(r - rms(A, SR)) < 0.1f * rms(A, SR), "routed: NEXT into a module with its own input goes into the main mix (rms %.4f)", r);
        free(A), free(B), free(C), free(mo), free(dout);
    }

    /* SPECTRAL with everything off gives back what went in, 2048 samples late */
    {
        Spectra *sp = spectra_new();
        SpectraSet off = {.bands = 1.f};
        float *l = malloc(sizeof(float) * SR), *r = malloc(sizeof(float) * SR);
        for (int i = 0; i < SR; i++) l[i] = in[2 * i], r[i] = in[2 * i + 1] * 0.5f + 0.1f * sinf(6.2831853f * 1000.f * i / SR);
        float *l0 = malloc(sizeof(float) * SR), *r0 = malloc(sizeof(float) * SR);
        memcpy(l0, l, sizeof(float) * SR), memcpy(r0, r, sizeof(float) * SR);
        for (int i = 0; i < SR; i += 100) spectra_run(sp, &off, l + i, r + i, SR - i < 100 ? SR - i : 100);
        float w = 0.f, big = 0.f;
        double ml = 0, mr = 0; /* (the 0 Hz and top bands are left out: a slow offset goes) */
        for (int i = 3 * SPECTRA_LATE; i < SR; i++) ml += l0[i - SPECTRA_LATE] - l[i], mr += r0[i - SPECTRA_LATE] - r[i];
        ml /= SR - 3 * SPECTRA_LATE, mr /= SR - 3 * SPECTRA_LATE;
        for (int i = 3 * SPECTRA_LATE; i < SR; i++) {
            w = fmaxf(w, fmaxf(fabsf(l0[i - SPECTRA_LATE] - l[i] - (float)ml), fabsf(r0[i - SPECTRA_LATE] - r[i] - (float)mr)));
            big = fmaxf(big, fabsf(l[i]));
        }
        CHECK(w < 0.02f * big, "SPECTRAL, all off: the sound itself, %d late (off by %.5f of %.3f)", SPECTRA_LATE, w, big);

        /* BLUR: a tone that stops goes on, at its own pitch */
        spectra_clear(sp);
        SpectraSet blur = {.blur = 0.9f, .bands = 1.f};
        const float hz = 440.f;
        for (int i = 0; i < SR; i++) l[i] = r[i] = i < SR / 2 ? 0.3f * sinf(6.2831853f * hz * i / SR) : 0.f;
        for (int i = 0; i < SR; i += 256) spectra_run(sp, &blur, l + i, r + i, SR - i < 256 ? SR - i : 256);
        double c, s, e2 = 0, best = 0, at = 0;
        for (int i = SR / 2; i < SR; i++) e2 += l[i] * l[i];
        for (double f = 400; f <= 480; f += 0.5) {
            c = s = 0;
            for (int i = SR / 2; i < SR; i++) c += l[i] * cos(6.283185307 * f * i / SR), s += l[i] * sin(6.283185307 * f * i / SR);
            if (c * c + s * s > best) best = c * c + s * s, at = f;
        }
        best *= 2.0 / (SR / 2) / (e2 + 1e-12);
        CHECK(e2 / (SR / 2) > 1e-3 && fabs(at - hz) <= 0.5 && best > 0.5, "SPECTRAL BLUR holds a tone at its pitch (rms %.3f, strongest at %.1f Hz, %.0f%% of it there)",
              sqrt(e2 / (SR / 2)), at, 100 * best);

        /* THIN: a tone in noise, told apart */
        float got[2];
        for (int side = 0; side < 2; side++) {
            spectra_clear(sp);
            SpectraSet th = {.blur = 0.4f, .thin = side ? -1.f : 1.f, .bands = 1.f};
            for (int i = 0; i < SR; i++) l[i] = r[i] = 0.05f * sinf(6.2831853f * hz * i / SR) + 0.05f * noise();
            for (int i = 0; i < SR; i += 256) spectra_run(sp, &th, l + i, r + i, SR - i < 256 ? SR - i : 256);
            c = s = e2 = 0;
            for (int i = SR / 2; i < SR; i++) c += l[i] * cos(6.283185307 * hz * i / SR), s += l[i] * sin(6.283185307 * hz * i / SR), e2 += l[i] * l[i];
            got[side] = (float)(2 * (c * c + s * s) / (SR / 2) / (e2 + 1e-12));
        }
        CHECK(got[0] > 0.9f && got[1] < 0.1f, "SPECTRAL THIN: TONES keeps the tone (%.0f%%), NOISE the rest (%.0f%%)", 100 * got[0], 100 * got[1]);

        /* RIPPLE: half a cycle on, the bands that were cut are the loud ones */
        float lev[2];
        for (int k = 0; k < 2; k++) {
            spectra_clear(sp);
            SpectraSet rp = {.ripple = 1.f, .bands = 1.f, .phase = 0.5f * (float)k};
            for (int i = 0; i < SR; i++) l[i] = r[i] = 0.2f * sinf(6.2831853f * 23.4375f * 32.f * powf(2.f, 0.25f) * i / SR);
            for (int i = 0; i < SR; i += 256) spectra_run(sp, &rp, l + i, r + i, SR - i < 256 ? SR - i : 256);
            for (int i = 0; i < SR; i++) out[2 * i] = l[i], out[2 * i + 1] = r[i];
            lev[k] = rms(out + SR, SR / 2);
        }
        CHECK(lev[0] > 10.f * lev[1], "SPECTRAL RIPPLE cuts a band, and lets it through half a cycle on (%.4f, %.4f)", lev[1], lev[0]);
        spectra_free(sp), free(l), free(r), free(l0), free(r0);
    }

    /* LOOP: at full it sings on for ever and stays within bounds, whatever the block; at 0 again it stops; with the effects
     * off it goes nowhere. A DROP shuts the input and lets the tail ring */
    {
        float end[2][2];
        for (int route = 0; route < NROUTE; route++) {
            float *o[2] = {out, malloc(sizeof(float) * 2 * total)};
            for (int k = 0; k < 2; k++) {
                Patch p;
                patch_factory(&p, 0);
                p.route = route, p.loop = 1.f;
                p.m[M_MOD].bypass = 1;
                p.m[M_DELAY].bypass = 1;
                int blk = k ? 96 : 256;
                engine_reset(e);
                int i = 0;
                for (; i < 9 * SR; i += blk) engine_process(e, &p, in + 2 * i, o[k] + 2 * i, blk);
                p.loop = 0.f;
                for (; i + blk <= total; i += blk) engine_process(e, &p, in + 2 * i, o[k] + 2 * i, blk);
                float pk = 0.f;
                int fin = 1;
                for (int j = 0; j < 2 * (total - blk); j++) pk = fmaxf(pk, fabsf(o[k][j])), fin &= isfinite(o[k][j]);
                CHECK(fin && pk < 1.f, "%s, LOOP full: finite, peak %.2f", eng_route_name(route), pk);
                end[route][k] = rms(o[k] + 2 * 8 * SR, SR);
                float gone = rms(o[k] + 2 * (total - SR / 2 - blk), SR / 2);
                CHECK(end[route][k] > 0.01f && gone < 0.5f * end[route][k], "%s, LOOP full: sings on (%.3f after 5 s of silence), and stops when it is off (%.4f)",
                      eng_route_name(route), end[route][k], gone);
            }
            free(o[1]);
        }
        Patch p;
        patch_default(&p);
        for (int m = M_MOD; m < NMOD; m++) p.m[m].bypass = 1;
        engine_reset(e);
        engine_process(e, &p, in, out, SR);
        float *o2 = malloc(sizeof(float) * 2 * SR);
        p.loop = 1.f;
        engine_reset(e);
        engine_process(e, &p, in, o2, SR);
        CHECK(!memcmp(out, o2, sizeof(float) * 2 * SR), "LOOP with the effects off changes nothing");
        free(o2);

        patch_factory(&p, 0);
        p.dry = 1.f;
        engine_reset(e);
        engine_process(e, &p, in, out, SR);
        p.cut = 1.f;
        engine_process(e, &p, in + 2 * SR, out, SR);
        for (int m = 0; m < NMOD; m++) p.m[m].bypass = 1;
        float tail_ = rms(out + SR, SR / 2);
        engine_reset(e);
        engine_process(e, &p, in, out, SR);
        CHECK(tail_ > 0.005f && rms(out, SR) < 1e-6f, "DROP: the tail rings on (%.4f), the input and DRY are shut (%.1e)", tail_, rms(out, SR));
    }

    printf("\n%d checks, %d failed. Engine cost: %.1f%% of one host core on average, worst %.1f%% (%s)\n", checks,
           fails, 100.0 * cpu_total / audio_total, 100.0 * worst, worst_name);
    engine_free(e);
    free(in); free(out);
    return fails ? 1 : 0;
}
