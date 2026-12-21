#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# MacMinix 1.5.10.7 (MINIX 1.5 for the Macintosh) on Mac OS 7.5.3, Quadra 800 (q800):
# 68040, 8 MB RAM, 640x480 screen in 256 colours on LEMU's NuBus video card.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The Quadra 800 starts from Apple's ROM, Quadra800.rom. pram.img holds its PRAM, with
# 32-bit addressing off: MacMinix 1.5 runs only in 24-bit mode, and 24-bit mode uses
# 8 MB at most. The disk is at SCSI ID 0. Notes: machines/q800/README.md in the QEMU source.
#   CD=/full/path/file.iso ./run.sh   a CD in a drive at SCSI ID 3
#   MAC_W=800 MAC_H=600 ./run.sh      another screen size (W a multiple of 8)
# Screen: builtin-video=off and nubus-lemufb, LEMU's NuBus video card in slot C.
# Mouse: seamless (abs-mouse=on), the Mac pointer goes where the host pointer is, with
# no grab. ./run.sh -M abs-mouse=off gives the relative mouse that the window grabs.
# Network: QEMU user networking (NAT). MINIX 1.5 has no network.
# The terminal holds the QEMU monitor.
exec "$q" \
	-name "MacMinix 1.5 68040 Quadra 800" \
	-M q800,builtin-video=off,abs-mouse=on -m 8 -bios Quadra800.rom \
	-device nubus-lemufb,width="${MAC_W:-640}",height="${MAC_H:-480}" \
	-drive file=pram.img,format=raw,if=mtd \
	-drive file=macminix.qcow2,if=none,id=hd0,format=qcow2 \
	-device scsi-hd,scsi-id=0,drive=hd0 \
	${CD:+-drive "file=$CD,if=none,id=cd0,media=cdrom,readonly=on,format=raw"} \
	${CD:+-device scsi-cd,scsi-id=3,drive=cd0} \
	-nic user,model=dp83932 \
	-monitor stdio \
	"$@"
