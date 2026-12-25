/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The audio pop-up (part of brickio): the sound settings every app shares, the same in every app, over
 * whatever page is showing. Opened by holding MENU (a tap still quits, as before); B or MENU closes it.
 *
 * The rows, named as HI5's AUDIO pop-up names them:
 *   OUTPUT / INPUT      the device: AUTO (a USB interface first) or one by name; kept in audio.txt
 *   OUT CH / IN CH      the pair of a multichannel interface (shown when it has more than two)
 *   CLOCK               the interface's clock source, where it has more than one (the MCHStreamer: its own, or
 *                       its ADAT input's), kept for it; shown NOT LOCKED when the source has no signal (0.7.2)
 *   BUFFER              AUTO or 32 .. 2048 frames: the latency, kept for each interface
 *   the app's own rows  under its own heading, or a thin line when that is only its name (RadioScan: its live input's
 *                       hum filter, gate ...); a fold row (a one-press preset such as MULTICHANNEL: OFF / STEMS / MIX
 *                       ONLY) hides the detail rows under it until A opens them (0.7.3)
 *   MORE                A: a page of the rows set once and left (B: back):
 *   LATENCY             A: the round trip measured, with a cable from the output to the input
 *   AUDIO MODE          the processor at full speed, interrupts off the audio cores (tune.h): off now, on from
 *                       the next start
 *   DRIVER              the newer USB audio driver or the kernel's own (kdrv.h), from the next start
 *   WI-FI               on / off, where the audio mode may turn it off (not an app that keeps it)
 * and below them how it runs, in one line; on MORE's page in full: the path, the hardware's format and period, the
 * latency (estimated or measured), dropouts, underruns, real-time priority. The first page is kept to what fits without
 * scrolling: a new row of brickio's goes there only if it's changed while playing.
 *
 * Nothing of the app's drawing: it gives two functions (fill a rectangle, draw a line of text in its own font)
 * and its colours, and the pop-up lays itself out in the area it's given. Nothing of its input either: the app
 * passes its buttons as UAP_* while the pop-up is open, and MENU's presses and releases always.
 * Main thread only. */
#pragma once

/* the buttons the pop-up uses */
enum { UAP_UP, UAP_DOWN, UAP_LEFT, UAP_RIGHT, UAP_A, UAP_B, UAP_X, UAP_Y, UAP_L1, UAP_R1, UAP_MENU };

/* how the app draws: rgb as 0xRRGGBB */
typedef struct {
    void (*fill)(int x, int y, int w, int h, unsigned rgb, void *ud);
    void (*text)(int x, int y, const char *s, unsigned rgb, void *ud);
    int cw, lh;  /* a character's width and a row's height, in pixels (the font's line and a little air) */
    unsigned shade;  /* drawn over the whole area behind the box (0: nothing; the page stays as it is) */
    unsigned box, frame, title, fg, dim, sel, accent, warn;
    void *ud;
} UapDraw;

/* a row of the app's own, after brickio's */
typedef struct {
    const char *label;
    void (*value)(char *buf, int n, void *ud);
    void (*adjust)(int dir, void *ud); /* left / right (A, when there's no press) */
    void (*press)(void *ud);           /* A, or NULL */
    void *ud;
    unsigned flags;                    /* UAP_ROW_*, 0 for a plain row (left out of an initialiser: 0) */
} UapRow;
/* Folding, to keep the pop-up short (0.7.3). A UAP_ROW_FOLD row heads the UAP_ROW_DETAIL rows right after it:
 * they're hidden until A on the fold row opens them, and A again folds them away. Its left / right are still the
 * app's (a preset, below), its press isn't used, and its value gets "(A: show 6)" or "(A: hide)" after it. A
 * detail row with no fold row above it is always shown. Folded, each time the rows are set (a new pointer) */
#define UAP_ROW_FOLD 1u
#define UAP_ROW_DETAIL 2u
#define UAP_ROW_GAP 4u /* a thin line above the row, to group the app's rows */

/* A one-press preset for a fold row: left / right step through the presets, each applied at once (apply sets the
 * app's detail rows); which says which preset the detail rows match now, -1 for none (shown as CUSTOM, and the
 * next step goes to the first preset, or the last going left). Pass the UapPresets as the row's ud:
 *   static const UapPreset mc_list[] = {{"OFF", mc_off}, {"STEMS", mc_stems}, {"MIX ONLY", mc_mix}};
 *   static const UapPresets mc = {mc_list, 3, mc_which, NULL};
 *   {"MULTICHANNEL", uap_preset_value, uap_preset_adjust, NULL, (void *)&mc, UAP_ROW_FOLD}, then the detail rows
 * An app that adds to the value (an interface without the channels) calls uap_preset_value from its own. */
typedef struct {
    const char *name;
    void (*apply)(void *ud);
} UapPreset;
typedef struct {
    const UapPreset *list;
    int n;
    int (*which)(void *ud); /* the preset matched now, or -1 */
    void *ud;               /* passed to apply and which */
} UapPresets;
void uap_preset_value(char *buf, int n, void *presets); /* the preset's name, or CUSTOM */
void uap_preset_adjust(int dir, void *presets);         /* the next (dir > 0) or previous preset, applied */
/* the app's rows (kept by pointer: static storage), under heading; n 0: none. The same pointer again keeps
 * which folds are open */
void uap_set_rows(const char *heading, const UapRow *rows, int n);
/* the app's name, in the title ("AUDIO  -  Columbia Street") */
void uap_set_title(const char *app_name);

/* MENU: hold it UAP_HOLD_MS to open the pop-up; a tap is the app's (quit), on release */
#define UAP_HOLD_MS 500
enum { UAP_MENU_NONE, UAP_MENU_QUIT, UAP_MENU_OPEN };
int uap_menu_press(unsigned now_ms);   /* MENU went down (while open: closes it) */
int uap_menu_release(unsigned now_ms); /* MENU let go: UAP_MENU_QUIT for a tap with nothing else pressed */
int uap_menu_tick(unsigned now_ms);    /* each frame: UAP_MENU_OPEN once, when MENU has been held long enough */
void uap_menu_combo(void);             /* another button while MENU is held: the app's MENU combo, not a tap
                                        * or a hold */
int uap_menu_held(void);               /* MENU is down (for an app's own MENU + button combos) */

int uap_is_open(void);
void uap_open(int on);
void uap_toggle(void); /* an app's own combo as well (HI5: R2 + SELECT): opens it, or closes it */
/* while open: every button is the pop-up's (1). Up / down a row, left / right (or Y / X) changes it, A presses
 * it; B or MENU closes it (B on MORE's page: back) */
int uap_button(int b);
/* the box, centred in the area (x, y, w, h) */
void uap_draw(const UapDraw *d, int x, int y, int w, int h);
/* the footer's hint for the app's own help text: "hold MENU: audio" */
#define UAP_HINT "hold MENU: audio"
