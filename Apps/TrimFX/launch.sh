#!/bin/sh
# TrimFX's launcher, run by MustardOS through mux_launch.sh. Keeps all four cores online at full
# speed while it runs, and puts the governor back after.
APP=trimfx
cd "$(dirname "$0")"

CPU=/sys/devices/system/cpu
gov_was=$(cat $CPU/cpu0/cpufreq/scaling_governor 2>/dev/null)
for c in 0 1 2 3; do
    [ -f $CPU/cpu$c/online ] && echo 1 > $CPU/cpu$c/online 2>/dev/null
done
echo performance > $CPU/cpu0/cpufreq/scaling_governor 2>/dev/null

# MustardOS's SETUP_APP has already put its own SDL2 first
export LD_LIBRARY_PATH="$LD_LIBRARY_PATH:/usr/lib"

# Optional settings (remove the # to use one):
# export TFX_BUFFER=256         # lower latency (512 by default; 1024 if it crackles; 32 is the least)
# Audio mode and the newer USB audio driver are on by default (log.txt: "audio mode:", "driver:", and
# LATENCY / ISSUE / SUMMARY lines for the latency and any dropouts):
# export TFX_TUNE=0             # no audio mode (full CPU speed, other interrupts off the audio cores, Wi-Fi
#                               #   off once the update check is done; all put back on exit)
# export TFX_WIFI=1             # audio mode, but Wi-Fi left on
# export TFX_DRIVER=builtin     # the Brick's own 4.9 USB audio driver, not Linux 5.15's (snd-usb-audio-bk.ko).
#                               #   A run with the newer one that doesn't end cleanly writes driver-off.txt and
#                               #   turns it off: delete that file to try it again
# export TFX_AUDIO=Scarlett     # output: the device whose name has this in it
# export TFX_AUDIO=internal     # output: the speaker / headphones (by default they stay silent with no USB output)
# export TFX_INPUT=Scarlett     # input: the same, for the capture side
# In audio.txt (this folder), for an interface with more than one clock source (the MCHStreamer):
#   clock@<vendor:product>=internal|adat   e.g. clock@2752:0019=adat (the audio pop-up's CLOCK row sets it)
# export TFX_JOYMAP=A=1,B=0     # another firmware's button numbers
# export TFX_LEDS=0             # leave the LEDs alone
# export TFX_LED_BAR=meter      # top bar: the output level meter instead of the chain
# export TFX_LOG=2              # a status line every second in log.txt, and every button press
# export TFX_PIN=0              # let the audio threads run on any core (by default: output on core 3, input on core 2)
# export TFX_PROBE=0            # don't run the one-time USB port probe (probe.txt)
# export TFX_UPDATE=0           # never check GitHub for a new version (an update replaces this file:
#                               #   set it again after)

# once, before the app: what the bottom USB port can be as a USB device, for Brick-to-Brick audio
# (brickio). It reads the kernel's files and makes a test that is never bound to the port; the result is
# probe.txt in this folder (send it). Delete probe.txt to run it again; TFX_PROBE=0 skips it.
# It gets 15 s at most: if it hangs, it is stopped and the app starts all the same.
if [ "${TFX_PROBE:-1}" != 0 ] && [ ! -f probe.txt ] && [ -f probe-gadget.sh ]; then
    sh probe-gadget.sh > probe.txt 2>&1 &
    probe=$!
    ( sleep 15; kill "$probe" 2>/dev/null && echo "(stopped after 15 s: the step above hung)" >> probe.txt ) &
    watch=$!
    wait "$probe" 2>/dev/null
    kill "$watch" 2>/dev/null
fi

# exit status 75: the app has just updated itself, so start the new version
while :; do
    ./"$APP" > log.txt 2>&1
    [ $? -eq 75 ] || break
done
sync

[ -n "$gov_was" ] && echo "$gov_was" > $CPU/cpu0/cpufreq/scaling_governor 2>/dev/null
