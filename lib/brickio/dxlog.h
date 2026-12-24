/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Where a late moment came from: DUPLEX's own record, for finding out why an app's audio thread is late (part of
 * duplex.c, off unless DxConfig.late_log names a file).
 *
 * The audio thread writes down each period in memory: when it began to wait for the input, when it woke and how much
 * input was there, when the app's work was done and how much processor time that took, and when the output was
 * written. It takes no lock, opens no file and prints nothing: a few clock readings a period. A thread of ordinary
 * priority reads that back after a late moment and puts it in words, with the periods around it:
 *
 *   INPUT LATE   the thread was waiting, and the input's period wasn't there: USB, its interrupt or the interface
 *   WOKEN LATE   the input had been there a while: the processor was doing something else, or slept
 *   APP          the app's own work took that long, on the processor
 *   HELD UP      the app's work took that long, but was waiting (a lock, the SD card, memory) or pushed aside
 *   OUTPUT       writing the output took that long
 *   DRAINED      the app on time all along: the interface took more than it sent, until nothing was held
 *   ADDED UP     no one step: periods each a little longer than there's time for
 *
 * The app's work is timed step by step where it says so (dx_mark), and a lock it waited for with who had it
 * (dx_waited).
 *
 * Two threads that only wake every millisecond, on the audio's core and the USB interrupt's, tell a core that
 * stood still from a thread that wasn't woken. With the newer driver, its own record of the USB transfers around
 * the moment too (kmod/snd-usb-audio-bk/src/bktrace.h). The file is written every few seconds, not at the moment. */
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DL_N 4096          /* periods kept: 5 s at 64 frames */
#define DL_BEFORE 24       /* periods before a moment looked at, and written */
#define DL_AFTER 8
#define DL_MOMENTS 32
#define DL_HB 4096         /* wakes kept, a millisecond each */
#define DL_USB 32768       /* USB transfers kept: ~8 s */
#define DL_TEXT 65536
#define DL_STEPS 12        /* steps of the app's work timed in a period (the first ones) */

typedef struct {
    uint64_t t0, woke, work, worked, wrote; /* ns: waiting from, input in, the app's work from and to, output written */
    uint32_t cpu_ns;       /* the processor time of the work */
    int32_t waiting;       /* input frames there on waking */
    int32_t left;          /* output frames still unplayed before the write (below 0: late by that) */
    uint16_t pushed, slept, minor, major; /* in the period: pushed off the core, waits, page faults (major: the card) */
    int16_t steps;
    int32_t holder;        /* the thread that had the lock waited for (0 none) */
    uint64_t held_at;      /* where it took it: an address in the program, from its start */
    struct { const char *name; uint32_t end; } step[DL_STEPS]; /* what ended when, ns from work */
} DlPeriod;

typedef struct { uint64_t t; float ms; } DlBeat; /* a watching thread's wake, and how late */
typedef struct { /* as the driver's struct bk_trace_ev */
    uint64_t t_ns;
    uint32_t seq;
    uint8_t ep, kind, dev, errs;
    int16_t status;
    uint16_t len, frame, npk;
} DlUsb;
_Static_assert(sizeof(DlUsb) == 24, "the driver's record: 24 bytes an event");

enum { DL_INPUT, DL_WOKEN, DL_APP, DL_HELD, DL_OUTPUT, DL_SUM, DL_DRAINED, DL_CAUSES };
static const char *const DL_NAME[DL_CAUSES] = {"INPUT LATE", "WOKEN LATE", "APP", "HELD UP", "OUTPUT", "ADDED UP", "DRAINED"};

static struct {
    int on, frames, rate, bus, usbdev, traced;
    char path[256];
    DlPeriod *p;
    atomic_uint w;                       /* periods written down */
    struct { unsigned at; int restart; } m[DL_MOMENTS];
    atomic_uint mw;                      /* moments */
    atomic_int stop, core;
    pthread_t th, hb[2];
    int th_on, hb_made[2], hb_core[2];
    atomic_int hb_on[2];
    DlBeat *beat[2];
    atomic_uint bw[2];
    int ufd;
    DlUsb *u;
    unsigned uw;
    uint64_t useq;
    char *text;
    size_t tn;
    unsigned cause[DL_CAUSES], moments, lost;
    /* the audio thread's own */
    struct rusage ru;
    DlPeriod cur;
} dl;

static uint64_t dl_ns(clockid_t c) { struct timespec t; clock_gettime(c, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

/* ---------------------------------------------------------------- the audio thread: each period */
static uint16_t dl_u16(long v) { return (uint16_t)(v < 0 ? 0 : v > 65535 ? 65535 : v); }
static uint64_t dl_cpu0;
static inline void dl_wait(void)
{
    if (!dl.on) return;
    if (atomic_load_explicit(&dl.core, memory_order_relaxed) < 0) atomic_store(&dl.core, sched_getcpu()), getrusage(RUSAGE_THREAD, &dl.ru);
    dl.cur.woke = dl.cur.work = dl.cur.worked = dl.cur.held_at = 0;
    dl.cur.cpu_ns = 0, dl.cur.left = 0, dl.cur.waiting = 0, dl.cur.steps = 0, dl.cur.holder = 0;
    dl.cur.t0 = dl_ns(CLOCK_MONOTONIC);
}
static inline void dl_woke(long waiting) { if (dl.on) dl.cur.woke = dl_ns(CLOCK_MONOTONIC), dl.cur.waiting = (int32_t)waiting; }
static inline void dl_work(void) { if (dl.on) dl_cpu0 = dl_ns(CLOCK_THREAD_CPUTIME_ID), dl.cur.work = dl_ns(CLOCK_MONOTONIC); }
static inline void dl_worked(void)
{
    if (!dl.on) return;
    dl.cur.worked = dl_ns(CLOCK_MONOTONIC);
    const uint64_t c = dl_ns(CLOCK_THREAD_CPUTIME_ID) - dl_cpu0;
    dl.cur.cpu_ns = c > UINT32_MAX ? UINT32_MAX : (uint32_t)c;
}
static inline void dl_step(const char *name)
{
    if (!dl.on || dl.cur.steps >= DL_STEPS) return;
    dl.cur.step[dl.cur.steps].name = name;
    dl.cur.step[dl.cur.steps++].end = (uint32_t)(dl_ns(CLOCK_MONOTONIC) - dl.cur.work);
}
extern const char __executable_start[] __attribute__((weak));
static inline void dl_holder(int tid, const void *at)
{
    if (!dl.on) return;
    dl.cur.holder = tid;
    dl.cur.held_at = at ? (uint64_t)((uintptr_t)at - (uintptr_t)__executable_start) : 0;
}
static inline void dl_left(long left) { if (dl.on) dl.cur.left = (int32_t)left; }
static inline void dl_wrote(void)
{
    if (!dl.on) return;
    struct rusage r;
    dl.cur.wrote = dl_ns(CLOCK_MONOTONIC);
    getrusage(RUSAGE_THREAD, &r);
    dl.cur.pushed = dl_u16(r.ru_nivcsw - dl.ru.ru_nivcsw), dl.cur.slept = dl_u16(r.ru_nvcsw - dl.ru.ru_nvcsw);
    dl.cur.minor = dl_u16(r.ru_minflt - dl.ru.ru_minflt), dl.cur.major = dl_u16(r.ru_majflt - dl.ru.ru_majflt);
    dl.ru = r;
    const unsigned w = atomic_load_explicit(&dl.w, memory_order_relaxed);
    dl.p[w % DL_N] = dl.cur;
    atomic_store_explicit(&dl.w, w + 1, memory_order_release);
}
/* the streams stopped in this period: what it hadn't come to yet, as of now */
static inline void dl_broke(void)
{
    if (!dl.on) return;
    const uint64_t t = dl_ns(CLOCK_MONOTONIC);
    if (!dl.cur.woke) dl.cur.woke = t;
    if (!dl.cur.work) dl.cur.work = t;
    if (!dl.cur.worked) dl.cur.worked = t;
    dl_wrote();
}
/* a late moment, in the period being written down */
static inline void dl_moment(int restart)
{
    if (!dl.on) return;
    const unsigned k = atomic_load_explicit(&dl.mw, memory_order_relaxed);
    dl.m[k % DL_MOMENTS].at = atomic_load_explicit(&dl.w, memory_order_relaxed), dl.m[k % DL_MOMENTS].restart = restart;
    atomic_store_explicit(&dl.mw, k + 1, memory_order_release);
}

/* ---------------------------------------------------------------- in words */
/* the cause of a moment, from the periods up to it (oldest first; the last is the late one): the longest step beyond
 * what a period takes by itself; under a millisecond, no one step. *ms: how much beyond; *which: its period */
static int dl_cause(const DlPeriod *p, int n, int frames, int rate, double *ms, int *which)
{
    const double per = (double)frames * 1e9 / rate;
    double worst = 0;
    int cause = DL_INPUT;
    *which = n - 1;
    for (int i = 0; i < n; i++) {
        const double over = (double)(p[i].waiting - frames) * 1e9 / rate, wait = (double)(p[i].woke - p[i].t0),
                     work = (double)(p[i].worked - p[i].work), out = (double)(p[i].wrote - p[i].worked);
        /* the input there on waking beyond a period: how long it had been there (a USB packet's worth is usual) */
        const double woken = over < wait ? over : wait;
        const double x[DL_CAUSES] = {
            [DL_INPUT] = wait - (woken > 0 ? woken : 0) - per,
            [DL_WOKEN] = woken - 1e6,
            [DL_APP] = p[i].cpu_ns >= work * 0.6 ? work - per / 2 : 0,
            [DL_HELD] = p[i].cpu_ns < work * 0.6 ? work - per / 2 : 0,
            [DL_OUTPUT] = out - per,
        };
        for (int k = 0; k < DL_CAUSES; k++)
            if (x[k] > worst) worst = x[k], cause = k, *which = i;
    }
    *ms = worst / 1e6;
    if (worst < 1e6) cause = DL_SUM;
    return cause;
}

/* a small file's first line; its length, 0 if none */
static int dl_text(const char *path, char *o, size_t n)
{
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    const ssize_t k = read(fd, o, n - 1);
    close(fd);
    if (k <= 0) return 0;
    o[k] = 0, o[strcspn(o, "\n")] = 0;
    return (int)strlen(o);
}

static void dl_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void dl_say(const char *fmt, ...)
{
    if (dl.tn >= DL_TEXT - 1) return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(dl.text + dl.tn, DL_TEXT - dl.tn, fmt, ap);
    va_end(ap);
    if (k < 0) return;
    if ((size_t)k >= DL_TEXT - dl.tn) { dl.text[dl.tn] = 0, dl.lost++; return; } /* (no room: the whole line or none) */
    dl.tn += (size_t)k;
}
static void dl_flush(void)
{
    if (!dl.tn) return;
    FILE *f = fopen(dl.path, "a");
    if (f) fwrite(dl.text, 1, dl.tn, f), fclose(f);
    dl.tn = 0;
}

/* the worst wake of a watching thread between two times */
static float dl_beat(int k, uint64_t a, uint64_t b)
{
    float worst = 0;
    const unsigned w = atomic_load_explicit(&dl.bw[k], memory_order_acquire);
    for (unsigned i = w > DL_HB - 64 ? w - (DL_HB - 64) : 0; i < w; i++) {
        const DlBeat *q = &dl.beat[k][i % DL_HB];
        if (q->t >= a && q->t <= b + 1000000 && q->ms > worst) worst = q->ms;
    }
    return worst;
}

static void dl_usb(uint64_t a, uint64_t b, uint64_t zero, int all)
{
    if (dl.ufd < 0) return;
    struct { uint8_t ep; uint64_t last, worst, from; unsigned bad; int out, least; } e[8];
    int ne = 0;
    const unsigned lo = dl.uw > DL_USB ? dl.uw - DL_USB : 0;
    for (unsigned i = lo; i < dl.uw; i++) {
        const DlUsb *v = &dl.u[i % DL_USB];
        if (v->t_ns + 60000000 < a || v->t_ns > b) continue;
        int k = 0;
        while (k < ne && e[k].ep != v->ep) k++;
        if (k == ne) {
            if (ne == 8) continue;
            memset(&e[ne], 0, sizeof e[ne]), e[ne].ep = v->ep, ne++;
        }
        if (v->kind != 'C') { if (v->kind != 'S') e[k].bad++; continue; }
        if (v->status || v->errs) e[k].bad++;
        if (e[k].last && v->t_ns > a && v->t_ns - e[k].last > e[k].worst) e[k].worst = v->t_ns - e[k].last, e[k].from = e[k].last;
        e[k].last = v->t_ns;
    }
    dl_say("  USB, the longest wait for a transfer to come back:");
    for (int k = 0; k < ne; k++)
        dl_say("%s 0x%02x %s %.1f ms from %+.1f%s", k ? ";" : "", e[k].ep, e[k].ep & 0x80 ? "in" : "out", (double)e[k].worst / 1e6,
               e[k].from ? ((double)e[k].from - (double)zero) / 1e6 : 0.0, e[k].bad ? " (with errors)" : "");
    dl_say("%s\n", ne ? "" : " none recorded");
    if (!all) return;
    dl_say("  transfers (ms, Sent / Failed / Came back, endpoint, status, bytes, bad packets):\n");
    for (unsigned i = lo; i < dl.uw; i++) {
        const DlUsb *v = &dl.u[i % DL_USB];
        if (v->t_ns >= a && v->t_ns <= b && v->t_ns + 25000000 >= zero && v->t_ns <= zero + 5000000)
            dl_say("   %+.3f %c %02x %d %u %u\n", ((double)v->t_ns - (double)zero) / 1e6, v->kind, v->ep, v->status, v->len, v->errs);
    }
}

static void dl_moment_out(unsigned at, int restart, unsigned upto)
{
    static DlPeriod p[DL_BEFORE + 1 + DL_AFTER];
    const unsigned from = at > DL_BEFORE ? at - DL_BEFORE : 0;
    int n = 0, nb = 0;
    for (unsigned i = from; i < upto && i <= at + DL_AFTER; i++) p[n] = dl.p[i % DL_N], nb += i <= at, n++;
    if (!nb) return;
    double ms;
    int k;
    /* (a restart: its own period never got written down; the one before is the last) */
    int c = dl_cause(p, nb, dl.frames, dl.rate, &ms, &k);
    const uint64_t zero = p[nb - 1].t0, a = p[0].t0, b = p[n - 1].wrote;
    const DlPeriod *q = &p[k];
    /* a pile of input on waking, and the core awake all along: it came all at once, late */
    const int burst = c == DL_WOKEN && dl.hb_on[0] && dl_beat(0, q->t0, q->woke) < ms / 2;
    if (burst) c = DL_INPUT;
    double work = 0;
    for (int i = 0; i < nb; i++) work += (double)(p[i].worked - p[i].work) / 1e6 / nb;
    if (c == DL_SUM && work < dl.frames * 500.0 / dl.rate) c = DL_DRAINED; /* (half the time to spare) */
    dl.cause[c]++, dl.moments++;
    struct tm tm;
    time_t now = time(NULL) - (time_t)((dl_ns(CLOCK_MONOTONIC) - zero) / 1000000000ull);
    localtime_r(&now, &tm);
    dl_say("\n#%u %02d:%02d:%02d (%.3f s) %s, %.1f ms: ", dl.moments, tm.tm_hour, tm.tm_min, tm.tm_sec, (double)zero / 1e9, DL_NAME[c], ms);
    if (burst) dl_say("%d frames of input came at once, that much late (the audio's core was awake)", q->waiting);
    else if (c == DL_INPUT) dl_say("the input's period came that much late");
    else if (c == DL_WOKEN) dl_say("the input was there (%d frames), the audio thread wasn't woken", q->waiting);
    else if (c == DL_APP) dl_say("the app's work took %.1f ms on the processor", (double)q->cpu_ns / 1e6);
    else if (c == DL_HELD) dl_say("the app's work took %.1f ms, %.1f of it on the processor (pushed aside %u, waited %u, faults %u, from the card %u)",
                                  (double)(q->worked - q->work) / 1e6, (double)q->cpu_ns / 1e6, q->pushed, q->slept, q->minor, q->major);
    else if (c == DL_OUTPUT) dl_say("the write took %.1f ms", (double)(q->wrote - q->worked) / 1e6);
    else
        dl_say("%s; the app's work took %.2f ms a period of %.2f on average", c == DL_DRAINED ? "the app was on time, and the interface had taken all there was" : "no one step was long",
               work, dl.frames * 1e3 / dl.rate);
    dl_say("%s\n", restart ? "; both streams restarted" : "");
    if (q->steps && (c == DL_APP || c == DL_HELD)) {
        uint32_t was = 0;
        dl_say("  its steps (ms):");
        for (int i = 0; i < q->steps; i++) dl_say("%s %s %.2f", i ? "," : "", q->step[i].name, (double)(q->step[i].end - was) / 1e6), was = q->step[i].end;
        dl_say(", the rest %.2f\n", (double)(q->worked - q->work - was) / 1e6);
    }
    for (int i = 0; i < nb; i++)
        if (p[i].holder) {
            char f[64], name[32] = "gone since";
            snprintf(f, sizeof f, "/proc/self/task/%d/comm", p[i].holder);
            dl_text(f, name, sizeof name);
            dl_say("  %+.2f ms: waited for a lock thread %d (%s) had, taken at 0x%llx\n", ((double)p[i].work - (double)zero) / 1e6, p[i].holder, name, (unsigned long long)p[i].held_at);
        }
    for (int h = 0; h < 2; h++)
        if (dl.hb_on[h]) dl_say("  core %d (%s): the watching thread woke at most %.2f ms late\n", dl.hb_core[h], h ? "the USB interrupt's" : "the audio's", dl_beat(h, a, b));
    dl_usb(a, b, zero, dl.moments <= 40);
    if (dl.moments > 200) return; /* (the file kept to a size: the causes are still counted) */
    dl_say("  periods (ms; wait, input frames there, work, its processor time, write, output frames left, pushed/waited/faults/card):\n");
    for (int i = 0; i < n; i++)
        dl_say("  %c%+.2f w %.2f in %d work %.2f cpu %.2f out %.2f left %d %u/%u/%u/%u\n", i == k ? '*' : ' ', ((double)p[i].t0 - (double)zero) / 1e6,
               (double)(p[i].woke - p[i].t0) / 1e6, p[i].waiting, (double)(p[i].worked - p[i].work) / 1e6, (double)p[i].cpu_ns / 1e6,
               (double)(p[i].wrote - p[i].worked) / 1e6, p[i].left, p[i].pushed, p[i].slept, p[i].minor, p[i].major);
}

/* ---------------------------------------------------------------- the reading thread, and the watching ones */
static void dl_usb_read(void)
{
    static DlUsb b[1024];
    while (dl.ufd >= 0) {
        ssize_t k = pread(dl.ufd, b, sizeof b, (off_t)(dl.useq * sizeof b[0]));
        if (k < (ssize_t)sizeof b[0]) return;
        const int m = (int)((size_t)k / sizeof b[0]);
        for (int i = 0; i < m; i++) {
            dl.useq = (dl.useq & ~0xffffffffull) + b[i].seq + 1;
            if (dl.usbdev < 0 || b[i].dev == dl.usbdev) dl.u[dl.uw++ % DL_USB] = b[i];
        }
        if (m < (int)(sizeof b / sizeof b[0])) return;
    }
}

static void *dl_thread(void *arg)
{
    (void)arg;
    /* the caller's cores as they are (brickio keeps them off the audio's), its priority the ordinary one */
    unsigned seen = 0;
    uint64_t flushed = dl_ns(CLOCK_MONOTONIC);
    for (int last = 0; !last;) {
        last = atomic_load(&dl.stop);
        dl_usb_read();
        const unsigned mw = atomic_load_explicit(&dl.mw, memory_order_acquire), w = atomic_load_explicit(&dl.w, memory_order_acquire);
        if (mw - seen > DL_MOMENTS / 2) dl.lost += mw - seen - DL_MOMENTS / 2, seen = mw - DL_MOMENTS / 2;
        while (seen != mw) {
            const unsigned at = dl.m[seen % DL_MOMENTS].at;
            if (!last && w <= at + DL_AFTER) break; /* (what follows it first) */
            dl_moment_out(at, dl.m[seen % DL_MOMENTS].restart, w);
            seen++;
        }
        const uint64_t t = dl_ns(CLOCK_MONOTONIC);
        if (dl.tn > DL_TEXT / 2 || t - flushed > 5000000000ull) dl_flush(), flushed = t;
        if (!last) usleep(50000);
    }
    return NULL;
}

/* the core the interface's USB interrupt goes to (-1: not known) */
static int dl_irq_core(void)
{
    char line[512], want[16], p[64], t[32] = "";
    FILE *f = dl.bus > 0 ? fopen("/proc/interrupts", "r") : NULL;
    if (!f) return -1;
    snprintf(want, sizeof want, ":usb%d", dl.bus);
    int irq = -1, core = -1;
    while (irq < 0 && fgets(line, sizeof line, f)) {
        const char *m = strstr(line, want);
        if (m && !(m[strlen(want)] >= '0' && m[strlen(want)] <= '9')) sscanf(line, " %d:", &irq);
    }
    fclose(f);
    if (irq < 0) return -1;
    snprintf(p, sizeof p, "/proc/irq/%d/smp_affinity_list", irq);
    if (dl_text(p, t, sizeof t)) sscanf(t, "%d", &core);
    return core;
}

static void *dl_beat_thread(void *arg)
{
    const int k = (int)(intptr_t)arg;
    struct timespec ts;
    if (!k) while (atomic_load(&dl.core) < 0 && !atomic_load(&dl.stop)) usleep(20000); /* (the audio thread's core, once it runs) */
    else for (int i = 0; i < 100 && !atomic_load(&dl.stop); i++) usleep(20000); /* (the audio mode places the interrupt after the start) */
    if (atomic_load(&dl.stop)) return NULL;
    const int core = k ? dl_irq_core() : atomic_load(&dl.core);
    if (core < 0 || (k && core == atomic_load(&dl.core))) return NULL;
    dl.hb_core[k] = core;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    pthread_setaffinity_np(pthread_self(), sizeof set, &set);
    struct sched_param sp = {.sched_priority = 95};
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) return NULL; /* (an ordinary thread's wakes say nothing) */
    atomic_store(&dl.hb_on[k], 1);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    while (!atomic_load_explicit(&dl.stop, memory_order_relaxed)) {
        ts.tv_nsec += 1000000;
        if (ts.tv_nsec >= 1000000000) ts.tv_nsec -= 1000000000, ts.tv_sec++;
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        const uint64_t want = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec, t = dl_ns(CLOCK_MONOTONIC);
        const unsigned w = atomic_load_explicit(&dl.bw[k], memory_order_relaxed);
        dl.beat[k][w % DL_HB].t = t, dl.beat[k][w % DL_HB].ms = t > want ? (float)((double)(t - want) / 1e6) : 0.f;
        atomic_store_explicit(&dl.bw[k], w + 1, memory_order_release);
        if (t > want + 5000000) clock_gettime(CLOCK_MONOTONIC, &ts);
    }
    return NULL;
}

/* ---------------------------------------------------------------- on, before the audio thread starts, and off, once it has ended */
#define DL_PARAM "/sys/module/snd_usb_audio_bk/parameters/trace"
#define DL_RECORD "/sys/kernel/debug/snd_usb_audio_bk_trace"
static int dl_put(const char *path, const char *v)
{
    const int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    const ssize_t k = write(fd, v, strlen(v));
    close(fd);
    return k > 0 ? 0 : -1;
}

static void dl_end(char *sum, size_t n)
{
    if (n) sum[0] = 0;
    if (!dl.on) return;
    dl.on = 0;
    atomic_store(&dl.stop, 1);
    if (dl.th_on) pthread_join(dl.th, NULL);
    for (int k = 0; k < 2; k++)
        if (dl.hb_made[k]) pthread_join(dl.hb[k], NULL);
    char t[200];
    int w = snprintf(t, sizeof t, "%u late moment%s in %u periods", dl.moments, dl.moments == 1 ? "" : "s", atomic_load(&dl.w));
    for (int c = 0; c < DL_CAUSES; c++)
        if (dl.cause[c]) w += snprintf(t + w, sizeof t - (size_t)w, ", %s %u", DL_NAME[c], dl.cause[c]);
    if (dl.lost) snprintf(t + w, sizeof t - (size_t)w, " (%u not written)", dl.lost);
    if (n) snprintf(sum, n, "%s", t);
    dl_say("\n== closed: %s\n", t);
    dl_flush();
    if (dl.ufd >= 0) close(dl.ufd);
    if (dl.traced) dl_put(DL_PARAM, "0");
    free(dl.p), free(dl.beat[0]), free(dl.beat[1]), free(dl.u), free(dl.text);
    memset(&dl, 0, sizeof dl);
}

/* path: the file; card: ALSA's id, for its place on the USB. 0, or -1 (no memory, or no such file) */
static int dl_begin(const char *path, const char *card, const char *what, int fr, int rate)
{
    static int again; /* (the first start of the run: the last run's file kept beside it) */
    char p[300], t[64];
    dl_end(NULL, 0);
    snprintf(dl.path, sizeof dl.path, "%s", path);
    if (!again) {
        const char *dot = strrchr(path, '.');
        const int stem = dot && !strchr(dot, '/') ? (int)(dot - path) : (int)strlen(path);
        snprintf(p, sizeof p, "%.*s-prev%s", stem, path, path + stem);
        rename(path, p);
    }
    dl.frames = fr, dl.rate = rate, dl.ufd = dl.usbdev = -1;
    atomic_store(&dl.core, -1);
    dl.p = calloc(DL_N, sizeof *dl.p), dl.beat[0] = calloc(DL_HB, sizeof(DlBeat)), dl.beat[1] = calloc(DL_HB, sizeof(DlBeat)), dl.text = malloc(DL_TEXT);
    FILE *f = fopen(path, "a");
    if (f) fclose(f);
    if (!f || !dl.p || !dl.beat[0] || !dl.beat[1] || !dl.text) {
        free(dl.p), free(dl.beat[0]), free(dl.beat[1]), free(dl.text);
        memset(&dl, 0, sizeof dl);
        return -1;
    }
    again = 1;
    memset(dl.p, 0, DL_N * sizeof *dl.p); /* (touched now, not by the audio thread) */
    const char *usb = "";
    snprintf(p, sizeof p, "/proc/asound/%.60s/usbbus", card);
    if (dl_text(p, t, sizeof t) && sscanf(t, "%d/%d", &dl.bus, &dl.usbdev) == 2 && access(DL_PARAM, F_OK) == 0) {
        if (access("/sys/kernel/debug/usb", F_OK) != 0) mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
        dl.traced = dl_put(DL_PARAM, "1") == 0;
        dl.ufd = dl.traced ? open(DL_RECORD, O_RDONLY | O_CLOEXEC) : -1;
        if (dl.ufd >= 0 && !(dl.u = calloc(DL_USB, sizeof *dl.u))) close(dl.ufd), dl.ufd = -1;
        usb = dl.ufd >= 0 ? ", with the newer driver's record of its transfers" : ", the newer driver's record not readable";
    }
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    dl_say("== %04d-%02d-%02d %02d:%02d:%02d %s, %d Hz, %d frames a period%s\n", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
           tm.tm_min, tm.tm_sec, what, rate, fr, usb);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED); /* (ordinary, whatever the caller is) */
    dl.on = 1;
    dl.th_on = pthread_create(&dl.th, &at, dl_thread, NULL) == 0;
    for (int k = 0; k < 2; k++) dl.hb_made[k] = pthread_create(&dl.hb[k], &at, dl_beat_thread, (void *)(intptr_t)k) == 0;
    pthread_attr_destroy(&at);
    return 0;
}
