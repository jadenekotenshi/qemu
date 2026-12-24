#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Mac OS 7.5.3 on a Quadra 800 (q800): 68040, 256 MB RAM, LEMU's NuBus video card
# (nubus-lemufb) at 1920x1080 in 256 colours, two SCSI disks.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The Quadra 800 starts from Apple's ROM, Quadra800.rom. pram.img holds its PRAM.
# Notes: machines/q800/README.md in the QEMU source.
# Screen: the built-in video is off, the card in slot C is the only screen. MAC_W and
#   MAC_H set its start size (W a multiple of 8); Monitors > Options lists 26 sizes.
#   Resize the window or go full screen (Ctrl-Alt-F) and Mac OS takes its size
#   (LemuResize in the Extensions folder; MAC_RESIZE=off stops it).
# MAC_MEM sets the RAM in MB (MacMinix runs alone with MAC_MEM=16).
# Mouse: abs-mouse=on, the Mac pointer follows the host pointer (no grab).
# Disks: macos753.qcow2 (Macintosh HD) at SCSI ID 0, extra.qcow2 (Extra HD) at 1.
#   CD=/full/path/file.iso ./run.sh   a CD in the drive at SCSI ID 3
# Network: QEMU user networking (NAT), Mac OS gets its address by DHCP.
# The terminal holds the QEMU monitor.
if [ -n "$CD" ]; then
	set -- -drive "file=$CD,if=none,id=cd0,media=cdrom,readonly=on,format=raw" "$@"
else
	set -- -drive "if=none,id=cd0,media=cdrom" "$@"
fi
exec "$q" \
	-name "Mac OS 7.5.3 68040 Quadra 800" \
	-M q800,builtin-video=off,abs-mouse=on -m "${MAC_MEM:-256}" -bios Quadra800.rom \
	-device nubus-lemufb,width="${MAC_W:-1920}",height="${MAC_H:-1080}",resize="${MAC_RESIZE:-on}" \
	-drive file=pram.img,format=raw,if=mtd \
	-drive file=macos753.qcow2,if=none,id=hd0,format=qcow2 \
	-device scsi-hd,scsi-id=0,drive=hd0 \
	-drive file=extra.qcow2,if=none,id=hd1,format=qcow2 \
	-device scsi-hd,scsi-id=1,drive=hd1 \
	-device scsi-cd,scsi-id=3,drive=cd0 \
	-nic user,model=dp83932 \
	-monitor stdio \
	"$@"
