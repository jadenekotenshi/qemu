#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# A/UX 3.1.1 on a Quadra 800 (q800): 68040, 128 MB RAM, on LEMU's NuBus video card, 1152x870
# with 256 colours, a screen that takes the window's size.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The Quadra 800 starts from Apple's ROM, Quadra800.rom. The disk is at SCSI ID 0.
# Notes: machines/q800/README.md in the QEMU source.
# Network: QEMU user networking (NAT). A/UX has the fixed address 192.168.1.2, so QEMU
# is given that network: telnet port 31123 and rsh port 31514 on this host.
# The terminal holds the QEMU monitor.
# Screen: LEMU's NuBus video card (nubus-lemufb) in slot C, the only screen, AUX_W x AUX_H
# (default 1152x870), with its PRAM AUX_PRAM (default pram-lemufb.img). resize=on: make
# the window larger or smaller, or full screen (Ctrl-Alt-F), and A/UX takes its size;
# LEMU Resize in Startup Items does that. In 256 colours it goes up to 3840x2160.
# abs-mouse=on: the Mac's pointer follows the host's, with no grab.
# AUX_VIDEO=builtin: the Quadra's built-in video instead, AUX_SCREEN (default 1152x870x8),
# with its PRAM AUX_PRAM (default pram.img). run-portrait.sh uses it for the Apple
# Portrait Display; run-hires.sh starts the card at 1600x1200 with millions of colours.
if [ "$AUX_VIDEO" = builtin ]; then
	set -- -M q800,abs-mouse=on -g "${AUX_SCREEN:-1152x870x8}" \
		-drive file="${AUX_PRAM:-pram.img}",format=raw,if=mtd "$@"
else
	set -- -M q800,builtin-video=off,abs-mouse=on \
		-device nubus-lemufb,width="${AUX_W:-1152}",height="${AUX_H:-870}",resize=on \
		-drive file="${AUX_PRAM:-pram-lemufb.img}",format=raw,if=mtd "$@"
fi
exec "$q" \
	-name "A/UX 3.1.1 68040 Quadra 800" \
	-m 128 -bios Quadra800.rom \
	-drive file=aux311.qcow2,if=none,id=hd0,format=qcow2 \
	-device scsi-hd,scsi-id=0,drive=hd0 \
	-nic user,model=dp83932,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:31123-192.168.1.2:23,hostfwd=tcp:127.0.0.1:31514-192.168.1.2:514 \
	-monitor stdio \
	"$@"
