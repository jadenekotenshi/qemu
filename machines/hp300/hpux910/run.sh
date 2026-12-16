#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# HP-UX 9.10 on an HP 9000/370 (hp9k370): 68030 and 68882 at 33 MHz, 32 MB RAM.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# rom/ holds the boot ROMs (hp9k370.rom, hp9k380.rom), the keyboard
# controller's firmware (1820-4784.bin) and the graphics cards' ROMs:
# machines/hp300/mkrom.sh makes them from MAME's ROM sets.
# The console is the 98550 colour display (1280 x 1024) with the HP-HIL
# keyboard and mouse; VUE starts at boot. GFX=98544 (mono), GFX=98543
# (4 planes) or GFX=none (a serial console on this terminal) choose another
# console. MACHINE=hp9k380 runs the same disk on a 68040.
# The serial port is on this terminal; Ctrl-A C switches to the QEMU monitor.
# The disk is at SCSI ID 0 on the 98265A at select code 14. Log in as
# root, no password.
# The network is QEMU's user network on the 98643 card (lan0): HP-UX is
# 10.0.2.15, the host side 10.0.2.2. telnet 127.0.0.1 9123, ftp port 9121.
gfx=${GFX:-98550}
machine=${MACHINE:-hp9k370}
display=
[ "$gfx" = none ] && display="-display none"
exec "$q" \
	-name "HP-UX 9.10 68k HP9000/${machine#hp9k}" \
	-M "$machine",gfx="$gfx" -m 32 -L rom \
	$display -serial mon:stdio \
	-drive file=hpux910.qcow2,if=none,id=hd0,format=qcow2 \
	-device scsi-hd,scsi-id=0,drive=hd0 \
	-nic user,model=hp98643,hostfwd=tcp:127.0.0.1:9123-:23,hostfwd=tcp:127.0.0.1:9121-:21 \
	"$@"
