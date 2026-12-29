/* SPDX-License-Identifier: GPL-3.0-or-later */
/* USB audio for the TrimUI Brick / Brick Pro: see usbaudio.h. */
#define _GNU_SOURCE
#include "usbaudio.h"
#include "monotime.h"

#include <errno.h>
#include <glob.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "aring.h"
#include "duplex.h"
#include "tune.h"
#include "kdrv.h"
#include "rtsys.h"
#include "pwfree.h"
#include "blocktime.h"
#include "uadev.h"
#include "boundcall.h"
#include "uaclock.h"
#include "midi.h"
#include "uaipad.h"
#include "link.h"
#include "blinkauto.h"
#include "plat.h"
#include "safefile.h"

/* (midi.c may not be linked into an app: then the USB MIDI row does nothing) */
__attribute__((weak)) void midi_ignore(const char *key, int on);
/* the clock link (link.c), lent to the iPad and back (uaipad.h); an app without link.c has none */
__attribute__((weak)) int link_follow_state(void);
__attribute__((weak)) void link_follow_stop(void);
__attribute__((weak)) int link_follow_resume(void);
__attribute__((weak)) int link_follow_start(const char *app, void (*on_bytes)(const uint8_t *b, int n, uint64_t t_us, void *ud), void *ud,
                                            void (*notice)(const char *msg));
__attribute__((weak)) void link_follow_data(int on);
/* another Brick's sound (blinkauto.c); an app without it has no BRICK AUDIO row */
__attribute__((weak)) int bla_lead_start(const BlConfig *c, const char *sysfs);
__attribute__((weak)) int bla_follow_start(const BlConfig *c);
__attribute__((weak)) void bla_stop(void);
__attribute__((weak)) void bla_send(int port, const float *stereo, int frames, double heard);
__attribute__((weak)) int bla_pull(int port, float *dst, int frames, double *heard);
__attribute__((weak)) int bla_peers(BlinkHello *first);
__attribute__((weak)) int bla_rate(int port);

static int rate_hz = 48000; /* UaConfig.rate, or the interface's own (rate_device) */
static int rate_device;     /* UA_RATE_DEVICE: chosen for each interface as it opens */
static int rate_told;       /* cfg.rate_changed called for rate_hz */
static char out_key[24];    /* the output interface's identity (uadev.h), for ua_status */
static float *mc_in, *mc_out; /* process_mc: every channel, MAXFR x MAXCH each */
#define RATE rate_hz
#define MAXCH 32  /* the direct path: every channel an interface has (an 18-in one's pairs past 4) */
#define SDLCH 8   /* SDL2's most */
#define NEW_DRIVER "snd-usb-audio-bk"
#define MAXFR 4096

static UaConfig cfg;
static ARing ring;
static SDL_AudioDeviceID out_dev, in_dev;
static char out_name[128], in_name[128];      /* open ("" = the default device) */
static char out_want[128], in_want[128];      /* chosen in SETUP ("" = AUTO) */
static int in_pair_want, out_pair_want;
static int buf_user;                          /* 0 AUTO, else frames */
#define NDEVBUF 8
static struct { char id[48]; int frames; } devbuf[NDEVBUF]; /* a buffer chosen for one interface (by card id) */
static int env_buffer;                        /* <app>_BUFFER: fixed for every interface */
/* AUTO on the direct path (DUPLEX / PLAYBACK) starts at the lowest buffer, 64 frames, and an interface that
 * can't keep up grows from there; where it settled is kept for that card (audio.txt "auto@<card>=") so the
 * next start begins there with no dropouts. Choosing AUTO again in SETUP forgets it. The SDL path starts at
 * 256 as before */
#define DX_AUTO 64
static struct { char id[48]; int frames; } autobuf[NDEVBUF];
static int buffer = 256;                      /* frames, now */
static atomic_int in_ch = 2, out_ch = 2, in_pair, out_pair, in_block = 256, have_in, guard;
static atomic_int rt_out, rt_in;              /* 0 not yet, 1 on, -1 refused */
static int out_core = -1, in_core = -1;      /* the cores the output and input threads keep to (-1: any) */
static atomic_uint out_calls, out_clips, dropouts, hw_period_a;
static atomic_ullong last_call_ns;
static unsigned reopens, notes;
static int started;
static Uint32 hw_at, last_out_check, last_in_check, grow_at;
static int just_opened; /* the output opened since AUTO last looked: its count starts over */
static unsigned seen_out_calls, seen_w, drop_mark;
static char hw_in[64], hw_out[64];
static int matched_period; /* the buffer was matched to this interface's period (once a device) */
static int direct_in, direct_out, direct_off; /* DIRECT in use; off (by setting, or it failed on this device) */
static char direct_failed[128];
/* DUPLEX: one USB interface both ways, run by duplex.c (no SDL streams, no cushion) */
static int duplex_on, duplex_off, duplex_periods = 2;
/* DUPLEX keeping a period more out, by itself: <app>_PERIODS unset, and the interface missing periods
 * with 2 queued (6 in 10 s): a full-speed one (the bluebox) at 128 frames. For that card, at that buffer
 * and below; kept in audio.txt (periods3@<card>=<frames>), so the next start needs no 10 s to find it */
static int periods_env, dx_periods_now = 2;
static char dx_more[48];
static int dx_more_frames; /* ... at this buffer and below */
static Uint32 dx_win_at;
static unsigned dx_win_x;
static int dx_win_armed; /* 0 for the first 3 s after opening: a reopen's own misses don't count */
static char duplex_failed[48];                /* a card it failed on: the SDL path for it */
static unsigned dx_seen_xruns;
static Uint32 dx_held_at; /* when to log what DUPLEX really holds (0: done) */
/* the system around the audio (rtsys.h), each off by a setting: <app>_MLOCK=0 (2: new mappings too),
 * <app>_NOIDLE=0, <app>_USBPM=0, <app>_IRQ=0; and the direct path's <app>_RESAMPLE=0, <app>_NATIVE=1 */
static int mlock_mode = 1, noidle_on = 1, usbpm_on = 1, irq_on = 1, resample_on = 1, native_want;
static int late_on;     /* <app>_LATELOG=1: late.txt beside audio.txt, where each late moment came from (dxlog.h) */
static int ride_on = 1; /* <app>_RIDE=0: an output that runs dry stops and restarts, as before 0.9.3 */
static unsigned dx_seen_rides, dx_seen_added;
static Uint32 dx_added_at;
static int noidle_fd = -1;
static RtsIrq irq_saved;
static int tuned_card = -1;
static char mem_note[96];
static void tune_card(const char *dev);
static void restore_pm(void);

static void lg(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void lg(const char *tag, const char *fmt, ...)
{
    char b[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (cfg.log) cfg.log(tag, "%s", b);
    else fprintf(stderr, "%s %s\n", tag, b);
}

/* <app>_<what> from the environment (NULL if unset) */
static const char *app_env(const char *app, const char *what)
{
    char n[64];
    snprintf(n, sizeof n, "%s_%s", app, what);
    return getenv(n);
}

static void go_realtime(atomic_int *flag, int prio, int core)
{
    if (atomic_load_explicit(flag, memory_order_relaxed)) return;
    /* the audio mode: above MustardOS's PipeWire (88), which otherwise can take the core from us */
    struct sched_param sp = {.sched_priority = prio + (tune_on() ? 10 : 0)};
    atomic_store(flag, pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0 ? 1 : -1);
    if (core >= 0) { /* a core of its own: neither the screen nor the other audio thread makes it wait */
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(core, &set);
        pthread_setaffinity_np(pthread_self(), sizeof set, &set);
    }
}

/* <app>_PIN (on unless 0): the output thread (the effects) on the last core, the input thread on the
 * one before, everything else (the main thread and every thread it starts from now on: SDL's, the
 * engine's helper) on the rest. One core for both audio threads made the input wait behind the
 * effects at small buffers: the capture side overran, and an interface whose playback follows its
 * capture (implicit feedback) slowed its output too */
static char pin_note[160]; /* logged once the log is set up (ua_start) */
static int pw_keep;          /* <APP>_PIPEWIRE=keep: an interface PipeWire holds is left to it (pw_free) */
static char pw_note[200];    /* (a PipeWire give-back at start, logged in ua_start) */
static void pin_cores(const char *app)
{
    const char *e = app_env(app, "MLOCK");
    mlock_mode = e && *e ? atoi(e) : 1;
    if (mlock_mode) rts_lock_memory(mlock_mode >= 2, mem_note, sizeof mem_note);
    e = app_env(app, "PIN");
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if ((e && *e == '0') || n < 3) return;
    /* <app>_CORES=out,in chooses them (an app with threads of its own to place: see ua_cores) */
    int oc = (int)n - 1, ic = (int)n - 2;
    if ((e = app_env(app, "CORES")) && sscanf(e, "%d,%d", &oc, &ic) == 2 && (oc < 0 || oc >= n || ic < 0 || ic >= n || oc == ic)) oc = (int)n - 1, ic = (int)n - 2;
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < n; i++)
        if (i != oc && i != ic) CPU_SET(i, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof set, &set) != 0) return;
    out_core = oc, in_core = ic;
    snprintf(pin_note, sizeof pin_note, "output thread on core %d, input thread on core %d, the rest on the others (%s_PIN=0 turns this off)",
             out_core, in_core, app);
}

/* the audio mode (tune.c), on unless <app>_TUNE=0, for as long as the app runs: the processor at full
 * speed, every interrupt but USB's off both audio cores (rtsys.h puts the USB controller's on the input
 * thread's), and the audio threads above PipeWire. Wi-Fi off once the app says it's done with the
 * network (ua_wifi(0): its update check); <app>_WIFI=1 keeps it on (HI5S sync), <app>_WIFI=0 has it off
 * from the start. All put back when the app ends, however it ends */
/* the pop-up's choices (uapanel.h), kept in audio.txt with the devices: the audio mode and the driver, read here
 * (before ua_start knows where audio.txt is: ua_settings, else audio.txt in the working folder). A setting in the
 * environment wins over them */
static char pin_settings[300] = "audio.txt";
static int set_tune = -1, set_driver = -1; /* -1 not chosen; 0 off / built-in; 1 on / the newer driver */
static int tune_env, driver_env;           /* set by <app>_TUNE / <app>_DRIVER */

void ua_settings(const char *path)
{
    if (path && *path) snprintf(pin_settings, sizeof pin_settings, "%s", path);
}

/* an interface's own choices (0.7), by its USB identity: the driver ("driver@0926:0206=new" or "=builtin", over the
 * general one) and a USB configuration ("usbconfig@0926:0206=2"); written by the Probe, or by hand */
#define NDEVSET 8
static struct { char key[24]; int driver; int usbcfg; char clock[64]; int midi; } devset[NDEVSET]; /* driver: -1 the general one; clock:
                                                                                          * its clock source (uaclock.h; "": as it is) */

static int devset_slot(const char *key, int make)
{
    for (int i = 0; i < NDEVSET; i++) if (devset[i].key[0] && !strcmp(devset[i].key, key)) return i;
    if (!make) return -1;
    for (int i = 0; i < NDEVSET; i++)
        if (!devset[i].key[0]) {
            snprintf(devset[i].key, sizeof devset[i].key, "%s", key);
            devset[i].driver = -1, devset[i].usbcfg = 0, devset[i].clock[0] = 0, devset[i].midi = -1;
            return i;
        }
    return -1;
}

static void pick_choice(const char *key, const char *v)
{
    int k;
    if (!strcmp(key, "tune")) set_tune = atoi(v) ? 1 : 0;
    else if (!strcmp(key, "driver")) set_driver = !strcmp(v, "builtin") || !strcmp(v, "built-in") ? 0 : 1;
    else if (!strncmp(key, "driver@", 7) && key[7] && (k = devset_slot(key + 7, 1)) >= 0)
        devset[k].driver = !strcmp(v, "builtin") || !strcmp(v, "built-in") ? 0 : !strcmp(v, "new") ? 1 : -1;
    else if (!strncmp(key, "usbconfig@", 10) && key[10] && (k = devset_slot(key + 10, 1)) >= 0) devset[k].usbcfg = atoi(v) > 0 ? atoi(v) : 0;
    else if (!strncmp(key, "clock@", 6) && key[6] && (k = devset_slot(key + 6, 1)) >= 0) snprintf(devset[k].clock, sizeof devset[k].clock, "%s", v);
    else if (!strncmp(key, "midi@", 5) && key[5] && (k = devset_slot(key + 5, 1)) >= 0) {
        /* (0.7.5) midi@368e:0018=off: its USB MIDI left alone (midi.h: midi_ignore) */
        devset[k].midi = !strcmp(v, "off") || !strcmp(v, "0") ? 0 : 1;
        if (midi_ignore) midi_ignore(devset[k].key, !devset[k].midi);
    }
}

/* interfaces known from the Probe's reports (0.7.2): where AUTO starts on the direct path (at 48 kHz; twice that at
 * 96 ...), and up to which buffer DUPLEX queues 3 periods rather than 2. What audio.txt keeps for the interface
 * (auto@, buffer@, periods3@) and <app>_BUFFER / <app>_PERIODS win over this; AUTO still grows from there if the
 * interface can't keep up. Any other interface: AUTO from 64 x 2, as before */
static const struct { const char *key, *name; int frames, p3_upto; } KNOWN[] = {
    /* linked 64 x 3 clean over 30 s and 90 s (48 x 3 clean but for an xrun as it started); 2 periods ran dry at every
     * size up to 256 */
    {"2752:0019", "the MCHStreamer ADAT", 64, 256},
    /* 64 x 3 clean over 90 s in its USB 2 mode (More channels), 64 x 2 failed long runs in both modes */
    {"0926:0206", "the MixPre-6 II", 64, 64},
    /* the newer driver's 128 x 2 clean over 90 s (through a hub); 64 x 2 lost packets on either driver */
    {"368e:0018", "the bluebox", 128, 64},
    /* the newer driver's 128 x 3 clean over 30 s, 64 x 2 not */
    {"2367:000c", "the OP-Z", 128, 128},
};
static int known(const char *key)
{
    for (int i = 0; key && *key && i < (int)(sizeof KNOWN / sizeof *KNOWN); i++)
        if (!strcmp(KNOWN[i].key, key)) return i;
    return -1;
}

/* the newer driver for an interface whose packets come more often than every millisecond (a high-speed one's: the
 * MCHStreamer, the MixPre-6 II's USB 2 mode): 0.7.2's module is the first that opens their streams at all (4.9's
 * ALSA core refused one of 5.15's rules for them), and it hasn't run on a Brick yet. Until it has, such an interface
 * stays on the built-in driver unless its own choice says otherwise (driver@<key>=new, or <app>_DRIVER=bk). 1: they
 * go to the newer one too */
#define NEW_DRIVER_SUBMS 0
static char drv_note[240]; /* logged once the log is set up (ua_start) */

/* 1 if the interface (its key) has a stream whose packets come more often than every millisecond (its stream0's
 * "Data packet interval: 125 us", which the kernel writes for a high-speed interface) */
static int sub_ms_packets(const char *key)
{
    for (int card = 0; card < 32; card++) {
        char k[24];
        if (uad_key(card, k, sizeof k) && !strcmp(k, key) && uad_packets_under_ms(card)) return 1;
    }
    return 0;
}

/* 1 if the interface (its key) can only run on the newer driver: its output takes its clock from its input, Roland's
 * way (uadev.h: uad_roland_clock). The E-4, 125 us packets too, ran clean on it on a Brick Pro at every size from 48 x 2,
 * and never started on the built-in one (BrickIO Probe, 2026-12-25) */
static int needs_new_driver(const char *key)
{
    for (int card = 0; card < 32; card++) {
        char k[24];
        if (uad_key(card, k, sizeof k) && !strcmp(k, key) && uad_roland_clock(card)) return 1;
    }
    return 0;
}

static void load_choices(void)
{
    FILE *f = fopen(pin_settings, "r");
    if (!f) return;
    char line[300];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = strchr(line, '=');
        if (v) *v++ = 0, pick_choice(line, v);
    }
    fclose(f);
}

static void tune_for(const char *app)
{
    const char *e = app_env(app, "TUNE");
    tune_env = e && *e;
    if (e && *e == '0') return;
    if (!tune_env && set_tune == 0) return; /* off in the pop-up */
    const char *w = app_env(app, "WIFI");
    TuneConfig t = {.keep_off = 0, .keep_wifi = w && *w == '1', .wifi_later = !(w && *w == '0')};
    if (out_core >= 0) t.keep_off |= 1u << out_core;
    if (in_core >= 0) t.keep_off |= 1u << in_core;
    tune_start(&t);
}

/* the newer USB audio driver (kdrv.h, kmod/snd-usb-audio-bk), on unless <app>_DRIVER=builtin: loaded
 * from the file the app ships (<app>_DRIVER_KO, else snd-usb-audio-bk.ko in the working folder) and
 * every USB audio interface moved to it, before SDL lists the devices; again after each hot-plug
 * (ua_event). Refused (not TrimUI's 4.9 kernel, no file): the built-in driver, as before, and the log
 * says why. The safety net (kd_guard): a run with it that didn't end cleanly turns it off for this app
 * (driver-off.txt) until the file is deleted, or <app>_DRIVER=bk */
static int kdrv_on;
static int driver_general = 1; /* the newer driver for an interface with no choice of its own */
static int want_new_driver(const char *key)
{
    int k = devset_slot(key, 0);
    if (k >= 0 && devset[k].driver >= 0) return devset[k].driver;
    if (driver_general && !NEW_DRIVER_SUBMS && sub_ms_packets(key) && !needs_new_driver(key)) {
        snprintf(drv_note, sizeof drv_note, "%s stays on the built-in driver: its packets come more often than every millisecond, "
                 "which the newer driver hasn't been run with on a Brick yet (driver@%s=new to try it)", key, key);
        return 0;
    }
    return driver_general;
}

static void driver_for(const char *app)
{
    const char *e = app_env(app, "DRIVER");
    driver_env = e && *e;
    /* the newer driver keeps the interfaces it took until they're unplugged or the Brick restarts: an app (or
     * the Probe) that ran with it before leaves them there. The built-in one chosen now: given back first */
    if (e && (!strcmp(e, "builtin") || !strcmp(e, "built-in") || !strcmp(e, "0"))) { /* (the environment wins over every choice) */
        kd_filter(NULL), kd_give_back();
        return;
    }
    driver_general = driver_env || set_driver != 0;
    int any = driver_general;
    for (int i = 0; i < NDEVSET && !any; i++) any = devset[i].key[0] && devset[i].driver == 1;
    if (!any) { /* the built-in one, chosen in the pop-up, and no interface wants the newer one */
        kd_filter(NULL), kd_give_back();
        return;
    }
    kd_filter(driver_env ? NULL : want_new_driver); /* (each interface as chosen for it; the environment: all) */
    if (!kd_guard(e && !strcmp(e, "bk"))) { /* (turned off by the safety net: the built-in driver, for all) */
        kd_filter(NULL), kd_give_back();
        return;
    }
    const char *ko = app_env(app, "DRIVER_KO");
    if (kd_load(ko && *ko ? ko : NULL) == 0) kdrv_on = 1, kd_give_back(), kd_take(); /* (an interface set to the built-in one, back first) */
    else kd_guard_clear(); /* nothing loaded: nothing to guard */
}

/* a USB configuration with more channels (uadev.h): the one chosen for an interface (usbconfig@<key>), or with
 * <app>_USBCONFIG=more the one with the most channels, for any interface that has one (=keep: never). Moving
 * it, the kernel lets the interface's drivers go and binds them again: its card goes and comes back. Before
 * the newer driver takes the interfaces (ua_pin), and after a hot-plug (ua_event). It stays so until the
 * interface is unplugged. note: what was done, for the log */
static int usbcfg_env; /* 1 more, -1 keep, 0 not set */
static char cfg_note[300];
static int usb_configs(char *note, size_t n)
{
    char t[4096];
    int moved = 0, cards = 0;
    size_t w = 0;
    note[0] = 0;
    if (usbcfg_env < 0) return 0;
    FILE *f = fopen("/proc/asound/cards", "r");
    size_t r = f ? fread(t, 1, sizeof t - 1, f) : 0;
    if (f) fclose(f);
    t[r] = 0;
    for (char *l = t; l && *l;) {
        int card;
        char *e = strchr(l, '\n');
        if (sscanf(l, " %d [", &card) == 1 && strstr(l, "USB-Audio") && (!e || strstr(l, "USB-Audio") < e)) {
            char key[24], dir[PATH_MAX];
            UadCfg c[8];
            int act = 0, nc = 0, want = 0;
            cards++;
            if (uad_key(card, key, sizeof key) && uad_usbdir(card, dir, sizeof dir)) nc = uad_configs(dir, c, 8, &act);
            int k = nc > 1 ? devset_slot(key, 0) : -1;
            if (k >= 0 && devset[k].usbcfg > 0) want = devset[k].usbcfg;
            else if (nc > 1 && usbcfg_env > 0) want = uad_better_config(c, nc, act);
            int ok = 0;
            for (int i = 0; i < nc; i++) ok |= c[i].value == want;
            if (want && want != act && ok) {
                int done = uad_set_config(dir, want) == 0, en = errno;
                const UadCfg *to = NULL;
                for (int i = 0; i < nc; i++) if (c[i].value == want) to = c + i;
                if (w < n) {
                    int m = done ? snprintf(note + w, n - w, "%scard %d (%s): USB configuration %d -> %d (USB Audio %d.0, %d in / %d out)", w ? "; " : "",
                                            card, key, act, want, to->uac, to->ch_in, to->ch_out)
                                 : snprintf(note + w, n - w, "%scard %d (%s): USB configuration %d refused (%s)", w ? "; " : "", card, key, want, strerror(en));
                    if (m > 0) w += (size_t)m;
                }
                moved += done;
            }
        }
        l = e ? e + 1 : NULL;
    }
    if (moved) /* its cards back, every one there was (a moment: the interface is set up again), before anything lists them */
        for (int i = 0; i < 40; i++) {
            usleep(100000);
            int k = 0;
            FILE *g = fopen("/proc/asound/cards", "r");
            if (g) { while (fgets(t, sizeof t, g)) k += strstr(t, "USB-Audio") != NULL; fclose(g); }
            if (k >= cards && i >= 5) break;
        }
    return moved;
}

void ua_wifi(int on) { tune_wifi(on); }

/* the app ending without ua_stop (a return from main, exit() from a menu): what ua_stop puts back, put back, and
 * the newer driver's run marked clean, so a normal quit isn't taken for a crash (driver-off.txt). A crash or a
 * kill (but SIGTERM: on_term) never gets here, which is what the safety net counts on. Not in a child the app forked */
static pid_t pin_pid;
static void at_exit(void)
{
    if (getpid() != pin_pid) return;
    if (kdrv_on) kd_guard_clear();
    rts_irq_restore(&irq_saved), restore_pm();
    rts_noidle_close(&noidle_fd);
    tune_stop();
    pwf_give_back();
}

/* SIGTERM (MustardOS asking the app to end: a quit from its menu, the power going off) with no handler of the app's:
 * the newer driver's run marked clean as at_exit does (the Brick wasn't frozen, nothing crashed), then the app ends
 * as it would have. Only what is safe in a signal: the file removed. The rest is put back by the processes that
 * outlive the app (the audio mode's keeper, PipeWire's giver) */
static void on_term(int sig)
{
    if (getpid() == pin_pid && kdrv_on) kd_guard_clear();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void term_clean(void)
{
    struct sigaction was;
    if (sigaction(SIGTERM, NULL, &was) != 0 || (was.sa_flags & SA_SIGINFO) || was.sa_handler != SIG_DFL) return; /* (the app's own) */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
}

void ua_pin(const char *app)
{
    static int done;
    if (done) return;
    done = 1;
    pin_pid = getpid();
    atexit(at_exit);
    load_choices();
    pin_cores(app);
    tune_for(app);
    const char *ue = app_env(app, "USBCONFIG");
    usbcfg_env = ue && !strcmp(ue, "more") ? 1 : ue && !strcmp(ue, "keep") ? -1 : 0;
    usb_configs(cfg_note, sizeof cfg_note);
    driver_for(app);
    if (kdrv_on) term_clean(); /* (a quit by SIGTERM isn't taken for a crash) */
    const char *pe = app_env(app, "PIPEWIRE");
    pw_keep = pe && !strcmp(pe, "keep");
    pwf_init("pipewire-off.txt", pw_note, sizeof pw_note); /* (in the working folder, as driver.run) */
}

int ua_cores(int *out, int *in)
{
    if (out) *out = out_core;
    if (in) *in = in_core;
    return out_core >= 0;
}

static void flush_denormals(void)
{
#if defined(__aarch64__)
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    fpcr |= 1u << 24;
    __asm__ volatile("msr fpcr, %0" : : "r"(fpcr));
#elif defined(__SSE__)
    __builtin_ia32_ldmxcsr(__builtin_ia32_stmxcsr() | 0x8040);
#endif
}

/* ---------------------------------------------------------------- the audio threads */
static void in_cb(void *ud, Uint8 *stream, int len)
{
    (void)ud;
    go_realtime(&rt_in, 82, in_core); /* above the output: it only copies, and must never miss a period */
    int ch = atomic_load_explicit(&in_ch, memory_order_relaxed);
    ar_push(&ring, (const float *)stream, len / (int)(sizeof(float) * (unsigned)ch), ch,
            cfg.process_mc ? AR_ALL : atomic_load_explicit(&in_pair, memory_order_relaxed), mono_ns());
}

/* ---------------------------------------------------------------- the latency test
 * With a cable from the output to the input: the effects go quiet, the input's noise is measured
 * (0.2 s), then a click goes out at the start of a buffer and the input is watched for it; the frames
 * between the two are the true round trip, the interface's converters and USB included. Five times,
 * the middle one kept. Audio thread only, but for lt_req (set by the main thread) and the results. */
enum { LT_IDLE, LT_NOISE, LT_CLICK, LT_WAIT, LT_GAP };
static atomic_int lt_req, lt_state, lt_result_us, lt_fail; /* result: microseconds, or -1 */
static int lt_n, lt_count, lt_since;
static float lt_noise;
static int lt_got[5];

static void lt_step(const float *in, float *out, int frames)
{
    if (atomic_exchange_explicit(&lt_req, 0, memory_order_acq_rel)) {
        lt_n = 0, lt_since = 0, lt_noise = 0.f;
        atomic_store(&lt_fail, 0), atomic_store(&lt_result_us, 0);
        atomic_store(&lt_state, LT_NOISE);
    }
    int st = atomic_load_explicit(&lt_state, memory_order_relaxed);
    if (st == LT_IDLE) return;
    memset(out, 0, sizeof(float) * 2 * (size_t)frames); /* the effects are quiet throughout */
    switch (st) {
    case LT_NOISE: /* the input's own level, for the threshold */
        for (int i = 0; i < 2 * frames; i++) lt_noise = fmaxf(lt_noise, fabsf(in[i]));
        if ((lt_since += frames) >= RATE / 5) atomic_store(&lt_state, LT_CLICK);
        break;
    case LT_CLICK: /* a click (a two-sample pulse, both sides) at frame 0 */
        out[0] = out[1] = 0.7f, out[2] = out[3] = -0.7f;
        lt_count = frames; /* (an input frame i in the next buffer is frames + i after it) */
        atomic_store(&lt_state, LT_WAIT);
        break;
    case LT_WAIT: {
        float th = fmaxf(0.03f, 4.f * lt_noise);
        lt_count += frames;
        for (int i = 0; i < frames; i++)
            if (fabsf(in[2 * i]) > th || fabsf(in[2 * i + 1]) > th) {
                lt_got[lt_n++] = lt_count - frames + i; /* frames from the click going out to it coming in */
                lt_since = 0;
                atomic_store(&lt_state, LT_GAP);
                break;
            }
        if (atomic_load(&lt_state) == LT_WAIT && lt_count > RATE / 2) { /* nothing back in 0.5 s: no cable */
            atomic_store(&lt_fail, 1), atomic_store(&lt_result_us, -1);
            atomic_store(&lt_state, LT_IDLE);
        }
    } break;
    case LT_GAP: /* let it ring out, then the next; after five, the middle one */
        if ((lt_since += frames) < RATE / 5) break;
        if (lt_n < 5) { atomic_store(&lt_state, LT_CLICK); break; }
        for (int a = 0; a < 5; a++)
            for (int b = a + 1; b < 5; b++)
                if (lt_got[b] < lt_got[a]) { int t = lt_got[a]; lt_got[a] = lt_got[b], lt_got[b] = t; }
        atomic_store(&lt_result_us, (int)((long long)lt_got[2] * 1000000 / RATE));
        atomic_store(&lt_state, LT_IDLE);
        break;
    }
}

/* the time each block stands for (blocktime.h): updated by the audio thread before the app's process, read
 * by the app from inside it (ua_block_time) */
static BlockTime btime;
void ua_block_time(uint64_t *t0, double *ns_per_frame)
{
    if (t0) *t0 = btime.t0;
    if (ns_per_frame) *ns_per_frame = btime.npf;
}

void ua_latency_test(void) { atomic_store(&lt_req, 1); }
int ua_latency_result(float *ms)
{
    if (atomic_load(&lt_req) || atomic_load(&lt_state) != LT_IDLE) return 1; /* running */
    int us = atomic_load(&lt_result_us);
    if (ms) *ms = us > 0 ? (float)us / 1000.f : 0.f;
    return atomic_load(&lt_fail) ? -1 : us > 0 ? 2 : 0;
}

/* the effects' stereo into the device's channels (pair), clipped and counted; s is already zeroed */
static void emit(const float *out, float *s, int frames, int ch, int pair)
{
    int g = atomic_load_explicit(&guard, memory_order_relaxed), clips = 0, a = pair * 2;
    if (a + 1 >= ch) a = 0;
    for (int i = 0; i < frames; i++) {
        float l = out[2 * i], r = out[2 * i + 1];
        if (l != l) l = 0.f; /* (never a NaN to the interface) */
        if (r != r) r = 0.f;
        if (l > 1.f || l < -1.f) clips++, l = l > 1.f ? 1.f : -1.f;
        if (r > 1.f || r < -1.f) clips++, r = r > 1.f ? 1.f : -1.f;
        if (g) l = r = 0.f;
        if (ch == 1) s[i] = 0.5f * (l + r);
        else s[i * ch + a] = l, s[i * ch + a + 1] = r;
    }
    if (clips) atomic_fetch_add_explicit(&out_clips, (unsigned)clips, memory_order_relaxed);
}

/* process_mc: every channel out, clipped and counted (dst: the device's, n samples) */
static void emit_mc(const float *src, float *dst, size_t n)
{
    int g = atomic_load_explicit(&guard, memory_order_relaxed);
    unsigned clips = 0;
    for (size_t i = 0; i < n; i++) {
        float v = src[i];
        if (v != v) v = 0.f;
        if (v > 1.f || v < -1.f) clips++, v = v > 1.f ? 1.f : -1.f;
        dst[i] = g ? 0.f : v;
    }
    if (clips) atomic_fetch_add_explicit(&out_clips, clips, memory_order_relaxed);
}

/* process_mc and the latency test: it listens on the input's chosen pair and clicks on the output's, the
 * rest quiet, as with stereo */
static void lt_mc(const float *in, int ich, float *out, int och, int frames)
{
    static float ti[MAXFR * 2], to[MAXFR * 2];
    if (!atomic_load_explicit(&lt_req, memory_order_relaxed) && atomic_load_explicit(&lt_state, memory_order_relaxed) == LT_IDLE) return;
    int a = atomic_load_explicit(&in_pair, memory_order_relaxed) * 2, b = a + 1;
    if (b >= ich) a = 0, b = ich > 1 ? 1 : 0;
    for (int i = 0; i < frames; i++) ti[2 * i] = ich > 0 ? in[i * ich + a] : 0.f, ti[2 * i + 1] = ich > 0 ? in[i * ich + b] : 0.f;
    memset(to, 0, sizeof(float) * 2 * (size_t)frames);
    lt_step(ti, to, frames);
    memset(out, 0, sizeof(float) * (size_t)frames * (size_t)och);
    int p = atomic_load_explicit(&out_pair, memory_order_relaxed) * 2;
    if (p + 1 >= och) p = 0;
    for (int i = 0; i < frames; i++) {
        if (och == 1) out[i] = 0.5f * (to[2 * i] + to[2 * i + 1]);
        else out[i * och + p] = to[2 * i], out[i * och + p + 1] = to[2 * i + 1];
    }
}

/* ---------------------------------------------------------------- the iPad (uaipad.h)
 * RECORD: the app's output (its chosen pair of every channel), copied to the iPad before the speaker guard, so
 * a Brick with no interface (the internal speaker kept quiet) still records into the iPad. With 4 or 8 channels the
 * app makes at least that many, whatever the interface has: the iPad takes them from 1, the interface its own
 * SAMPLE: the iPad's stereo in place of the input's chosen pair (no input: two channels of it); its 4 or 8 channels
 * in place of the input's from 1 on. The interface's other channels stay the app's, the iPad playing or not */
static int ipad_mode, ipad_ch = 2, ipad_took_link, ipad_avail = -1; /* (the pop-up's IPAD USB row: ua_set_ipad) */
static void ipad_out_mc(const float *dev, int ch, int frames, uint64_t t)
{
    if (atomic_load_explicit(&ui_mode_now, memory_order_relaxed) != UI_RECORD || ch <= 0) return;
    if (ar_channels(&ui_ring) > 2) { ui_out_ch(dev, ch, frames, t); return; }
    static float st[MAXFR * 2];
    int a = atomic_load_explicit(&out_pair, memory_order_relaxed) * 2;
    if (a + 1 >= ch) a = 0;
    for (int i = 0; i < frames; i++)
        st[2 * i] = dev[i * ch + a], st[2 * i + 1] = ch > 1 ? dev[i * ch + a + 1] : dev[i * ch + a];
    ui_out(st, frames, t);
}
/* the channels the app makes, of the interface's ch: the iPad's 4 or 8, if those are more (the audio thread) */
static int ipad_och(int ch)
{
    if (atomic_load_explicit(&ui_mode_now, memory_order_acquire) != UI_RECORD) return ch;
    int n = ar_channels(&ui_ring);
    return n > 2 && n > ch ? n : ch;
}
/* the app's och channels (src, used up): a copy to the iPad, the interface's first ch of them to it */
static void out_mc(float *src, int och, float *dst, int ch, int frames, uint64_t t)
{
    ipad_out_mc(src, och, frames, t);
    if (och > ch)
        for (int i = 0; i < frames; i++) {
            if (ch == 1) src[i] = 0.5f * (src[i * och] + src[i * och + 1]); /* (a mono output: both sides) */
            else memmove(src + i * ch, src + i * och, sizeof(float) * (size_t)ch);
        }
    emit_mc(src, dst, (size_t)frames * (size_t)ch);
}
static int ipad_in_mc(float *in, int *ich, int frames, uint64_t t, int on)
{
    if (atomic_load_explicit(&ui_mode_now, memory_order_relaxed) != UI_SAMPLE) return on;
    static float st[MAXFR * AR_MAXCH];
    int got = ui_in(st, frames, t, on), c = *ich, n = ar_channels(&ui_ring);
    if (n > 2) {
        if (c <= n) {
            memcpy(in, st, sizeof(float) * (size_t)n * (size_t)frames);
            *ich = n;
            return got;
        }
        for (int i = 0; i < frames; i++) memcpy(in + i * c, st + i * n, sizeof(float) * (size_t)n);
        return got || on;
    }
    if (c < 2) { /* no input (or mono): the iPad's two channels are the input */
        memcpy(in, st, sizeof(float) * 2 * (size_t)frames);
        *ich = 2;
        return got;
    }
    int a = atomic_load_explicit(&in_pair, memory_order_relaxed) * 2;
    if (a + 1 >= c) a = 0;
    for (int i = 0; i < frames; i++) in[i * c + a] = st[2 * i], in[i * c + a + 1] = st[2 * i + 1];
    return got || (on && c > 2);
}
/* the input channels the app gets, of the interface's ch: the iPad's 4 or 8, if those are more */
static int in_ch_now(int ch)
{
    return ipad_mode == UI_SAMPLE && ui_ch > ch && ui_ch > 2 ? ui_ch : ch;
}
static int out_ch_now(int ch) { return ipad_mode == UI_RECORD && ui_ch > ch && ui_ch > 2 ? ui_ch : ch; }
static void in_pair_fit(int ch) { atomic_store(&in_pair, in_pair_want * 2 + 1 < in_ch_now(ch) ? in_pair_want : 0); }

/* ---------------------------------------------------------------- another Brick (ua_set_brick)
 * As the iPad, a tap and never the device: SEND copies the app's output to the Bricks that listen, LISTEN puts the
 * sending Brick's stereo in place of the input's chosen pair. It takes over only what it replaces: a multichannel
 * interface's other channels stay the app's */
enum { BR_OFF, BR_SEND, BR_LISTEN };
static int brick_mode, brick_own_link;  /* (the pop-up's row; the link set up for it, the app having none up) */
static atomic_int brick_now, brick_mute; /* the audio thread's: the mode; another rate coming in, not to be played */
static void brick_out(const float *dev, int ch, int frames)
{
    if (atomic_load_explicit(&brick_now, memory_order_acquire) != BR_SEND || ch <= 0) return;
    static float st[MAXFR * 2];
    int a = ch > 2 ? atomic_load_explicit(&out_pair, memory_order_relaxed) * 2 : 0;
    if (a + 1 >= ch) a = 0;
    for (int i = 0; i < frames; i++) st[2 * i] = dev[i * ch + a], st[2 * i + 1] = ch > 1 ? dev[i * ch + a + 1] : dev[i * ch + a];
    bla_send(0, st, frames, -1.0);
}
/* in: *ich channels, room for two at least; the new have_input */
static int brick_in(float *in, int *ich, int frames, int on)
{
    if (atomic_load_explicit(&brick_now, memory_order_acquire) != BR_LISTEN) return on;
    static float st[MAXFR * 2];
    int got = bla_pull(0, st, frames, NULL), c = *ich;
    if (atomic_load_explicit(&brick_mute, memory_order_relaxed)) memset(st, 0, sizeof(float) * 2 * (size_t)frames), got = 0;
    if (c <= 2) { /* a stereo input, mono or none: the Brick's two channels are the input */
        memcpy(in, st, sizeof(float) * 2 * (size_t)frames);
        *ich = 2;
        return got;
    }
    int a = atomic_load_explicit(&in_pair, memory_order_relaxed) * 2;
    if (a + 1 >= c) a = 0;
    for (int i = 0; i < frames; i++) in[i * c + a] = st[2 * i], in[i * c + a + 1] = st[2 * i + 1];
    return got || on;
}

static void out_cb(void *ud, Uint8 *stream, int len)
{
    (void)ud;
    static int ftz;
    static float in[MAXFR * 2], out[MAXFR * 2];
    if (!ftz) flush_denormals(), ftz = 1;
    go_realtime(&rt_out, 80, out_core);
    uint64_t t = mono_ns(), prev = atomic_exchange_explicit(&last_call_ns, t, memory_order_relaxed);
    /* a dropout: a gap past what the device can hold (two of its periods, or of our buffers) */
    unsigned per = atomic_load_explicit(&hw_period_a, memory_order_relaxed);
    int ch = atomic_load_explicit(&out_ch, memory_order_relaxed), pair = atomic_load_explicit(&out_pair, memory_order_relaxed);
    int frames = len / (int)(sizeof(float) * (unsigned)ch);
    if (frames > MAXFR) frames = MAXFR;
    double hold_ns = 2.0 * (double)((int)per > frames ? (int)per : frames) / RATE * 1e9;
    if (prev && (double)(t - prev) > hold_ns * 1.25) atomic_fetch_add_explicit(&dropouts, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&out_calls, 1, memory_order_relaxed);

    int live = atomic_load_explicit(&have_in, memory_order_acquire);
    if (cfg.process_mc) { /* every channel: the ring holds the input's (up to 8), the output takes the app's */
        int ich = live ? ar_channels(&ring) : 0;
        int on = live ? ar_pull(&ring, mc_in, frames, atomic_load_explicit(&in_block, memory_order_relaxed), t) : 0;
        on = ipad_in_mc(mc_in, &ich, frames, t, on);
        on = brick_in(mc_in, &ich, frames, on);
        bt_update(&btime, t, frames, RATE);
        int och = ipad_och(ch);
        memset(mc_out, 0, sizeof(float) * (size_t)frames * (size_t)och);
        cfg.process_mc(mc_in, ich, mc_out, och, frames, on, cfg.ud);
        lt_mc(mc_in, ich, mc_out, och, frames);
        memset(stream, 0, (size_t)len);
        brick_out(mc_out, och, frames); /* (first: out_mc may close mc_out up) */
        out_mc(mc_out, och, (float *)stream, ch, frames, t);
        return;
    }
    int on = live ? ar_pull(&ring, in, frames, atomic_load_explicit(&in_block, memory_order_relaxed), t) : 0;
    if (!live) memset(in, 0, sizeof(float) * 2 * (size_t)frames);
    int two = 2;
    on = ui_in(in, frames, t, on); /* (SAMPLE: the iPad's, in place of the interface's) */
    on = brick_in(in, &two, frames, on);
    bt_update(&btime, t, frames, RATE);
    cfg.process(in, out, frames, on, cfg.ud);
    lt_step(in, out, frames);
    memset(stream, 0, (size_t)len);
    emit(out, (float *)stream, frames, ch, pair);
    ui_out(out, frames, t); /* (RECORD: the app's output, to the iPad too) */
    brick_out(out, 2, frames);
}

/* DUPLEX, each period (duplex.c's thread): the input's pair straight in, the effects, out. No ring:
 * the input is read the moment its period is in, sample for sample */
static void dx_thread(void) { go_realtime(&rt_out, 80, out_core); atomic_store(&rt_in, atomic_load(&rt_out)); }
static void dx_period(const float *cap, float *play, int frames, void *ud)
{
    (void)ud;
    static int ftz;
    static float in[MAXFR * 2], out[MAXFR * 2];
    if (!ftz) flush_denormals(), ftz = 1;
    if (frames > MAXFR) frames = MAXFR;
    uint64_t woke = mono_ns(); /* (the input's period has just come in: the block's stretch ends here) */
    atomic_store_explicit(&last_call_ns, woke, memory_order_relaxed);
    atomic_fetch_add_explicit(&out_calls, 1, memory_order_relaxed);
    int ch = atomic_load_explicit(&in_ch, memory_order_relaxed), a = atomic_load_explicit(&in_pair, memory_order_relaxed) * 2, b = a + 1, clips = 0;
    if (cfg.process_mc) { /* every channel, straight: the input's period as it came, the output's as the app makes it */
        int hch = atomic_load_explicit(&out_ch, memory_order_relaxed), och = ipad_och(hch), ich = ch > 0 ? ch : 0;
        for (size_t i = 0, n = (size_t)frames * (size_t)ich; i < n; i++)
            if (fabsf(cap[i]) >= 0.9999f) clips++;
        if (clips) atomic_fetch_add_explicit(&ring.clips, (unsigned)clips, memory_order_relaxed);
        int on = ich > 0;
        if (atomic_load_explicit(&ui_mode_now, memory_order_relaxed) == UI_SAMPLE || /* the iPad's in place of a pair */
            atomic_load_explicit(&brick_now, memory_order_relaxed) == BR_LISTEN) { /* or another Brick's */
            if (ich > 0) memcpy(mc_in, cap, sizeof(float) * (size_t)frames * (size_t)ich);
            on = ipad_in_mc(mc_in, &ich, frames, woke, on);
            on = brick_in(mc_in, &ich, frames, on);
            cap = mc_in;
        }
        bt_update(&btime, woke, frames, RATE);
        memset(mc_out, 0, sizeof(float) * (size_t)frames * (size_t)och);
        dx_mark("input");
        cfg.process_mc(cap, ich, mc_out, och, frames, on, cfg.ud);
        dx_mark("app's end");
        lt_mc(cap, ich, mc_out, och, frames);
        brick_out(mc_out, och, frames); /* (first: out_mc may close mc_out up) */
        out_mc(mc_out, och, play, hch, frames, woke);
        return;
    }
    if (b >= ch) a = 0, b = ch > 1 ? 1 : 0; /* a pair the interface hasn't: the first; mono: both */
    if (ch <= 0) memset(in, 0, sizeof(float) * 2 * (size_t)frames); /* playback only */
    for (int i = 0; i < frames && ch > 0; i++) {
        float x = cap[i * ch + a], y = cap[i * ch + b];
        if (x != x) x = 0.f;
        if (y != y) y = 0.f;
        if (fabsf(x) >= 0.9999f || fabsf(y) >= 0.9999f) clips++;
        in[2 * i] = x, in[2 * i + 1] = y;
    }
    if (clips) atomic_fetch_add_explicit(&ring.clips, (unsigned)clips, memory_order_relaxed);
    int on = ui_in(in, frames, woke, ch > 0), two = 2; /* (SAMPLE: the iPad's, in place of the interface's) */
    on = brick_in(in, &two, frames, on);
    bt_update(&btime, woke, frames, RATE);
    dx_mark("input");
    cfg.process(in, out, frames, on, cfg.ud);
    dx_mark("app's end");
    lt_step(in, out, frames);
    int och = atomic_load_explicit(&out_ch, memory_order_relaxed);
    memset(play, 0, sizeof(float) * (size_t)frames * (size_t)och);
    emit(out, play, frames, och, atomic_load_explicit(&out_pair, memory_order_relaxed));
    ui_out(out, frames, woke); /* (RECORD: the app's output, to the iPad too) */
    brick_out(out, 2, frames);
}

/* ---------------------------------------------------------------- the kernel's view */
/* the ALSA card a device name belongs to: its id or its name in /proc/asound/cards; -1 if none.
 * usb: set if the kernel's USB audio driver runs it */
static int card_of(const char *dev, int *usb)
{
    *usb = 0;
    if (!dev || !*dev) return -1;
    FILE *f = fopen("/proc/asound/cards", "r");
    if (!f) return -1;
    char line[256];
    int found = -1;
    while (found < 0 && fgets(line, sizeof line, f)) {
        int card;
        char id[64] = "", rest[192] = "";
        if (sscanf(line, " %d [%63[^]]]: %191[^\n]", &card, id, rest) < 2) continue;
        for (int k = (int)strlen(id) - 1; k >= 0 && id[k] == ' '; k--) id[k] = 0;
        char *dash = strstr(rest, " - ");
        const char *name = dash ? dash + 3 : "";
        if ((strlen(id) >= 3 && strcasestr(dev, id)) || (strlen(name) >= 3 && strcasestr(dev, name))) {
            found = card;
            *usb = strstr(rest, "USB-Audio") != NULL;
        }
    }
    fclose(f);
    return found;
}

/* the ALSA card id of a device (for remembering its buffer), "" if none */
static void card_id(const char *dev, char *id, int n)
{
    int usb, card = card_of(dev, &usb);
    id[0] = 0;
    if (card < 0) return;
    char p[64];
    snprintf(p, sizeof p, "/proc/asound/card%d/id", card);
    FILE *f = fopen(p, "r");
    if (f) { if (fgets(id, n, f)) id[strcspn(id, "\r\n")] = 0; fclose(f); }
}

static int is_usb(const char *dev)
{
    int usb;
    if (!dev) return 0;
    if (strcasestr(dev, "usb") || strcasestr(dev, "uac")) return 1;
    card_of(dev, &usb);
    return usb;
}

/* a USB card's channels one way: the most a setting offers at the rate running (uadev.h: every setting of
 * every PCM device, channels and rates together), the PCM device that has them (*pcm), its rates for the
 * log. 2 when nothing is known */
static int native_channels(const char *dev, int capture, char *rates, int n, int *pcm)
{
    int usb, card = card_of(dev, &usb);
    if (rates && n) rates[0] = 0;
    if (pcm) *pcm = 0;
    if (card < 0) return 2;
    static UadDir d; /* (the main thread's) */
    if (!uad_read(card, capture, &d)) return 2;
    int ch = uad_channels(&d, rate_hz, pcm);
    if (rates && n) uad_rates_text(&d, rates, (size_t)n);
    return ch > 0 ? (ch > MAXCH ? MAXCH : ch) : 2;
}

/* an interface's identity for its settings (uadev.h: "0926:0206", the same whatever ALSA calls it), and its
 * ALSA id (what audio.txt used before 0.7); "" if none */
/* an ALSA id many products share ("Device", "Audio_1"...): no older entry is taken by it (it could be another one's) */
static int generic_id(const char *id)
{
    static const char *const G[] = {"Device", "Audio", "Codec", "Card", "Interface", "Headset", "Headphones", "Microphone",
                                    "Speaker", "Adapter", "Set", "USB", "Generic", "Default", "Sound", "Microphon"};
    size_t l = strlen(id);
    const char *u = strrchr(id, '_');
    if (u && u[1] && strspn(u + 1, "0123456789") == strlen(u + 1)) l = (size_t)(u - id); /* ("Device_1": a second one) */
    for (size_t i = 0; i < sizeof G / sizeof G[0]; i++)
        if (strlen(G[i]) == l && !strncasecmp(id, G[i], l)) return 1;
    return 0;
}

static void dev_ids(const char *dev, char *key, char *id)
{
    int usb, card = card_of(dev, &usb);
    key[0] = id[0] = 0;
    if (card < 0) return;
    uad_key(card, key, 24);
    card_id(dev, id, 48);
}

/* a setting kept for an interface: by its key, or by its ALSA id (an older entry: moved to the key, written
 * so at the next save) */
static int same_dev(char *stored, size_t n, const char *key, const char *id)
{
    if (!*stored) return 0;
    if (*key && !strcmp(stored, key)) return 1;
    if (*id && !(*key && generic_id(id)) && !strcmp(stored, id)) { /* (a name many share: its key alone) */
        if (*key) snprintf(stored, n, "%s", key);
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- the clock source (uaclock.h, 0.7.2)
 * An interface with a clock selector (the MCHStreamer: its own clock, or the one on its ADAT input) runs on the
 * source chosen for it (clock@<key> in audio.txt; the pop-up's CLOCK row), set before its streams open and after
 * a hot-plug (each open goes through here). Once open, the source is checked: one that isn't locked (an ADAT clock
 * with nothing on the ADAT input) is logged and shown (UA_NOTE_CLOCK) */
static struct {
    char key[24];   /* the interface it's for */
    int n, cur;     /* its sources, the one in use (-1: not known) */
    int valid;      /* that one locked: 1, 0 not, -1 not said */
    char name[64];  /* its short name ("ADAT") */
    Uint32 read_at; /* when last read (the pop-up asks each frame: read once a second at most) */
} clk;

static void clock_note(int card, const char *key)
{
    UcClock c;
    clk.n = uc_read(card, &c), clk.cur = c.cur, clk.valid = -1, clk.name[0] = 0;
    snprintf(clk.key, sizeof clk.key, "%s", key);
    if (clk.n > 1 && c.cur >= 0) clk.valid = c.valid[c.cur], uc_short(&c, c.cur, clk.name, sizeof clk.name);
    clk.read_at = SDL_GetTicks();
}

static void clock_apply(const char *dev)
{
    int usb, card = card_of(dev, &usb);
    if (card < 0 || !usb) { clk.n = 0, clk.key[0] = 0; return; }
    char key[24] = "";
    uad_key(card, key, sizeof key);
    int k = *key ? devset_slot(key, 0) : -1;
    if (k >= 0 && devset[k].clock[0]) {
        UcClock c;
        int i = uc_read(card, &c) > 1 ? uc_match(&c, devset[k].clock) : -2;
        char note[160];
        if (i == -2) lg("AUDIO", "clock: %s has no clock source to choose (clock@%s=%s left as it is)", key, key, devset[k].clock);
        else if (i < 0) lg("AUDIO", "clock: %s has no source '%s' (it has '%s'%s%s)", key, devset[k].clock, c.name[0], c.n > 1 ? ", '" : "", c.n > 1 ? c.name[1] : "");
        else if (i != c.cur) {
            if (uc_set(card, i, note, sizeof note) == 0) lg("AUDIO", "clock: %s on '%s' (clock@%s)", key, c.name[i], key);
            else lg("AUDIO", "clock: %s", note);
        }
    }
    clock_note(card, key);
}

/* once open: the source in use, locked or not */
static void clock_check(int card)
{
    char key[24] = "";
    if (card < 0) return;
    uad_key(card, key, sizeof key);
    clock_note(card, key);
    if (clk.n < 2) return;
    if (clk.valid == 0) {
        lg("ISSUE", "clock: %s runs on '%s', which isn't locked (nothing on that input?): the audio may stop or drift. "
           "CLOCK in the audio pop-up chooses another", key, clk.name);
        notes |= UA_NOTE_CLOCK;
    } else lg("AUDIO", "clock: %s runs on '%s'%s", key, clk.name, clk.valid == 1 ? " (locked)" : "");
}

/* the rate for these interfaces: UA_RATE_DEVICE, their own (uadev.h); otherwise as asked */
static int rate_for(const char *o, const char *i)
{
    if (!rate_device) return rate_hz;
    static UadDir dout, din;
    int usb, co = card_of(o, &usb), ci = cfg.no_input ? -1 : card_of(i, &usb);
    dout.n = din.n = 0;
    if (co >= 0) uad_read(co, 0, &dout);
    if (ci >= 0) uad_read(ci, 1, &din);
    return uad_pick_rate(&dout, &din, 0);
}

/* what an open stream really runs at: "S24_3LE 48000 Hz 2 ch, period 1024" */
static int read_hw(int card, int capture, char *out, int n, int *period)
{
    char pat[64];
    glob_t g;
    snprintf(pat, sizeof pat, "/proc/asound/card%d/pcm*%c/sub*/hw_params", card, capture ? 'c' : 'p');
    out[0] = 0;
    if (glob(pat, 0, NULL, &g) != 0) return 0;
    int ok = 0;
    for (size_t i = 0; i < g.gl_pathc && !ok; i++) {
        FILE *f = fopen(g.gl_pathv[i], "r");
        if (!f) continue;
        char line[128], fmt[32] = "", rate[32] = "", ch[16] = "", per[32] = "";
        while (fgets(line, sizeof line, f)) {
            sscanf(line, "format: %31s", fmt);
            sscanf(line, "rate: %31s", rate);
            sscanf(line, "channels: %15s", ch);
            sscanf(line, "period_size: %31s", per);
        }
        fclose(f);
        if (!*fmt) continue;
        snprintf(out, (size_t)n, "%s %s Hz %s ch, period %s", fmt, rate, ch, per);
        if (period) *period = atoi(per);
        ok = 1;
    }
    globfree(&g);
    return ok;
}

/* a buffer the apps take: a power of two from 32 to 4096, or (0.7.2) one of whole USB packets at 48 kHz, 1.5 times
 * one (48, 96, 192 ... 3072): the position of a USB interface moves a packet (48 frames at 48 kHz) at a time, and
 * a period of whole packets ends on one. The MixPre-6 II ran 48 x 2 clean where 64 x 2 didn't (BrickIO Probe) */
static int pow2(int b) { return b > 0 && !(b & (b - 1)); }
static int valid_buffer(int b) { return uad_valid_buffer(b); }
/* the buffers in frames for 48 kHz, scaled to the rate (192 kHz: four times the frames, the same time) */
static int rmul(void) { return rate_hz > 96000 ? 4 : rate_hz > 48000 ? 2 : 1; }
static int sdl_start(void) { return 256 * rmul(); }
static int max_buffer(void) { int m = 2048 * rmul(); return m > MAXFR ? MAXFR : m; }

/* ---------------------------------------------------------------- closing (0.9.10)
 * SDL_CloseAudioDevice waits for the device's thread, and that one for the interface: one that has stopped for good
 * held the app's main thread until it was unplugged. So the close is waited for a second; then the interface is
 * taken off the USB bus and put back (its "authorized" file), which ends the thread's wait as unplugging it does.
 * An interface that never played at all is left alone after that (stalled), each way by itself: opened again it would only
 * stop again. Until the app ends, or a device or a driver is chosen */
static char stalled[2][24];         /* by key: 0 the output, 1 the input */
static unsigned open_calls, open_w; /* out_calls and the ring's w as each was opened */

static int is_stalled(const char *dev, int capture)
{
    if (!stalled[capture][0]) return 0;
    int usb, card = card_of(dev, &usb);
    char key[24];
    return card >= 0 && usb && uad_key(card, key, sizeof key) && !strcmp(key, stalled[capture]);
}

static void close_call(void *a) { SDL_CloseAudioDevice((SDL_AudioDeviceID)(uintptr_t)a); }
static char usb_path[PATH_MAX + 16]; /* (static: a write that never comes back still has it) */
static void usb_off(void *a) { rts_write_file(a, "0"); }
static void usb_on(void *a) { rts_write_file(a, "1"); }

/* closes *dev; 1 if the interface had to be reset for it (its card has gone and come back: choose again) */
static int close_dev(SDL_AudioDeviceID *dev, const char *name, int capture)
{
    static int jammed; /* a reset that never came back: no other */
    if (!*dev) return 0;
    char dir[PATH_MAX] = "", key[24] = "";
    int usb, card = card_of(name, &usb), reset = 0;
    if (card >= 0 && usb && uad_usbdir(card, dir, sizeof dir)) uad_key(card, key, sizeof key);
    BcCall *c = bc_start(close_call, (void *)(uintptr_t)*dev);
    *dev = 0;
    if (!bc_wait(c, 1000)) {
        const int never = capture ? atomic_load(&ring.w) == open_w : atomic_load(&out_calls) - open_calls < 16;
        if (never && *key) {
            snprintf(stalled[capture], sizeof stalled[capture], "%s", key);
            if (!capture) snprintf(stalled[1], sizeof stalled[1], "%s", key); /* (nor is its input any use as the clock) */
        }
        lg("ISSUE", "the %s's stream doesn't end: %s has stopped answering%s", capture ? "input" : "output", *name ? name : "the default device",
           never && *key ? ". It never ran: left alone from now on (choosing a device tries it again)" : "");
        if (*dir && !jammed) {
            snprintf(usb_path, sizeof usb_path, "%s/authorized", dir);
            BcCall *u = bc_start(usb_off, usb_path);
            const int off = bc_wait(u, 2000);
            bc_end(u);
            const int freed = off && bc_wait(c, 2000);
            if (off) u = bc_start(usb_on, usb_path), jammed = !bc_wait(u, 3000), bc_end(u);
            else jammed = 1;
            lg("AUDIO", "%s taken off the USB bus and put back: %s", key, freed ? "the stream ended" : "the stream still hasn't ended (restart the Brick)");
            tuned_card = -1, reset = 1;
        }
    }
    bc_end(c);
    return reset;
}

/* ---------------------------------------------------------------- choosing and opening */
static const char *pick(int capture)
{
    const char *want = capture ? in_want : out_want;
    int n = SDL_GetNumAudioDevices(capture);
    if (*want) {
        if (!strcasecmp(want, "internal")) return NULL;
        for (int i = 0; i < n; i++) {
            const char *d = SDL_GetAudioDeviceName(i, capture);
            if (d && !strcmp(d, want) && !is_stalled(d, capture)) return d;
        }
    }
    const char *env = app_env(cfg.app, capture ? "INPUT" : "AUDIO");
    if (env && !strcasecmp(env, "internal")) return NULL;
    for (int i = 0; i < n; i++) {
        const char *d = SDL_GetAudioDeviceName(i, capture);
        if (!d || is_stalled(d, capture)) continue;
        if (env && *env && strcasecmp(env, "auto") ? strcasestr(d, env) != NULL : is_usb(d)) return d;
    }
    return NULL;
}

static int asked_out(void)
{
    const char *env = app_env(cfg.app, "AUDIO");
    return *out_want || (env && *env && strcasecmp(env, "auto"));
}

/* PipeWire letting go (pwfree.h): MustardOS's PipeWire can hold a USB interface as the system's sound, and
 * DIRECT and DUPLEX then can't open it. Asked to let go before they open it, given back when the app ends
 * (a crash included: the giver process; a freeze: pipewire-off.txt at the next start). <APP>_PIPEWIRE=keep
 * leaves it to PipeWire */
static void pw_free(const char *dev)
{
    int usb, card = card_of(dev, &usb);
    if (pw_keep || card < 0 || !usb) return;
    char name[128] = "", product[128] = "", p[96], note[600];
    snprintf(p, sizeof p, "/sys/class/sound/card%d/device/../product", card);
    FILE *f = fopen(p, "r");
    if (f) { if (fgets(product, sizeof product, f)) product[strcspn(product, "\r\n")] = 0; fclose(f); }
    f = fopen("/proc/asound/cards", "r");
    char line[256];
    while (f && fgets(line, sizeof line, f)) { /* " 1 [II   ]: USB-Audio - MixPre-6 II": the name after " - " */
        int k;
        char *dash = strstr(line, " - ");
        if (sscanf(line, " %d", &k) == 1 && k == card && dash) {
            snprintf(name, sizeof name, "%s", dash + 3);
            name[strcspn(name, "\r\n")] = 0;
        }
    }
    if (f) fclose(f);
    if (pwf_release(card, name, product, note, sizeof note) != 0 && *note) lg("AUDIO", "%s", note);
}

/* DIRECT: the device through plughw:CARD=<id>. SDL's ALSA backend opens $AUDIODEV when given no
 * name, so that is set around the call. Only on ALSA, only for a USB card, and checked afterwards
 * (ua_tick) that this card's stream is the one that opened. */
static SDL_AudioDeviceID open_direct(const char *name, int capture, int pcm, SDL_AudioSpec *want, SDL_AudioSpec *have)
{
    int usb, card = card_of(name, &usb);
    const char *drv = SDL_GetCurrentAudioDriver();
    if (direct_off || card < 0 || !usb || !drv || strcmp(drv, "alsa") || (name && !strcmp(name, direct_failed))) return 0;
    char p[64], id[48] = "";
    snprintf(p, sizeof p, "/proc/asound/card%d/id", card);
    FILE *f = fopen(p, "r");
    if (f) { if (fgets(id, sizeof id, f)) id[strcspn(id, "\r\n")] = 0; fclose(f); }
    if (!*id) return 0;
    char devs[96], keep[256] = "";
    const char *was = getenv("AUDIODEV");
    int had = was != NULL;
    if (had) snprintf(keep, sizeof keep, "%s", was);
    snprintf(devs, sizeof devs, "plughw:CARD=%s,DEV=%d", id, pcm);
    pw_free(name);
    setenv("AUDIODEV", devs, 1);
    SDL_AudioDeviceID d = SDL_OpenAudioDevice(NULL, capture, want, have, 0);
    if (had) setenv("AUDIODEV", keep, 1);
    else unsetenv("AUDIODEV");
    if (d) lg("AUDIO", "%s: DIRECT through %s", capture ? "in" : "out", devs);
    return d;
}

static void open_out(const char *name)
{
    char keep[128];
    snprintf(keep, sizeof keep, "%s", name ? name : "");
    name = *keep ? keep : NULL;
    if (close_dev(&out_dev, out_name, 0)) snprintf(keep, sizeof keep, "%s", (name = pick(0)) ? name : ""), name = *keep ? keep : NULL;
    atomic_store(&rt_out, 0);
    clock_apply(name);
    char rates[96];
    if (!buf_user && buffer < sdl_start()) buffer = sdl_start(); /* (AUTO on two streams starts where it always did) */
    int pcm, ch = native_channels(name, 0, rates, sizeof rates, &pcm);
    if (ch > SDLCH) ch = SDLCH;
    SDL_AudioSpec want = {0}, have;
    want.freq = RATE, want.format = AUDIO_F32SYS, want.channels = (Uint8)ch, want.samples = (Uint16)(buffer < 64 ? 64 : buffer), want.callback = out_cb; /* 32: DUPLEX only */
    out_dev = open_direct(name, 0, pcm, &want, &have);
    direct_out = out_dev != 0;
    if (!out_dev) out_dev = SDL_OpenAudioDevice(name, 0, &want, &have, 0);
    if (!out_dev && ch != 2) want.channels = 2, ch = 2, out_dev = SDL_OpenAudioDevice(name, 0, &want, &have, 0);
    if (!out_dev && name) name = NULL, want.channels = 2, ch = 2, out_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!out_dev) { out_name[0] = 0; lg("AUDIO", "no output: %s", SDL_GetError()); return; }
    snprintf(out_name, sizeof out_name, "%s", name ? name : "");
    atomic_store(&out_ch, ch);
    atomic_store(&out_pair, out_pair_want * 2 + 1 < ch ? out_pair_want : 0);
    atomic_store(&hw_period_a, 0);
    atomic_store(&last_call_ns, 0);
    int g = cfg.speaker_guard && !asked_out() && !is_usb(name);
    if (g != atomic_load(&guard)) notes |= g ? UA_NOTE_GUARD : UA_NOTE_UNGUARD;
    atomic_store(&guard, g);
    lg("AUDIO", "out: %s, %d ch (pair %d), %d Hz, %d frames (%.1f ms), SDL %s%s%s%s", name ? name : "default", ch, atomic_load(&out_pair) + 1,
       have.freq, have.samples, have.samples * 1000.0 / RATE, SDL_GetCurrentAudioDriver(), *rates ? ", rates " : "", rates,
       g ? " | no USB output: the speaker stays silent" : "");
    open_calls = atomic_load(&out_calls);
    hw_at = SDL_GetTicks() + 1200, just_opened = 1;
    if (cfg.opened) cfg.opened(have.samples, name ? name : "default");
    if (direct_out) tune_card(name);
    SDL_PauseAudioDevice(out_dev, 0);
}

/* name: the input's own, or NULL for none. Never the system's default: with no interface, PipeWire (MustardOS) makes
 * that the monitor of its output, and the app hears itself (Columbia Street 0.13.0 on a Brick Pro: a feedback loop) */
static void open_in(const char *name)
{
    char keep[128];
    snprintf(keep, sizeof keep, "%s", name ? name : "");
    name = *keep ? keep : NULL;
    if (close_dev(&in_dev, in_name, 1)) snprintf(keep, sizeof keep, "%s", (name = pick(1)) ? name : ""), name = *keep ? keep : NULL;
    atomic_store_explicit(&have_in, 0, memory_order_release);
    atomic_store(&rt_in, 0);
    if (!name) {
        in_name[0] = 0, direct_in = 0;
        atomic_store(&in_ch, 2);
        lg("AUDIO", "in: none (no interface with an input; the system's default can be this app's own output)");
        return;
    }
    char rates[96];
    int pcm, ch = native_channels(name, 1, rates, sizeof rates, &pcm);
    if (ch > SDLCH) ch = SDLCH;
    SDL_AudioSpec want = {0}, have;
    want.freq = RATE, want.format = AUDIO_F32SYS, want.channels = (Uint8)ch, want.samples = (Uint16)(buffer < 64 ? 64 : buffer), want.callback = in_cb;
    in_dev = open_direct(name, 1, pcm, &want, &have);
    direct_in = in_dev != 0;
    if (!in_dev) in_dev = SDL_OpenAudioDevice(name, 1, &want, &have, 0);
    if (!in_dev && ch != 2) want.channels = 2, ch = 2, in_dev = SDL_OpenAudioDevice(name, 1, &want, &have, 0);
    if (!in_dev) { in_name[0] = 0; lg("AUDIO", "no input: %s: %s", name, SDL_GetError()); return; }
    snprintf(in_name, sizeof in_name, "%s", name);
    atomic_store(&in_ch, ch);
    atomic_store(&ring.ch, cfg.process_mc ? (ch < AR_MAXCH ? ch : AR_MAXCH) : 2); /* (every channel, or the pair) */
    ar_restart(&ring);
    in_pair_fit(ch);
    atomic_store(&in_block, have.samples > 0 ? have.samples : buffer);
    lg("AUDIO", "in: %s, %d ch (pair %d), %d Hz, %d frames%s%s", name, ch, atomic_load(&in_pair) + 1, have.freq, have.samples,
       *rates ? ", rates " : "", rates);
    seen_w = open_w = atomic_load(&ring.w);
    last_in_check = SDL_GetTicks();
    atomic_store_explicit(&have_in, 1, memory_order_release);
    hw_at = SDL_GetTicks() + 1200;
    SDL_PauseAudioDevice(in_dev, 0);
}

static int buf_global; /* the buffer for an interface with none of its own (audio.txt "buffer=") */

/* the buffer for this output device: <app>_BUFFER, else the one chosen for this interface, else the
 * general one (0 = AUTO) */
static void buffer_for(const char *dev)
{
    if (env_buffer) { buf_user = env_buffer; buffer = buf_user; return; }
    char key[24], id[48];
    dev_ids(dev, key, id);
    buf_user = buf_global;
    for (int i = 0; i < NDEVBUF; i++)
        if (same_dev(devbuf[i].id, sizeof devbuf[i].id, key, id)) buf_user = valid_buffer(devbuf[i].frames) ? devbuf[i].frames : 0;
    buffer = buf_user ? buf_user : sdl_start();
}

/* AUTO's buffer kept for an interface (key, or its ALSA id from before 0.7); make: a slot for it, by key */
static int auto_slot(const char *key, const char *id, int make)
{
    for (int i = 0; i < NDEVBUF; i++) if (same_dev(autobuf[i].id, sizeof autobuf[i].id, key, id)) return i;
    if (!make || (!*key && !*id)) return -1;
    for (int i = 0; i < NDEVBUF; i++) if (!autobuf[i].id[0]) return i;
    return 0;
}

/* DUPLEX: input and output both on one USB card, on ALSA, not turned off or failed there */
static int duplex_wanted(const char *o, const char *i)
{
    const char *drv = SDL_GetCurrentAudioDriver();
    if (duplex_off || !o || !drv || strcmp(drv, "alsa") || !is_usb(o)) return 0;
    if (cfg.no_input) { /* playback only (a synth): the USB output straight, one thread */
        char ido[48];
        card_id(o, ido, sizeof ido);
        return *ido && strcmp(ido, duplex_failed);
    }
    if (!i) return 0;
    char ido[48], idi[48];
    card_id(o, ido, sizeof ido);
    card_id(i, idi, sizeof idi);
    return *ido && !strcmp(ido, idi) && strcmp(ido, duplex_failed);
}

/* a USB card opened: kept awake, and its controller's interrupt on the audio's spare core (the input
 * thread's: idle under DUPLEX, and the one the interrupt wakes with two streams), off the screen's */
/* the card's autosuspend setting as it was, to put back: by ua_stop, by the exit hook, and (the audio mode on)
 * by its keeper however the app ends */
static char pm_path[PATH_MAX + 32], pm_was[16];
static void keep_pm(const char *path, const char *was)
{
    snprintf(pm_path, sizeof pm_path, "%s", path), snprintf(pm_was, sizeof pm_was, "%s", was);
    tune_remember(path, was);
}
static void restore_pm(void)
{
    if (*pm_path && *pm_was) rts_write_file(pm_path, pm_was);
    pm_path[0] = pm_was[0] = 0;
}

static void tune_card(const char *dev)
{
    int usb, card = card_of(dev, &usb);
    if (card < 0 || !usb || card == tuned_card) return;
    tuned_card = card;
    if (usbpm_on) {
        restore_pm(); /* (the last card's) */
        int a = rts_usb_awake_kept(card, keep_pm);
        if (a > 0) lg("AUDIO", "card %d: USB autosuspend off", card);
    }
    if (irq_on && in_core >= 0) {
        char note[120];
        rts_irq_restore(&irq_saved); /* (the last card's, as it was) */
        rts_irq_steer(card, in_core, &irq_saved, note, sizeof note);
        for (int i = 0; i < irq_saved.n; i++) { /* the keeper puts them back too, even after a crash */
            char p[64];
            snprintf(p, sizeof p, "/proc/irq/%d/smp_affinity_list", irq_saved.e[i].irq);
            tune_remember(p, irq_saved.e[i].was);
        }
        lg("AUDIO", "%s", note);
    }
}

static int start_duplex(const char *o, const char *i)
{
    char keep_o[128], keep_i[128], id[48], key[24], rates[96], err[400];
    snprintf(keep_o, sizeof keep_o, "%s", o), snprintf(keep_i, sizeof keep_i, "%s", i ? i : "");
    const int was_reset = close_dev(&out_dev, out_name, 0) | close_dev(&in_dev, in_name, 1); /* the card is one stream each way: SDL's go first */
    atomic_store_explicit(&have_in, 0, memory_order_release);
    dx_stop();
    duplex_on = 0;
    if (was_reset && (is_stalled(keep_o, 0) || (*keep_i && is_stalled(keep_i, 1)))) return 0; /* (follow chooses again) */
    dev_ids(keep_o, key, id);
    int kn = known(key);
    if (!buf_user) { /* AUTO: where this card settled, else where the Probe's reports put it, else the lowest */
        int k = auto_slot(key, id, 0);
        buffer = k >= 0 && valid_buffer(autobuf[k].frames) ? autobuf[k].frames : kn >= 0 ? KNOWN[kn].frames * rmul() : DX_AUTO * rmul();
        if (!(k >= 0 && valid_buffer(autobuf[k].frames)) && kn >= 0)
            lg("AUDIO", "AUTO starts at %d frames for %s (%s), as its Probe reports found", buffer, KNOWN[kn].name, key);
    }
    clock_apply(keep_o);
    int pcm_o = 0, pcm_i = 0;
    int cho = native_channels(keep_o, 0, rates, sizeof rates, &pcm_o), chi = cfg.no_input ? 0 : native_channels(keep_i, 1, NULL, 0, &pcm_i);
    atomic_store(&out_ch, cho), atomic_store(&in_ch, chi);
    atomic_store(&out_pair, out_pair_want * 2 + 1 < cho ? out_pair_want : 0);
    in_pair_fit(chi);
    atomic_store(&rt_out, 0), atomic_store(&rt_in, 0);
    atomic_store(&hw_period_a, 0), atomic_store(&last_call_ns, 0);
    if (atomic_load(&guard)) notes |= UA_NOTE_UNGUARD;
    atomic_store(&guard, 0);
    int per = !periods_env && ((same_dev(dx_more, sizeof dx_more, key, id) && buffer <= dx_more_frames) || (kn >= 0 && buffer <= KNOWN[kn].p3_upto * rmul()))
                  ? 3 : duplex_periods;
    pw_free(keep_o);
    if (chi > 0 && *keep_i && strcmp(keep_i, keep_o)) pw_free(keep_i);
    DxConfig c = {.card = id, .ch_in = chi, .ch_out = cho, .frames = buffer, .periods = per, .rate = rate_hz,
                  .on_thread = dx_thread, .period = dx_period, .ud = NULL, .log = lg, .resample = resample_on, .native = native_want,
                  .dev_out = pcm_o, .dev_in = pcm_i, .stop_dry = !ride_on};
    char late[256];
    if (late_on) {
        const char *set = cfg.settings ? cfg.settings : "", *sl = strrchr(set, '/');
        snprintf(late, sizeof late, "%.*slate.txt", sl ? (int)(sl + 1 - set) : 0, set);
        c.late_log = late;
    }
    if (dx_start(&c, err, sizeof err) < 0) {
        lg("AUDIO", "DUPLEX not possible on %s (%s): two streams instead", id, err);
        snprintf(duplex_failed, sizeof duplex_failed, "%s", id);
        return 0;
    }
    duplex_on = 1, direct_in = direct_out = 1;
    snprintf(out_key, sizeof out_key, "%s", key);
    tune_card(keep_o);
    snprintf(out_name, sizeof out_name, "%s", keep_o), snprintf(in_name, sizeof in_name, "%s", keep_i);
    int fr = dx_frames();
    atomic_store(&in_block, fr);
    atomic_store_explicit(&have_in, chi > 0, memory_order_release);
    dx_seen_xruns = 0, dx_seen_rides = 0, dx_seen_added = 0, dx_added_at = SDL_GetTicks();
    if (ride_on && !dx_rides_out())
        lg("AUDIO", "DUPLEX: a late moment restarts both streams (the newer driver loaded is older than brickio 0.9.3, or ALSA converts the rate)");
    dx_periods_now = per, dx_win_x = 0, dx_win_armed = 0, dx_win_at = SDL_GetTicks() + 3000;
    dx_held_at = SDL_GetTicks() + 3000;
    if (!dx_held_at) dx_held_at = 1;
    if (chi > 0)
        lg("AUDIO", "in + out: %s, %d / %d ch (pairs %d / %d), %d Hz, %d frames%s%s", keep_o, chi, cho, atomic_load(&in_pair) + 1,
           atomic_load(&out_pair) + 1, rate_hz, fr, *rates ? ", rates " : "", rates);
    else
        lg("AUDIO", "out: %s, %d ch (pair %d), %d Hz, %d frames, float to the interface's own format%s%s", keep_o, cho, atomic_load(&out_pair) + 1,
           rate_hz, fr, *rates ? ", rates " : "", rates);
    hw_at = SDL_GetTicks() + 1200;
    if (cfg.opened) cfg.opened(fr, keep_o);
    last_out_check = SDL_GetTicks(); just_opened = 1;
    seen_out_calls = atomic_load(&out_calls);
    return 1;
}

/* everything closed (the rate is about to change: nothing may run at the old one meanwhile) */
static void close_all(void)
{
    dx_stop(), duplex_on = 0;
    close_dev(&out_dev, out_name, 0);
    close_dev(&in_dev, in_name, 1);
    atomic_store_explicit(&have_in, 0, memory_order_release);
    out_name[0] = in_name[0] = 0;
}

static void ipad_up(int mode);
static void brick_rate(void);
static void brick_off(int link);
static int brick_other_rate(void);

/* UA_RATE_DEVICE: the rate for the interfaces about to open, decided, and the app told (once a rate) */
static int follow_rate(const char *o, const char *i)
{
    int r = rate_for(o, i), changed = r != rate_hz;
    if (changed) {
        close_all();
        lg("AUDIO", "rate: %d Hz, the interface's own (was %d)", r, rate_hz);
        int ipad_rebind = ipad_mode && ui_rate_for(r) != ui_rate_for(rate_hz); /* (the gadget's rate is in its descriptors) */
        rate_hz = r, ring.rate = r;
        if (!buf_user) buffer = sdl_start();
        if (ipad_rebind) ui_stop(), ipad_up(ipad_mode); /* the iPad at the new rate too */
        else if (ipad_mode) ui_start(ipad_mode, r);
        brick_rate(); /* and the other Brick told */
    }
    if (changed || !rate_told) {
        rate_told = 1;
        if (cfg.rate_changed) cfg.rate_changed(rate_hz, cfg.ud);
    }
    return changed;
}

static void follow(int force)
{
    /* the devices wanted now (each pick looks through SDL's list and the cards) */
    const char *o = pick(0), *i = cfg.no_input ? NULL : pick(1);
    if (rate_device && follow_rate(o, i)) buffer_for(o), matched_period = 0, force = 1; /* (the new interface's own buffer, at the new rate) */
    if (duplex_wanted(o, i)) {
        if (!force && duplex_on && dx_alive() && !strcmp(o, out_name) && !strcmp(i ? i : "", in_name)) return; /* as it is */
        if (!force && strcmp(o, out_name)) buffer_for(o), matched_period = 0;
        if (start_duplex(o, i)) return;
    }
    if (duplex_on) dx_stop(), duplex_on = 0, out_name[0] = in_name[0] = 0, force = 1;
    o = pick(0), i = cfg.no_input ? NULL : pick(1); /* (again: a DUPLEX try can change SDL's list, PipeWire let go) */
    int out_changes = force || !out_dev || strcmp(o ? o : "", out_name);
    if (out_changes && !force) buffer_for(o), matched_period = 0;
    if (out_changes) open_out(o);
    if (cfg.no_input) { /* playback only: no input opened at all */
        close_dev(&in_dev, in_name, 1);
        atomic_store_explicit(&have_in, 0, memory_order_release);
        in_name[0] = 0;
    } else if (force || out_changes || !in_dev || strcmp(i ? i : "", in_name))
        open_in(i);
    /* one interface both ways, DIRECT: one clock, one period: a smaller cushion */
    char ido[48], idi[48];
    card_id(out_name, ido, sizeof ido);
    card_id(in_name, idi, sizeof idi);
    atomic_store(&ring.locked, direct_in && direct_out && *ido && !strcmp(ido, idi));
    dev_ids(out_name, out_key, ido);
    last_out_check = SDL_GetTicks();
    seen_out_calls = atomic_load(&out_calls);
}

/* ---------------------------------------------------------------- settings (audio.txt) */
static void save(void)
{
    if (!cfg.settings) return;
    static int failed; /* said once, until a save works again */
    SafeFile sf;
    FILE *f = safe_open(&sf, cfg.settings);
    if (!f) goto done;
    fprintf(f, "in=%s\nout=%s\nin_pair=%d\nout_pair=%d\nbuffer=%d\n", in_want, out_want, in_pair_want, out_pair_want, buf_global);
    for (int i = 0; i < NDEVBUF; i++)
        if (devbuf[i].id[0]) fprintf(f, "buffer@%s=%d\n", devbuf[i].id, devbuf[i].frames);
    if (*dx_more && dx_more_frames > 0) fprintf(f, "periods3@%s=%d\n", dx_more, dx_more_frames);
    if (set_tune >= 0) fprintf(f, "tune=%d\n", set_tune);
    if (set_driver >= 0) fprintf(f, "driver=%s\n", set_driver ? "new" : "builtin");
    for (int i = 0; i < NDEVBUF; i++)
        if (autobuf[i].id[0] && autobuf[i].frames > 0) fprintf(f, "auto@%s=%d\n", autobuf[i].id, autobuf[i].frames);
    for (int i = 0; i < NDEVSET; i++) {
        if (!devset[i].key[0]) continue;
        if (devset[i].driver >= 0) fprintf(f, "driver@%s=%s\n", devset[i].key, devset[i].driver ? "new" : "builtin");
        if (devset[i].usbcfg > 0) fprintf(f, "usbconfig@%s=%d\n", devset[i].key, devset[i].usbcfg);
        if (devset[i].clock[0]) fprintf(f, "clock@%s=%s\n", devset[i].key, devset[i].clock);
        if (devset[i].midi == 0) fprintf(f, "midi@%s=off\n", devset[i].key);
    }
done:
    if (safe_close(&sf, 0)) { failed = 0; return; }
    if (!failed) lg("AUDIO", "audio.txt: not saved (%s): the one before stays", strerror(errno));
    failed = 1;
}

static void load(void)
{
    if (!cfg.settings) return;
    FILE *f = fopen(cfg.settings, "r");
    if (!f) return;
    char line[300];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = strchr(line, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(line, "in")) snprintf(in_want, sizeof in_want, "%s", v);
        else if (!strcmp(line, "out")) snprintf(out_want, sizeof out_want, "%s", v);
        else if (!strcmp(line, "in_pair")) in_pair_want = atoi(v) & (MAXCH / 2 - 1);
        else if (!strcmp(line, "out_pair")) out_pair_want = atoi(v) & (MAXCH / 2 - 1);
        else if (!strcmp(line, "buffer")) buf_user = atoi(v);
        else if (!strcmp(line, "tune") || !strcmp(line, "driver") || !strncmp(line, "driver@", 7) || !strncmp(line, "usbconfig@", 10) ||
                 !strncmp(line, "clock@", 6) || !strncmp(line, "midi@", 5))
            pick_choice(line, v);
        else if (!strncmp(line, "periods3@", 9) && valid_buffer(atoi(v)))
            snprintf(dx_more, sizeof dx_more, "%s", line + 9), dx_more_frames = atoi(v);
        else if (!strncmp(line, "auto@", 5) && valid_buffer(atoi(v))) {
            int k = auto_slot(line + 5, "", 1);
            if (k >= 0) snprintf(autobuf[k].id, sizeof autobuf[k].id, "%s", line + 5), autobuf[k].frames = atoi(v);
        } else if (!strncmp(line, "buffer@", 7)) {
            for (int i = 0; i < NDEVBUF; i++)
                if (!devbuf[i].id[0]) { snprintf(devbuf[i].id, sizeof devbuf[i].id, "%s", line + 7), devbuf[i].frames = atoi(v); break; }
        } else if (!strncmp(line, "periods3@", 9) || !strncmp(line, "auto@", 5)) /* (0.7.3: said, not dropped silently) */
            lg("AUDIO", "audio.txt: %s=%s left out: not a buffer the apps take (32, 48, 64, 96, 128 ... 4096)", line, v);
    }
    fclose(f);
}

/* ---------------------------------------------------------------- the app's side */
/* ---------------------------------------------------------------- the log: issues and latency
 * For every app the same, through cfg.log, whatever its own log does:
 *   LATENCY  what the audio path holds, each time it changes (opening, a reopen, a new buffer, the
 *            direct thread's measurement), and a cable loop's measured round trip (ua_latency_test)
 *   ISSUE    a 10 s window with anything wrong in it (dropouts, the input's underruns and skips, clips,
 *            reopens, slips): what, how many, at what buffer; nothing when all is well
 *   SUMMARY  at ua_stop: the whole run in one line */
static struct {
    Uint32 next;                   /* the next 10 s window's end (0: not started) */
    unsigned u, s, d, ic, oc, r, sl; /* the counters at the window's start */
    unsigned tu, ts, td, tic, toc, tr, tsl, windows; /* the run's totals, and its windows with issues */
    float lat;                     /* the latency last logged (ms; 0: none yet) */
    Uint32 lat_at;                 /* when */
    float lmin, lmax;              /* the run's least and most (ms; lmax 0: none yet) */
    int lt_seen;                   /* the cable loop's last result logged (microseconds) */
    uint64_t t0;
    char path[96];
} wl;

/* a counter's growth since the last look (a reopen can start one again from 0) */
static unsigned grew(unsigned now, unsigned *was)
{
    unsigned d = now >= *was ? now - *was : now;
    *was = now;
    return d;
}

static void path_text(const UaStatus *s, char *b, size_t n)
{
    int usb;
    char drv[64] = "", d[80] = ""; /* (the driver this card is on: one interface can be kept on the built-in one) */
    const int card = card_of(out_name, &usb);
    if (card >= 0 && usb && kd_card_driver(card, drv, sizeof drv)) snprintf(d, sizeof d, ", driver %s", drv);
    if (s->duplex)
        snprintf(b, n, "%s, %d frames x %d periods%s%s", s->have_input ? "DUPLEX" : "PLAYBACK", dx_frames(), dx_periods_now,
                 d, s->resampling ? ", ALSA converting the rate" : "");
    else
        snprintf(b, n, "%s, %d frames%s", s->direct_out ? "DIRECT" : "shared (dmix)", s->buffer, d);
}

static void watch(Uint32 now)
{
    if (hw_at || (!out_dev && !duplex_on)) return; /* not open, or not settled */
    UaStatus s;
    ua_status(&s);
    char path[96];
    path_text(&s, path, sizeof path);
    int ho, hi;
    /* logged as the path opens or changes, then only when it has moved by a period or more, and at most
     * every 10 s: the figure is steady (ua_status), and the log shows where it settles, not each step */
    float per_ms = (float)(duplex_on ? dx_frames() : buffer) * 1000.f / RATE, step_ms = per_ms > 0.5f ? per_ms : 0.5f;
    int new_path = strcmp(path, wl.path) != 0;
    if (s.latency_ms > 0.f && (new_path || (fabsf(s.latency_ms - wl.lat) >= step_ms && (Sint32)(now - wl.lat_at) >= 10000))) {
        wl.lat = s.latency_ms, wl.lat_at = now;
        snprintf(wl.path, sizeof wl.path, "%s", path);
        if (s.have_input)
            lg("LATENCY", "round trip ~%.1f ms %s: in %.1f + out %.1f, the interface's converters apart (%s)", s.latency_ms,
               duplex_on && dx_held(&ho, &hi) ? "measured" : "estimated", s.in_ms, s.out_ms, path);
        else
            lg("LATENCY", "out ~%.1f ms %s, the interface's converters apart (%s)", s.latency_ms,
               duplex_on && dx_held(&ho, &hi) ? "measured" : "estimated", path);
    }
    if (s.latency_ms > 0.f) {
        if (!wl.lmax || s.latency_ms < wl.lmin) wl.lmin = s.latency_ms;
        if (s.latency_ms > wl.lmax) wl.lmax = s.latency_ms;
    }
    int us = atomic_load(&lt_result_us);
    if (atomic_load(&lt_state) == LT_IDLE && !atomic_load(&lt_req) && us != wl.lt_seen) {
        wl.lt_seen = us;
        if (us > 0) lg("LATENCY", "round trip through a cable, measured: %.2f ms (%d frames), the interface included", us / 1000.0, (int)((long long)us * rate_hz / 1000000));
        else if (us < 0) lg("ISSUE", "latency test: nothing came back in 0.5 s (no cable from the output to the input?)");
    }
    if (!wl.next) { /* the first look: the counters as they are */
        wl.next = now + 10000;
        grew(s.underruns, &wl.u), grew(s.skips, &wl.s), grew(s.dropouts, &wl.d), grew(s.in_clips, &wl.ic);
        grew(s.out_clips, &wl.oc), grew(s.reopens, &wl.r), grew(s.slips, &wl.sl);
        return;
    }
    if ((Sint32)(now - wl.next) < 0) return;
    wl.next = now + 10000;
    unsigned d = grew(s.dropouts, &wl.d), u = grew(s.underruns, &wl.u), k = grew(s.skips, &wl.s), ic = grew(s.in_clips, &wl.ic);
    unsigned oc = grew(s.out_clips, &wl.oc), r = grew(s.reopens, &wl.r), sl = grew(s.slips, &wl.sl);
    wl.td += d, wl.tu += u, wl.ts += k, wl.tic += ic, wl.toc += oc, wl.tr += r, wl.tsl += sl;
    if (!(d | u | k | ic | oc | r | sl)) return;
    wl.windows++;
    char b[300];
    size_t n = 0;
    struct { unsigned v; const char *what; } it[] = {{d, "output dropouts"}, {u, "input underruns"}, {k, "input skips"},
        {ic, "input clips"}, {oc, "output clips"}, {r, "reopens"}, {sl, "clock slips"}};
    b[0] = 0;
    for (unsigned i = 0; i < sizeof it / sizeof it[0]; i++)
        if (it[i].v && n < sizeof b) n += (size_t)snprintf(b + n, sizeof b - n, "%s%u %s", n ? ", " : "", it[i].v, it[i].what);
    lg("ISSUE", "last 10 s: %s (%s, ~%.1f ms%s)", b, path, s.latency_ms,
       d && !s.buffer_auto ? "; a bigger buffer rides it out" : d ? "; AUTO grows the buffer after 3 in 20 s" : "");
}

void ua_start(const UaConfig *c)
{
    cfg = *c;
    /* the rate: as asked (8 to 384 kHz), or the interface's own; <app>_RATE chooses one for an app that runs any */
    rate_device = c->rate == UA_RATE_DEVICE, rate_told = 0;
    rate_hz = c->rate >= 8000 && c->rate <= 384000 ? c->rate : 48000;
    if (rate_device) {
        const char *re = app_env(cfg.app, "RATE");
        if (re && atoi(re) >= 8000 && atoi(re) <= 384000) rate_device = 0, rate_hz = atoi(re);
    }
    ar_init(&ring);
    ring.rate = rate_hz;
    if (cfg.process_mc && !mc_in) {
        mc_in = calloc((size_t)MAXFR * MAXCH, sizeof(float));
        mc_out = calloc((size_t)MAXFR * MAXCH, sizeof(float));
        if (!mc_in || !mc_out) free(mc_in), free(mc_out), mc_in = mc_out = NULL, cfg.process_mc = NULL;
    }
    if (!cfg.process && !cfg.process_mc) return; /* (nothing to run) */
    ua_pin(cfg.app); /* (if the app didn't before SDL_Init) */
    memset(&wl, 0, sizeof wl), wl.t0 = mono_ns();
    if (*pin_note) lg("AUDIO", "%s", pin_note);
    if (*cfg_note) lg("AUDIO", "%s", cfg_note);
    if (cfg.process_mc) lg("AUDIO", "every channel to the app (up to %d each way direct, %d through SDL)", MAXCH, SDLCH);
    if (*pw_note) lg("AUDIO", "%s", pw_note), pw_note[0] = 0;
    if (*tune_note()) lg("AUDIO", "audio mode: %s", tune_note());
    else if (!tune_env && set_tune == 0) lg("AUDIO", "audio mode: off (chosen on the audio pop-up, kept in audio.txt)");
    if (*kd_note()) lg("AUDIO", "driver: %s", kd_note());
    else if (!driver_env && set_driver == 0) lg("AUDIO", "driver: the built-in one (chosen on the audio pop-up, kept in audio.txt)");
    if (*drv_note) lg("AUDIO", "driver: %s", drv_note), drv_note[0] = 0;
    load();
    const char *e = app_env(cfg.app, "BUFFER");
    if (!valid_buffer(buf_user)) buf_user = 0;
    buf_global = buf_user;
    env_buffer = e && *e && valid_buffer(atoi(e)) ? atoi(e) : 0;
    e = app_env(cfg.app, "DIRECT");
    direct_off = e && *e == '0';
    e = app_env(cfg.app, "DUPLEX");
    duplex_off = e && *e == '0';
    e = app_env(cfg.app, "PERIODS");
    duplex_periods = e && atoi(e) >= 3 ? 3 : 2;
    periods_env = e && *e;
    struct { const char *name; int *flag; } onoff[] = {
        {"NOIDLE", &noidle_on}, {"USBPM", &usbpm_on}, {"IRQ", &irq_on}, {"RESAMPLE", &resample_on}};
    for (unsigned k = 0; k < sizeof onoff / sizeof onoff[0]; k++) {
        e = app_env(cfg.app, onoff[k].name);
        *onoff[k].flag = !(e && *e == '0');
    }
    e = app_env(cfg.app, "RIDE");
    ride_on = !(e && *e == '0');
    e = app_env(cfg.app, "LATELOG");
    late_on = e && *e == '1';
    e = app_env(cfg.app, "NATIVE");
    native_want = !(e && *e == '0'); /* on: no plug layer; plughw whenever the interface won't */
    if (*mem_note) lg("AUDIO", "%s (%s_MLOCK=0 turns this off)", mem_note, cfg.app);
    if (noidle_on && noidle_fd < 0) {
        char note[96];
        noidle_fd = rts_noidle_open(note, sizeof note);
        lg("AUDIO", "%s (%s_NOIDLE=0 turns this off)", note, cfg.app);
    }
    buffer_for(pick(0)); /* AUTO: 64 on the direct path, 256 on two streams (matched to the interface's period); grows if it must */
    started = 1;
    if (!rate_device) {
        rate_told = 1;
        if (cfg.rate_changed) cfg.rate_changed(rate_hz, cfg.ud);
    }
    follow(1);
    /* again, now that the audio's libraries are loaded and its threads started: their pages locked as touched */
    if (mlock_mode) rts_lock_memory(mlock_mode >= 2, mem_note, sizeof mem_note);
}

void ua_event(const SDL_Event *e)
{
    if (!started) return;
    /* a device plugged in goes to the built-in driver first: over to the newer one (its card goes and
     * comes back, which is two more events, with nothing then left to move) */
    if (e->type == SDL_AUDIODEVICEADDED) {
        char note[300];
        if (usb_configs(note, sizeof note)) lg("AUDIO", "%s", note); /* (its card goes and comes back: two more events) */
        if (kdrv_on && kd_take() > 0) lg("AUDIO", "driver: %s", kd_note());
        if (*drv_note) lg("AUDIO", "driver: %s", drv_note), drv_note[0] = 0;
    }
    if (e->type == SDL_AUDIODEVICEADDED || e->type == SDL_AUDIODEVICEREMOVED) follow(0);
}

static void reopen(const char *why)
{
    lg("AUDIO", "reopening the devices: %s (buffer %d)", why, buffer);
    reopens++;
    follow(1);
}

/* AUTO: three dropouts within 20 s and the buffer grows a step (to 2048). Those of an interface pulled out or coming
 * back, and of the output that stood in for it, say nothing of what the buffer can do (and where it settles is kept):
 * the count starts over 3 s after an output opens */
static void auto_grow(Uint32 now)
{
    static Uint32 settled_at;
    if (just_opened) settled_at = now + 3000, just_opened = 0;
    if (!grow_at || (Sint32)(now - settled_at) < 0) grow_at = now + 20000, drop_mark = atomic_load(&dropouts);
    if ((Sint32)(now - grow_at) >= 0) {
        unsigned d = atomic_load(&dropouts);
        if (!buf_user && d - drop_mark >= 3 && buffer < max_buffer()) {
            /* the next of the buffers: whole packets stay whole packets (48 -> 96 -> 192); a power of two, or one
             * matched to an odd period, the power of two above it. The largest at most */
            int nb = 32;
            if (valid_buffer(buffer) && !pow2(buffer)) nb = buffer * 2;
            else
                while (nb <= buffer) nb *= 2;
            buffer = nb < max_buffer() ? nb : max_buffer();
            if (duplex_on) { /* kept for this card: the next start begins here */
                char id[48], key[24];
                dev_ids(out_name, key, id);
                int k = auto_slot(key, id, 1);
                if (k >= 0) snprintf(autobuf[k].id, sizeof autobuf[k].id, "%s", *key ? key : id), autobuf[k].frames = buffer, save();
            }
            notes |= UA_NOTE_BUFFER;
            char why[64];
            snprintf(why, sizeof why, "%u output dropouts in 20 s", d - drop_mark);
            reopen(why);
        }
        drop_mark = atomic_load(&dropouts), grow_at = now + 20000;
    }
}

int ua_tick(void)
{
    if (brick_mode) brick_other_rate();
    if (!started) return 0;
    Uint32 now = SDL_GetTicks();
    watch(now);
    /* what the hardware runs, a moment after opening; the buffer matched to the period */
    if (hw_at && (Sint32)(now - hw_at) >= 0) {
        hw_at = 0;
        int usb, pc = 0, pp = 0;
        hw_in[0] = hw_out[0] = 0;
        int ci = card_of(in_name, &usb), co = card_of(out_name, &usb);
        if (ci >= 0 && read_hw(ci, 1, hw_in, sizeof hw_in, &pc)) lg("HW", "in:  card %d: %s", ci, hw_in);
        if (co >= 0 && read_hw(co, 0, hw_out, sizeof hw_out, &pp)) lg("HW", "out: card %d: %s", co, hw_out);
        /* 5.15's low-latency playback: on, or why not (the built-in driver, mmap through plughw, implicit feedback) */
        char ll[200];
        if (co >= 0 && *hw_out && kd_lowlat(co, ll, sizeof ll) >= 0) lg("AUDIO", "driver: %s", ll);
        if (co >= 0 && usb) clock_check(co);
        /* DIRECT must have opened this card's stream; if it didn't, the shared path for this device */
        if ((direct_out && co >= 0 && !*hw_out) || (direct_in && ci >= 0 && !*hw_in)) {
            snprintf(direct_failed, sizeof direct_failed, "%s", direct_out && !*hw_out ? out_name : in_name);
            lg("AUDIO", "DIRECT didn't open %s's stream: the shared path for it", direct_failed);
            reopen("DIRECT failed");
            return (int)notes;
        }
        if (pp > 0) atomic_store(&hw_period_a, (unsigned)pp);
        char hz[24];
        snprintf(hz, sizeof hz, " %d Hz", rate_hz);
        if (pp > 0 && strstr(hw_out, " Hz") && !strstr(hw_out, hz))
            lg("HINT", "the interface plays at %s: the sound is converted from %d Hz. Set it to %d Hz if it can", hw_out, rate_hz, rate_hz);
        if (!buf_user && !matched_period && pp > buffer && pp <= max_buffer()) {
            matched_period = 1;
            buffer = pp;
            notes |= UA_NOTE_BUFFER;
            reopen("matching the interface's period");
        }
        int rto = atomic_load(&rt_out), rti = atomic_load(&rt_in);
        lg("AUDIO", "real-time priority: output %s, input %s", rto > 0 ? "on" : rto < 0 ? "REFUSED" : "-", rti > 0 ? "on" : rti < 0 ? "REFUSED" : "-");
    }
    /* DUPLEX: its missed periods are dropouts; its thread ended (the device went, or failed) */
    if (duplex_on) {
        unsigned x = dx_xruns();
        if (x != dx_seen_xruns) atomic_fetch_add(&dropouts, x - dx_seen_xruns), dx_seen_xruns = x;
        unsigned worst, r = dx_rides(&worst);
        if (r != dx_seen_rides) {
            dx_seen_rides = r;
            lg("AUDIO", "DUPLEX: the output ran dry, silence until it was full again, no restart (%u since opening, the worst %.1f ms behind)", r,
               worst * 1000.0 / RATE);
        }
        if ((Sint32)(now - dx_added_at) >= 10000) {
            const unsigned a = dx_added();
            if (a != dx_seen_added)
                lg("AUDIO", "DUPLEX: the interface took %u frames more than it sent in the last %.0f s: as many put in, so the output doesn't run dry (%u since opening)",
                   a - dx_seen_added, (now - dx_added_at) / 1000.0, a);
            dx_seen_added = a, dx_added_at = now;
        }
        if (!dx_alive()) {
            char id[48];
            card_id(out_name, id, sizeof id);
            lg("AUDIO", "DUPLEX stopped on %s: two streams for it from now on", *id ? id : "the interface");
            snprintf(duplex_failed, sizeof duplex_failed, "%s", id);
            notes |= UA_NOTE_REOPEN;
            reopen("DUPLEX stopped");
            return (int)notes;
        }
        /* missing periods with 2 queued: a period more, for this card (each is a dropout counted above) */
        if (dx_periods_now < 3 && !periods_env && (Sint32)(now - dx_win_at) >= 0) {
            unsigned xr = dx_xruns();
            if (!dx_win_armed) { /* the 10 s count starts once the reopen has settled */
                dx_win_armed = 1, dx_win_x = xr, dx_win_at = now + 10000;
            } else if (xr - dx_win_x >= 6) {
                char was[48], id[48], key[24];
                snprintf(was, sizeof was, "%s", dx_more);
                dev_ids(out_name, key, id);
                snprintf(dx_more, sizeof dx_more, "%s", *key ? key : id);
                if (strcmp(was, dx_more) || dx_frames() > dx_more_frames) dx_more_frames = dx_frames();
                save();
                lg("AUDIO", "DUPLEX missed %u periods in 10 s with 2 queued: 3 queued from now on for %s at %d frames and below (a period more latency; "
                   "%s_PERIODS=2 keeps 2)", xr - dx_win_x, *dx_more ? dx_more : "the interface", dx_frames(), cfg.app);
                notes |= UA_NOTE_REOPEN;
                reopen("the interface needs a period more");
                return (int)notes;
            }
            dx_win_x = xr, dx_win_at = now + 10000;
        }
        int ho, hi;
        if (dx_held_at && (Sint32)(now - dx_held_at) >= 0 && dx_held(&ho, &hi)) {
            dx_held_at = 0;
            int fr = dx_frames();
            if (cfg.no_input)
                lg("AUDIO", "PLAYBACK holds %d frames out (%.1f ms), the driver's queue included: out in ~%.1f ms + the interface's converters", ho,
                   ho * 1000.0 / RATE, ho * 1000.0 / RATE);
            else
                lg("AUDIO", "DUPLEX holds %d frames out and %d in (%.1f + %.1f ms), the driver's queue included: round trip ~%.1f ms + the interface "
                   "(%.1f periods)", ho, hi, ho * 1000.0 / RATE, hi * 1000.0 / RATE, (ho + hi + fr) * 1000.0 / RATE,
                   (double)(ho + hi + fr) / fr);
        }
        if (now - last_out_check > 1500) {
            if (atomic_load(&out_calls) == seen_out_calls) { notes |= UA_NOTE_REOPEN; reopen("the interface stopped"); return (int)notes; }
            seen_out_calls = atomic_load(&out_calls), last_out_check = now;
        }
    }
    /* the watchdog: a device that stopped calling back is opened again */
    if (out_dev && now - last_out_check > 1500) {
        unsigned c = atomic_load(&out_calls);
        if (c == seen_out_calls && SDL_GetAudioDeviceStatus(out_dev) == SDL_AUDIO_PLAYING) { notes |= UA_NOTE_REOPEN; reopen("the output stopped"); }
        seen_out_calls = atomic_load(&out_calls), last_out_check = now;
    }
    if (in_dev && now - last_in_check > 1500) {
        unsigned w = atomic_load(&ring.w);
        if (w == seen_w && SDL_GetAudioDeviceStatus(in_dev) == SDL_AUDIO_PLAYING) { notes |= UA_NOTE_REOPEN; reopen("the input stopped"); }
        seen_w = atomic_load(&ring.w), last_in_check = now;
    }
    auto_grow(now);
    int n = (int)notes;
    notes = 0;
    return n;
}

const char *ua_note_text(int note, char *b, int n)
{
    switch (note) {
    case UA_NOTE_GUARD: snprintf(b, (size_t)n, "NO USB OUTPUT: SPEAKER MUTED"); break;
    case UA_NOTE_UNGUARD: snprintf(b, (size_t)n, "OUTPUT: %s", *out_name ? out_name : "DEFAULT"); break;
    case UA_NOTE_BUFFER: snprintf(b, (size_t)n, "AUDIO BUFFER %d", buffer); break;
    case UA_NOTE_REOPEN: snprintf(b, (size_t)n, "AUDIO REOPENED"); break;
    case UA_NOTE_CLOCK: snprintf(b, (size_t)n, "CLOCK %s NOT LOCKED", *clk.name ? clk.name : "SOURCE"); break;
    default: b[0] = 0;
    }
    return b;
}

void ua_stop(void)
{
    if (started) {
        double min = (double)(mono_ns() - wl.t0) / 60e9;
        lg("SUMMARY", "%.1f min: %u output dropouts, %u input underruns, %u skips, %u clips in / %u out, %u reopens, %u slips; "
           "%u of the 10 s windows had an issue; latency ~%.1f ms, %.1f-%.1f over the run (%s)", min, wl.td, wl.tu, wl.ts, wl.tic, wl.toc,
           wl.tr, wl.tsl, wl.windows, wl.lat, wl.lmin, wl.lmax, *wl.path ? wl.path : "never opened");
    }
    if (kdrv_on) kd_guard_clear(); /* a clean end: the newer driver stays on for the next start */
    dx_stop(), duplex_on = 0;
    close_dev(&out_dev, out_name, 0);
    close_dev(&in_dev, in_name, 1);
    rts_irq_restore(&irq_saved), restore_pm(), tuned_card = -1;
    rts_noidle_close(&noidle_fd);
    started = 0;
    if (brick_mode) brick_off(0);
    ipad_took_link = 0; /* (0.7.7) the app is closing: its clock link isn't set up again, whichever it stops first */
    if (ipad_mode) ua_set_ipad(UI_OFF); /* (the port let go, for the next app) */
    tune_stop(); /* (and if the app never gets here, the keeper puts it back as it ends) */
    pwf_give_back(); /* (PipeWire has the interface back: the system's sound as it was) */
}

void ua_cycle_device(int capture, int dir)
{
    stalled[0][0] = stalled[1][0] = 0; /* (one that stopped may be tried again) */
    int n = SDL_GetNumAudioDevices(capture), idx = -1;
    char *want = capture ? in_want : out_want;
    for (int i = 0; i < n; i++)
        if (*want && !strcmp(want, SDL_GetAudioDeviceName(i, capture))) idx = i;
    /* the iPad's card (uaipad.h) is never the device: it runs only while the iPad streams. Passed over */
    for (int k = 0; k <= n; k++) {
        idx += dir;
        if (idx < -1) idx = n - 1;
        if (idx >= n) idx = -1;
        const char *d = idx >= 0 ? SDL_GetAudioDeviceName(idx, capture) : NULL;
        if (!d || !strstr(d, UI_CARD)) break;
    }
    if (idx < 0) want[0] = 0;
    else snprintf(want, 128, "%s", SDL_GetAudioDeviceName(idx, capture));
    if (!capture) buffer_for(pick(0)), matched_period = 0; /* this interface's own buffer, if it has one */
    save();
    follow(1); /* both directions again: the buffer, and whether they are one interface (the cushion) */
}

void ua_cycle_pair(int capture, int dir)
{
    int ch = capture ? in_ch_now(atomic_load(&in_ch)) : atomic_load(&out_ch), np = ch / 2 > 0 ? ch / 2 : 1;
    int *w = capture ? &in_pair_want : &out_pair_want;
    *w = ((atomic_load(capture ? &in_pair : &out_pair) + dir) % np + np) % np;
    atomic_store(capture ? &in_pair : &out_pair, *w); /* takes effect at once: no reopening */
    save();
}

static void keep_buffer(int frames);
void ua_cycle_buffer(int dir)
{
    /* (48 and 96: one USB packet and two at 48 kHz; 0.7.2) */
    static const int B[] = {0, 32, 48, 64, 96, 128, 256, 512, 1024, 2048, 4096};
    const int nb = (int)(sizeof B / sizeof B[0]);
    int k = 0, last = rate_hz > 48000 ? nb - 1 : nb - 2; /* (4096 above 48 kHz: the same time as 2048 at 48) */
    for (int i = 0; i < nb; i++) if (B[i] == buf_user) k = i;
    k += dir;
    if (k < 0 || k > last) return; /* the ends: AUTO and the largest (no wrapping round from AUTO to it) */
    keep_buffer(B[k]);
    reopen(buf_user ? "the buffer was set" : "the buffer is AUTO");
}

/* A on the pop-up's BUFFER: the buffer running now (AUTO's, grown after dropouts) kept as this interface's,
 * so the next start begins with one that works */
void ua_keep_buffer(void)
{
    if (buf_user == buffer) return;
    keep_buffer(buffer);
    reopen("the buffer was kept");
}

static void keep_buffer(int frames)
{
    buf_user = frames;
    buffer = buf_user ? buf_user : sdl_start();
    matched_period = 0;
    /* kept for this interface (by its USB identity), so each interface comes back with its own */
    char id[48], key[24];
    dev_ids(out_name, key, id);
    if (!buf_user) { /* AUTO chosen again: from the lowest once more */
        int a = auto_slot(key, id, 0);
        if (a >= 0) autobuf[a].id[0] = 0, autobuf[a].frames = 0;
    }
    if (*key || *id) {
        int slot = -1;
        for (int i = 0; i < NDEVBUF; i++) if (same_dev(devbuf[i].id, sizeof devbuf[i].id, key, id)) slot = i;
        for (int i = 0; i < NDEVBUF && slot < 0; i++) if (!devbuf[i].id[0]) slot = i;
        if (slot < 0) slot = 0;
        snprintf(devbuf[slot].id, sizeof devbuf[slot].id, "%s", *key ? key : id);
        devbuf[slot].frames = buf_user;
    } else
        buf_global = buf_user;
    save();
}

void ua_status(UaStatus *s)
{
    memset(s, 0, sizeof *s);
    snprintf(s->in_name, sizeof s->in_name, "%s", in_dev || duplex_on ? (*in_name ? in_name : "DEFAULT") : "");
    snprintf(s->out_name, sizeof s->out_name, "%s", out_dev || duplex_on ? (*out_name ? out_name : "DEFAULT") : "");
    s->duplex = duplex_on;
    s->rate = rate_hz;
    s->multichannel = cfg.process_mc != NULL;
    snprintf(s->key_out, sizeof s->key_out, "%s", out_key);
    s->in_auto = !*in_want, s->out_auto = !*out_want;
    s->in_ch = in_ch_now(atomic_load(&in_ch)), s->out_dev_ch = atomic_load(&out_ch), s->out_ch = out_ch_now(s->out_dev_ch);
    if (!*s->in_name && ipad_mode == UI_SAMPLE) /* (no input of its own: the iPad is all of it) */
        snprintf(s->in_name, sizeof s->in_name, "IPAD USB"), s->in_ch = ui_ch;
    s->in_pair = atomic_load(&in_pair), s->out_pair = atomic_load(&out_pair);
    s->buffer = buffer, s->buffer_auto = !buf_user;
    s->guard = atomic_load(&guard);
    s->direct_in = (in_dev || duplex_on) && direct_in, s->direct_out = (out_dev || duplex_on) && direct_out;
    s->have_input = in_dev != 0 || (duplex_on && !cfg.no_input);
    int ro = atomic_load(&rt_out), ri = atomic_load(&rt_in);
    s->rt = ro < 0 || ri < 0 ? -1 : ro > 0 ? 1 : 0;
    snprintf(s->hw_in, sizeof s->hw_in, "%s", hw_in);
    snprintf(s->hw_out, sizeof s->hw_out, "%s", hw_out);
    s->underruns = atomic_load(&ring.underruns), s->skips = atomic_load(&ring.skips);
    s->dropouts = atomic_load(&dropouts), s->in_clips = atomic_load(&ring.clips), s->out_clips = atomic_load(&out_clips);
    s->reopens = reopens;
    s->cushion = atomic_load(&ring.fill), s->margin = atomic_load(&ring.margin), s->drift_ppm = atomic_load(&ring.ppm);
    s->exact = atomic_load(&ring.exact) && in_dev, s->slips = atomic_load(&ring.slips);
    unsigned per = atomic_load(&hw_period_a);
    float outbuf = 2.f * (float)((int)per > buffer ? (int)per : buffer);
    /* the cushion the ring holds, not its level this instant: that swings by a capture buffer with every
     * burst, and a latency that jumps several times a second moves everything timed by it (an app's clock
     * out, its sampler's input) */
    unsigned tgt = atomic_load(&ring.target);
    if (tgt && in_dev) s->cushion = tgt; /* (so latency_ms less the cushion is the output's part, as before) */
    s->in_ms = in_dev ? (float)s->cushion * 1000.f / RATE : 0.f;
    s->out_ms = outbuf * 1000.f / RATE;
    s->latency_ms = s->in_ms + s->out_ms;
    if (duplex_on) { /* a period in, what the output queues: no cushion */
        int fr = dx_frames();
        s->cushion = 0, s->margin = 0, s->drift_ppm = 0, s->exact = 1, s->slips = 0;
        /* a period in (none playback only), what the output queues; measured, once known: what each direction
         * holds, the driver's queue included */
        s->in_ms = cfg.no_input ? 0.f : (float)fr * 1000.f / RATE;
        s->out_ms = (float)fr * (float)dx_periods_now * 1000.f / RATE;
        int ho, hi;
        if (dx_held(&ho, &hi)) s->out_ms = (float)ho * 1000.f / RATE, s->in_ms = cfg.no_input ? 0.f : (float)((hi > 0 ? hi : 0) + fr) * 1000.f / RATE;
        s->latency_ms = s->in_ms + s->out_ms;
        s->have_input = !cfg.no_input;
        s->native = dx_native(), s->resampling = dx_resampling();
    }
}

/* ---------------------------------------------------------------- the pop-up's (uapanel.h) */
int ua_tune_state(void) { return tune_on(); }
int ua_tune_next(void) { return set_tune >= 0 ? set_tune : 1; }
int ua_tune_forced(void) { return tune_env; }
/* off: put back now (the keeper does it); on: from the next start (the keeper is forked before the app's threads
 * start, never under them). Kept in audio.txt */
void ua_set_tune(int on)
{
    set_tune = on ? 1 : 0;
    if (!on && tune_on()) {
        tune_stop();
        lg("AUDIO", "audio mode off (the pop-up): the processor, interrupts and Wi-Fi put back");
    }
    save();
}

int ua_driver_state(void) { return kdrv_on; }
int ua_clock(char *name, int n, int *valid)
{
    if (name && n) name[0] = 0;
    if (valid) *valid = -1;
    if (!started || !(out_dev || duplex_on)) return 0;
    if ((Uint32)(SDL_GetTicks() - clk.read_at) > 1000) { /* (once a second at most: it opens the card's controls) */
        int usb, card = card_of(out_name, &usb);
        char key[24] = "";
        if (card >= 0 && usb) uad_key(card, key, sizeof key), clock_note(card, key);
        else clk.n = 0, clk.read_at = SDL_GetTicks();
    }
    if (name && n) snprintf(name, (size_t)n, "%s", clk.name);
    if (valid) *valid = clk.valid;
    return clk.n;
}

/* (0.7.5) the output interface's USB MIDI: -1 it has none (or isn't USB), 0 left alone (midi@<key>=off), 1 used */
int ua_usb_midi(void)
{
    if (!started || !(out_dev || duplex_on)) return -1;
    static struct { char name[128], key[24]; Uint32 at; int read; } um; /* (the pop-up asks every frame: the card's files once a second) */
    if (!um.read || strcmp(um.name, out_name) || (Uint32)(SDL_GetTicks() - um.at) > 1000) {
        int usb, card = card_of(out_name, &usb);
        char p[64];
        snprintf(p, sizeof p, "/dev/snd/midiC%dD0", card);
        if (card < 0 || !usb || !uad_key(card, um.key, sizeof um.key) || access(p, F_OK) != 0) um.key[0] = 0;
        snprintf(um.name, sizeof um.name, "%s", out_name);
        um.at = SDL_GetTicks(), um.read = 1;
    }
    if (!um.key[0]) return -1;
    int k = devset_slot(um.key, 0);
    return k >= 0 && devset[k].midi == 0 ? 0 : 1;
}

void ua_set_usb_midi(int on)
{
    int usb, card = card_of(out_name, &usb);
    char key[24] = "";
    if (card < 0 || !usb || !uad_key(card, key, sizeof key)) return;
    int k = devset_slot(key, 1);
    if (k < 0) return;
    devset[k].midi = on ? 1 : 0;
    if (midi_ignore) midi_ignore(key, !on);
    lg("AUDIO", "midi: %s's USB MIDI %s (midi@%s, the pop-up)", key, on ? "used" : "left alone: other MIDI interfaces still work", key);
    save();
}

/* ---------------------------------------------------------------- the iPad (0.7.5, uaipad.h) */

int ua_ipad(void)
{
    if (ipad_avail < 0) ipad_avail = ui_available("."); /* (once: the modules ship with the app, or not) */
    return ipad_avail ? ipad_mode : -1;
}

int ua_ipad_port(void) { return ipad_mode ? ui_port() : 0; }
int ua_ipad_channels(void) { return ipad_mode ? ui_ch : 2; }

/* the iPad off, and the clock link given the port back if it was lent: 1 if it was */
static int ipad_off(void)
{
    ipad_mode = UI_OFF;
    in_pair_fit(atomic_load(&in_ch));
    int back = ipad_took_link && link_follow_resume ? link_follow_resume() : 0;
    ipad_took_link = 0;
    return back;
}

/* the gadget (re)bound and the iPad's stream started at rate_hz (its thread already stopped) */
static void ipad_up(int mode)
{
    char note[200] = "";
    char board[48] = "";
    plat_board(plat_get(), board, sizeof board);
    ui_set_channels(cfg.process_mc ? ipad_ch : 2, rate_hz); /* (a stereo app has room for a pair) */
    const char *product = plat_is_pro(board) == 1 ? "Brick Pro" : "Brick";
    if (!ui_load(".", note, sizeof note) || !ui_gadget_up(mode, rate_hz, product, note, sizeof note)) {
        lg("AUDIO", "ipad: not set up: %s", note);
        ipad_off();
        return;
    }
    ipad_mode = mode;
    in_pair_fit(atomic_load(&in_ch));
    if (!ui_start(mode, rate_hz)) lg("AUDIO", "ipad: the stream won't start (no libasound)");
    lg("AUDIO", "ipad: %s%s", note, ipad_took_link ? "; the clock link off while it is" : "");
}

void ua_set_ipad(int mode)
{
    if (mode < UI_OFF || mode > UI_SAMPLE || mode == ipad_mode || (mode && ua_ipad() < 0)) return;
    ui_stop();
    if (mode == UI_OFF) {
        ui_gadget_down();
        int back = ipad_off();
        lg("AUDIO", "ipad: off, the bottom port let go%s", back ? " (the clock link is back on it)" : "");
        return;
    }
    if (brick_mode == BR_LISTEN) ua_set_brick(BR_OFF); /* (the same port) */
    if (!ipad_mode && link_follow_state && link_follow_stop && link_follow_state() > 0) /* (the port is the iPad's now) */
        link_follow_stop(), ipad_took_link = 1;
    ipad_up(mode);
}

void ua_set_ipad_channels(int ch)
{
    ch = ch >= 8 ? 8 : ch >= 4 ? 4 : 2;
    if (ch == ipad_ch) return;
    ipad_ch = ch;
    if (ipad_mode) ui_stop(), ipad_up(ipad_mode); /* (the count is in the port's descriptors: set up anew) */
}

void ua_cycle_ipad(int dir)
{
    if (ua_ipad() < 0) return;
    /* OFF, RECORD, RECORD 4 and 8 CH, SAMPLE, SAMPLE 4 and 8 CH: 4 and 8 where the app has them and the rate has room */
    int w = 1 + (cfg.process_mc && ui_fit(4, rate_hz)) + (cfg.process_mc && ui_fit(8, rate_hz)), n = 1 + 2 * w;
    int k = ipad_mode ? 1 + (ipad_mode - 1) * w + (ui_ch == 8 ? 2 : ui_ch == 4 ? 1 : 0) : 0;
    k = ((k + (dir > 0 ? 1 : -1)) % n + n) % n;
    int mode = k ? 1 + (k - 1) / w : UI_OFF, ch = k ? 2 << ((k - 1) % w) : ipad_ch;
    if (mode == ipad_mode) ua_set_ipad_channels(ch);
    else ipad_ch = ch, ua_set_ipad(mode); /* (the port set up once) */
}

/* ---------------------------------------------------------------- another Brick (0.9.1, blinkauto.h) */

int ua_brick(void)
{
    if (!cfg.brick_name || !bla_lead_start || !link_follow_data) return -1;
    const char *e = app_env(cfg.app, "BRICKAUDIO");
    return e && *e == '0' ? -1 : brick_mode;
}

static int brick_start(int mode)
{
    BlConfig c = {.app = cfg.app, .name = cfg.brick_name, .rate = rate_hz, .nports = 1};
    c.ports[0] = (BlinkPort){mode == BR_SEND ? BLINK_PORT_AUDIO_OUT : BLINK_PORT_AUDIO_IN, 0, 2, "MAIN"};
    atomic_store(&brick_mute, 0);
    if ((mode == BR_SEND ? bla_lead_start(&c, NULL) : bla_follow_start(&c)) != 0) return 0;
    atomic_store_explicit(&brick_now, mode, memory_order_release);
    return 1;
}

/* the sessions ended; LISTEN: the bottom port back as it was, with the app's clock link alone, or (the app closing:
 * link 0) left to the app. A link set up only for this goes */
static void brick_off(int link)
{
    int was = brick_mode;
    brick_mode = BR_OFF;
    atomic_store(&brick_now, BR_OFF);
    bla_stop();
    if (was != BR_LISTEN) return;
    link_follow_data(0);
    if (brick_own_link) link_follow_stop();
    else if (link && link_follow_state() > 0) link_follow_stop(), link_follow_resume();
    brick_own_link = 0;
}

void ua_set_brick(int mode)
{
    if (mode < BR_OFF || mode > BR_LISTEN || ua_brick() < 0 || mode == brick_mode) return;
    if (brick_mode) brick_off(1);
    if (mode == BR_OFF) { lg("AUDIO", "brick: off"); return; }
    if (mode == BR_LISTEN) {
        if (ipad_mode) ua_set_ipad(UI_OFF); /* (the same port; the app's link is back on it) */
        brick_own_link = link_follow_state() <= 0;
        link_follow_stop();
        link_follow_data(1); /* the port again, with the channel beside the clock link */
        if (!(brick_own_link ? link_follow_start(cfg.app, NULL, NULL, NULL) : link_follow_resume())) {
            lg("AUDIO", "brick: the bottom port can't be set up to listen (the log's link: line says why)");
            link_follow_data(0);
            if (!brick_own_link) link_follow_resume();
            brick_own_link = 0;
            return;
        }
    }
    brick_mode = mode;
    if (!brick_start(mode)) {
        lg("AUDIO", "brick: couldn't be started");
        brick_off(1);
        return;
    }
    lg("AUDIO", mode == BR_SEND ? "brick: the output goes to the Bricks listening on the top port's hub too, at %d Hz" :
       "brick: listening on the bottom port at %d Hz, in place of the input", rate_hz);
}

void ua_cycle_brick(int dir)
{
    if (ua_brick() >= 0) ua_set_brick(((brick_mode + (dir > 0 ? 1 : -1)) % 3 + 3) % 3);
}

/* the audio runs at another rate now: the sessions again, at that one */
static void brick_rate(void)
{
    if (!brick_mode) return;
    atomic_store(&brick_now, BR_OFF);
    bla_stop();
    if (!brick_start(brick_mode)) brick_off(1);
}

/* LISTEN: the rate the other Brick's sound comes at if it isn't this one's (then not played), else 0 */
static int brick_other_rate(void)
{
    int r = brick_mode == BR_LISTEN ? bla_rate(0) : 0;
    if (r == rate_hz) r = 0;
    if (atomic_exchange(&brick_mute, r != 0) != (r != 0) && r)
        lg("AUDIO", "brick: the other Brick is at %d Hz, this one at %d: not played", r, rate_hz);
    return r;
}

int ua_brick_peers(char *name, int n, int *rate)
{
    BlinkHello h;
    memset(&h, 0, sizeof h);
    int k = brick_mode ? bla_peers(&h) : 0, r = k ? brick_other_rate() : 0;
    if (name && n > 0) snprintf(name, (size_t)n, "%s", k ? h.name : "");
    if (rate) *rate = r;
    return k;
}

void ua_cycle_clock(int dir)
{
    int usb, card = card_of(out_name, &usb);
    UcClock c;
    char key[24] = "";
    if (card < 0 || !usb || !uad_key(card, key, sizeof key) || uc_read(card, &c) < 2) return;
    int i = ((c.cur < 0 ? 0 : c.cur) + (dir < 0 ? -1 : 1) + c.n) % c.n;
    int k = devset_slot(key, 1);
    if (k < 0) return;
    snprintf(devset[k].clock, sizeof devset[k].clock, "%s", c.name[i]);
    save();
    clk.read_at = 0;
    reopen("the clock source chosen"); /* (closed, set, opened again: clock_apply) */
}

int ua_driver_next(void) { return (set_driver >= 0 ? set_driver : 1) && !kd_blocked(); }
int ua_driver_forced(void) { return driver_env; }
int ua_driver_blocked(void) { return kd_blocked(); }
/* from the next start (the interfaces aren't moved under the running audio). On also forgets driver-off.txt: the
 * user asked to try it again */
void ua_set_driver(int on)
{
    set_driver = on ? 1 : 0;
    if (on && kd_blocked()) {
        kd_forget();
        lg("AUDIO", "driver: driver-off.txt deleted (the pop-up): the newer driver again from the next start");
    }
    save();
}

int ua_wifi_state(void) { return tune_wifi_state(); }
int ua_no_input(void) { return cfg.no_input; }
