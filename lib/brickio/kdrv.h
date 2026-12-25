/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The newer USB audio driver, for the app (part of brickio): kmod/snd-usb-audio-bk, Linux 5.15's USB
 * audio driver built for the Brick's 4.9 kernel, loaded beside the driver built into it, and every
 * USB audio interface moved over to it. What kmod/snd-usb-audio-bk/bk-usb-audio.sh does (load, take),
 * done by the app, through the same files:
 *
 *   - kd_load: the module from a file shipped with the app (finit_module). Loaded already (another
 *     app, an earlier start): left as it is. The kernel refuses it on any other kernel than TrimUI's
 *     4.9.191: then nothing changes, and the app goes on with the built-in driver
 *   - kd_take: each interface the built-in driver has, unbound from it and bound to the new one
 *     (/sys/bus/usb/drivers/<driver>/unbind, bind). Its card goes and comes back, under the same
 *     name ("USB-Audio" in /proc/asound/cards), so call it before the audio opens (usbaudio does, in
 *     ua_pin, before SDL_Init), and after a hot-plug (the built-in driver is first on the bus, so it
 *     takes a device plugged in later)
 *
 * The module stays loaded when the app ends (harmless: a restart unloads it). Root is needed.
 *
 * The safety net, as it's on by default: kd_guard, before loading, writes driver.run in the working
 * folder, and kd_guard_clear (the app ending cleanly: ua_stop) removes it. Found at the next start, the
 * run with the newer driver didn't end cleanly (the app crashed or was killed, or the Brick froze and
 * was restarted: driver.run's boot id says which), so driver-off.txt is written, saying so, and the
 * built-in driver is used from then on, until driver-off.txt is deleted or the app is told to
 * (<APP>_DRIVER=bk) */
#pragma once

/* the module file (NULL: snd-usb-audio-bk.ko in the working folder); 0 loaded (or already), -1 not */
int kd_load(const char *ko);
/* interfaces moved to the new driver (0: none to move), -1 if it isn't loaded */
int kd_take(void);
/* which devices kd_take moves (new in 0.7): want_new(key) says, for a device's "vvvv:pppp" (USB vendor and
 * product), 1 to the newer driver, 0 left on the built-in one. NULL: every device (as before) */
void kd_filter(int (*want_new)(const char *key));
int kd_loaded(void);
/* the other way (the probe, comparing the two): every interface on the new driver back to the built-in one;
 * the number moved, -1 if the new one isn't loaded. New in 0.7 */
int kd_give_back(void);
/* the last thing done or refused, one line, for the log */
const char *kd_note(void);
/* 1: go ahead (driver.run written), 0: the built-in driver this time (kd_note says why). force: past a
 * driver-off.txt */
int kd_guard(int force);
/* the app ended cleanly (or loaded nothing): driver.run removed */
void kd_guard_clear(void);
/* driver-off.txt is there (a run with the newer driver didn't end cleanly); kd_forget removes it, to try again */
int kd_blocked(void);
void kd_forget(void);
/* whether card's playback gets 5.15's low-latency mode (what was just written goes out in the next USB
 * packets, rather than through a queue filled a few ms ahead), for the log: 1 on, 0 off (the built-in
 * driver, the module's lowlatency=N, implicit feedback, or an mmap stream: ALSA's plug layer drives the
 * card by mmap when it converts the format), -1 not known (the playback not open, not a USB card). why:
 * one line saying which. Read once the playback has started: hw_params says how it's written. New in 0.6.1 */
int kd_lowlat(int card, char *why, int n);
/* the driver a card is on now ("snd-usb-audio", "snd-usb-audio-bk"), or 0 and d empty: no such card. New in 0.9.9 */
int kd_card_driver(int card, char *d, int n);
/* the tests' stand-in for / (NULL on the Brick) */
void kd_root(const char *root);
