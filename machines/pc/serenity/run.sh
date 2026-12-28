#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SerenityOS (git master, x86_64) on a PC (i440fx): 4 GB RAM, NVMe disk, virtio-gpu screen,
# Intel HDA sound, Intel PRO/1000 network, UEFI. SerenityOS uses 1 CPU (its smp=on panics).
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-x86_64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-x86_64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-x86_64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-x86_64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# UEFI (OVMF, bin/share/qemu/edk2-x86_64-code.fd) starts Kernel.efi from the disk's EFI
#   partition; its cmdline.txt holds the kernel command line.
# Mouse: absolute. The SerenityOS kernel drives the VMware backdoor (vmmouse, on the PC
#   by default), so the window never grabs the pointer.
# The terminal shows the firmware and boot messages only (no login there).
#   Ctrl-A c = QEMU monitor (again = back), Ctrl-A x = quit.
# Network: 10.0.2.15 by DHCP on QEMU user mode NAT. ssh -p 5522 anon@127.0.0.1 (password foo).
exec "$q" \
 -name "SerenityOS X86_64 PC" \
 -M pc -accel tcg,thread=multi -cpu max,-x2apic -smp 2 -m 4G \
 -drive if=pflash,format=raw,readonly=on,file=bin/share/qemu/edk2-x86_64-code.fd \
 -drive file=serenity.qcow2,if=none,id=hd0,format=qcow2 -device nvme,serial=serenity,drive=hd0 \
 -vga none -device virtio-gpu-pci \
 -device virtio-rng-pci \
 -device ich9-intel-hda -device hda-output \
 -nic user,model=e1000,hostfwd=tcp:127.0.0.1:5522-:22 \
 -serial mon:stdio \
 "$@"
