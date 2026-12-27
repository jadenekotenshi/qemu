#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# NCR UNIX System V.3 on an NCR Tower 32/200 (tower32): 68020, 8 MB RAM.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The console is this terminal; Ctrl-A C switches to the QEMU monitor.
# Log in as root, no password. Stop UNIX with: /etc/shutdown -y -g0 -i6
# The tape drive holds NCR's installation tape; see README.txt.
exec "$q" \
	-name "NCR UNIX V.3 Tower 32/200" \
	-M tower32 -m 8 \
	-drive file=ncrunixv3.qcow2,format=qcow2,if=scsi \
	-drive file=unixv3.tap,format=raw,if=none,id=tape,readonly=on \
	-device scsi-tape,drive=tape,scsi-id=3 \
	-display none -serial mon:stdio \
	"$@"
