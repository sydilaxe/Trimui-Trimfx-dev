/* SPDX-License-Identifier: GPL-3.0-or-later */
/* PipeWire letting go of a USB audio interface (part of brickio): MustardOS's PipeWire takes a USB audio
 * interface as the system's sound and keeps its PCM open, and an app's direct path then can't open it
 * (EBUSY: the app falls back to the shared path, ~18 ms more). Header only (static), so a module that uses
 * it adds no file to an app's build; its state is that module's own (one includer: usbaudio.c, the probe).
 *
 *   pwf_held       1 if a pipewire or wireplumber process has one of the card's PCMs open (that way, or either: -1)
 *   pwf_release    asks PipeWire to let go: WirePlumber's tool turns the device's profile off
 *                  (`wpctl set-profile <id> 0`), its profile noted first, to give back. 1 let go (or
 *                  already), 0 PipeWire doesn't have it, -1 it couldn't be asked (no wpctl, not listed)
 *   pwf_give_back  every device let go of put back as it was (its profile again)
 *
 * Given back whatever happens to the app: by pwf_give_back (the app's end), by a small giver process if
 * the app crashes or is killed (one a device: it waits on a pipe the app holds; when that closes, it gives
 * back), and,
 * if the Brick froze, at the next start from the state file (pwf_init). The state file is written before
 * the profile is turned off. The tools need the PipeWire server's environment: taken from the pipewire
 * process's own (/proc/<pid>/environ). Root is needed to read it (the apps and the probe run as root). */
#pragma once
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define PWF_MAX 8

static struct {
    char state[512];          /* the state file: "<wpctl id> <profile>" a line */
    char env[1024];           /* the server's environment, as shell assignments, for its tools */
    int id[PWF_MAX], prof[PWF_MAX], n;
    int giver_fd[PWF_MAX];    /* each device's giver: the write end of its pipe (0: none) */
    pid_t giver[PWF_MAX];
} pwf;

static inline int pwf_read(const char *path, char *out, size_t n)
{
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t r = fread(out, 1, n - 1, f);
    fclose(f);
    out[r] = 0;
    return (int)r;
}

/* the pid of the process named comm (the first found), 0 none */
static inline int pwf_pid(const char *comm)
{
    DIR *d = opendir("/proc");
    struct dirent *de;
    int pid = 0;
    while (d && !pid && (de = readdir(d))) {
        int p = atoi(de->d_name);
        if (p <= 0) continue;
        char cp[64], c[64];
        snprintf(cp, sizeof cp, "/proc/%d/comm", p);
        if (pwf_read(cp, c, sizeof c) > 0 && (c[strcspn(c, "\n")] = 0, !strcmp(c, comm))) pid = p;
    }
    if (d) closedir(d);
    return pid;
}

/* the server's environment for its tools (pwf.env); 0 if PipeWire isn't running */
static inline int pwf_env(void)
{
    if (pwf.env[0]) return 1;
    int pid = pwf_pid("pipewire");
    if (!pid) return 0;
    char ep[64], buf[8192];
    snprintf(ep, sizeof ep, "/proc/%d/environ", pid);
    FILE *f = fopen(ep, "r");
    size_t k = f ? fread(buf, 1, sizeof buf - 1, f) : 0, w = 0;
    if (f) fclose(f);
    buf[k] = 0;
    static const char *const KEEP[] = {"XDG_RUNTIME_DIR=", "PIPEWIRE_RUNTIME_DIR=", "PIPEWIRE_REMOTE=", "DBUS_SESSION_BUS_ADDRESS=", "HOME="};
    for (size_t i = 0; i < k; i += strlen(buf + i) + 1)
        for (size_t j = 0; j < sizeof KEEP / sizeof *KEEP; j++) {
            size_t kl = strlen(KEEP[j]);
            if (strncmp(buf + i, KEEP[j], kl) || strchr(buf + i, '\'')) continue;
            int r = snprintf(pwf.env + w, sizeof pwf.env - w, "%.*s'%s' ", (int)kl, buf + i, buf + i + kl);
            if (r > 0 && (size_t)r < sizeof pwf.env - w) w += (size_t)r;
        }
    if (!w) snprintf(pwf.env, sizeof pwf.env, " "); /* (running, with nothing to pass: the tools' defaults) */
    return 1;
}

/* a command's output (stderr too), up to n; its exit status (-1: it couldn't run) */
static inline int pwf_sh(const char *cmd, char *out, size_t n)
{
    out[0] = 0;
    FILE *f = popen(cmd, "r");
    if (!f) return -1;
    size_t w = 0, r;
    while (w < n - 1 && (r = fread(out + w, 1, n - 1 - w, f)) > 0) w += r;
    out[w] = 0;
    char sink[256];
    while (fread(sink, 1, sizeof sink, f) > 0) {}
    int st = pclose(f);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* the id wpctl gives the device named, from `wpctl status` (its "Devices:" lines: " 45. MixPre-6 II  [alsa]"); 0 none */
static inline int pwf_device(const char *status, const char *name)
{
    const char *dv = strstr(status, "Devices:");
    if (!name || !*name) return 0;
    for (const char *l = dv; l && *l;) {
        const char *e = strchr(l, '\n');
        size_t len = e ? (size_t)(e - l) : strlen(l);
        char line[256];
        snprintf(line, sizeof line, "%.*s", (int)(len < 255 ? len : 255), l);
        if (l != dv && !strstr(line, "[alsa]") && strchr(line, ':')) break; /* (the next section) */
        int id = atoi(line + strcspn(line, "0123456789"));
        if (id > 0 && strstr(line, "[alsa]") && strstr(line, name)) return id;
        if (!e) break;
        l = e + 1;
    }
    return 0;
}

/* the ids of every device in `wpctl status`'s "Devices:" sections, up to max; also their lines, shortened,
 * into seen (for a note: what wpctl listed). How many */
static inline int pwf_device_ids(const char *status, int *ids, int max, char *seen, size_t sn)
{
    int k = 0;
    size_t w = 0;
    if (seen && sn) seen[0] = 0;
    for (const char *dv = strstr(status, "Devices:"); dv; dv = strstr(dv + 8, "Devices:"))
        for (const char *l = strchr(dv, '\n'); l && *++l;) {
            const char *e = strchr(l, '\n');
            size_t len = e ? (size_t)(e - l) : strlen(l);
            char line[256];
            snprintf(line, sizeof line, "%.*s", (int)(len < 255 ? len : 255), l);
            size_t ll = strlen(line);
            while (ll && (line[ll - 1] == ' ' || line[ll - 1] == '\t')) line[--ll] = 0;
            if (ll && line[ll - 1] == ':') break; /* (the next section, "Sinks:": a device's name may have a ':' in it) */
            char *d = line + strcspn(line, "0123456789");
            int id = atoi(d);
            if (id > 0 && strchr(d, '.')) {
                if (k < max) ids[k++] = id;
                if (seen && sn > w + 1) { /* "57. MixPre-6 II [alsa]", spaces squeezed */
                    int r = snprintf(seen + w, sn - w, "%s", w ? "; " : "");
                    w += r > 0 ? (size_t)r : 0;
                    for (char *c = d, last = 0; *c && w < sn - 1; last = *c++)
                        if (*c != ' ' || last != ' ') seen[w++] = *c;
                    while (w && seen[w - 1] == ' ') w--;
                    seen[w] = 0;
                }
            }
            l = e;
            if (!l) break;
        }
    return k;
}

/* 1 if `wpctl inspect` of a device (its "api.alsa.card = "1"" line) or pw-dump's JSON of it says ALSA card */
static inline int pwf_is_card(const char *text, int card)
{
    for (const char *p = strstr(text, "api.alsa.card"); p; p = strstr(p + 13, "api.alsa.card")) {
        const char *v = p + 13;
        if (*v == '"') v++; /* (pw-dump: "api.alsa.card": 1) */
        v += strspn(v, " \t=:\"");
        if (*v >= '0' && *v <= '9' && atoi(v) == card) return 1;
    }
    return 0;
}

/* the id of the device that is ALSA card in pw-dump's JSON (its top-level objects start "\n  {"); 0 none */
static inline int pwf_dump_device(const char *dump, int card)
{
    for (const char *p = strstr(dump, "\"api.alsa.card\""); p; p = strstr(p + 15, "\"api.alsa.card\"")) {
        if (!pwf_is_card(p, card)) continue;
        const char *o = p;
        while (o > dump && strncmp(o, "\n  {", 4)) o--;
        const char *t = strstr(o, "\"type\""), *id = strstr(o, "\"id\"");
        if (t && t < p && id && id < p && strstr(t, "Interface:Device") && strstr(t, "Interface:Device") < strchr(t, ','))
            return atoi(id + strcspn(id, "0123456789"));
    }
    return 0;
}

/* 1 if a pipewire / wireplumber process has /dev/snd/pcmC<card>D<any><p|c> open (capture -1: either way; every PCM
 * device of the card: an interface's other streams are on D1, D2...) */
static inline int pwf_held(int card, int capture)
{
    char want[48];
    size_t wl = (size_t)snprintf(want, sizeof want, "/dev/snd/pcmC%dD", card);
    DIR *d = opendir("/proc");
    struct dirent *de;
    int held = 0;
    while (d && !held && (de = readdir(d))) {
        int pid = atoi(de->d_name);
        if (pid <= 0) continue;
        char cp[64], c[64];
        snprintf(cp, sizeof cp, "/proc/%d/comm", pid);
        if (pwf_read(cp, c, sizeof c) <= 0) continue;
        c[strcspn(c, "\n")] = 0;
        if (strcmp(c, "pipewire") && strcmp(c, "wireplumber")) continue;
        char fdd[64];
        snprintf(fdd, sizeof fdd, "/proc/%d/fd", pid);
        DIR *f = opendir(fdd);
        struct dirent *fe;
        while (f && !held && (fe = readdir(f))) {
            char lp[400], tgt[64];
            snprintf(lp, sizeof lp, "%s/%s", fdd, fe->d_name);
            ssize_t k = readlink(lp, tgt, sizeof tgt - 1);
            if (k <= 0) continue;
            tgt[k] = 0;
            if (strncmp(tgt, want, wl)) continue;
            const char *q = tgt + wl + strspn(tgt + wl, "0123456789");
            if (q == tgt + wl || q[1]) continue; /* (D<n> then one letter) */
            held = (capture != 1 && *q == 'p') || (capture != 0 && *q == 'c');
        }
        if (f) closedir(f);
    }
    if (d) closedir(d);
    return held;
}

/* the profiles in the state file (or this process's own, when it's gone), given back; the file removed */
static inline void pwf_give_back_file(void)
{
    char t[512], cmd[1400], out[256];
    if (!pwf.state[0] || pwf_read(pwf.state, t, sizeof t) <= 0) return;
    pwf_env();
    for (char *l = t; l && *l;) {
        int id = 0, prof = 0;
        if (sscanf(l, "%d %d", &id, &prof) == 2 && id > 0) {
            snprintf(cmd, sizeof cmd, "%swpctl set-profile %d %d 2>&1", pwf.env, id, prof);
            pwf_sh(cmd, out, sizeof out);
        }
        l = strchr(l, '\n');
        if (l) l++;
    }
    unlink(pwf.state);
}

/* where the state is kept (a file that outlives a freeze: on the card), and what a run that never ended
 * left let go of, given back. note: one line for the log ("" nothing done) */
static inline void pwf_init(const char *state_path, char *note, size_t n)
{
    snprintf(pwf.state, sizeof pwf.state, "%s", state_path);
    if (note && n) note[0] = 0;
    char t[16];
    if (pwf_read(pwf.state, t, sizeof t) > 0) {
        pwf_give_back_file();
        if (note && n) snprintf(note, n, "PipeWire: an interface a run before this one had it let go of, given back");
    }
}

/* the giver: a process of its own, one a device, that gives it back when the app's end of its pipe closes
 * (the app ending, a crash or a kill included). Its command is made before the fork: the giver only waits,
 * then runs it (nothing but read and exec after a fork from an app with threads) */
static inline void pwf_giver(int slot, int id, int prof)
{
    char cmd[3200];
    snprintf(cmd, sizeof cmd, "%swpctl set-profile %d %d >/dev/null 2>&1; sed -i '/^%d %d$/d' '%s' 2>/dev/null; "
             "[ -s '%s' ] || rm -f '%s'", pwf.env, id, prof, id, prof, pwf.state, pwf.state, pwf.state);
    int p[2];
    if (pipe(p) < 0) return;
    pid_t k = fork();
    if (k < 0) { close(p[0]), close(p[1]); return; }
    if (k == 0) {
        setsid();
        signal(SIGINT, SIG_IGN), signal(SIGTERM, SIG_IGN), signal(SIGHUP, SIG_IGN);
        for (int fd = 3; fd < 1024; fd++) /* (the app's devices and pipes aren't kept open by this one) */
            if (fd != p[0]) close(fd);
        char c;
        while (read(p[0], &c, 1) != 0) {}
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(p[0]);
    fcntl(p[1], F_SETFD, FD_CLOEXEC);
    pwf.giver_fd[slot] = p[1], pwf.giver[slot] = k;
}

/* ask PipeWire to let go of card (its ALSA number; name and product: how wpctl may list it). 1 let go (or
 * already), 0 PipeWire doesn't have it, -1 it couldn't be asked: note says why */
static inline int pwf_release(int card, const char *name, const char *product, char *note, size_t n)
{
    if (note && n) note[0] = 0;
    if (!pwf_held(card, -1)) return 0;
    if (!pwf_env()) return 0;
    char cmd[1400], st[8192], out[256];
    int r = 0, id = 0, ids[32], nd = 0;
    char seen[400];
    /* a card just plugged in: PipeWire holds it a moment before wpctl lists its device. Asked again, up to 3 s */
    for (int tries = 0; tries < 4 && !id; tries++) {
        if (tries) sleep(1);
        snprintf(cmd, sizeof cmd, "%swpctl status 2>&1", pwf.env);
        r = pwf_sh(cmd, st, sizeof st);
        if (r == 127 || r < 0) {
            if (note && n) snprintf(note, n, "PipeWire has card %d, and wpctl isn't there to ask it to let go", card);
            return -1;
        }
        nd = pwf_device_ids(st, ids, 32, seen, sizeof seen);
        for (int i = 0; i < nd && !id; i++) { /* by its ALSA card number: the name it's listed under varies */
            char in[4096];
            snprintf(cmd, sizeof cmd, "%swpctl inspect %d 2>&1", pwf.env, ids[i]);
            if (pwf_sh(cmd, in, sizeof in) == 0 && pwf_is_card(in, card)) id = ids[i];
        }
        if (!id) { /* (pw-dump: every object, the devices' ALSA card numbers among them) */
            char *dump = malloc(1 << 20);
            snprintf(cmd, sizeof cmd, "%spw-dump 2>/dev/null", pwf.env);
            if (dump && pwf_sh(cmd, dump, 1 << 20) == 0) id = pwf_dump_device(dump, card);
            free(dump);
        }
        if (!id) id = pwf_device(st, product);
        if (!id) id = pwf_device(st, name);
        if (!pwf_held(card, -1)) return 0; /* (let go of meanwhile) */
    }
    if (!id) {
        if (note && n)
            snprintf(note, n, "PipeWire has card %d, but none of wpctl's devices is it (exit %d; it lists: %.240s)", card, r,
                     nd ? seen : (st[0] ? "no devices" : "nothing"));
        return -1;
    }
    for (int i = 0; i < pwf.n; i++)
        if (pwf.id[i] == id) { /* let go of already, and taken again (a hot-plug?): asked again, given back as before */
            snprintf(cmd, sizeof cmd, "%swpctl set-profile %d 0 2>&1", pwf.env, id);
            pwf_sh(cmd, out, sizeof out);
            for (int t = 0; t < 20 && pwf_held(card, -1); t++) usleep(100000);
            if (note && n) snprintf(note, n, "PipeWire had card %d again: asked again to let go", card);
            return pwf_held(card, -1) ? -1 : 1;
        }
    int prof = 1; /* (its profile now, to give back: pw-dump's "Profile" param, its index) */
    snprintf(cmd, sizeof cmd, "%spw-dump %d 2>/dev/null", pwf.env, id);
    if (pwf_sh(cmd, st, sizeof st) == 0) {
        const char *p = strstr(st, "\"Profile\"");
        const char *x = p ? strstr(p, "\"index\"") : NULL;
        if (x) prof = atoi(x + strcspn(x, "0123456789"));
    }
    if (prof == 0) prof = 1;
    if (pwf.state[0]) { /* written before it's turned off: given back even after a freeze */
        int fd = open(pwf.state, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd >= 0) {
            char line[48];
            int k = snprintf(line, sizeof line, "%d %d\n", id, prof);
            if (write(fd, line, (size_t)k) != k) {}
            fsync(fd);
            close(fd);
        }
    }
    if (pwf.n < PWF_MAX) {
        pwf.id[pwf.n] = id, pwf.prof[pwf.n] = prof;
        pwf_giver(pwf.n, id, prof);
        pwf.n++;
    }
    snprintf(cmd, sizeof cmd, "%swpctl set-profile %d 0 2>&1", pwf.env, id);
    r = pwf_sh(cmd, out, sizeof out);
    out[strcspn(out, "\n")] = 0;
    /* PipeWire closes it a moment later */
    for (int t = 0; t < 20 && pwf_held(card, -1); t++) usleep(100000);
    int still = pwf_held(card, -1);
    if (note && n)
        snprintf(note, n, "PipeWire had card %d: asked to let go (device %d, profile %d -> off%s%.120s)%s; given back when the app ends", card, id,
                 prof, r ? ": " : "", r ? out : "", still ? ", but it still has it" : "");
    return still ? -1 : 1;
}

/* every device let go of, given back (the app's end) */
static inline void pwf_give_back(void)
{
    for (int i = 0; i < pwf.n; i++)
        if (pwf.giver_fd[i] > 0) { /* its giver does it: its pipe closed, then waited for */
            close(pwf.giver_fd[i]);
            while (waitpid(pwf.giver[i], NULL, 0) < 0 && errno == EINTR) {}
            pwf.giver_fd[i] = 0, pwf.giver[i] = 0;
        }
    pwf.n = 0;
    pwf_give_back_file(); /* (anything left: a giver that couldn't be made) */
}
