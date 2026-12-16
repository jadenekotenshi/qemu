#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Solaris 10 for x86 on a PC (i440FX): x86-64 CPU, 2 GB RAM, 64-bit kernel, IDE disk,
# standard VGA screen at 1280x1024, Intel PRO/1000 network (e1000g).
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-x86_64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-x86_64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-x86_64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-x86_64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The window shows GRUB, the boot and the CDE/JDS login. The terminal holds ttya and the
#   QEMU monitor: Ctrl-A c switches between them, Ctrl-A x quits.
#   CD=/full/path/file.iso ./run.sh   a CD on the IDE secondary master.
# Network: QEMU user networking (NAT). Solaris gets 10.0.2.15 by DHCP. Telnet: port 45023
#   on this host.
exec "$q" \
	-name "Solaris 10 X86_64 PC" \
	-M pc-i440fx-11.2 -cpu qemu64 -m 2048 -rtc base=utc \
	-vga std \
	-drive file=sol10.qcow2,if=none,id=hd,format=qcow2 \
	-device ide-hd,drive=hd,bus=ide.0,unit=0 \
	-drive "${CD:+file=$CD,format=raw,}if=none,id=cd,media=cdrom,readonly=on" \
	-device ide-cd,drive=cd,bus=ide.1,unit=0 \
	-nic user,model=e1000,hostname=sol10,hostfwd=tcp:127.0.0.1:45023-:23 \
	-boot order=c,menu=off \
	-serial mon:stdio \
	"$@"
