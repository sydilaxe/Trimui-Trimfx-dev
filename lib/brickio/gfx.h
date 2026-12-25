/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Drawing (part of brickio): fills, discs, rings, lines, shapes and text into the app's own 640 x 480 XRGB8888
 * buffer, for the apps that draw their screen themselves. Everything is clipped to the screen; colours are 0xRRGGBB.
 * Text is Noto Sans Mono Bold in two sizes (gfx_font.h), ASCII 32 to 126, others as '?'. No SDL, no memory of its
 * own but the target's address and the font's row table. One thread only. */
#pragma once
#include <stdint.h>

#define SCREEN_W 640
#define SCREEN_H 480

enum { FONT_SMALL, FONT_LARGE };

void gfx_target(uint32_t *fb);
void gfx_clear(uint32_t c);
void gfx_fill(int x, int y, int w, int h, uint32_t c);
void gfx_fill_a(int x, int y, int w, int h, uint32_t c, int alpha);
void gfx_rect(int x, int y, int w, int h, int t, uint32_t c);
void gfx_disc(float cx, float cy, float r, uint32_t c);
void gfx_ring(float cx, float cy, float r, float t, uint32_t c);
void gfx_line(float x0, float y0, float x1, float y1, float t, uint32_t c); /* anti-aliased, t wide, round ends */
void gfx_stroke(float x0, float y0, float x1, float y1, float t, uint32_t c); /* flat ends: pieces of a longer line */
void gfx_poly(const float *xy, int n, uint32_t c); /* filled, even-odd */
void gfx_poly_a(const float *xy, int n, uint32_t c, int alpha); /* filled, see-through */
void gfx_tri(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t c);
int gfx_text(int x, int y, const char *s, uint32_t c, int font);
int gfx_text_w(const char *s, int font);
int gfx_font_h(int font);
uint32_t gfx_mix(uint32_t a, uint32_t b, float t);
