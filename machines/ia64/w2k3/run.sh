#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-ia64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-ia64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-ia64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# Windows Server 2003 has no driver for the rx2660's SAS controller, so it
# runs on the virtual PC: LSI 53C895A disk, VGA, USB keyboard and tablet.
# The terminal shows the firmware messages and holds the QEMU monitor
# (Ctrl-A C). nvram.bin keeps the EFI boot options. Remote Desktop:
# 127.0.0.1:6689 once it is turned on in Windows.
exec "$q" \
 -name "Windows Server 2003 IA64 VPC" \
 -M itanium2-vpc,nvram=nvram.bin -m 2G \
 -serial mon:stdio \
 -drive file=w2k3.qcow2,format=qcow2 \
 -drive media=cdrom,readonly=on \
 -nic user,hostfwd=tcp:127.0.0.1:6689-:3389 \
 "$@"
