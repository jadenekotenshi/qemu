#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# UniOS-U 1.40 (UNIX System V, 1990) on an OMRON LUNA-68K (luna68k): 68030, 16 MB RAM.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# Log in as root, no password. Shut down with: cd /; /etc/shutdown -y -g0 -i0
# X11: /usr/bin/X11/xinit /usr/bin/X11/kterm -- /usr/bin/X11/Xsx :0 >& /dev/null
# The six ROM files are in roms. This terminal is the QEMU monitor. See README.txt.
# Network (NAT): telnet 127.0.0.1 2368, type demo (there is no "login:"), then su. rsh: port 2370.
exec "$q" \
	-name "UniOS-U 1.40 68030 LUNA-68K" \
	-M luna68k,nvram=nvram.bin -m 16 -L roms \
	-drive if=scsi,bus=0,unit=6,file=unios140.qcow2,format=qcow2 \
	-nic user,model=lance,net=200.10.10.0/24,host=200.10.10.1,hostfwd=tcp:127.0.0.1:2368-200.10.10.2:23,hostfwd=tcp:127.0.0.1:2370-200.10.10.2:514 \
	-serial null -serial null -serial null \
	-monitor stdio \
	"$@"
