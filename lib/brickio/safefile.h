/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A file saved whole or not at all (part of brickio), header only.
 *
 * The new contents go to <path>.tmp, every write is checked, and only a complete file takes the old one's place:
 * a full or failing SD card costs the change, never the settings that were there.
 *
 *   SafeFile s;
 *   FILE *f = safe_open(&s, path);       // NULL: errno says why
 *   if (f) fprintf(f, ...);
 *   if (!safe_close(&s, 0)) ...          // 0: not saved, the old file is as it was; errno says why
 *
 * flush 1 also waits until the card has it, so a power cut leaves the old file or the new one: for a song. It can
 * take a card a long time, so never on a thread that plays, or that reads MIDI while something plays. With flush 0
 * a power cut in the seconds after a save can still lose the file. */
#ifndef BRICKIO_SAFEFILE_H
#define BRICKIO_SAFEFILE_H

#include <errno.h>
#include <stdio.h>
#include <unistd.h>

typedef struct {
    FILE *f;
    const char *path; /* the caller's: it must last until safe_close */
    char tmp[4200];
} SafeFile;

static inline FILE *safe_open(SafeFile *s, const char *path)
{
    s->f = NULL, s->path = path;
    int n = snprintf(s->tmp, sizeof s->tmp, "%s.tmp", path);
    if (n < 0 || (size_t)n >= sizeof s->tmp) return errno = ENAMETOOLONG, (FILE *)NULL;
    return s->f = fopen(s->tmp, "wb");
}

static inline int safe_close(SafeFile *s, int flush)
{
    if (!s->f) return 0; /* safe_open's errno still says why */
    int e = 0;
    errno = 0;
    if (fflush(s->f) != 0 || ferror(s->f)) e = errno ? errno : EIO;
    if (!e && flush && fsync(fileno(s->f)) != 0) e = errno;
    if (fclose(s->f) != 0 && !e) e = errno ? errno : EIO;
    s->f = NULL;
    if (!e && rename(s->tmp, s->path) != 0) e = errno;
    if (e) unlink(s->tmp), errno = e;
    return !e;
}

#endif
