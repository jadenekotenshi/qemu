#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# AIX 5L 5.1 for Itanium (IA-64) on an HP i2000 workstation: one Itanium CPU,
# 2 GB RAM, QLogic ISP12160 SCSI disk, ATAPI CD-ROM, ATI Rage 128 Pro graphics
# with CDE, PS/2 keyboard and mouse, serial console.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-ia64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-ia64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-ia64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The firmware is LEMU's EFI firmware (bin/share/qemu/ia64-firmware.bin).
# firmware-base=auto moves it from 1 MB to the top of low RAM, out of the way
# of the AIX 5L loader. nvram.bin keeps the EFI boot options.
# The window shows the CDE login. The terminal is the system console.
#   Ctrl-A c = QEMU monitor (again = back), Ctrl-A x = quit.
# usb=off: AIX 5.1 has no driver for the i2000's USB controller, and QEMU
#   would send the keys and the mouse to USB devices instead of PS/2.
# -vga ati: AIX 5.1 has a driver for the Rage 128 Pro, not for the Quadro2.
# No network: AIX 5L for IA-64 has no driver for the onboard Intel 82559.
exec "$q" \
 -name "AIX 5.1 IA64 I2000" \
 -M hp-i2000,nvram=nvram.bin,firmware-base=auto,usb=off -m 2G \
 -vga ati -serial mon:stdio \
 -drive file=aix51.qcow2,format=qcow2 \
 -drive media=cdrom,readonly=on \
 -nic none \
 "$@"
