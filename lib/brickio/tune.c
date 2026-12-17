/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The audio mode (part of brickio): see tune.h */
#define _GNU_SOURCE
#include "tune.h"
#include "plat.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAXSAVED 256

static struct { char path[192]; char was[64]; } saved[MAXSAVED];
static int nsaved;
static char root[128], note[400];
static const char *netscript = PLAT_MUOS_NETSCRIPT; /* the firmware's Wi-Fi script (plat.h), chosen at tune_start */
static int wifi_stop;  /* the keeper may stop Wi-Fi, and starts it again at the end if it did */
static int wifi_later; /* ... only when the app asks (tune_wifi) */
static int keep_fd = -1;
static int wifi_off; /* the app's side: Wi-Fi off now (the keeper's doing), as far as the app has asked */
static pid_t keeper;

/* ---------------------------------------------------------------- files */
static void at(char *p, size_t n, const char *path) { snprintf(p, n, "%s%s", root, path); }

static int rd(const char *path, char *b, size_t n)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (!fgets(b, (int)n, f)) b[0] = 0;
    fclose(f);
    b[strcspn(b, "\r\n")] = 0;
    return 0;
}

static int wr(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY | O_TRUNC);
    if (fd < 0) return -1;
    size_t n = strlen(s);
    int ok = write(fd, s, n) == (ssize_t)n;
    return close(fd) == 0 && ok ? 0 : -1;
}

/* path set to val, what was there kept to be put back; 1 changed, 0 already so, -1 couldn't */
static int change(const char *path, const char *val)
{
    char was[64];
    if (rd(path, was, sizeof was) < 0) return -1;
    if (!strcmp(was, val)) return 0;
    if (nsaved == MAXSAVED || strlen(path) >= sizeof saved[0].path) return -1;
    if (wr(path, val) < 0) return -1;
    snprintf(saved[nsaved].path, sizeof saved[0].path, "%s", path);
    snprintf(saved[nsaved].was, sizeof saved[0].was, "%s", was);
    nsaved++;
    return 1;
}

static int each(const char *pattern, const char *val, int *seen)
{
    char p[192];
    at(p, sizeof p, pattern);
    glob_t g;
    int changed = 0;
    *seen = 0;
    if (glob(p, 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            int r = change(g.gl_pathv[i], val);
            if (r >= 0) (*seen)++;
            if (r > 0) changed++;
        }
        globfree(&g);
    }
    return changed;
}

/* ---------------------------------------------------------------- cores as lists ("0-1,3") */
static unsigned list_mask(const char *s)
{
    unsigned m = 0;
    while (*s) {
        char *e;
        long a = strtol(s, &e, 10), b = a;
        if (e == s) break;
        if (*e == '-') b = strtol(e + 1, &e, 10);
        for (long i = a; i <= b && i < 32; i++)
            if (i >= 0) m |= 1u << i;
        s = *e == ',' ? e + 1 : e;
        if (*e != ',') break;
    }
    return m;
}

static void mask_list(unsigned m, char *b, size_t n)
{
    b[0] = 0;
    for (int i = 0; i < 32; i++) {
        if (!(m >> i & 1)) continue;
        int j = i;
        while (j + 1 < 32 && (m >> (j + 1) & 1)) j++;
        size_t l = strlen(b);
        if (j == i) snprintf(b + l, n - l, "%s%d", l ? "," : "", i);
        else snprintf(b + l, n - l, "%s%d-%d", l ? "," : "", i, j);
        i = j;
    }
}

static int is_usb(const char *name)
{
    char s[64];
    size_t i = 0;
    for (; name[i] && i < sizeof s - 1; i++) s[i] = (char)(name[i] | 0x20);
    s[i] = 0;
    return strstr(s, "usb") || strstr(s, "hci") || strstr(s, "udc");
}

/* the interrupts off keep_off, but USB's (rtsys.h places the interface's controller) */
static void irqs(const TuneConfig *c, int *moved)
{
    char p[192], line[512];
    at(p, sizeof p, "/proc/interrupts");
    FILE *f = fopen(p, "r");
    if (!f) return;
    int ncpu = 0;
    if (fgets(line, sizeof line, f))
        for (char *t = strtok(line, " \t\n"); t; t = strtok(NULL, " \t\n")) ncpu += !strncmp(t, "CPU", 3);
    if (ncpu <= 0 || ncpu > 32) ncpu = 4;
    unsigned all = ncpu == 32 ? ~0u : (1u << ncpu) - 1;
    unsigned off = c->keep_off & all;
    unsigned rest = all & ~off;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ') s++;
        char *e;
        long irq = strtol(s, &e, 10);
        if (e == s || *e != ':') continue; /* IPI, ERR and the like */
        line[strcspn(line, "\n")] = 0;
        char *name = strrchr(line, ' ');
        name = name ? name + 1 : line;
        char ap[192], cur[64], want[64];
        snprintf(p, sizeof p, "/proc/irq/%ld/smp_affinity_list", irq);
        at(ap, sizeof ap, p);
        if (rd(ap, cur, sizeof cur) < 0) continue;
        unsigned m = list_mask(cur) & all;
        if (is_usb(name)) continue;
        if (rest && (m & off)) {
            mask_list((m & rest) ? (m & rest) : rest, want, sizeof want);
            *moved += change(ap, want) > 0; /* the per-core timers refuse: left */
        }
    }
    fclose(f);
    if (rest) { /* interrupts set up from now on */
        char hex[16];
        snprintf(hex, sizeof hex, "%x", rest);
        at(p, sizeof p, "/proc/irq/default_smp_affinity");
        change(p, hex);
    }
}

static int wifi_up(void)
{
    char p[192];
    at(p, sizeof p, "/sys/class/net/wlan*/operstate");
    glob_t g;
    int up = 0;
    if (glob(p, 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc && !up; i++) {
            char s[16];
            up = rd(g.gl_pathv[i], s, sizeof s) == 0 && (!strcmp(s, "up") || !strcmp(s, "dormant"));
        }
        globfree(&g);
    }
    return up;
}

/* the firmware's Wi-Fi script (MustardOS's network script, or the stock /etc/wifi/wifi_init.sh on NextUI), waited for */
static void net(const char *what)
{
    char p[192];
    at(p, sizeof p, netscript);
    pid_t k = fork();
    if (k == 0) {
        execl("/bin/sh", "sh", p, what, (char *)NULL);
        _exit(127);
    }
    if (k > 0)
        while (waitpid(k, NULL, 0) < 0 && errno == EINTR) {}
}

/* ---------------------------------------------------------------- the keeper */
static void put_back(void)
{
    for (int i = nsaved - 1; i >= 0; i--) wr(saved[i].path, saved[i].was);
    nsaved = 0;
}

/* (the keeper) one more file to put back, told by the app (tune_remember): the first value seen for a path
 * is the one there before the app */
static void remember(const char *path, const char *was)
{
    for (int i = 0; i < nsaved; i++)
        if (!strcmp(saved[i].path, path)) return;
    if (nsaved == MAXSAVED || strlen(path) >= sizeof saved[0].path) return;
    snprintf(saved[nsaved].path, sizeof saved[0].path, "%.191s", path);
    snprintf(saved[nsaved].was, sizeof saved[0].was, "%.63s", was);
    nsaved++;
}

static void keep(int fd)
{
    prctl(PR_SET_NAME, "brickio-tune", 0, 0, 0);
    /* the app's terminal and its group's signals are the app's: the keeper outlives them */
    signal(SIGHUP, SIG_IGN), signal(SIGINT, SIG_IGN), signal(SIGTERM, SIG_IGN);
    signal(SIGQUIT, SIG_IGN), signal(SIGPIPE, SIG_IGN);
    long maxfd = sysconf(_SC_OPEN_MAX);
    for (int i = 3; i < (maxfd > 0 && maxfd < 4096 ? maxfd : 4096); i++)
        if (i != fd) close(i);
    int off = 0; /* Wi-Fi stopped by the keeper, now */
    if (wifi_stop && !wifi_later) net("stop"), off = 1;
    char b[256], rec[260];
    int rn = -1; /* in a record (tune_remember's "S<path>\t<was>\n"): its length so far */
    for (;;) {
        ssize_t r = read(fd, b, sizeof b);
        if (r == 0 || (r < 0 && errno != EINTR)) break; /* the app has gone, or tune_stop */
        for (ssize_t i = 0; i < r; i++) {
            if (rn >= 0) {
                if (b[i] != '\n') { if (rn < (int)sizeof rec - 1) rec[rn++] = b[i]; continue; }
                rec[rn] = 0, rn = -1;
                char *tab = strchr(rec, '\t');
                if (tab) *tab = 0, remember(rec, tab + 1);
                continue;
            }
            if (b[i] == 'S') rn = 0;
            /* the app's tune_wifi: w off, W on */
            if (b[i] == 'w' && wifi_stop && !off) net("stop"), off = 1;
            if (b[i] == 'W' && off) net("start"), off = 0;
        }
    }
    put_back();
    /* Wi-Fi takes seconds to connect: started on its own, so the app's quit doesn't wait for it */
    if (off && fork() == 0) {
        setsid();
        net("start");
    }
    _exit(0);
}

/* ---------------------------------------------------------------- the app's side */
int tune_start(const TuneConfig *c)
{
    if (keeper > 0) return -1;
    snprintf(root, sizeof root, "%s", c->root ? c->root : "");
    if (!*root && geteuid() != 0) {
        snprintf(note, sizeof note, "off: not root");
        return -1;
    }
    nsaved = 0, wifi_stop = 0, wifi_later = c->wifi_later;
    Plat plat = plat_at(root);
    netscript = plat_netscript(plat);
    int pol;
    int gov = each("/sys/devices/system/cpu/cpufreq/policy*/scaling_governor", "performance", &pol);
    if (!pol) gov = each("/sys/devices/system/cpu/cpu*/cpufreq/scaling_governor", "performance", &pol);
    int moved = 0;
    irqs(c, &moved);
    char p[192];
    struct stat st;
    at(p, sizeof p, netscript);
    const char *wifi = "Wi-Fi kept (the app asked)";
    if (!c->keep_wifi) {
        if (!wifi_up()) wifi = "Wi-Fi was off";
        else if (stat(p, &st) != 0) wifi = plat == PLAT_MUSTARDOS ? "Wi-Fi left on (no MustardOS network script)" : "Wi-Fi left on (no /etc/wifi/wifi_init.sh)";
        else wifi_stop = 1, wifi = wifi_later ? "Wi-Fi off once the app's done with the network" : "Wi-Fi off until the app ends";
    }
    int pfd[2];
    if (pipe(pfd) < 0) {
        put_back();
        snprintf(note, sizeof note, "off: no pipe");
        return -1;
    }
    fflush(NULL);
    pid_t k = fork();
    if (k < 0) {
        close(pfd[0]), close(pfd[1]);
        put_back();
        snprintf(note, sizeof note, "off: no keeper");
        return -1;
    }
    if (k == 0) {
        close(pfd[1]);
        keep(pfd[0]);
    }
    close(pfd[0]);
    fcntl(pfd[1], F_SETFD, FD_CLOEXEC); /* a program the app runs later doesn't hold the keeper up */
    keep_fd = pfd[1], keeper = k;
    wifi_off = wifi_stop && !wifi_later;
    char govs[160];
    if (!pol) snprintf(govs, sizeof govs, "no cpufreq");
    else if (gov) snprintf(govs, sizeof govs, "governor performance (was %s) on %d of %d", saved[0].was, gov, pol);
    else snprintf(govs, sizeof govs, "governor already performance");
    snprintf(note, sizeof note, "%s, %d interrupt%s moved off the audio cores, %s; all put back when the app ends",
             govs, moved, moved == 1 ? "" : "s", wifi);
    return 0;
}

void tune_stop(void)
{
    if (keeper <= 0) return;
    close(keep_fd);
    while (waitpid(keeper, NULL, 0) < 0 && errno == EINTR) {}
    keep_fd = -1, keeper = 0, nsaved = 0, wifi_off = 0;
}

int tune_on(void) { return keeper > 0; }

void tune_wifi(int on)
{
    if (keeper <= 0 || !wifi_stop) return;
    char c = on ? 'W' : 'w';
    wifi_off = !on;
    if (write(keep_fd, &c, 1) != 1) {}
}
const char *tune_note(void) { return note; }

void tune_remember(const char *path, const char *was)
{
    if (keeper <= 0 || !path || !was || strchr(path, '\n') || strchr(was, '\n') || strchr(path, '\t')) return;
    char rec[300];
    int n = snprintf(rec, sizeof rec, "S%s\t%s\n", path, was);
    if (n > 0 && n < (int)sizeof rec && write(keep_fd, rec, (size_t)n) != n) {} /* (one write under PIPE_BUF: whole) */
}

int tune_wifi_state(void) { return keeper > 0 && wifi_stop ? !wifi_off : -1; }
