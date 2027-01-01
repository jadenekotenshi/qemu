#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# xv6 (MIT's teaching Unix) on QEMU's RISC-V virt machine: 3 CPUs, 128 MB, virtio disk,
# network, keyboard and tablet, ramfb screen. This kernel has TCP/IP (microps) and a
# screen. ./run-mit.sh starts MIT's own kernel, unchanged.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-riscv64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-riscv64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-riscv64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-riscv64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The shell is in the window and in the terminal. Ctrl-A c = QEMU monitor, Ctrl-A x = quit.
# The kernel looks for each virtio device on a fixed bus number.
# Network: QEMU user mode NAT. init sets 10.0.2.15. tcpecho: telnet 127.0.0.1 10907.
exec "$q" \
 -name "xv6 RISC-V VIRT" \
 -M virt -bios none -kernel kernel -m 128M -smp 3 \
 -global virtio-mmio.force-legacy=false \
 -drive file=fs.img,if=none,id=hd0,format=raw -device virtio-blk-device,drive=hd0,bus=virtio-mmio-bus.0 \
 -netdev user,id=net0,hostfwd=tcp:127.0.0.1:10907-:7 \
 -device virtio-net-device,netdev=net0,csum=off,gso=off,guest_csum=off,bus=virtio-mmio-bus.1 \
 -device ramfb \
 -device virtio-keyboard-device,bus=virtio-mmio-bus.2 \
 -device virtio-tablet-device,bus=virtio-mmio-bus.3 \
 -serial mon:stdio \
 "$@"
