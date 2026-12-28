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
# QNX 2.21 with QNX Windows 2.3.5: a 486 with 16 MB, an IBM 8514/A with a
# VGA (256 colours, up to 2048x1536), a 64 MB IDE disk, a Microsoft serial
# mouse on COM1 and a WD8003EB Ethernet card (IRQ 5, 0x280, 0xd0000) on
# QEMU's user network.
exec "$q" \
 -name "QNX 2.21 486 PC" \
 -M pc -cpu 486 -m 16 \
 -rtc base=localtime \
 -vga none -device ibm8514 \
 -drive file=qnx221.qcow2,if=none,id=hd0,format=qcow2 \
 -device ide-hd,drive=hd0,bus=ide.0,unit=0,cyls=978,heads=4,secs=32 \
 -drive if=floppy,index=0,id=fd0 -global isa-fdc.fallback=144 \
 -boot order=c,menu=off \
 -chardev msmouse,id=ms -serial chardev:ms \
 -netdev user,id=n0,hostfwd=tcp:127.0.0.1:22123-:23 \
 -device wd8003,netdev=n0,model=8003eb,irq=5 \
 -monitor stdio \
 "$@"
