/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BRICKIO_WAVREC_H
#define BRICKIO_WAVREC_H
/* What an app plays, recorded to the card: <dir>/<NAME>_nnn.wav, 16 bits stereo, from a bar line to the frame.
 *
 * The audio thread puts its frames in a ring (no locks, no waiting); a thread of the recorder's own writes them, and keeps
 * the file's lengths right as it goes, so one cut short by the battery still plays. No file is ever written over. One
 * recording at a time. From HI5.
 *
 * An app with lanes can have them recorded too: wr_tracks before wr_start, and wr_push_tracks for wr_push. Each is a mono
 * file beside the mix's (<NAME>_nnn_<TRACK>.wav), the same length, so they line up in a DAW. */
#include <stdint.h>

enum { WR_OFF, WR_ARMED, WR_ON, WR_ENDING };
int wr_state(void);
int wr_seconds(void);

/* bar: begin on the next multiple of it, in wr_push's pos (16 for a bar of steps); it waits for the music to play.
 * 0: at once. Gives 0 when it can't, and errno says why */
int wr_start(const char *dir, const char *name, double bar);
void wr_stop(void);
/* from the screen's thread, now and then. 1: one has just ended, and msg says what came of it */
int wr_poll(char *msg, int n);
void wr_close(void); /* at quit: ends one, and waits for its file */

/* from the audio thread: frames of the mix, the music's place after them, and how far it goes in a frame (0: stopped) */
void wr_push(const int16_t *pcm, int frames, int rate, double pos, double per_frame);

/* the tracks. Which ones the next recording has, by name (a file's: letters, digits, '-'); n 0: the mix alone, as it
 * starts. The names are copied */
#define WR_TRACKS 8
void wr_tracks(const char *const *name, int n);
/* from the audio thread: how many the one under way has, 0 when there is none (the lanes needn't be made then) */
int wr_track_count(void);
/* wr_push, with the lanes: float, full scale 1, `stride` to a frame, the first ones the tracks in their order (NULL, or
 * too few of them: silence) */
void wr_push_tracks(const int16_t *pcm, const float *trk, int stride, int frames, int rate, double pos, double per_frame);

#endif
