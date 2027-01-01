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
# An IBM PC XT (5160): the system board switches say 640 KB, CGA 80x25 and
# two floppy drives; the IBM/Xebec fixed disk adapter with IBM's BIOS
# 62X0822 (fw/) and a 10 MB disk, Xebec type 0. thre-kick=off: COM1 is an
# INS8250, as in the PC. QNX 1.2 hangs without it. README.txt explains the
# rest. COM1 is a second login: telnet localhost 10112.
exec "$q" \
 -name "QNX 1.2 8088 IBM PC XT" \
 -M isapc,fd-bootchk=off -cpu 486 -m 1 \
 -global isa-pcspk.xt-switches=0x6d \
 -vga std -global isa-vga.cga-crtc=on \
 -option-rom fw/ibm-xebec-62x0822-1985.bin \
 -drive file=qnx12.qcow2,if=none,id=hd0,format=qcow2 \
 -device xt-hdc,drive0=hd0 \
 -drive if=floppy,index=0,id=fd0 \
 -drive if=floppy,index=1,id=fd1 \
 -global isa-fdc.fallback=120 -global isa-fdc.fixed-rate=on \
 -boot order=c,menu=off \
 -global isa-serial.thre-kick=off \
 -serial telnet:127.0.0.1:10112,server=on,wait=off \
 -nic none \
 -monitor stdio \
 "$@"
