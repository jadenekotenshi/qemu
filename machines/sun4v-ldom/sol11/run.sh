#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Oracle Solaris 11.4 for SPARC in a sun4v logical domain (-M sun4v-ldom): 4 UltraSPARC T2
# CPUs (Solaris 11.4 needs the T2's VIS 2), 4 GB RAM, a virtual disk with a ZFS root and a
# virtual network device. QEMU is the hypervisor; the firmware is OpenBIOS for sun4v
# (bin/share/qemu/openbios-sun4v).
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-sparc64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-sparc64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-sparc64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-sparc64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# No screen: a logical domain has no graphics. The console is this terminal (the domain's
#   hypervisor console): the firmware's 0 > prompt, the boot, then the login. Ctrl-A c
#   switches to the QEMU monitor and back, Ctrl-A x quits, Ctrl-A b sends a BREAK.
# nvram.vars keeps the OpenBoot variables (boot-device, auto-boot?).
#   CD=/full/path/file.iso ./run.sh   a CD/DVD as a second virtual disk (boot cdrom).
# Network: QEMU user networking (NAT). Solaris gets 10.0.2.15 by DHCP. ssh: port 41122 on
#   this host.
exec "$q" \
	-name "Solaris 11.4 SPARC SUN4V-LDOM" \
	-M sun4v-ldom,nvram=nvram.vars -cpu Sun-UltraSparc-T2 -smp 4 -m 4096 \
	-drive file=sol11.qcow2,format=qcow2,if=none,id=vd0 -device sun4v-vdisk,drive=vd0 \
	${CD:+-drive "file=$CD,format=raw,if=none,readonly=on,id=cd0"} \
	${CD:+-device sun4v-vdisk,drive=cd0,cdrom=on} \
	-netdev user,id=n0,hostname=sol11,hostfwd=tcp:127.0.0.1:41122-:22 -device sun4v-vnet,netdev=n0 \
	-nographic \
	"$@"
