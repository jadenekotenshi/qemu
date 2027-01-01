#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# MIT's own xv6 for RISC-V, unchanged: 3 CPUs, 128 MB, virtio disk. It has only a serial
# console: this terminal. Ctrl-A x = quit, Ctrl-A c = QEMU monitor.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-riscv64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-riscv64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-riscv64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-riscv64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
exec "$q" \
 -name "xv6 MIT RISC-V VIRT" \
 -M virt -bios none -kernel kernel-mit -m 128M -smp 3 \
 -global virtio-mmio.force-legacy=false \
 -drive file=fs-mit.img,if=none,id=hd0,format=raw -device virtio-blk-device,drive=hd0,bus=virtio-mmio-bus.0 \
 -nographic \
 "$@"
