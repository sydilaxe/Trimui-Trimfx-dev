/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The drawing every app with a 640 x 480 framebuffer shares: see gfx.h */
#include "gfx.h"

#include <math.h>
#include <string.h>

#include "gfx_font.h"

static uint32_t *fb;

void gfx_target(uint32_t *p) { fb = p; }

static inline uint32_t blend(uint32_t d, uint32_t c, int a)
{
    uint32_t rb = ((c & 0xff00ff) * a + (d & 0xff00ff) * (255 - a)) >> 8;
    uint32_t g = ((c & 0x00ff00) * a + (d & 0x00ff00) * (255 - a)) >> 8;
    return (rb & 0xff00ff) | (g & 0x00ff00);
}

uint32_t gfx_mix(uint32_t a, uint32_t b, float t)
{
    int k = (int)(t * 255.f);
    k = k < 0 ? 0 : k > 255 ? 255 : k;
    return blend(a, b, k);
}

void gfx_clear(uint32_t c) { gfx_fill(0, 0, SCREEN_W, SCREEN_H, c); }

static inline int clip(int *x, int *y, int *w, int *h)
{
    if (*x < 0) {
        *w += *x;
        *x = 0;
    }
    if (*y < 0) {
        *h += *y;
        *y = 0;
    }
    if (*x + *w > SCREEN_W)
        *w = SCREEN_W - *x;
    if (*y + *h > SCREEN_H)
        *h = SCREEN_H - *y;
    return *w > 0 && *h > 0;
}

/* the first row pixel by pixel, the rest copied from it (memcpy is the fastest store there is, NEON on the
 * A53); a frame is mostly fills */
void gfx_fill(int x, int y, int w, int h, uint32_t c)
{
    if (!clip(&x, &y, &w, &h))
        return;
    uint32_t *first = fb + y * SCREEN_W + x;
    for (int i = 0; i < w; i++)
        first[i] = c;
    for (int j = 1; j < h; j++)
        memcpy(first + j * SCREEN_W, first, (size_t)w * 4);
}

void gfx_fill_a(int x, int y, int w, int h, uint32_t c, int alpha)
{
    if (!clip(&x, &y, &w, &h))
        return;
    for (int j = y; j < y + h; j++) {
        uint32_t *row = fb + j * SCREEN_W + x;
        for (int i = 0; i < w; i++)
            row[i] = blend(row[i], c, alpha);
    }
}

void gfx_rect(int x, int y, int w, int h, int t, uint32_t c)
{
    gfx_fill(x, y, w, t, c);
    gfx_fill(x, y + h - t, w, t, c);
    gfx_fill(x, y + t, t, h - 2 * t, c);
    gfx_fill(x + w - t, y + t, t, h - 2 * t, c);
}

/* Anti-aliased disc / ring via per-pixel distance coverage. Only the edges need the distance itself: a
 * pixel clearly inside is the colour (as the blend at full coverage gives it, whatever was under it), one
 * clearly outside is left, by its squared distance with a margin, so the picture is the same as working
 * every pixel out. */
static void shape(float cx, float cy, float r_out, float r_in, uint32_t c)
{
    int x0 = (int)floorf(cx - r_out - 1), x1 = (int)ceilf(cx + r_out + 1);
    int y0 = (int)floorf(cy - r_out - 1), y1 = (int)ceilf(cy + r_out + 1);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > SCREEN_W) x1 = SCREEN_W;
    if (y1 > SCREEN_H) y1 = SCREEN_H;
    const float m = 0.01f; /* the margin: inside it, the distance decides as before */
    float out_far = r_out + .5f + m, out_full = r_out - .5f - m;
    float in_full = r_in + .5f + m, in_far = r_in - .5f - m;
    float far2 = out_far * out_far, full2 = out_full > 0.f ? out_full * out_full : -1.f;
    float infull2 = r_in > 0.f ? in_full * in_full : -1.f, infar2 = r_in > 0.f && in_far > 0.f ? in_far * in_far : -1.f;
    uint32_t cf = blend(0, c, 255);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            float dx = x + .5f - cx, dy = y + .5f - cy, d2 = dx * dx + dy * dy;
            if (d2 >= far2 || d2 <= infar2)
                continue; /* outside, or in the ring's hole */
            if (d2 <= full2 && d2 >= infull2) {
                fb[y * SCREEN_W + x] = cf; /* covered */
                continue;
            }
            float d = sqrtf(d2);
            float a = r_out + .5f - d;
            if (r_in > 0.f) {
                float b = d - (r_in - .5f);
                if (b < a)
                    a = b;
            }
            if (a <= 0.f)
                continue;
            int ai = a >= 1.f ? 255 : (int)(a * 255.f);
            uint32_t *p = fb + y * SCREEN_W + x;
            *p = blend(*p, c, ai);
        }
}

void gfx_disc(float cx, float cy, float r, uint32_t c) { shape(cx, cy, r, 0.f, c); }
void gfx_ring(float cx, float cy, float r, float t, uint32_t c) { shape(cx, cy, r + t / 2, r - t / 2, c); }

int gfx_font_h(int font) { return font == FONT_LARGE ? FONT_LARGE_H : FONT_SMALL_H; }

int gfx_text_w(const char *s, int font)
{
    return (int)strlen(s) * (font == FONT_LARGE ? FONT_LARGE_W : FONT_SMALL_W);
}

/* each glyph row's inked columns [first, end), worked out once: three quarters of a glyph is empty */
static uint8_t span_s[95][FONT_SMALL_H][2], span_l[95][FONT_LARGE_H][2];
static int spans_ready;
static void spans_init(void)
{
    for (int f = 0; f < 2; f++) {
        int gw = f ? FONT_LARGE_W : FONT_SMALL_W, gh = f ? FONT_LARGE_H : FONT_SMALL_H;
        for (int ch = 0; ch < 95; ch++)
            for (int j = 0; j < gh; j++) {
                const uint8_t *g = (f ? font_large_data[ch] : font_small_data[ch]) + j * gw;
                int a = 0, b = 0;
                for (int i = 0; i < gw; i++)
                    if (g[i]) {
                        if (b == 0)
                            a = i;
                        b = i + 1;
                    }
                uint8_t *sp = f ? span_l[ch][j] : span_s[ch][j];
                sp[0] = (uint8_t)a, sp[1] = (uint8_t)b;
            }
    }
    spans_ready = 1;
}

int gfx_text(int x, int y, const char *s, uint32_t c, int font)
{
    int gw = font == FONT_LARGE ? FONT_LARGE_W : FONT_SMALL_W;
    int gh = font == FONT_LARGE ? FONT_LARGE_H : FONT_SMALL_H;
    if (!spans_ready)
        spans_init();
    uint32_t cf = blend(0, c, 255); /* a fully inked pixel, whatever was under it */
    for (; *s; s++, x += gw) {
        int ch = (unsigned char)*s;
        if (ch < 32 || ch > 126)
            ch = '?';
        const uint8_t *g = font == FONT_LARGE ? font_large_data[ch - 32] : font_small_data[ch - 32];
        if (x >= 0 && x + gw <= SCREEN_W && y >= 0 && y + gh <= SCREEN_H) { /* all on screen: no clipping */
            for (int j = 0; j < gh; j++) {
                const uint8_t *sp = font == FONT_LARGE ? span_l[ch - 32][j] : span_s[ch - 32][j];
                const uint8_t *gr = g + j * gw;
                uint32_t *row = fb + (y + j) * SCREEN_W + x;
                for (int i = sp[0]; i < sp[1]; i++) {
                    int a = gr[i];
                    if (a == 255)
                        row[i] = cf;
                    else if (a)
                        row[i] = blend(row[i], c, a);
                }
            }
            continue;
        }
        for (int j = 0; j < gh; j++) {
            int py = y + j;
            if (py < 0 || py >= SCREEN_H)
                continue;
            for (int i = 0; i < gw; i++) {
                int px = x + i, a = g[j * gw + i];
                if (a && px >= 0 && px < SCREEN_W) {
                    uint32_t *p = fb + py * SCREEN_W + px;
                    *p = blend(*p, c, a);
                }
            }
        }
    }
    return x;
}

/* flat-filled triangle, scanline, for the angular panels */
void gfx_tri(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t c)
{
    float ymin = y0 < y1 ? (y0 < y2 ? y0 : y2) : (y1 < y2 ? y1 : y2);
    float ymax = y0 > y1 ? (y0 > y2 ? y0 : y2) : (y1 > y2 ? y1 : y2);
    int ya = (int)ymin, yb = (int)ymax;
    if (ya < 0)
        ya = 0;
    if (yb >= SCREEN_H)
        yb = SCREEN_H - 1;
    for (int y = ya; y <= yb; y++) {
        float yc = y + 0.5f, xs[3];
        int n = 0;
        float px[3] = {x0, x1, x2}, py[3] = {y0, y1, y2};
        for (int e = 0; e < 3; e++) {
            float ax = px[e], ay = py[e], bx = px[(e + 1) % 3], by = py[(e + 1) % 3];
            if ((yc >= ay && yc < by) || (yc >= by && yc < ay))
                xs[n++] = ax + (yc - ay) * (bx - ax) / (by - ay);
        }
        if (n < 2)
            continue;
        float xa = xs[0] < xs[1] ? xs[0] : xs[1], xb = xs[0] < xs[1] ? xs[1] : xs[0];
        gfx_fill((int)xa, y, (int)(xb - xa) + 1, 1, c);
    }
}

/* A capsule: each pixel's coverage from its distance to the segment. A row is worked out only where the line
 * can touch it (with a pixel to spare), not across the whole box, so a long slanted line costs its length. */
void gfx_line(float x0, float y0, float x1, float y1, float t, uint32_t c)
{
    float r = t * 0.5f, dx = x1 - x0, dy = y1 - y0, ll = dx * dx + dy * dy;
    int bx0 = (int)floorf(fminf(x0, x1) - r - 1), bx1 = (int)ceilf(fmaxf(x0, x1) + r + 1);
    int by0 = (int)floorf(fminf(y0, y1) - r - 1), by1 = (int)ceilf(fmaxf(y0, y1) + r + 1);
    if (bx0 < 0) bx0 = 0;
    if (by0 < 0) by0 = 0;
    if (bx1 > SCREEN_W) bx1 = SCREEN_W;
    if (by1 > SCREEN_H) by1 = SCREEN_H;
    int slanted = fabsf(dy) > 0.01f;
    float k = slanted ? dx / dy : 0.f, reach = slanted ? (r + .5f) * sqrtf(ll) / fabsf(dy) + 1.5f : 0.f;
    for (int y = by0; y < by1; y++) {
        int xa = bx0, xb = bx1;
        if (slanted) {
            float mid = x0 + (y + .5f - y0) * k;
            if (mid - reach > (float)xa) xa = mid - reach < (float)bx1 ? (int)(mid - reach) : bx1;
            if (mid + reach < (float)xb) xb = mid + reach > (float)bx0 ? (int)(mid + reach) + 1 : bx0;
        }
        for (int x = xa; x < xb; x++) {
            float px = x + .5f - x0, py = y + .5f - y0;
            float u = ll > 0.f ? (px * dx + py * dy) / ll : 0.f;
            u = u < 0.f ? 0.f : u > 1.f ? 1.f : u;
            float ex = px - u * dx, ey = py - u * dy;
            float a = r + .5f - sqrtf(ex * ex + ey * ey);
            if (a <= 0.f)
                continue;
            uint32_t *q = fb + y * SCREEN_W + x;
            *q = blend(*q, c, a >= 1.f ? 255 : (int)(a * 255.f));
        }
    }
}

/* Flat ends, for a line made of many short pieces: a piece stops where the next begins (a gfx_line's round ends
 * would lie over its neighbours', and a glow under a bright wire would break the wire up). Column by column, or
 * row by row when steep, each covering t pixels across the line. */
void gfx_stroke(float x0, float y0, float x1, float y1, float t, uint32_t c)
{
    int steep = fabsf(y1 - y0) > fabsf(x1 - x0);
    if (steep) {
        float s = x0;
        x0 = y0, y0 = s;
        s = x1, x1 = y1, y1 = s;
    }
    if (x0 > x1) {
        float s = x0;
        x0 = x1, x1 = s;
        s = y0, y0 = y1, y1 = s;
    }
    float dx = x1 - x0, k = dx > 1e-6f ? (y1 - y0) / dx : 0.f, half = t * 0.5f * sqrtf(1.f + k * k);
    int lim_a = steep ? SCREEN_H : SCREEN_W, lim_b = steep ? SCREEN_W : SCREEN_H;
    for (int a = (int)floorf(x0); a <= (int)floorf(x1); a++) {
        if (a < 0 || a >= lim_a)
            continue;
        float at = a + 0.5f < x0 ? x0 : a + 0.5f > x1 ? x1 : a + 0.5f;
        float m = y0 + (at - x0) * k, lo = m - half, hi = m + half;
        for (int b = (int)floorf(lo); b <= (int)floorf(hi); b++) {
            if (b < 0 || b >= lim_b)
                continue;
            float cov = fminf(hi, b + 1.f) - fmaxf(lo, (float)b);
            uint32_t *p = fb + (steep ? a * SCREEN_W + b : b * SCREEN_W + a);
            *p = blend(*p, c, cov >= 1.f ? 255 : (int)(cov * 255.f));
        }
    }
}

void gfx_poly_a(const float *xy, int n, uint32_t c, int alpha)
{
    float ymin = 1e9f, ymax = -1e9f;
    for (int i = 0; i < n; i++)
        ymin = fminf(ymin, xy[2 * i + 1]), ymax = fmaxf(ymax, xy[2 * i + 1]);
    int y0 = (int)ceilf(ymin - .5f), y1 = (int)floorf(ymax - .5f);
    if (y0 < 0) y0 = 0;
    if (y1 >= SCREEN_H) y1 = SCREEN_H - 1;
    for (int y = y0; y <= y1; y++) {
        float yc = y + .5f, xs[64];
        int k = 0;
        for (int i = 0, j = n - 1; i < n; j = i++) {
            float ya = xy[2 * j + 1], yb = xy[2 * i + 1];
            if ((ya <= yc) != (yb <= yc) && k < 64)
                xs[k++] = xy[2 * j] + (yc - ya) / (yb - ya) * (xy[2 * i] - xy[2 * j]);
        }
        for (int a = 1; a < k; a++) /* few crossings: insertion sort */
            for (int b = a; b > 0 && xs[b - 1] > xs[b]; b--) {
                float tmp = xs[b];
                xs[b] = xs[b - 1];
                xs[b - 1] = tmp;
            }
        for (int a = 0; a + 1 < k; a += 2) {
            int xa = (int)ceilf(xs[a] - .5f), xb = (int)floorf(xs[a + 1] - .5f);
            if (xb >= xa && alpha >= 255)
                gfx_fill(xa, y, xb - xa + 1, 1, c);
            else if (xb >= xa)
                gfx_fill_a(xa, y, xb - xa + 1, 1, c, alpha);
        }
    }
}

void gfx_poly(const float *xy, int n, uint32_t c) { gfx_poly_a(xy, n, c, 255); }
