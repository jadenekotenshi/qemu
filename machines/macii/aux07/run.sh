#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# A/UX 0.7, Apple's beta of 1987, on a Macintosh IIx (macii): 68030 and 68882, 8 MB RAM,
# the Macintosh II Video Card in slot 9.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# No Mac ROM: QEMU loads the kernel, unix (the disk's /unix), as A/UX 0.7's booter did.
# pram.img holds the PRAM. The disk is at SCSI ID 0. Notes: machines/macii/README.md in
# the QEMU source.
# Network: none. The terminal holds the QEMU monitor.
exec "$q" \
	-name "A/UX 0.7 68030 Macintosh IIx" \
	-M macii,video=toby -m 8 -kernel unix \
	-drive file=pram.img,format=raw,if=mtd \
	-drive file=aux07.qcow2,if=none,id=hd0,format=qcow2 \
	-device scsi-hd,scsi-id=0,drive=hd0 \
	-monitor stdio \
	"$@"
