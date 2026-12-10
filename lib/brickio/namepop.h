/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The name pop-up (part of brickio): name a sample and choose the folder it goes in, with the d-pad and the face
 * buttons, the same in every app (Columbia Street's recordings, Conduit's takes ...).
 *
 *   NAME     A: the keyboard. The name is a file name's: A-Z, 0-9 and '-', up to NP_NAME_MAX
 *   FOLDER   left / right: the folders the app offers, then + NEW FOLDER (when it allows one), which A names on
 *            the same keyboard
 *   SAVE     A: done (np_button answers NP_SAVED; read the choice with np_result)
 *   CANCEL   A, or B anywhere outside the keyboard: nothing changes (NP_CANCELLED)
 *
 * The keyboard: the d-pad moves over the keys, A types the key (DEL: one back, OK: done), B one back (on an empty
 * name: done), X a space as '-', Y one back, START done. L1 / R1 move the cursor along the name.
 *
 * Nothing of the app's drawing or input, as uapanel: it draws through a UapDraw (the app's font and colours) in the
 * area it's given, and takes NP_* buttons while it is open. No files either: the app does the renaming and moving
 * with what np_result gives it. Main thread only. */
#pragma once
#include "uapanel.h" /* UapDraw */

#define NP_NAME_MAX 24    /* characters of a name (and of a new folder's) */
#define NP_FOLDERS_MAX 64 /* folders offered */

enum { NP_UP, NP_DOWN, NP_LEFT, NP_RIGHT, NP_A, NP_B, NP_X, NP_Y, NP_L1, NP_R1, NP_START, NP_SELECT };
enum { NP_NONE, NP_OPEN, NP_SAVED, NP_CANCELLED }; /* np_button's answer */

typedef struct {
    const char *title;            /* "NAME REC1", "SAVE TAKE" ... */
    const char *name;             /* the name to start from (made fit: upper case, the characters allowed) */
    const char *const *folders;   /* the folders it can go in (copied); NULL / 0: no FOLDER row */
    int nfolders;
    int folder;                   /* the one chosen at first (its index; nfolders: + NEW FOLDER), -1: the first */
    int allow_new;                /* + NEW FOLDER after them */
    const char *new_name;         /* a new folder's name to start from ("SAMPLES3") */
} NpOpen;

void np_open(const NpOpen *o);
int np_is_open(void);
void np_close(void);              /* (cancelled) */
int np_button(int b);             /* NP_NONE (not open), NP_OPEN (taken), NP_SAVED or NP_CANCELLED (it closed) */
void np_draw(const UapDraw *d, int x, int y, int w, int h);
/* the choice, after NP_SAVED: the name; the folder's index, or -1 for a new one named new_folder */
void np_result(char *name, int n, int *folder, char *new_folder, int nf);

/* a name made fit for a file: upper case, A-Z 0-9 '-' (a space or '_' as '-'), no '-' first or last, at most max
 * characters; "" when nothing is left */
void np_fit(char *out, int n, const char *in, int max);
