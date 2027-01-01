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
# QNX 2.15C: a 486 with 16 MB, a VGA and a 64 MB IDE disk.
# edge-irq-withdrawal: without it an interrupt of COM1 from the BIOS's test
# stays in the PIC, and QNX hangs at the start.
# COM1 is a second login: telnet localhost 10215.
exec "$q" \
 -name "QNX 2.15 486 PC" \
 -M pc -cpu 486 -m 16 \
 -rtc base=localtime \
 -vga std \
 -drive file=qnx215.qcow2,if=none,id=hd0,format=qcow2 \
 -device ide-hd,drive=hd0,bus=ide.0,unit=0,cyls=978,heads=4,secs=32 \
 -drive if=floppy,index=0,id=fd0 -global isa-fdc.fallback=144 \
 -boot order=c,menu=off \
 -global isa-i8259.edge-irq-withdrawal=on \
 -serial telnet:127.0.0.1:10215,server=on,wait=off \
 -nic none \
 -monitor stdio \
 "$@"
