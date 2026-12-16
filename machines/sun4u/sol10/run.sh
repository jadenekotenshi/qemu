#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Solaris 10 on an Ultra 5 (sun4u): UltraSPARC-IIi, 1 GB RAM, 64-bit kernel, IDE disk and
# the ATI Rage Pro screen at 1280x1024 with 24-bit colour.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-sparc64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-sparc64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-sparc64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-sparc64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The firmware is Sun's OpenBoot 3.31 with its POST (bin/share/qemu/ultra5-obp-3.31.bin).
# -bios openbios-sparc64 starts LEMU's OpenBIOS instead. Notes: machines/sun4u/README.md in
# the QEMU source.
# Screen: the Rage Pro (-vga ati) with 8 MB, as Sun's PGX64 (vram-mb=8: room for 24 bits a
#   pixel), a Sun type 5 keyboard and a Sun mouse (sun-keyboard=on). The console is there:
#   the ok prompt, the boot, then the desktop login.
# Terminal: ttya and the QEMU monitor. Ctrl-A c switches between them, Ctrl-A x quits.
#   NOGRAPHIC=1 ./run.sh   no screen: the console is on ttya in this terminal.
#   CD=/full/path/file.iso ./run.sh   a CD on the IDE secondary master (c0t2d0).
# Network: QEMU user networking (NAT). Solaris gets 10.0.2.15 by DHCP. Telnet: port 41023
#   on this host.
if [ -n "$NOGRAPHIC" ]; then
	set -- -M sun4u -nographic -vga none "$@"
else
	set -- -M sun4u,sun-keyboard=on -vga ati -global ati-rage-pro.vram-mb=8 \
		-prom-env output-device=screen:r1280x1024x76 -serial mon:stdio "$@"
fi
exec "$q" \
	-name "Solaris 10 SPARC ULTRA5" \
	-m 1024 \
	-drive file=sol10.qcow2,if=none,id=hd,format=qcow2 \
	-device ide-hd,drive=hd,bus=ide.0,unit=0 \
	${CD:+-drive "file=$CD,if=none,id=cd,media=cdrom,readonly=on,format=raw"} \
	${CD:+-device ide-cd,drive=cd,bus=ide.1,unit=0} \
	-nic user,model=sunhme,hostname=sol10,hostfwd=tcp:127.0.0.1:41023-:23 \
	-boot c \
	"$@"
