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
# QEMU monitor. nvram.bin keeps the EFI boot options. lan0 (Broadcom BCM5704)
# is on the user mode network: give it 10.0.2.15, gateway 10.0.2.2.
exec "$q" \
 -name "HP-UX 11.31 IA64 RX2660" \
 -M hp-rx2660,nvram=nvram.bin -m 4G \
 -nographic -vga none -serial mon:stdio \
 -drive file=hpux1131.qcow2,format=qcow2 \
 -drive media=cdrom,readonly=on \
 -nic user,hostfwd=tcp:127.0.0.1:6423-:23,hostfwd=tcp:127.0.0.1:6422-:22 \
 "$@"
