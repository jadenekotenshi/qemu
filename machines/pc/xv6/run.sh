#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# xv6 for x86-64 (MIT's teaching Unix, 64-bit port) on a PC: 2 CPUs, 512 MB, VGA text
# screen, two IDE disks: xv6.img (boot block and kernel) and fs.img (the files).
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-x86_64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-x86_64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-x86_64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-x86_64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The shell is in the window and in the terminal. Ctrl-A c = QEMU monitor, Ctrl-A x = quit.
exec "$q" \
 -name "xv6 X86_64 PC" \
 -M pc -m 512 -smp 2 \
 -drive file=xv6.img,index=0,media=disk,format=raw \
 -drive file=fs.img,index=1,media=disk,format=raw \
 -vga std \
 -nic none \
 -serial mon:stdio \
 "$@"
