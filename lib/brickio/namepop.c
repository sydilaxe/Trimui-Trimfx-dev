/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The name pop-up: see namepop.h */
#include "namepop.h"

#include <stdio.h>
#include <string.h>

enum { F_NAME, F_FOLDER, F_SAVE, F_CANCEL, NFIELD };

/* the keyboard: 10 keys a row; '<' is DEL (three wide), the last row one wide OK */
static const char keys[] = "ABCDEFGHIJ"
                           "KLMNOPQRST"
                           "UVWXYZ-<<<"
                           "1234567890"
                           "**********";
#define KCOLS 10
#define KROWS 5
static int key_at(int r, int c) { return keys[r * KCOLS + c]; }
/* the first column of the key under (r, c), and how many it spans */
static int key_span(int r, int c, int *first)
{
    int k = key_at(r, c), a = c, b = c;
    while (a > 0 && key_at(r, a - 1) == k && (k == '<' || k == '*')) a--;
    while (b < KCOLS - 1 && key_at(r, b + 1) == k && (k == '<' || k == '*')) b++;
    *first = a;
    return b - a + 1;
}

static int open_, field, editing; /* editing: 0 no, 1 the name, 2 a new folder's name */
static int kx, ky;                /* the key chosen */
static char title[64], name[NP_NAME_MAX + 1], newf[NP_NAME_MAX + 1];
static int cur; /* the cursor in what's being typed */
static char folders[NP_FOLDERS_MAX][NP_NAME_MAX * 2 + 1];
static int nfolders, folder, allow_new; /* folder == nfolders: + NEW FOLDER */

static int fits(int c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-'; }

void np_fit(char *out, int n, const char *in, int max)
{
    int k = 0;
    if (n <= 0) return;
    if (max > n - 1) max = n - 1;
    for (const char *p = in ? in : ""; *p && k < max; p++) {
        int c = (unsigned char)*p;
        if (c >= 'a' && c <= 'z') c -= 32;
        if (c == ' ' || c == '_') c = '-';
        if (!fits(c) || (c == '-' && (k == 0 || out[k - 1] == '-'))) continue;
        out[k++] = (char)c;
    }
    while (k > 0 && out[k - 1] == '-') k--;
    out[k] = 0;
}

void np_open(const NpOpen *o)
{
    if (!o) return;
    snprintf(title, sizeof title, "%s", o->title ? o->title : "NAME");
    np_fit(name, sizeof name, o->name, NP_NAME_MAX);
    np_fit(newf, sizeof newf, o->new_name ? o->new_name : "NEW", NP_NAME_MAX);
    nfolders = 0;
    for (int i = 0; o->folders && i < o->nfolders && i < NP_FOLDERS_MAX; i++)
        snprintf(folders[nfolders++], sizeof folders[0], "%s", o->folders[i] ? o->folders[i] : "");
    allow_new = o->allow_new;
    folder = o->folder >= 0 && o->folder < nfolders + (allow_new ? 1 : 0) ? o->folder : nfolders || !allow_new ? 0 : nfolders;
    field = F_NAME, editing = 0, kx = ky = 0, cur = (int)strlen(name);
    open_ = 1;
}

int np_is_open(void) { return open_; }
void np_close(void) { open_ = 0, editing = 0; }

static int has_folder_row(void) { return nfolders > 0 || allow_new; }

void np_result(char *nm, int n, int *fo, char *nf, int nfn)
{
    if (nm && n > 0) snprintf(nm, (size_t)n, "%s", name);
    if (fo) *fo = !has_folder_row() ? -2 : folder >= nfolders ? -1 : folder;
    if (nf && nfn > 0) snprintf(nf, (size_t)nfn, "%s", folder >= nfolders ? newf : "");
}

/* ---------------------------------------------------------------- typing */
static char *typed(void) { return editing == 2 ? newf : name; }

static void type_char(int c)
{
    char *s = typed();
    int len = (int)strlen(s);
    if (len >= NP_NAME_MAX || !fits(c)) return;
    if (cur > len) cur = len;
    memmove(s + cur + 1, s + cur, (size_t)(len - cur + 1));
    s[cur++] = (char)c;
}

static void del_char(void)
{
    char *s = typed();
    int len = (int)strlen(s);
    if (cur > len) cur = len;
    if (cur <= 0) return;
    memmove(s + cur - 1, s + cur, (size_t)(len - cur + 1));
    cur--;
}

static void end_typing(void)
{
    char *s = typed(), t[NP_NAME_MAX + 1];
    np_fit(t, sizeof t, s, NP_NAME_MAX); /* no '-' first, last or twice */
    if (!*t) snprintf(t, sizeof t, "%s", editing == 2 ? "NEW" : "SAMPLE");
    snprintf(s, NP_NAME_MAX + 1, "%s", t);
    editing = 0;
}

static void key_press(void)
{
    int k = key_at(ky, kx);
    if (k == '<') del_char();
    else if (k == '*') end_typing();
    else type_char(k);
}

static int keyboard_button(int b)
{
    switch (b) {
    case NP_UP: ky = (ky + KROWS - 1) % KROWS; break;
    case NP_DOWN: ky = (ky + 1) % KROWS; break;
    case NP_LEFT:
    case NP_RIGHT: { /* over a wide key in one step */
        int a, n = key_span(ky, kx, &a);
        kx = b == NP_LEFT ? (a + KCOLS - 1) % KCOLS : (a + n) % KCOLS;
        break;
    }
    case NP_A: key_press(); break;
    case NP_B:
        if (!*typed()) end_typing();
        else del_char();
        break;
    case NP_Y: del_char(); break;
    case NP_X: type_char('-'); break;
    case NP_L1: if (cur > 0) cur--; break;
    case NP_R1: if (cur < (int)strlen(typed())) cur++; break;
    case NP_START: end_typing(); break;
    }
    return NP_OPEN;
}

int np_button(int b)
{
    if (!open_) return NP_NONE;
    if (editing) return keyboard_button(b);
    int rows = has_folder_row() ? NFIELD : NFIELD - 1;
    /* the fields, in order, skipping FOLDER when there is none */
    int idx = field == F_NAME ? 0 : field == F_FOLDER ? 1 : has_folder_row() ? field : field - 1;
    switch (b) {
    case NP_UP:
    case NP_DOWN:
        idx = (idx + (b == NP_UP ? rows - 1 : 1)) % rows;
        field = idx == 0 ? F_NAME : has_folder_row() ? idx : idx + 1;
        break;
    case NP_LEFT:
    case NP_RIGHT: {
        int nf = nfolders + (allow_new ? 1 : 0);
        if (field == F_FOLDER && nf > 0) folder = (folder + (b == NP_LEFT ? nf - 1 : 1)) % nf;
        break;
    }
    case NP_A:
    case NP_START:
        if (b == NP_START || field == F_SAVE) {
            open_ = 0;
            return NP_SAVED;
        }
        if (field == F_CANCEL) {
            open_ = 0;
            return NP_CANCELLED;
        }
        if (field == F_NAME) editing = 1, cur = (int)strlen(name), kx = ky = 0;
        else if (field == F_FOLDER && folder >= nfolders && allow_new) editing = 2, cur = (int)strlen(newf), kx = ky = 0;
        break;
    case NP_B:
        open_ = 0;
        return NP_CANCELLED;
    }
    return NP_OPEN;
}

/* ---------------------------------------------------------------- drawing */
static void put(const UapDraw *d, int x, int y, const char *s, int maxc, unsigned rgb)
{
    char b[160];
    if (maxc <= 0) return;
    if (maxc > (int)sizeof b - 1) maxc = (int)sizeof b - 1;
    snprintf(b, (size_t)maxc + 1, "%s", s);
    d->text(x, y, b, rgb, d->ud);
}

void np_draw(const UapDraw *d, int x, int y, int w, int h)
{
    if (!open_ || !d || !d->fill || !d->text || d->cw <= 0 || d->lh <= 0) return;
    int cw = d->cw, lh = d->lh, pad = cw;
    int rows = 1 + (has_folder_row() ? 1 : 0) + 2; /* NAME, FOLDER, SAVE, CANCEL */
    int kh = editing ? KROWS * (lh + lh / 2) + lh / 2 : 0;
    int bw = 44 * cw + 2 * pad, bh = (rows + 3) * lh + kh + 2 * pad;
    if (bw > w - 2 * cw) bw = w - 2 * cw;
    if (bh > h) bh = h;
    int bx = x + (w - bw) / 2, by = y + (h - bh) / 2;
    if (d->shade) d->fill(x, y, w, h, d->shade, d->ud);
    d->fill(bx - 2, by - 2, bw + 4, bh + 4, d->frame, d->ud);
    d->fill(bx, by, bw, bh, d->box, d->ud);
    int cols = (bw - 2 * pad) / cw, lc = 8, vc = cols - lc - 1;
    int tx = bx + pad, ty = by + pad;
    put(d, tx, ty, title, cols, d->title);
    ty += lh;
    d->fill(tx, ty - lh / 4, bw - 2 * pad, 1, d->frame, d->ud);
    for (int f = 0; f < NFIELD; f++) {
        if (f == F_FOLDER && !has_folder_row()) continue;
        int on = f == field;
        if (on && !editing) d->fill(bx + 2, ty - 1, bw - 4, lh, d->sel, d->ud);
        char v[160] = "";
        static const char *const lab[NFIELD] = {"NAME", "FOLDER", "SAVE", "CANCEL"};
        if (f == F_NAME) {
            if (editing == 1) {
                snprintf(v, sizeof v, "%.*s|%s", cur, name, name + cur);
            }
            else snprintf(v, sizeof v, "%s", *name ? name : "(none)");
        }
        else if (f == F_FOLDER) {
            if (folder >= nfolders) {
                if (editing == 2) snprintf(v, sizeof v, "+ NEW: %.*s|%s", cur, newf, newf + cur);
                else snprintf(v, sizeof v, "< + NEW: %s >  (A: name it)", newf);
            }
            else snprintf(v, sizeof v, "< %s >", folders[folder]);
        }
        put(d, tx, ty, lab[f], lc, on ? d->fg : d->dim);
        put(d, tx + (lc + 1) * cw, ty, v, vc, (on || (editing == 1 && f == F_NAME) || (editing == 2 && f == F_FOLDER)) ? d->fg : d->dim);
        ty += lh;
    }
    if (editing) {
        ty += lh / 2;
        int kw = (bw - 2 * pad) / KCOLS, khh = lh + lh / 2;
        for (int r = 0; r < KROWS; r++) {
            for (int c = 0; c < KCOLS; c++) {
                char k[8];
                int a, span = key_span(r, c, &a), sa;
                if (a != c) continue; /* drawn with its first column */
                int ch = key_at(r, c), x0 = tx + c * kw, wk = span * kw - 2;
                snprintf(k, sizeof k, "%s", ch == '<' ? "DEL" : ch == '*' ? "OK" : (char[2]){(char)ch, 0});
                key_span(ky, kx, &sa);
                int sel = r == ky && sa == a;
                d->fill(x0, ty, wk, khh - 2, sel ? d->accent : d->sel, d->ud);
                int len = (int)strlen(k);
                put(d, x0 + (wk - len * cw) / 2, ty + (khh - 2 - lh) / 2 + 2, k, len, sel ? d->box : d->fg);
            }
            ty += khh;
        }
    }
    put(d, tx, by + bh - pad - lh + 2,
        editing ? "A type  B del  X -  L1/R1 cursor  START ok" : "^v choose  <> folder  A edit/save  B cancel",
        cols, d->dim);
}
