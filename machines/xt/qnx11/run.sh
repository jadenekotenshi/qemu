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
# An IBM PC: the system board switches say 640 KB, CGA 80x25 and two floppy
# drives. fixed-rate: the PC's floppy adapter has no data rate register.
# README.txt explains the rest.
exec "$q" \
 -name "QNX 1.1 demo 8088 IBM PC" \
 -M isapc,fd-bootchk=off -cpu 486 -m 1 \
 -global isa-pcspk.xt-switches=0x6d \
 -vga std -global isa-vga.cga-crtc=on \
 -drive file=qnx11.img,if=floppy,index=0,id=fd0,format=raw \
 -drive if=floppy,index=1,id=fd1 \
 -global isa-fdc.fallback=120 -global isa-fdc.fixed-rate=on \
 -boot order=a,menu=off \
 -serial none \
 -nic none \
 -monitor stdio \
 "$@"
