#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-i386 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-i386 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-i386 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-i386 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The window is the screen, with SunView.
# TCP 38623 is the guest's telnet.
# This terminal is the QEMU monitor. "change floppy0 FILE.img raw" puts a
# diskette into the drive.
exec "$q" \
 -name "SunOS 4.0.2 i386 Sun386i" \
 -M sun386i -m 16 \
 -drive if=scsi,unit=2,format=raw,file=sunos402.img \
 -drive if=mtd,format=raw,file=nvram \
 -nic user,hostfwd=tcp:127.0.0.1:38623-:23 \
 -display sdl \
 -monitor stdio \
 "$@"
