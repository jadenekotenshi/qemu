#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# OpenVMS x86-64 V9.2-3 (VSI) on a q35 PC: 4 CPUs (TCG), 8 GB RAM, SATA disk
# (DKA0), empty SATA CD-ROM (DKA100), e1000 network (EIA0), standard VGA.
# Needs LEMU commit 1e65be3fb4 (BT flags): without it RMS fails at boot.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-x86_64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-x86_64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-x86_64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-x86_64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# UEFI (OVMF, bin/share/qemu/edk2-x86_64-code.fd) -> VSI Boot Manager -> VMS.
#   nvram.fd keeps the UEFI boot options and the Boot Manager's AUTOACTION BOOT.
# The window is the VMS console (OPA0). The terminal shows the Boot Manager
#   and the boot text only: VMS has no login there.
#   Ctrl-A c = QEMU monitor (again = back), Ctrl-A x = quit.
# VMS reads the clock as local time: -rtc base=localtime.
# EIA0 gets 10.0.2.15 by DHCP on QEMU user mode NAT.
#   ssh -p 9822 SYSTEM@127.0.0.1, telnet 127.0.0.1 9823.
exec "$q" \
 -name "OpenVMS 9.2-3 X86_64 Q35" \
 -M q35 -accel tcg,thread=multi -cpu max -smp 4 -m 8G -rtc base=localtime \
 -drive if=pflash,format=raw,readonly=on,file=bin/share/qemu/edk2-x86_64-code.fd \
 -drive if=pflash,format=raw,file=nvram.fd \
 -drive file=vms923.qcow2,if=none,id=hd0,format=qcow2 -device ide-hd,drive=hd0,bus=ide.0,bootindex=0 \
 -drive if=none,id=cd0,media=cdrom,readonly=on -device ide-cd,drive=cd0,bus=ide.1 \
 -nic user,model=e1000,hostfwd=tcp:127.0.0.1:9822-:22,hostfwd=tcp:127.0.0.1:9823-:23 \
 -serial mon:stdio \
 "$@"
