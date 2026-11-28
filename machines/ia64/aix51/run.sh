#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-ia64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-ia64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-ia64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The console is the serial port in this terminal; Ctrl-A C switches to the
# QEMU monitor. firmware-base=auto moves the firmware from 1 MB to the top of
# low RAM, out of the way of the AIX 5L loader. nvram.bin keeps the EFI boot
# options.
# No network: AIX 5L for IA-64 has no driver for the onboard Intel 82559.
exec "$q" \
 -name "AIX 5.1 IA64 I2000" \
 -M hp-i2000,nvram=nvram.bin,firmware-base=auto -m 2G \
 -serial mon:stdio \
 -drive file=aix51.qcow2,format=qcow2 \
 -drive media=cdrom,readonly=on \
 -nic none \
 "$@"
