#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# OpenVMS 8.4 for Integrity (Itanium) on an HP rx2660: one Itanium 2 CPU, 4 GB RAM,
# LSI SAS1068 disk, Broadcom BCM5704 network (EWA0), serial console (OPA0).
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-ia64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-ia64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-ia64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The firmware is LEMU's EFI firmware (bin/share/qemu/ia64-firmware.bin).
# nvram.bin keeps the EFI boot options.
# The terminal is the VMS console (OPA0). Ctrl-A c = QEMU monitor (again =
#   back), Ctrl-A x = quit. With no licence (PAK) loaded, OpenVMS allows logins
#   on OPA0 only.
# EWA0 is on QEMU user mode NAT. TCP/IP Services is installed, not set up.
exec "$q" \
 -name "OpenVMS 8.4 IA64 RX2660" \
 -M hp-rx2660,nvram=nvram.bin -m 4G \
 -nographic -vga none -serial mon:stdio \
 -drive file=vms84.qcow2,format=qcow2 \
 -drive media=cdrom,readonly=on \
 -nic user \
 "$@"
