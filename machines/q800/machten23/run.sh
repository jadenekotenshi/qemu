#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Professional MachTen 2.3 (Tenon) on Mac OS 7.5.3, Quadra 800 (q800): 68040, 128 MB RAM,
# LEMU's NuBus video card (nubus-lemufb) at 1920x1080 with 256 colours.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The Quadra 800 starts from Apple's ROM, Quadra800.rom. pram.img holds its PRAM.
# The disk is at SCSI ID 0. Notes: machines/q800/README.md in the QEMU source.
#   CD=/full/path/file.iso ./run.sh   a CD in a drive at SCSI ID 3
# Network: QEMU user networking (NAT). MachTen has the fixed address 192.168.1.23, so QEMU
# is given that network: telnet port 23023 and ftp port 23021 on this host.
# Screen: the built-in video is off, the card in slot C is the only screen. MAC_W and
#   MAC_H set its start size (W a multiple of 8); Monitors > Options lists 26 sizes.
#   Resize the window or go full screen (Ctrl-Alt-F) and Mac OS takes its size
#   (LemuResize in the Extensions folder; MAC_RESIZE=off stops it). While X11 runs the
#   screen keeps its size: XMachTen draws with the size it started with.
# Mouse: seamless (abs-mouse=on), the Mac pointer goes where the host pointer is, with
# no grab. ./run.sh -M abs-mouse=off gives the relative mouse that the window grabs.
# The terminal holds the QEMU monitor.
exec "$q" \
	-name "MachTen 2.3 68040 Quadra 800" \
	-M q800,builtin-video=off,abs-mouse=on -m 128 -bios Quadra800.rom \
	-device nubus-lemufb,width="${MAC_W:-1920}",height="${MAC_H:-1080}",resize="${MAC_RESIZE:-on}" \
	-drive file=pram.img,format=raw,if=mtd \
	-drive file=machten23.qcow2,if=none,id=hd0,format=qcow2 \
	-device scsi-hd,scsi-id=0,drive=hd0 \
	${CD:+-drive "file=$CD,if=none,id=cd0,media=cdrom,readonly=on,format=raw"} \
	${CD:+-device scsi-cd,scsi-id=3,drive=cd0} \
	-nic user,model=dp83932,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:23023-192.168.1.23:23,hostfwd=tcp:127.0.0.1:23021-192.168.1.23:21 \
	-monitor stdio \
	"$@"
