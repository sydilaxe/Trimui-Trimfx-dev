#!/bin/sh
# Moves USB audio interfaces between the driver built into the Brick's kernel
# (snd-usb-audio, Linux 4.9's) and snd-usb-audio-bk (Linux 5.15's, loaded as
# a module), and back. Run as root, before the app opens its audio: a card
# that changes driver closes and comes back under another number.
#
#   bk-usb-audio.sh load [module.ko] [param=value ...]
#                                load the module (lowlatency=1 is its default)
#   bk-usb-audio.sh take [all|VID:PID]
#                                give these devices to the module (all: every
#                                one the built-in driver has)
#   bk-usb-audio.sh give [all|VID:PID]
#                                and back to the built-in driver
#   bk-usb-audio.sh status       which driver has which device
#   bk-usb-audio.sh unload       give everything back, unload the module
#
# A device plugged in later goes to the built-in driver first, as it's ahead
# on the bus: run take again after a hot-plug.

set -u

OLD=snd-usb-audio
NEW=snd-usb-audio-bk
DRV=/sys/bus/usb/drivers
HERE=$(dirname "$0")

die() { echo "bk-usb-audio: $*" >&2; exit 1; }

# the interfaces (1-1.2:1.0 and so on) a driver has
ifaces() {
	for i in "$DRV/$1"/*:*; do
		[ -e "$i" ] && basename "$i"
	done
}

# the device's VID:PID, for an interface
vidpid() {
	d=/sys/bus/usb/devices/${1%%:*}
	printf '%s:%s' "$(cat "$d/idVendor" 2>/dev/null)" "$(cat "$d/idProduct" 2>/dev/null)"
}

# move every interface of the matching devices from driver $1 to driver $2
move() {
	from=$1 to=$2 want=${3:-all}
	[ -d "$DRV/$to" ] || die "$to isn't loaded"
	moved=
	for i in $(ifaces "$from"); do
		[ "$want" = all ] || [ "$(vidpid "$i")" = "$want" ] || continue
		echo "$i" > "$DRV/$from/unbind" 2>/dev/null && moved="$moved $i"
	done
	[ -n "$moved" ] || { echo "nothing to move from $from"; return 0; }
	# the control interface claims its streaming and MIDI interfaces itself,
	# so binding those after it answers busy, which is fine
	for i in $moved; do
		echo "$i" > "$DRV/$to/bind" 2>/dev/null
	done
	for i in $moved; do
		if [ -e "$DRV/$to/$i" ]; then
			echo "$i $(vidpid "$i") -> $to"
		else # never left with no driver: back where it was
			echo "$i" > "$DRV/$from/bind" 2>/dev/null
			echo "$i $(vidpid "$i") -> $to refused it, back to $from"
		fi
	done
}

status() {
	for d in $OLD $NEW; do
		[ -d "$DRV/$d" ] || { echo "$d: not loaded"; continue; }
		for i in $(ifaces "$d"); do
			echo "$d $i $(vidpid "$i") $(cat "/sys/bus/usb/devices/${i%%:*}/product" 2>/dev/null)"
		done
	done
}

[ "$(id -u)" = 0 ] || die "run as root"

case "${1:-status}" in
load)
	shift
	ko=${1:-$HERE/$NEW.ko}
	[ $# -gt 0 ] && shift
	[ -d "$DRV/$NEW" ] && { echo "$NEW already loaded"; exit 0; }
	insmod "$ko" "$@" || die "insmod $ko failed (dmesg says why)"
	;;
take) move $OLD $NEW "${2:-all}" ;;
give) move $NEW $OLD "${2:-all}" ;;
status) status ;;
unload)
	[ -d "$DRV/$NEW" ] || { echo "$NEW isn't loaded"; exit 0; }
	move $NEW $OLD all
	rmmod snd_usb_audio_bk || die "rmmod failed: is a card still open?"
	;;
*) sed -n '2,20p' "$0"; exit 2 ;;
esac
