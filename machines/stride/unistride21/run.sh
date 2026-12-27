#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# UniStride 2.1 (UNIX System V, 1987) on a Stride 440 (stride): 68010, 4 MB RAM.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The console is this terminal; Ctrl-A C switches to the QEMU monitor.
# Log in as root, no password. Stop UNIX with: cd /; sync; halt -q
# Then you see the ROM's > prompt: Ctrl-A X ends QEMU, IH starts UNIX again.
# Log in over the network: telnet 127.0.0.1 4423
exec "$q" \
	-name "UniStride 2.1 Stride 440" \
	-M stride -m 4 -bios stride440.rom \
	-drive if=mtd,file=cmos.img,format=raw \
	-drive if=ide,file=unistride21.qcow2,format=qcow2 \
	-nic user,model=omninet,hostfwd=tcp:127.0.0.1:4423-:23 \
	-display none -serial mon:stdio \
	"$@"
