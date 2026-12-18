#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Solaris 2.1 on a SPARCstation 20 (sun4m): one SuperSPARC-II, 512 MB RAM, a SCSI disk
# and a cg3 screen at 1024x768 with 256 colours.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-sparc ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-sparc ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-sparc ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-sparc ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The firmware is Sun's OpenBoot 2.25 with its POST (bin/share/qemu/ss20-obp-2.25.bin). It
# keeps its settings (eeprom) in nvram.bin.
# The cg3's FCode is bin/share/qemu/QEMU,cgthree.bin.
# Notes: machines/sun4m/README.md in the QEMU source.
# Screen: the cg3 with a Sun type 5 keyboard and a Sun mouse. The console is there: the ok
#   prompt, the boot, then the console login. Log in, then type openwin for OpenWindows.
# Terminal: ttya and the QEMU monitor. Ctrl-A c switches between them, Ctrl-A x quits.
#   NOGRAPHIC=1 ./run.sh   no screen: the console is on ttya in this terminal.
#   CD=/full/path/file.iso ./run.sh   a CD in a drive at SCSI target 6 (c0t6d0).
# Network: QEMU user networking (NAT). Solaris has the fixed address 10.0.2.15, gateway
#   10.0.2.2, DNS 10.0.2.3. Telnet: port 42123 on this host.
# Solaris 2.1 can't count past 1999: its clock is set 28 years back (56 from 2028), which
# keeps the day of the week and the leap years.
y=$(date -u +%Y); y=$((y - 28)); [ $y -ge 2000 ] && y=$((y - 28))
if [ -n "$NOGRAPHIC" ]; then
	set -- -nographic -vga none "$@"
else
	set -- -vga cg3 -serial mon:stdio "$@"
fi
exec "$q" \
	-name "Solaris 2.1 SPARC SS-20" \
	-rtc base=$y-$(date -u +%m-%dT%H:%M:%S) \
	-M SS-20 -bios ss20-obp-2.25.bin -m 512 \
	-drive file=nvram.bin,if=none,id=nvram,format=raw -global sysbus-m48t08.drive=nvram \
	-drive file=sol21.qcow2,if=scsi,bus=0,unit=3,format=qcow2 \
	${CD:+-drive "file=$CD,if=none,id=cd,media=cdrom,readonly=on,format=raw"} \
	${CD:+-device scsi-cd,drive=cd,scsi-id=6,physical_block_size=512} \
	-nic user,model=lance,hostname=sol21,hostfwd=tcp:127.0.0.1:42123-:23 \
	"$@"
