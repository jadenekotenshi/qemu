#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# PiXP RC1 (Windows XP Professional SP1 for ARM64) on QEMU's ARM64 virt machine: 4 CPUs,
# 2 GB RAM, NVMe disk, UEFI, ramfb screen, Intel 82574L network (e1000e), Intel HD audio,
# USB 3 keyboard and tablet. XP has drivers for these only, not for virtio.
cd "$(dirname "$0")" || exit 1
# On an Apple Silicon Mac XP runs on the Mac's own CPU (HVF). It needs QEMU's GICv2 there:
# with a GICv3 XP does not start, and Hypervisor.framework has only that (kernel-irqchip=off).
# Other computers emulate a Cortex-A72 (TCG).
cpu="-accel tcg,thread=multi -cpu cortex-a72"
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-aarch64 cpu="-accel hvf,kernel-irqchip=off -cpu host" ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-aarch64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-aarch64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-aarch64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# efivars.fd keeps the UEFI settings.
# Network: QEMU user mode NAT, DHCP. Remote Desktop: 127.0.0.1:6489 once it is turned on in XP.
exec "$q" \
 -name "Windows XP ARM64 VIRT" \
 -M virt,gic-version=2 $cpu -smp 4 -m 2G \
 -drive if=pflash,format=raw,readonly=on,file=bin/share/qemu/edk2-aarch64-code.fd \
 -drive if=pflash,format=raw,file=efivars.fd \
 -rtc base=localtime \
 -device ramfb \
 -device qemu-xhci -device usb-kbd -device usb-tablet \
 -drive file=pixp.qcow2,if=none,id=hd0,format=qcow2 -device nvme,serial=pixp,drive=hd0 \
 -device intel-hda -device hda-output \
 -nic user,model=e1000e,hostfwd=tcp:127.0.0.1:6489-:3389 \
 -monitor stdio \
 "$@"
