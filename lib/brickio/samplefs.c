/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Sample files: see samplefs.h */
#include "samplefs.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static int is_name(const char *s)
{
    char t[NP_NAME_MAX + 1];
    if (!s || !*s || strlen(s) > NP_NAME_MAX) return 0;
    np_fit(t, sizeof t, s, NP_NAME_MAX);
    return !strcmp(t, s);
}

static int is_dir(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static int exists(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0;
}

void sfs_split(const char *file, char *name, int n, char *tail, int tn)
{
    const char *b = file ? strrchr(file, '/') : NULL;
    b = b ? b + 1 : file ? file : "";
    size_t k = strcspn(b, "_");
    if (!b[k]) { /* no '_': the name up to the extension */
        const char *dot = strrchr(b, '.');
        k = dot && dot != b ? (size_t)(dot - b) : strlen(b);
    }
    if (name && n > 0) snprintf(name, (size_t)n, "%.*s", (int)k, b);
    if (tail && tn > 0) snprintf(tail, (size_t)tn, "%s", b + k);
}

static int cmp_name(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

int sfs_folders(const char *root, char (*out)[NP_NAME_MAX + 1], int max)
{
    DIR *d = root ? opendir(root) : NULL;
    int n = 0;
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < max) {
        char p[SFS_PATH + NP_NAME_MAX + 2];
        if (e->d_name[0] == '.' || !is_name(e->d_name)) continue;
        snprintf(p, sizeof p, "%s/%s", root, e->d_name);
        if (!is_dir(p)) continue;
        snprintf(out[n++], NP_NAME_MAX + 1, "%.*s", NP_NAME_MAX, e->d_name);
    }
    closedir(d);
    qsort(out, (size_t)n, sizeof *out, cmp_name);
    return n;
}

void sfs_fresh_folder(const char *root, const char *prefix, char *out, int n)
{
    char pre[NP_NAME_MAX + 1];
    np_fit(pre, sizeof pre, prefix && *prefix ? prefix : "SAMPLES", NP_NAME_MAX - 3);
    for (int k = 1; k < 1000; k++) {
        char p[SFS_PATH + NP_NAME_MAX + 2];
        snprintf(out, (size_t)n, "%s%d", pre, k);
        snprintf(p, sizeof p, "%s/%s", root ? root : ".", out);
        if (!exists(p)) return;
    }
}

int sfs_make_folder(const char *root, const char *folder, const char *mark, const char *mark_text)
{
    char p[SFS_PATH + NP_NAME_MAX + 2];
    if (!root || !*root || !is_name(folder)) return EINVAL;
    if (mkdir(root, 0755) != 0 && errno != EEXIST) return errno;
    snprintf(p, sizeof p, "%s/%s", root, folder);
    if (mkdir(p, 0755) != 0 && errno != EEXIST) return errno;
    if (!is_dir(p)) return ENOTDIR;
    if (mark && *mark) {
        char m[sizeof p + 64];
        snprintf(m, sizeof m, "%s/%s", p, mark);
        if (!exists(m)) {
            FILE *f = fopen(m, "w");
            if (!f) return errno;
            if (mark_text) fputs(mark_text, f);
            fclose(f);
        }
    }
    return 0;
}

int sfs_free_name(const char *dir, const char *name, const char *const *tails, int ntails, char *out, int n)
{
    char base[NP_NAME_MAX + 1];
    np_fit(base, sizeof base, name, NP_NAME_MAX - 4); /* room for -999 */
    if (!*base) snprintf(base, sizeof base, "SAMPLE");
    for (int i = 1; i < 1000; i++) {
        if (i == 1) snprintf(out, (size_t)n, "%s", base);
        else snprintf(out, (size_t)n, "%s-%d", base, i);
        int free_ = 1;
        for (int j = 0; j < ntails && free_; j++) {
            char p[SFS_PATH + SFS_REL];
            snprintf(p, sizeof p, "%s/%s%s", dir, out, tails[j] ? tails[j] : "");
            if (exists(p)) free_ = 0;
        }
        if (free_) return 0;
    }
    return -1;
}

int sfs_move(const char *from, const char *dir, const char *name, const char *tail, char *to, int tn)
{
    char dest[SFS_PATH + SFS_REL];
    if (!from || !dir || !is_name(name) || (tail && strchr(tail, '/'))) return EINVAL;
    snprintf(dest, sizeof dest, "%s/%s%s", dir, name, tail ? tail : "");
    if (to && tn > 0) snprintf(to, (size_t)tn, "%s", dest);
    if (!strcmp(dest, from)) return 0;
    /* a case-only change on FAT is the same file: let it through */
    if (exists(dest) && strcasecmp(dest, from)) return EEXIST;
    if (rename(from, dest) != 0) return errno;
    return 0;
}

static int is_wav(const char *s)
{
    size_t l = strlen(s);
    return s[0] != '.' && l > 4 && !strcasecmp(s + l - 4, ".wav");
}

static int scan(const char *root, const char *sub, SfsEntry *out, int n, int max)
{
    char dp[SFS_PATH + NP_NAME_MAX + 2];
    if (*sub) snprintf(dp, sizeof dp, "%s/%s", root, sub);
    else snprintf(dp, sizeof dp, "%s", root);
    DIR *d = opendir(dp);
    if (!d) return n;
    struct dirent *e;
    while ((e = readdir(d)) && n < max) {
        char p[sizeof dp + 256];
        struct stat st;
        if (e->d_name[0] == '.' || strlen(e->d_name) + strlen(sub) + 2 > SFS_REL) continue;
        snprintf(p, sizeof p, "%s/%s", dp, e->d_name);
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (!*sub && strlen(e->d_name) <= NP_NAME_MAX) n = scan(root, e->d_name, out, n, max);
            continue;
        }
        if (!is_wav(e->d_name)) continue;
        snprintf(out[n].rel, SFS_REL, "%.*s%s%.*s", NP_NAME_MAX, sub, *sub ? "/" : "", SFS_REL - NP_NAME_MAX - 2, e->d_name);
        out[n].mtime = st.st_mtime;
        out[n].size = (long long)st.st_size;
        n++;
    }
    closedir(d);
    return n;
}

static int by_name(const void *a, const void *b)
{
    const SfsEntry *x = a, *y = b;
    int fx = strchr(x->rel, '/') != NULL, fy = strchr(y->rel, '/') != NULL;
    if (fx != fy) return fx - fy; /* root's own first, then the folders' */
    return strcasecmp(x->rel, y->rel);
}

static int newest(const void *a, const void *b)
{
    const SfsEntry *x = a, *y = b;
    if (x->mtime != y->mtime) return x->mtime < y->mtime ? 1 : -1;
    return strcasecmp(x->rel, y->rel);
}

int sfs_list_wavs(const char *root, SfsEntry *out, int max, int order)
{
    if (!root || !out || max <= 0) return 0;
    int n = scan(root, "", out, 0, max);
    qsort(out, (size_t)n, sizeof *out, order == SFS_NEWEST ? newest : by_name);
    return n;
}

void sfs_stamp_name(char *out, int n, const char *prefix, time_t t)
{
    struct tm tm;
    char pre[NP_NAME_MAX + 1];
    np_fit(pre, sizeof pre, prefix && *prefix ? prefix : "TAKE", NP_NAME_MAX - 7);
    localtime_r(&t, &tm);
    snprintf(out, (size_t)n, "%s-%02d%02d%02d", pre, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

/* ---------------------------------------------------------------- with the name pop-up */
int sfs_pick_scan(SfsPick *p, const char *root, const char *root_label, const char *new_prefix)
{
    memset(p, 0, sizeof *p);
    snprintf(p->root, sizeof p->root, "%s", root ? root : ".");
    if (root_label) {
        p->with_root = 1;
        np_fit(p->names[0], sizeof p->names[0], root_label, NP_NAME_MAX);
        p->n = 1;
    }
    p->n += sfs_folders(p->root, p->names + p->n, NP_FOLDERS_MAX - p->n);
    for (int i = 0; i < p->n; i++) p->ptr[i] = p->names[i];
    sfs_fresh_folder(p->root, new_prefix, p->fresh, sizeof p->fresh);
    return p->n;
}

int sfs_pick_find(const SfsPick *p, const char *folder)
{
    if (!folder || !*folder) return p->with_root ? 0 : -1;
    for (int i = p->with_root; i < p->n; i++)
        if (!strcmp(p->names[i], folder)) return i;
    return -1;
}

void sfs_pick_open(const SfsPick *p, const char *title, const char *name, int folder)
{
    NpOpen o = {title, name, p->ptr, p->n, folder, 1, p->fresh};
    np_open(&o);
}

int sfs_pick_result(const SfsPick *p, char *name, int nn, char *dir, int dn, char *folder, int fn, const char *mark,
                    const char *mark_text)
{
    char nf[NP_NAME_MAX + 1], sub[NP_NAME_MAX + 1] = "";
    int fo = -2;
    np_result(name, nn, &fo, nf, sizeof nf);
    if (fo == -1) { /* + NEW */
        int r = sfs_make_folder(p->root, nf, mark, mark_text);
        if (r) return r;
        snprintf(sub, sizeof sub, "%s", nf);
    }
    else if (fo >= 0 && fo < p->n && !(p->with_root && fo == 0))
        snprintf(sub, sizeof sub, "%s", p->names[fo]);
    if (folder && fn > 0) snprintf(folder, (size_t)fn, "%s", sub);
    if (dir && dn > 0) {
        if (*sub) snprintf(dir, (size_t)dn, "%s/%s", p->root, sub);
        else snprintf(dir, (size_t)dn, "%s", p->root);
    }
    return 0;
}
