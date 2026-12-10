/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Sample files (part of brickio): how the TrimUI apps name, file and list the samples they record and load, the same
 * in every app, so a take saved in one app reads the same in another (docs/samples.md).
 *
 *   names    A-Z, 0-9 and '-' (namepop's np_fit): FLIP, TAKE-142233, SAMPLES2
 *   files    <NAME><tail>: the name, then what the app keeps after it, from the first '_' (FLIP_2BAR.wav,
 *            AB_t1.wav, AB_mix.wav) or just the extension (FLIP.wav)
 *   folders  one deep under the app's samples folder (Columbia Street's breaks/, Conduit's recordings/), named like
 *            names; + NEW starts at SAMPLES1, SAMPLES2 ... A folder may hold a mark file so it is listed while empty
 *   taken    a name taken there becomes NAME-2, NAME-3 ... (sfs_free_name), and a move never overwrites
 *
 * With namepop: sfs_pick_scan lists a root's folders, sfs_pick_open opens the pop-up on them and sfs_pick_result
 * gives the name and the folder's path (making a new one) after NP_SAVED.
 *
 * Main thread (or a loader thread) only: it touches files, never the audio. */
#pragma once
#include <time.h>

#include "namepop.h"

#define SFS_PATH 1024
#define SFS_REL 128 /* "FOLDER/NAME_tail.wav" */

/* "FLIP_2BAR.wav" -> "FLIP" and "_2BAR.wav"; "AB.wav" -> "AB" and ".wav"; a path's folders are left out */
void sfs_split(const char *file, char *name, int n, char *tail, int tn);

/* the folders in root that a name could be (np_fit leaves them as they are), sorted; how many (at most max) */
int sfs_folders(const char *root, char (*out)[NP_NAME_MAX + 1], int max);

/* the first <prefix>1, <prefix>2 ... that is not in root */
void sfs_fresh_folder(const char *root, const char *prefix, char *out, int n);

/* root/folder made, and root first; mark (a file name, NULL: none) written in it with mark_text, so the folder is
 * listed while empty. 0, or the errno (EINVAL: folder isn't a name) */
int sfs_make_folder(const char *root, const char *folder, const char *mark, const char *mark_text);

/* name, or name-2, name-3 ... such that dir/<it><tail> is free for every tail given (a mix and its tracks move
 * together). 0, or -1 when none to 999 is */
int sfs_free_name(const char *dir, const char *name, const char *const *tails, int ntails, char *out, int n);

/* the file (or folder) from renamed dir/<name><tail>, never over another; to (may be NULL) the new path. 0, or the
 * errno (EEXIST: taken, EINVAL: name isn't one) */
int sfs_move(const char *from, const char *dir, const char *name, const char *tail, char *to, int tn);

/* the .wav files in root and in its folders one deep (rel: "FOLDER/NAME_t1.wav"), dot files left out */
typedef struct {
    char rel[SFS_REL];
    time_t mtime;
    long long size;
} SfsEntry;
enum { SFS_BY_NAME, SFS_NEWEST };
int sfs_list_wavs(const char *root, SfsEntry *out, int max, int order);

/* <prefix>-hhmmss of t (local time), the name a take starts from: TAKE-142233 */
void sfs_stamp_name(char *out, int n, const char *prefix, time_t t);

/* the pop-up's folders for a root */
typedef struct {
    char root[SFS_PATH];
    int with_root; /* the first folder offered is root itself (under root_label) */
    char names[NP_FOLDERS_MAX][NP_NAME_MAX + 1];
    const char *ptr[NP_FOLDERS_MAX];
    int n;
    char fresh[NP_NAME_MAX + 1]; /* + NEW's name to start from */
} SfsPick;
/* root's folders (root_label: root itself first, under that label; NULL: only its folders); new_prefix: + NEW's
 * (SAMPLES); how many */
int sfs_pick_scan(SfsPick *p, const char *root, const char *root_label, const char *new_prefix);
/* the index of folder among them (NULL or "": root itself when offered), or -1 */
int sfs_pick_find(const SfsPick *p, const char *folder);
/* namepop opened on them: folder the index chosen at first (-1: the first; p->n: + NEW) */
void sfs_pick_open(const SfsPick *p, const char *title, const char *name, int folder);
/* after NP_SAVED: the name, the folder's path (dir), its name ("" for root itself), a new one made (with mark, as
 * sfs_make_folder). 0, or the errno */
int sfs_pick_result(const SfsPick *p, char *name, int nn, char *dir, int dn, char *folder, int fn, const char *mark,
                    const char *mark_text);
