#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# HP-UX 7.0 on an HP 9000/370 (hp9k370): 68030 and 68882 at 33 MHz, 32 MB RAM.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# rom/ holds the boot ROM (hp9k370.rom), the keyboard controller's firmware
# (1820-4784.bin) and the graphics cards' ROMs: machines/hp300/mkrom.sh makes
# them from MAME's ROM sets.
# The console is the 98550 colour display (1280 x 1024) with the HP-HIL
# keyboard and mouse. GFX=none: no window, a serial console on this terminal.
# The serial port is on this terminal; Ctrl-A C switches to the QEMU monitor.
# The disks are on the 98265A at select code 14: hpux70.qcow2 (SCSI ID 0) and
# frame.qcow2 (SCSI ID 1, /usr/frame: FrameMaker 2.1X). Log in as root,
# no password. X11: type xinit on the console. FrameMaker: maker in an hpterm.
# The network is QEMU's user network on the 98643 card (lan0): HP-UX is
# 10.0.2.15, the host side 10.0.2.2. telnet 127.0.0.1 7023, ftp port 7021.
gfx=${GFX:-98550}
display=
[ "$gfx" = none ] && display="-display none"
exec "$q" \
	-name "HP-UX 7.0 68k HP9000/370" \
	-M hp9k370,gfx="$gfx" -m 32 -L rom \
	$display -serial mon:stdio \
	-drive file=hpux70.qcow2,if=none,id=hd0,format=qcow2 \
	-device scsi-hd,scsi-id=0,drive=hd0,vendor=HP,product=97548S \
	-drive file=frame.qcow2,if=none,id=hd1,format=qcow2 \
	-device scsi-hd,scsi-id=1,drive=hd1,vendor=HP,product=97548S \
	-nic user,model=hp98643,hostfwd=tcp:127.0.0.1:7023-:23,hostfwd=tcp:127.0.0.1:7021-:21 \
	"$@"
