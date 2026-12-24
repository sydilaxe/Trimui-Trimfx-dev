/* SPDX-License-Identifier: GPL-3.0-or-later */
/* An iPad on the Brick's bottom port, from inside the app (part of brickio, 0.7.5): what
 * kmod/usb-gadget-bk/brick-usb-device.sh does, done by usbaudio when the audio pop-up's IPAD USB row says so.
 * The port becomes a class-compliant USB audio (UAC2) and MIDI device for the iPad (docs/ipad.md):
 *
 *   RECORD   the iPad records the app: a copy of the app's main output (the pair it plays, after the effects)
 *            goes to the iPad as a USB input, while the app keeps playing to its own interface. Or 4 or 8 channels
 *            (0.9.0, ui_set_channels): the app's outputs from 1, each its own on the iPad
 *   SAMPLE   the app samples the iPad: what the iPad plays to "Brick" comes in as the app's input, in place of
 *            its interface's input pair. Or 4 or 8 channels of it (0.9.0, ui_set_channels), as the app's inputs from 1
 *   MIDI     both ways in either: the port's MIDI is a raw MIDI card ("Brick") that midi.c opens by itself
 *
 * One way at a time: the port's controller driver has a single isochronous endpoint (the kmod's README).
 *
 * The iPad is a tap, never the app's output or input device: it runs on the iPad's clock, and stops when the iPad
 * isn't recording or playing, which would stall an app whose audio it drove. Between the app's audio thread and the
 * iPad's own thread is an ARing (aring.h), which follows the two clocks' drift; when the iPad stops listening, the
 * ring fills and the app never notices.
 *
 *   ui_available   the modules in the working folder, a device controller and configfs: 1, or 0 (the row hidden)
 *   ui_load        the two modules (finit_module); loaded already: fine
 *   ui_gadget_up   the gadget, bound to the port (any other gadget unbound first: the caller stops its clock link)
 *   ui_gadget_down the gadget taken away
 *   ui_port        2 the iPad has configured the port, 1 the port is up and waiting, 0 not up
 *   ui_start/stop  the iPad's thread: RECORD writes the ring to the USBHost card; SAMPLE reads it into the ring
 *
 * Header only (static), like uadev.h: an app adds no file to its build. ui_root moves /sys and /proc for the tests
 * (which also leave modules and streams alone). */
#pragma once
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "aring.h"

#define UI_FN __attribute__((unused))

enum { UI_OFF, UI_RECORD, UI_SAMPLE };
#define UI_GADGET "brickiodev"
#define UI_KO_AUDIO "usb_f_uac2_bk.ko"
#define UI_KO_MIDI "usb_f_midi_bk.ko"
#define UI_CARD "USBHost" /* the audio card on the Brick's side (f_uac2's, as the kmod names it) */

static char ui_root_[128];
static UI_FN void ui_root(const char *r) { snprintf(ui_root_, sizeof ui_root_, "%s", r ? r : ""); }

static UI_FN int ui_put(const char *dir, const char *file, const char *v)
{
    char p[512];
    snprintf(p, sizeof p, "%s/%s", dir, file);
    int fd = open(p, O_WRONLY | O_TRUNC | O_CLOEXEC | (*ui_root_ ? O_CREAT : 0), 0644);
    if (fd < 0) return 0;
    char line[160];
    int n = snprintf(line, sizeof line, "%s\n", v);
    int ok = write(fd, line, (size_t)n) == n;
    close(fd);
    return ok;
}

static UI_FN int ui_get(const char *path, char *out, size_t n)
{
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    if (!fgets(out, (int)n, f)) out[0] = 0;
    fclose(f);
    out[strcspn(out, "\r\n")] = 0;
    return out[0] != 0;
}

static UI_FN void ui_cfg(char *p, size_t n, const char *rest)
{
    snprintf(p, n, "%s/sys/kernel/config/usb_gadget%s%s", ui_root_, rest ? "/" : "", rest ? rest : "");
}

/* the device controller (the bottom port): its name, 0 none */
static UI_FN int ui_udc(char *name, size_t n)
{
    char p[256];
    snprintf(p, sizeof p, "%s/sys/class/udc", ui_root_);
    DIR *d = opendir(p);
    struct dirent *e;
    name[0] = 0;
    while (d && (e = readdir(d)))
        if (e->d_name[0] != '.') { snprintf(name, n, "%s", e->d_name); break; }
    if (d) closedir(d);
    return name[0] != 0;
}

static UI_FN int ui_available(const char *dir)
{
    char p[512], u[64];
    struct stat st;
    snprintf(p, sizeof p, "%s/%s", dir && *dir ? dir : ".", UI_KO_AUDIO);
    if (stat(p, &st) != 0) return 0;
    snprintf(p, sizeof p, "%s/%s", dir && *dir ? dir : ".", UI_KO_MIDI);
    if (stat(p, &st) != 0) return 0;
    ui_cfg(p, sizeof p, NULL);
    return stat(p, &st) == 0 && ui_udc(u, sizeof u);
}

static UI_FN int ui_load_one(const char *dir, const char *ko, char *note, int n)
{
    char p[512], mod[64];
    struct stat st;
    snprintf(mod, sizeof mod, "%.*s", (int)(strlen(ko) - 3), ko); /* usb_f_uac2_bk */
    snprintf(p, sizeof p, "%s/sys/module/%s", ui_root_, mod);
    if (stat(p, &st) == 0) return 1;
    if (*ui_root_) return 1; /* (the tests load nothing) */
    snprintf(p, sizeof p, "%s/%s", dir && *dir ? dir : ".", ko);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { snprintf(note, (size_t)n, "%s: %s", p, strerror(errno)); return 0; }
#ifdef SYS_finit_module
    long r = syscall(SYS_finit_module, fd, "", 0);
    int e = errno;
#else
    long r = -1;
    int e = ENOSYS;
#endif
    close(fd);
    if (r != 0 && e != EEXIST) { snprintf(note, (size_t)n, "%s refused by the kernel (%s)", ko, strerror(e)); return 0; }
    return 1;
}

static UI_FN int ui_load(const char *dir, char *note, int n)
{
    return ui_load_one(dir, UI_KO_MIDI, note, n) && ui_load_one(dir, UI_KO_AUDIO, note, n);
}

static UI_FN void ui_gadget_down(void)
{
    char g[256], p[512];
    ui_cfg(g, sizeof g, UI_GADGET);
    struct stat st;
    if (stat(g, &st) != 0) return;
    ui_put(g, "UDC", "");
    snprintf(p, sizeof p, "%s/configs/c.1/uac2.x", g), unlink(p);
    snprintf(p, sizeof p, "%s/configs/c.1/midi.x", g), unlink(p);
    snprintf(p, sizeof p, "%s/configs/c.1/strings/0x409", g), rmdir(p);
    snprintf(p, sizeof p, "%s/configs/c.1", g), rmdir(p);
    snprintf(p, sizeof p, "%s/functions/uac2.x", g), rmdir(p);
    snprintf(p, sizeof p, "%s/functions/midi.x", g), rmdir(p);
    snprintf(p, sizeof p, "%s/strings/0x409", g), rmdir(p);
    rmdir(g);
}

/* the rate the gadget offers: the app's, where a USB audio host takes it, else 48 kHz (ALSA converts) */
static UI_FN int ui_rate_for(int app_rate)
{
    return app_rate == 44100 || app_rate == 48000 || app_rate == 88200 || app_rate == 96000 ? app_rate : 48000;
}

/* the channels, in RECORD or SAMPLE: 2 (stereo), or 4 or 8, each its own on the iPad (AUM's 1-2, 3-4 ...) */
static int ui_ch = 2;

/* the bytes a sample can have so that ch channels fit the port's one isochronous packet a millisecond (1024 bytes;
 * the gadget asks for a frame to spare): 3 (24-bit), 2 (16-bit), 0 they don't fit */
static UI_FN int ui_fit(int ch, int rate)
{
    int fr = (ui_rate_for(rate) + 999) / 1000 + 1;
    return fr * ch * 3 <= 1024 ? 3 : fr * ch * 2 <= 1024 ? 2 : 0;
}

/* with the stream stopped, before ui_gadget_up and ui_start: 2, 4 or 8, fewer if the rate has no room. Returns them */
static UI_FN int ui_set_channels(int ch, int rate)
{
    ch = ch >= 8 ? 8 : ch >= 4 ? 4 : 2;
    while (ch > 2 && !ui_fit(ch, rate)) ch /= 2;
    return ui_ch = ch;
}

static UI_FN int ui_gadget_up(int mode, int rate, const char *product, char *note, int n)
{
    char base[256], g[512], p[640], u[64], v[64];
    if (!ui_udc(u, sizeof u)) { snprintf(note, (size_t)n, "no USB device controller"); return 0; }
    ui_gadget_down();
    /* any other gadget holding the port (TrimUI's own; a clock link the caller didn't stop) lets go */
    ui_cfg(base, sizeof base, NULL);
    DIR *d = opendir(base);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, UI_GADGET)) continue;
        snprintf(g, sizeof g, "%s/%s", base, e->d_name);
        snprintf(p, sizeof p, "%s/UDC", g);
        if (ui_get(p, v, sizeof v)) ui_put(g, "UDC", "");
    }
    if (d) closedir(d);

    ui_cfg(g, sizeof g, UI_GADGET);
    int mk = mkdir(g, 0755) == 0;
    if (*ui_root_) { /* (configfs makes these by itself) */
        snprintf(p, sizeof p, "%s/strings", g), mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/configs", g), mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/functions", g), mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/configs/c.1", g), mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/configs/c.1/strings", g), mkdir(p, 0755);
    }
    if (!mk) { snprintf(note, (size_t)n, "can't make the gadget (%s)", strerror(errno)); return 0; }
    /* a version for each mode and channel count, so a host that remembers the device by its identity sees the change */
    snprintf(v, sizeof v, "0x01%d%d", ui_ch > 2 ? ui_ch : 0, mode == UI_RECORD ? 1 : 2);
    int ok = ui_put(g, "idVendor", "0x1d6b") && ui_put(g, "idProduct", "0x0105") &&
             ui_put(g, "bcdDevice", v) && ui_put(g, "bcdUSB", "0x0200") &&
             ui_put(g, "bDeviceClass", "0xEF") && ui_put(g, "bDeviceSubClass", "0x02") && ui_put(g, "bDeviceProtocol", "0x01");
    snprintf(p, sizeof p, "%s/strings/0x409", g);
    ok = ok && (mkdir(p, 0755) == 0 || errno == EEXIST) && ui_put(p, "manufacturer", "TrimUI") &&
         ui_put(p, "product", product && *product ? product : "Brick") && ui_put(p, "serialnumber", "brickio");
    if (!(*ui_root_)) snprintf(p, sizeof p, "%s/configs/c.1", g), ok = ok && (mkdir(p, 0755) == 0 || errno == EEXIST);
    snprintf(p, sizeof p, "%s/configs/c.1/strings/0x409", g);
    ok = ok && (mkdir(p, 0755) == 0 || errno == EEXIST) && ui_put(p, "configuration", mode == UI_RECORD ? "brickio record" : "brickio sample");
    snprintf(p, sizeof p, "%s/configs/c.1", g);
    ok = ok && ui_put(p, "MaxPower", "100") && ui_put(p, "bmAttributes", "0xC0");
    if (!ok) { snprintf(note, (size_t)n, "can't set the gadget up (%s)", strerror(errno)); ui_gadget_down(); return 0; }

    char f[640], r[16], cm[16], cs[16];
    snprintf(cm, sizeof cm, "%d", (1 << ui_ch) - 1);
    snprintf(cs, sizeof cs, "%d", ui_fit(ui_ch, rate));
    snprintf(r, sizeof r, "%d", ui_rate_for(rate));
    snprintf(f, sizeof f, "%s/functions/uac2.x", g);
    ok = mkdir(f, 0755) == 0;
    if (ok && mode == UI_RECORD) /* to the iPad (its input): asynchronous, no feedback needed */
        ok = ui_put(f, "p_chmask", cm) && ui_put(f, "p_srate", r) && ui_put(f, "p_ssize", cs) && ui_put(f, "c_chmask", "0");
    else if (ok) /* from the iPad (its output): adaptive, as no second isochronous endpoint is left for feedback */
        ok = ui_put(f, "c_chmask", cm) && ui_put(f, "c_srate", r) && ui_put(f, "c_ssize", cs) && ui_put(f, "c_sync", "adaptive") &&
             ui_put(f, "p_chmask", "0");
    ok = ok && ui_put(f, "p_mute_present", "0") && ui_put(f, "p_volume_present", "0") && ui_put(f, "c_mute_present", "0") &&
         ui_put(f, "c_volume_present", "0");
    snprintf(p, sizeof p, "%s/configs/c.1/uac2.x", g);
    ok = ok && symlink(f, p) == 0;
    if (!ok) { snprintf(note, (size_t)n, "the audio function: %s (module not loaded?)", strerror(errno)); ui_gadget_down(); return 0; }
    snprintf(f, sizeof f, "%s/functions/midi.x", g);
    ok = mkdir(f, 0755) == 0 && ui_put(f, "id", "Brick") && ui_put(f, "in_ports", "1") && ui_put(f, "out_ports", "1") &&
         ui_put(f, "buflen", "512");
    snprintf(p, sizeof p, "%s/configs/c.1/midi.x", g);
    ok = ok && symlink(f, p) == 0;
    if (!ok) { snprintf(note, (size_t)n, "the MIDI function: %s (module not loaded?)", strerror(errno)); ui_gadget_down(); return 0; }
    if (!ui_put(g, "UDC", u)) { snprintf(note, (size_t)n, "the port refused it (%s)", strerror(errno)); ui_gadget_down(); return 0; }
    snprintf(note, (size_t)n, "the bottom port is a USB audio and MIDI device (%s, %d ch, %d-bit, %s Hz, on %s)",
             mode == UI_RECORD ? "the iPad records the app" : "the app samples the iPad", ui_ch, 8 * ui_fit(ui_ch, rate), r, u);
    return 1;
}

static UI_FN int ui_port(void)
{
    char g[256], p[512], u[64], st[32];
    ui_cfg(g, sizeof g, UI_GADGET);
    snprintf(p, sizeof p, "%s/UDC", g);
    if (!ui_get(p, u, sizeof u)) return 0;
    snprintf(p, sizeof p, "%s/sys/class/udc/%s/state", ui_root_, u);
    ui_get(p, st, sizeof st);
    return !strcmp(st, "configured") ? 2 : 1;
}

/* the ALSA card named UI_CARD: its number, -1 none */
static UI_FN int ui_card(void)
{
    char p[192], l[256], id[64];
    snprintf(p, sizeof p, "%s/proc/asound/cards", ui_root_);
    FILE *f = fopen(p, "r");
    int card = -1, c;
    while (f && fgets(l, sizeof l, f))
        if (sscanf(l, " %d [%63[^] ]", &c, id) == 2 && !strcmp(id, UI_CARD)) { card = c; break; }
    if (f) fclose(f);
    return card;
}

/* ---------------------------------------------------------------- the iPad's thread */
typedef struct snd_pcm ui_pcm;
static struct {
    void *lib;
    int (*open)(ui_pcm **, const char *, int, int);
    int (*set_params)(ui_pcm *, int, int, unsigned, unsigned, int, unsigned);
    long (*writei)(ui_pcm *, const void *, unsigned long);
    long (*readi)(ui_pcm *, void *, unsigned long);
    int (*recover)(ui_pcm *, int, int);
    int (*close)(ui_pcm *);
} UA_;

static ARing ui_ring;
static atomic_int ui_mode_now; /* the audio thread's view: UI_OFF, UI_RECORD (push), UI_SAMPLE (pull) */
static atomic_int ui_run, ui_block;
static atomic_uint ui_xruns;
static int ui_rate_now = 48000, ui_thr_on;
static pthread_t ui_thr;

static UI_FN uint64_t ui_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static UI_FN int ui_alsa(void)
{
    if (UA_.lib) return 0;
    void *l = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!l) return -1;
#define UI_SYM(f, nm) if (!(*(void **)&UA_.f = dlsym(l, nm))) { dlclose(l); return -1; }
    UI_SYM(open, "snd_pcm_open") UI_SYM(set_params, "snd_pcm_set_params") UI_SYM(writei, "snd_pcm_writei")
    UI_SYM(readi, "snd_pcm_readi") UI_SYM(recover, "snd_pcm_recover") UI_SYM(close, "snd_pcm_close")
#undef UI_SYM
    UA_.lib = l;
    return 0;
}

#define UI_BLOCK 240 /* 5 ms at 48 kHz */
static UI_FN void *ui_loop(void *arg)
{
    (void)arg;
    struct sched_param sp = {.sched_priority = 60};
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp); /* (best effort) */
    int mode = atomic_load(&ui_mode_now);
    const int ch = ar_channels(&ui_ring);
    float buf[UI_BLOCK * AR_MAXCH];
    ui_pcm *pcm = NULL;
    while (atomic_load(&ui_run)) {
        if (!pcm) { /* the card comes with the gadget; open it (again, after the port went and came back) */
            int card = ui_card();
            char dev[32];
            snprintf(dev, sizeof dev, "plughw:%d", card);
            /* 0 playback, 1 capture; 1 SND_PCM_NONBLOCK; 14 FLOAT_LE, 3 RW_INTERLEAVED; 40 ms */
            if (card < 0 || UA_.open(&pcm, dev, mode == UI_RECORD ? 0 : 1, 1) < 0) { pcm = NULL; usleep(200000); continue; }
            if (UA_.set_params(pcm, 14, 3, (unsigned)ch, (unsigned)ui_rate_now, 1, 40000) < 0) { UA_.close(pcm), pcm = NULL; usleep(500000); continue; }
        }
        long r;
        if (mode == UI_RECORD) {
            ar_pull(&ui_ring, buf, UI_BLOCK, atomic_load(&ui_block), ui_now_ns());
            for (int done = 0; done < UI_BLOCK && atomic_load(&ui_run);) {
                r = UA_.writei(pcm, buf + ch * done, (unsigned long)(UI_BLOCK - done));
                if (r > 0) { done += (int)r; continue; }
                if (r == -EAGAIN) { usleep(2000); continue; } /* the iPad not taking it (not recording): wait */
                atomic_fetch_add(&ui_xruns, 1);
                if (UA_.recover(pcm, (int)r, 1) < 0) { UA_.close(pcm), pcm = NULL; break; }
            }
        } else {
            r = UA_.readi(pcm, buf, UI_BLOCK);
            if (r > 0) ar_push(&ui_ring, buf, (int)r, ch, ch > 2 ? AR_ALL : 0, ui_now_ns()), atomic_store(&ui_block, (int)r);
            else if (r == -EAGAIN || r == 0) usleep(2000);
            else {
                atomic_fetch_add(&ui_xruns, 1);
                if (UA_.recover(pcm, (int)r, 1) < 0) UA_.close(pcm), pcm = NULL, usleep(100000);
            }
        }
    }
    if (pcm) UA_.close(pcm);
    return NULL;
}

static UI_FN void ui_stop(void)
{
    atomic_store(&ui_mode_now, UI_OFF); /* the audio thread stops pushing or pulling first */
    if (ui_thr_on) atomic_store(&ui_run, 0), pthread_join(ui_thr, NULL), ui_thr_on = 0;
}

/* 1 started; with a stand-in root (the tests): the ring only, no thread */
static UI_FN int ui_start(int mode, int app_rate)
{
    ui_stop();
    if (mode == UI_OFF) return 1;
    ui_rate_now = app_rate > 0 ? app_rate : 48000;
    if (!*ui_root_) usleep(20000); /* (an audio callback that saw the old mode is done with the ring: longer than any) */
    ar_init(&ui_ring);
    ui_ring.rate = ui_rate_now;
    atomic_store(&ui_ring.ch, ui_ch);
    atomic_store(&ui_block, 256);
    atomic_store(&ui_xruns, 0);
    if (!*ui_root_) {
        if (ui_alsa() < 0) return 0;
        atomic_store(&ui_run, 1);
        atomic_store(&ui_mode_now, mode); /* (the thread reads it first) */
        if (pthread_create(&ui_thr, NULL, ui_loop, NULL) != 0) { atomic_store(&ui_mode_now, UI_OFF); return 0; }
        ui_thr_on = 1;
    } else
        atomic_store(&ui_mode_now, mode);
    return 1;
}

/* the audio thread: the app's out, src_ch interleaved (RECORD: a copy to the iPad, as many channels as it has) */
static inline void ui_out_ch(const float *out, int src_ch, int frames, uint64_t now_ns)
{
    if (atomic_load_explicit(&ui_mode_now, memory_order_acquire) != UI_RECORD) return;
    ar_push(&ui_ring, out, frames, src_ch, ar_channels(&ui_ring) > 2 ? AR_ALL : 0, now_ns);
    atomic_store_explicit(&ui_block, frames, memory_order_relaxed);
}
static inline void ui_out(const float *out, int frames, uint64_t now_ns) { ui_out_ch(out, 2, frames, now_ns); }

/* the audio thread: the app's stereo in (SAMPLE: replaced by the iPad's); returns the new "have input". With 4 or 8
 * channels, in takes ar_channels(&ui_ring) of them a frame */
static inline int ui_in(float *in, int frames, uint64_t now_ns, int had)
{
    if (atomic_load_explicit(&ui_mode_now, memory_order_acquire) != UI_SAMPLE) return had;
    return ar_pull(&ui_ring, in, frames, atomic_load_explicit(&ui_block, memory_order_relaxed), now_ns);
}
