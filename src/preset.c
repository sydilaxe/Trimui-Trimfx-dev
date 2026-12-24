/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "preset.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsp.h"
#include "safefile.h" /* lib/brickio: saved whole, or the old file kept */

#ifndef TFX_VERSION
#define TFX_VERSION "0"
#endif

void matrix_defaults(Target matrix[NAX][2])
{
    static const Target D[NAX][2] = {
        {{M_MOD, 0, 1.f}, {M_TONE, 0, 0.5f}},
        {{M_DELAY, 1, 0.8f}, {M_MOD, 1, 0.6f}},
        {{M_DELAY, 0, 1.f}, {M_VERB, 3, 0.6f}},
        {{M_VERB, 0, 1.f}, {M_VERB, -1, 0.5f}},
    };
    memcpy(matrix, D, sizeof D);
}

void preset_default(Preset *p)
{
    memset(p, 0, sizeof *p);
    snprintf(p->name, sizeof p->name, "INIT");
    patch_default(&p->patch);
    matrix_defaults(p->matrix);
    p->morph_to = -1;
    motion_default(p->mo);
}

int preset_write(const char *path, const Preset *s)
{
    const Patch *p = &s->patch;
    SafeFile sf;
    FILE *f = safe_open(&sf, path);
    if (!f) return -1;
    fprintf(f, "# TrimFX %s\nname=%s\n", TFX_VERSION, s->name);
    fprintf(f, "in_db=%g\nout_db=%g\ndry=%g\nloop=%g\nbpm=%g\norder=%d\nroute=%d\n", p->in_db, p->out_db, p->dry, p->loop, p->bpm, p->order, p->route);
    for (int m = 0; m < NMOD; m++) {
        fprintf(f, "m%d.algo=%d\nm%d.bypass=%d\nm%d.mix=%g\n", m, p->m[m].algo, m, p->m[m].bypass, m, p->m[m].mix);
        for (int a = 0; a < eng_info(m)->nalgo; a++)
            for (int k = 0; k < NPARAM; k++) fprintf(f, "m%d.p%d.%d=%g\n", m, a, k, p->m[m].p[a][k]);
    }
    fprintf(f, "sticks.matrix=%d\nsticks.latch=%d\n", s->stick_matrix, s->stick_latch);
    for (int a = 0; a < NAX; a++)
        for (int j = 0; j < 2; j++) {
            const Target *t = &s->matrix[a][j];
            fprintf(f, "x%d.%d=%d,%d,%g\n", a, j, t->mod, t->param, t->depth);
        }
    fprintf(f, "morph.to=%d\nmorph=%g\n", s->morph_to, s->morph);
    for (int k = 0; k < NMOTION; k++) {
        const Motion *m = &s->mo[k];
        fprintf(f, "l%d=%d,%d,%u\n", k, m->shape, m->rate, m->seed);
        for (int j = 0; j < 2; j++) fprintf(f, "l%d.%d=%d,%d,%g\n", k, j, m->to[j].mod, m->to[j].param, m->to[j].depth);
    }
    return safe_close(&sf, 1) ? 0 : -1;
}

static float num(const char *v, float lo, float hi) { return clampf(strtof(v, NULL), lo, hi); }
static int wrap_to(int v, int n) { return ((v % n) + n) % n; }
static void read_target(const char *v, Target *into)
{
    Target t = {-1, 0, 0.f};
    if (sscanf(v, "%d,%d,%f", &t.mod, &t.param, &t.depth) == 3 && target_ok(t)) t.depth = clampf(t.depth, -1.f, 1.f), *into = t;
}

int preset_read(const char *path, Preset *s)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    preset_default(s);
    Patch *p = &s->patch;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        char *k = line, *v = eq + 1;
        v[strcspn(v, "\r\n")] = 0;
        int m, a, i;
        if (!strcmp(k, "name")) snprintf(s->name, sizeof s->name, "%s", v);
        else if (!strcmp(k, "in_db")) p->in_db = num(v, -24.f, 24.f);
        else if (!strcmp(k, "out_db")) p->out_db = num(v, -24.f, 24.f);
        else if (!strcmp(k, "dry")) p->dry = num(v, 0.f, 1.f);
        else if (!strcmp(k, "loop")) p->loop = num(v, 0.f, 1.f);
        else if (!strcmp(k, "bpm")) p->bpm = strtof(v, NULL);
        else if (!strcmp(k, "order")) p->order = wrap_to(atoi(v), NORDER);
        else if (!strcmp(k, "route")) p->route = atoi(v) == ROUTE_SEND ? ROUTE_SEND : ROUTE_SERIES;
        else if (!strcmp(k, "sticks.matrix")) s->stick_matrix = atoi(v) != 0;
        else if (!strcmp(k, "sticks.latch")) s->stick_latch = atoi(v) != 0;
        else if (!strcmp(k, "morph")) s->morph = num(v, 0.f, 1.f);
        else if (!strcmp(k, "morph.to")) i = atoi(v), s->morph_to = i >= 0 && i < 16 ? i : -1;
        else if (sscanf(k, "m%d.p%d.%d", &m, &a, &i) == 3) {
            if (m >= 0 && m < NMOD && a >= 0 && a < MAXALGO && i >= 0 && i < NPARAM) p->m[m].p[a][i] = num(v, 0.f, 1.f);
        } else if (sscanf(k, "m%d.%*s", &m) == 1 && m >= 0 && m < NMOD && strchr(k, '.')) {
            if (strstr(k, ".algo")) p->m[m].algo = wrap_to(atoi(v), eng_info(m)->nalgo);
            else if (strstr(k, ".bypass")) p->m[m].bypass = atoi(v) != 0;
            else if (strstr(k, ".mix")) p->m[m].mix = num(v, 0.f, 1.f);
        } else if (sscanf(k, "x%d.%d", &a, &i) == 2) {
            if (a >= 0 && a < NAX && i >= 0 && i < 2) read_target(v, &s->matrix[a][i]);
        } else if (sscanf(k, "l%d.%d", &m, &i) == 2) {
            if (m >= 0 && m < NMOTION && i >= 0 && i < 2) read_target(v, &s->mo[m].to[i]);
        } else if (sscanf(k, "l%d", &m) == 1 && m >= 0 && m < NMOTION) {
            int sh, rt;
            unsigned seed;
            if (sscanf(v, "%d,%d,%u", &sh, &rt, &seed) == 3 && sh >= 0 && sh < NSHAPE && rt >= 0 && rt < NRATE)
                s->mo[m].shape = sh, s->mo[m].rate = rt, s->mo[m].seed = seed;
        }
    }
    fclose(f);
    if (!(p->bpm >= 40.f && p->bpm <= 240.f)) p->bpm = 100.f;
    return 0;
}
