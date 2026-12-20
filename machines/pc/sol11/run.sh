#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Oracle Solaris 11.4 for x86 on a PC (Q35): x86-64 CPU, 4 CPUs, 4 GB RAM, SATA disk (AHCI)
# with a ZFS root, standard VGA screen, vmmouse (absolute pointer), Intel PRO/1000 network.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-x86_64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-x86_64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-x86_64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-x86_64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The window shows GRUB, the boot and the GNOME login. The terminal holds ttya and the
#   QEMU monitor: Ctrl-A c switches between them, Ctrl-A x quits.
#   CD=/full/path/file.iso ./run.sh   a CD on the second SATA port.
# Network: QEMU user networking (NAT). Solaris gets 10.0.2.15 by DHCP. ssh: port 45122 on
#   this host.
exec "$q" \
	-name "Solaris 11.4 X86_64 Q35" \
	-M q35 -accel tcg,thread=multi -cpu max -smp 4 -m 4G -rtc base=utc \
	-vga std \
	-drive file=sol11.qcow2,if=none,id=hd0,format=qcow2 -device ide-hd,drive=hd0,bus=ide.0,bootindex=0 \
	-drive "${CD:+file=$CD,format=raw,}if=none,id=cd0,media=cdrom,readonly=on" -device ide-cd,drive=cd0,bus=ide.1 \
	-nic user,model=e1000,hostname=sol11,hostfwd=tcp:127.0.0.1:45122-:22 \
	-serial mon:stdio \
	"$@"
