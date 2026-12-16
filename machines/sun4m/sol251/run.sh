#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Solaris 2.5.1 on a SPARCstation 20 (sun4m): one SuperSPARC-II, 512 MB RAM (Solaris
# sees 448 MB: the CG14 takes one memory slot), a SCSI disk and the CG14 screen at 1280x1024:
# an 8 bit desktop, and 24 bit TrueColor for the apps that ask for it.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-sparc ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-sparc ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-sparc ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-sparc ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The firmware is Sun's OpenBoot 2.25 with its POST (bin/share/qemu/ss20-obp-2.25.bin). It
# keeps its settings (eeprom) in nvram.bin. Notes: machines/sun4m/README.md in the QEMU source.
# Screen: the CG14 with a Sun type 5 keyboard and a Sun mouse. The console is there: the ok
#   prompt, the boot, then the CDE login.
# Terminal: ttya and the QEMU monitor. Ctrl-A c switches between them, Ctrl-A x quits.
#   NOGRAPHIC=1 ./run.sh   no screen: the console is on ttya in this terminal.
#   CD=/full/path/file.iso ./run.sh   a CD in a drive at SCSI target 6 (c0t6d0).
# Network: QEMU user networking (NAT). Solaris has the fixed address 10.0.2.15, gateway
#   10.0.2.2, DNS 10.0.2.3. Telnet: port 42513 on this host.
if [ -n "$NOGRAPHIC" ]; then
	set -- -nographic -vga none "$@"
else
	set -- -vga cg14 -serial mon:stdio "$@"
fi
exec "$q" \
	-name "Solaris 2.5.1 SPARC SS-20" \
	-M SS-20 -bios ss20-obp-2.25.bin -m 512 \
	-drive file=nvram.bin,if=none,id=nvram,format=raw -global sysbus-m48t08.drive=nvram \
	-drive file=sol251.qcow2,if=scsi,bus=0,unit=3,format=qcow2 \
	${CD:+-drive "file=$CD,if=none,id=cd,media=cdrom,readonly=on,format=raw"} \
	${CD:+-device scsi-cd,drive=cd,scsi-id=6,physical_block_size=512} \
	-nic user,model=lance,hostname=sol251,hostfwd=tcp:127.0.0.1:42513-:23 \
	"$@"
