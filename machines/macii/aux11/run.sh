#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# A/UX 1.1 on a Macintosh IIx (macii): 68030 and 68882, 32 MB RAM, LEMU's video card in slot 9.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The IIx starts from Apple's ROM, 97221136.rom. pram.img holds the PRAM. The disk is at
# SCSI ID 0. Notes: machines/macii/README.md in the QEMU source.
# video=lemufb is a must: with Apple's 8*24 card the A/UX 1.1 kernel panics.
# Network: Apple's NuBus Ethernet card (A/UX's ae0) in slot A, on QEMU's user mode NAT:
#   A/UX is 10.0.2.15, this computer 10.0.2.2 (WRP for Archaic: 10.0.2.2:8080).
#   telnet port 32125 on this host reaches A/UX's telnetd.
# serial0 (the modem port) has a login: telnet port 32025 on this host.
# The terminal holds the QEMU monitor.
# Screen: AUX_SCREEN=1024x768 (default), 640x480, 832x624 or 1152x870 (1 MB at most).
s=${AUX_SCREEN:-1024x768}
exec "$q" \
	-name "A/UX 1.1 68030 Macintosh IIx" \
	-M macii,video=lemufb -m 32 -bios 97221136.rom \
	-global "nubus-lemufb.width=${s%x*}" -global "nubus-lemufb.height=${s#*x}" \
	-rtc base=localtime \
	-drive file=pram.img,format=raw,if=mtd \
	-drive file=aux11.qcow2,if=none,id=hd0,format=qcow2 \
	-device scsi-hd,scsi-id=0,drive=hd0 \
	-nic user,model=ae6,hostfwd=tcp:127.0.0.1:32125-:23 \
	-serial telnet:127.0.0.1:32025,server=on,wait=off \
	-monitor stdio \
	"$@"
