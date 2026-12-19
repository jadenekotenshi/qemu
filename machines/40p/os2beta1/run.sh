#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Boots the INSTALLED OS/2 for PowerPC Beta 1: hd0.img plus cd-nb.iso, both made
# by install.sh. COM1 is only watched for the beta kernel's db> debugger.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-ppc ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-ppc ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-ppc ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
for f in fw/P12H0456.IMG nvram.bin hd0.img cd-nb.iso; do
	[ -f "$f" ] || { echo "$f not found - run ./install.sh first (see install.md)" >&2; exit 1; }
done
mkdir -p logs
LOG=logs/com1.log
SOCK=logs/com1.sock

rm -f $LOG $SOCK

# the bootloader auto-boots after a short countdown (answering its "Press ENTER"
# early would enter the interactive manual mode and stall), so nothing is sent
# to it; COM1 is only watched for the beta kernel's db> debugger prompts (the
# vm_map.c wiring assertion, benign - see install.md), which each get a c.
babysit() (
	export LC_ALL=C
	while [ ! -S $SOCK ]; do sleep 0.2; done
	asserts=0
	while :; do
		a=$(grep -c 'Assertion failed' $LOG 2>/dev/null)
		a=${a:-0}
		if [ "$a" -gt "$asserts" ]; then
			sleep 1
			printf 'c\n'
			asserts=$a
		fi
		sleep 0.4
	done | nc -U $SOCK > /dev/null 2>&1
)
babysit &
BB=$!
trap 'kill $BB 2>/dev/null' EXIT INT TERM
# SDL on macOS drops the click that focuses a window
export SDL_MOUSE_FOCUS_CLICKTHROUGH=1
exec "$q" \
 -name "OS/2 Beta 1 POWERPC 40P" \
 -M 40p,vga-bar=on -cpu 601 -m 128 \
 -bios fw/P12H0456.IMG \
 -drive file=nvram.bin,if=none,id=nvram,format=raw -global isa-m48t59.drive=nvram \
 -global mc146818rtc.base_year=1900 \
 -vga none -device s3-trio,model=1,vram_size_mb=2 \
 -global lsi53c810.select-latency-us=200 -global lsi53c810.select-timeout=on \
 -global raven-pcihost.prep-non-contiguous-io=on \
 -monitor stdio \
 -chardev socket,id=com1,path=$SOCK,server=on,wait=off,logfile=$LOG -serial chardev:com1 \
 -drive file=hd0.img,if=none,id=hd0,format=raw \
 -device scsi-hd,drive=hd0,scsi-id=6 \
 -drive file=cd-nb.iso,if=none,id=cd0,format=raw,readonly=on \
 -device scsi-cd,drive=cd0,scsi-id=3 \
 "$@"
