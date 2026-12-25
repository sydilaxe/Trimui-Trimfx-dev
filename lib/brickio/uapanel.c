/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The audio pop-up (part of brickio): see uapanel.h */
#include "uapanel.h"

#include <stdio.h>
#include <string.h>

#include "usbaudio.h"

/* ---------------------------------------------------------------- MENU */
static int menu_down, menu_combo, menu_opened, menu_closing;
static unsigned menu_at;

int uap_menu_press(unsigned now_ms)
{
    menu_down = 1, menu_combo = 0, menu_opened = 0, menu_at = now_ms;
    menu_closing = 0;
    if (uap_is_open()) { /* MENU closes the pop-up, and its release isn't a tap */
        uap_open(0);
        menu_closing = 1;
    }
    return UAP_MENU_NONE;
}

int uap_menu_release(unsigned now_ms)
{
    int tap = menu_down && !menu_combo && !menu_opened && !menu_closing && now_ms - menu_at < UAP_HOLD_MS;
    menu_down = 0, menu_closing = 0;
    return tap ? UAP_MENU_QUIT : UAP_MENU_NONE;
}

int uap_menu_tick(unsigned now_ms)
{
    if (!menu_down || menu_combo || menu_opened || menu_closing || now_ms - menu_at < UAP_HOLD_MS) return UAP_MENU_NONE;
    menu_opened = 1;
    uap_open(1);
    return UAP_MENU_OPEN;
}

void uap_menu_combo(void)
{
    if (menu_down) menu_combo = 1;
}

int uap_menu_held(void) { return menu_down; }

/* ---------------------------------------------------------------- the rows */
enum { R_OUT, R_IN, R_OUTPAIR, R_INPAIR, R_CLOCK, R_BUFFER, R_LATENCY, R_MODE, R_DRIVER, R_WIFI, R_MIDI, R_IPAD, R_BRICK, R_MORE, R_APP };
#define MAXROWS 40
static const UapRow *app_rows;
static int napp;
static const char *app_heading = "", *app_name = "";
static int open_, sel; /* sel: an index into the rows shown */
static int more; /* on MORE's page: the rows set once and left */
static unsigned char unfolded[MAXROWS]; /* by the app's row: a fold row opened */

void uap_set_rows(const char *heading, const UapRow *rows, int n)
{
    if (rows != app_rows) memset(unfolded, 0, sizeof unfolded);
    app_heading = heading ? heading : "", app_rows = rows, napp = rows ? n : 0;
    if (napp > MAXROWS) napp = MAXROWS;
}
void uap_set_title(const char *name) { app_name = name ? name : ""; }
int uap_is_open(void) { return open_; }
void uap_open(int on) { open_ = on, sel = 0, more = 0; } /* from the top each time */
void uap_toggle(void) { uap_open(!open_); }

/* the rows shown now: the sound's that apply, the app's (R_APP + i), then MORE; or on its page, the rest of brickio's */
static int rows_now(int *ids, const UaStatus *st)
{
    const UaStatus s = *st;
    int n = 0, in = !ua_no_input();
    if (more) {
        if (in) ids[n++] = R_LATENCY;
        ids[n++] = R_MODE;
        ids[n++] = R_DRIVER;
        if (ua_wifi_state() >= 0) ids[n++] = R_WIFI;
        if (ua_usb_midi() >= 0) ids[n++] = R_MIDI;
        if (ua_ipad() >= 0) ids[n++] = R_IPAD;
        if (ua_brick() >= 0) ids[n++] = R_BRICK;
        return n;
    }
    ids[n++] = R_OUT;
    if (in) ids[n++] = R_IN;
    if ((s.out_dev_ch ? s.out_dev_ch : s.out_ch) > 2) ids[n++] = R_OUTPAIR;
    if (in && s.in_ch > 2) ids[n++] = R_INPAIR;
    if (ua_clock(NULL, 0, NULL) > 1) ids[n++] = R_CLOCK;
    ids[n++] = R_BUFFER;
    int hide = 0; /* under a folded fold row */
    for (int i = 0; i < napp && n < MAXROWS - 1; i++) {
        unsigned f = app_rows[i].flags;
        if (f & UAP_ROW_FOLD) hide = !unfolded[i];
        else if (!(f & UAP_ROW_DETAIL)) hide = 0;
        else if (hide) continue;
        ids[n++] = R_APP + i;
    }
    ids[n++] = R_MORE;
    return n;
}

/* the detail rows under fold row i */
static int details(int i)
{
    int k = 0;
    while (i + 1 + k < napp && (app_rows[i + 1 + k].flags & (UAP_ROW_DETAIL | UAP_ROW_FOLD)) == UAP_ROW_DETAIL) k++;
    return k;
}
static int is_fold(int id) { return id >= R_APP && (app_rows[id - R_APP].flags & UAP_ROW_FOLD); }
static int is_detail(int id) { return id >= R_APP && (app_rows[id - R_APP].flags & UAP_ROW_DETAIL); }

/* ---------------------------------------------------------------- presets */
void uap_preset_value(char *buf, int n, void *presets)
{
    const UapPresets *p = presets;
    int k = p && p->which ? p->which(p->ud) : -1;
    snprintf(buf, (size_t)n, "%s", k >= 0 && k < p->n ? p->list[k].name : "CUSTOM");
}
void uap_preset_adjust(int dir, void *presets)
{
    const UapPresets *p = presets;
    if (!p || p->n <= 0) return;
    int k = p->which ? p->which(p->ud) : -1;
    if (k < 0 || k >= p->n) k = dir > 0 ? 0 : p->n - 1;
    else k = ((k + (dir > 0 ? 1 : -1)) % p->n + p->n) % p->n;
    if (p->list[k].apply) p->list[k].apply(p->ud);
}

static const char *label(int id)
{
    static const char *const l[] = {"OUTPUT", "INPUT", "OUT CH", "IN CH", "CLOCK", "BUFFER", "LATENCY", /* as HI5's */
                                    "AUDIO MODE", "DRIVER", "WI-FI", "USB MIDI", "IPAD USB", "BRICK AUDIO", "MORE"};
    return id >= R_APP ? app_rows[id - R_APP].label : l[id];
}

static void value(int id, const UaStatus *st, char *v, int n)
{
    const UaStatus s = *st;
    float ms;
    switch (id) {
    case R_OUT:
    case R_IN: {
        int au = id == R_IN ? s.in_auto : s.out_auto;
        const char *nm = id == R_IN ? s.in_name : s.out_name;
        snprintf(v, (size_t)n, "%s%s", au ? "AUTO: " : "", *nm ? nm : "none");
        break;
    }
    case R_OUTPAIR:
    case R_INPAIR: {
        int ch = id == R_INPAIR ? s.in_ch : s.out_dev_ch ? s.out_dev_ch : s.out_ch, pr = id == R_INPAIR ? s.in_pair : s.out_pair;
        snprintf(v, (size_t)n, "%d-%d of %d", pr * 2 + 1, pr * 2 + 2, ch);
        break;
    }
    case R_CLOCK: {
        char nm[64];
        int ok;
        ua_clock(nm, sizeof nm, &ok);
        snprintf(v, (size_t)n, "%s%s", nm, ok == 0 ? "  NOT LOCKED" : ok == 1 ? "  (locked)" : "");
        break;
    }
    case R_BUFFER:
        snprintf(v, (size_t)n, "%s%d frames  %.1f ms%s", s.buffer_auto ? "AUTO  " : "", s.buffer,
                 (float)s.buffer * 1000.f / (float)(s.rate > 0 ? s.rate : 48000), s.buffer_auto ? "  (A: keep)" : "");
        break;
    case R_LATENCY: {
        int r = ua_latency_result(&ms);
        if (r == 2) snprintf(v, (size_t)n, "%.1f ms round trip  (A: again)", ms);
        else snprintf(v, (size_t)n, "%s", r == 1 ? "listening..." : r == -1 ? "nothing came back (A: again)" : "A: out to in, by a cable");
        break;
    }
    case R_MODE: {
        int now = ua_tune_state(), next = ua_tune_next();
        if (ua_tune_forced()) snprintf(v, (size_t)n, "%s  (set in launch.sh)", now ? "ON" : "OFF");
        else if (now == next) snprintf(v, (size_t)n, "%s", now ? "ON" : "OFF");
        else snprintf(v, (size_t)n, "%s  (%s from the next start)", now ? "ON" : "OFF", next ? "ON" : "OFF");
        break;
    }
    case R_DRIVER: {
        int now = ua_driver_state(), next = ua_driver_next();
        const char *nw = now ? "NEW" : "BUILT-IN";
        if (ua_driver_forced()) snprintf(v, (size_t)n, "%s  (set in launch.sh)", nw);
        else if (ua_driver_blocked()) snprintf(v, (size_t)n, "%s  (off after a crash: > to retry)", nw);
        else if (now == next) snprintf(v, (size_t)n, "%s", nw);
        else snprintf(v, (size_t)n, "%s  (%s from the next start)", nw, next ? "NEW" : "BUILT-IN");
        break;
    }
    case R_WIFI: snprintf(v, (size_t)n, "%s", ua_wifi_state() ? "ON" : "OFF  (the audio mode's)"); break;
    case R_MIDI: snprintf(v, (size_t)n, "%s", ua_usb_midi() ? "ON" : "OFF  (audio only: other MIDI still works)"); break;
    case R_IPAD: {
        int m = ua_ipad(), port = ua_ipad_port();
        /* RECORD: the iPad records the app's output; SAMPLE: the app's input is the iPad (uaipad.h) */
        const char *st = !m ? "" : port == 2 ? "  iPad connected" : "  plug in the iPad";
        int ch = ua_ipad_channels();
        if (m && ch > 2) snprintf(v, (size_t)n, "%s %d CH%s", m == 1 ? "RECORD" : "SAMPLE", ch, st);
        else snprintf(v, (size_t)n, "%s%s", m == 1 ? "RECORD" : m == 2 ? "SAMPLE" : "OFF", st);
        break;
    }
    case R_BRICK: {
        char nm[32];
        int m = ua_brick(), r, k = ua_brick_peers(nm, sizeof nm, &r);
        /* SEND: the app's output to the Bricks listening; LISTEN: the app's input is the sending Brick */
        const char *md = m == 1 ? "SEND" : m == 2 ? "LISTEN" : "OFF";
        if (!m) snprintf(v, (size_t)n, "OFF");
        else if (!k) snprintf(v, (size_t)n, "%s  link a Brick", md);
        else if (r) snprintf(v, (size_t)n, "%s  %s is at %d Hz: set both alike", md, nm, r);
        else if (k > 1) snprintf(v, (size_t)n, "%s  %s and %d more", md, nm, k - 1);
        else snprintf(v, (size_t)n, "%s  %s", md, nm);
        break;
    }
    case R_MORE: /* what is there */
        snprintf(v, (size_t)n, "A: %sdriver%s%s%s%s", ua_no_input() ? "" : "latency, ", ua_wifi_state() >= 0 ? ", Wi-Fi" : "",
                 ua_usb_midi() >= 0 ? ", MIDI" : "", ua_ipad() >= 0 ? ", iPad" : "", ua_brick() >= 0 ? ", Brick" : "");
        break;
    default:
        if (id >= R_APP && app_rows[id - R_APP].value) app_rows[id - R_APP].value(v, n, app_rows[id - R_APP].ud);
        else v[0] = 0;
        if (is_fold(id) && details(id - R_APP)) {
            size_t l = strlen(v);
            if (unfolded[id - R_APP]) snprintf(v + l, (size_t)n - l, "  (A: hide)");
            else snprintf(v + l, (size_t)n - l, "  (A: show %d)", details(id - R_APP));
        }
    }
}

static void adjust(int id, int dir)
{
    switch (id) {
    case R_OUT: ua_cycle_device(0, dir); break;
    case R_IN: ua_cycle_device(1, dir); break;
    case R_OUTPAIR: ua_cycle_pair(0, dir); break;
    case R_INPAIR: ua_cycle_pair(1, dir); break;
    case R_BUFFER: ua_cycle_buffer(dir); break;
    case R_CLOCK: ua_cycle_clock(dir); break;
    case R_MODE: if (!ua_tune_forced()) ua_set_tune(dir > 0); break;
    case R_DRIVER: if (!ua_driver_forced()) ua_set_driver(dir > 0); break;
    case R_WIFI: ua_wifi(dir > 0); break;
    case R_MIDI: ua_set_usb_midi(dir > 0); break;
    case R_IPAD: ua_cycle_ipad(dir); break;
    case R_BRICK: ua_cycle_brick(dir); break;
    case R_MORE: break; /* (A opens it) */
    default:
        if (id >= R_APP && app_rows[id - R_APP].adjust) app_rows[id - R_APP].adjust(dir, app_rows[id - R_APP].ud);
    }
}

static void press(int id)
{
    if (is_fold(id) && details(id - R_APP)) unfolded[id - R_APP] = !unfolded[id - R_APP]; /* the rows under it */
    else if (id == R_MORE) more = 1, sel = 0;
    else if (id == R_LATENCY) ua_latency_test();
    else if (id == R_BUFFER) ua_keep_buffer();
    else if (id == R_MODE) { if (!ua_tune_forced()) ua_set_tune(!ua_tune_next()); }
    else if (id == R_DRIVER) { if (!ua_driver_forced()) ua_set_driver(!ua_driver_next()); }
    else if (id == R_WIFI) ua_wifi(!ua_wifi_state());
    else if (id == R_MIDI) ua_set_usb_midi(!ua_usb_midi());
    else if (id >= R_APP && app_rows[id - R_APP].press) app_rows[id - R_APP].press(app_rows[id - R_APP].ud);
    else adjust(id, 1);
}

int uap_button(int b)
{
    if (!open_) return 0;
    UaStatus s;
    ua_status(&s);
    int ids[MAXROWS], n = rows_now(ids, &s);
    if (sel >= n) sel = n - 1;
    if (sel < 0) sel = 0;
    switch (b) {
    case UAP_UP: sel = (sel + n - 1) % n; break;
    case UAP_DOWN: sel = (sel + 1) % n; break;
    case UAP_LEFT:
    case UAP_Y: adjust(ids[sel], -1); break;
    case UAP_RIGHT:
    case UAP_X: adjust(ids[sel], 1); break;
    case UAP_A: press(ids[sel]); break;
    case UAP_B:
        if (more) { /* back, to the MORE row */
            more = 0;
            sel = rows_now(ids, &s) - 1;
            break;
        }
        open_ = 0;
        break;
    case UAP_MENU: open_ = 0; break;
    }
    return 1;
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

static void status_lines(char l[3][160], const UaStatus *st)
{
    const UaStatus s = *st;
    float ms;
    const char *path = s.duplex ? (s.have_input ? "DUPLEX" : "PLAYBACK") : s.direct_out ? "DIRECT" : "SHARED";
    snprintf(l[0], 160, "%s%s%s  %s ~%.1f ms  driver %s", path, s.native ? " NATIVE" : "", s.resampling ? " RESAMPLED" : "",
             s.have_input ? "round trip" : "out", s.latency_ms, ua_driver_state() ? "NEW" : "BUILT-IN");
    snprintf(l[1], 160, "%s", *s.hw_out ? s.hw_out : "(the hardware's format: not open)");
    int lt = ua_latency_result(&ms);
    char meas[40] = "";
    if (lt == 2) snprintf(meas, sizeof meas, "  measured %.1f ms", ms);
    snprintf(l[2], 160, "dropouts %u  underruns %u  reopens %u  RT %s%s", s.dropouts, s.underruns, s.reopens,
             s.rt > 0 ? "on" : s.rt < 0 ? "REFUSED" : "-", meas);
}

/* the first page's one line: whether it runs well, the delay, the rate */
static int status_short(char *l, int n, const UaStatus *s)
{
    int bad = s->dropouts || s->rt < 0;
    snprintf(l, (size_t)n, "%s   %.1f ms %s   %g kHz   %u dropout%s%s", bad ? "CHECK" : "OK", s->latency_ms,
             s->have_input ? "round trip" : "out", (double)s->rate / 1000., s->dropouts, s->dropouts == 1 ? "" : "s",
             s->rt < 0 ? "   RT REFUSED" : "");
    return bad;
}

/* a thin line above row i: before the app's rows (when their heading is only the app's name, already in the title),
 * one flagged UAP_ROW_GAP, and MORE */
static int first_app(const int *ids, int i) { return ids[i] >= R_APP && (i == 0 || ids[i - 1] < R_APP); }
static int headed(const int *ids, int i) { return first_app(ids, i) && *app_heading && strcmp(app_heading, app_name); }
static int gap(const int *ids, int i)
{
    return i > 0 && (ids[i] == R_MORE || (first_app(ids, i) && !headed(ids, i)) ||
                     (ids[i] >= R_APP && (app_rows[ids[i] - R_APP].flags & UAP_ROW_GAP)));
}

void uap_draw(const UapDraw *d, int x, int y, int w, int h)
{
    if (!open_ || !d || !d->fill || !d->text || d->cw <= 0 || d->lh <= 0) return;
    UaStatus s; /* (once a frame: every row reads it) */
    ua_status(&s);
    int ids[MAXROWS], n = rows_now(ids, &s);
    if (sel >= n) sel = n - 1;
    if (sel < 0) sel = 0;
    int cw = d->cw, lh = d->lh, pad = cw, nst = more ? 3 : 1;
    int extra = 0, gaps = 1, lc = 0; /* the app's heading; the thin lines (one over the status); the widest label */
    for (int i = 0; i < n; i++) {
        extra += headed(ids, i), gaps += gap(ids, i);
        int l = (int)strlen(label(ids[i])) + (is_detail(ids[i]) ? 2 : 0);
        if (l > lc) lc = l;
    }
    /* the box: title, the rows, the status, the hint. All on one page: the rows a little closer when that's what it
     * takes (down to 7/8), and only then scrolled */
    int bw = 60 * cw + 2 * pad, room = h - 4 - 2 * pad, fixed = 2 + extra + nst;
    if (bw > w - 4) bw = w - 4;
    int low = lh - lh / 8;
#define NEED(rows) (((rows) + fixed) * lh + gaps * (lh / 3))
    while (lh > low && NEED(n) > room) lh--;
    int vis = n; /* rows that fit, scrolled to keep the selection in view */
    while (vis > 1 && NEED(vis) > room) vis--;
    int bh = NEED(vis) + 2 * pad, gh = lh / 3;
#undef NEED
    if (bh > h - 4) bh = h - 4;
    int top = 0;
    if (sel >= vis) top = sel - vis + 1;
    int bx = x + (w - bw) / 2, by = y + (h - bh) / 2;
    if (d->shade) d->fill(x, y, w, h, d->shade, d->ud);
    d->fill(bx - 2, by - 2, bw + 4, bh + 4, d->frame, d->ud);
    d->fill(bx, by, bw, bh, d->box, d->ud);
    int cols = (bw - 2 * pad) / cw;
    if (lc > cols / 2) lc = cols / 2;
    int vc = cols - lc - 2, tx = bx + pad, ty = by + pad;
    char t[160];
    snprintf(t, sizeof t, "AUDIO%s%s%s", *app_name ? "  -  " : "", app_name, more ? "  -  MORE" : "");
    put(d, tx, ty, t, cols, d->title);
    ty += lh;
    for (int i = top; i < n && i < top + vis; i++) {
        if (gap(ids, i)) {
            d->fill(tx, ty + gh / 2 - 1, bw - 2 * pad, 1, d->sel, d->ud);
            ty += gh;
        }
        if (headed(ids, i)) { /* the app's own, under its heading */
            put(d, tx, ty, app_heading, cols, d->accent);
            ty += lh;
        }
        if (i == sel) d->fill(bx + 2, ty - 1, bw - 4, lh, d->sel, d->ud);
        char v[160];
        value(ids[i], &s, v, sizeof v);
        int ind = is_detail(ids[i]) ? 2 : 0; /* a detail row, set in under its fold row */
        put(d, tx + ind * cw, ty, label(ids[i]), lc - ind, i == sel ? d->fg : d->dim);
        put(d, tx + (lc + 2) * cw, ty, v, vc, d->fg);
        ty += lh;
    }
    if (top + vis < n) put(d, bx + bw - pad - cw, ty - lh, "v", 1, d->fg);
    d->fill(tx, ty + gh / 2 - 1, bw - 2 * pad, 1, d->sel, d->ud);
    ty += gh;
    char l[3][160];
    if (more) {
        status_lines(l, &s);
        for (int k = 0; k < 3; k++, ty += lh) put(d, tx, ty, l[k], cols, k == 2 && (s.dropouts || s.rt < 0) ? d->warn : d->dim);
    } else {
        int bad = status_short(l[0], sizeof l[0], &s);
        put(d, tx, ty, l[0], cols, bad ? d->warn : d->accent);
    }
    put(d, tx, by + bh - pad - lh, more ? "up/down choose  left/right change  A test / toggle  B back"
                                        : "up/down choose  left/right change  A press  B close", cols, d->dim);
}
