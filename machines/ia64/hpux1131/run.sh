#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# HP-UX 11i v3 (B.11.31) for Itanium on an HP rx2660: one Itanium 2 CPU, 4 GB RAM,
# LSI SAS1068 disk, Broadcom BCM5704 network, ATI ES1000 graphics with CDE,
# USB keyboard and mouse, serial console.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-ia64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-ia64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-ia64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The firmware is LEMU's EFI firmware (bin/share/qemu/ia64-firmware.bin).
# nvram.bin keeps the EFI boot options.
# The window shows the boot, then the CDE login. The terminal shows the
#   firmware and the boot loader, then a login of its own (getty on tty2p0).
#   Ctrl-A c = QEMU monitor (again = back), Ctrl-A x = quit.
# -use-usb-mouse-instead-of-tablet: the HP-UX X server takes a USB mouse,
#   not a tablet.
# guest_hwcursor=true: QEMU draws the mouse pointer into the screen, so it
#   does not jump. -global alone turns the card off, so -vga ati comes too.
#   Click in the window to use the mouse, Ctrl-Alt-G lets it go.
# An idle HP-UX halts the CPU (kctune idle_cpu_hint_enable=1), so QEMU uses
#   little host CPU.
# lan0 has the fixed address 10.0.2.15 (gateway 10.0.2.2, DNS 10.0.2.3) on
#   QEMU user mode NAT. telnet 127.0.0.1 6423, ssh -p 6422 root@127.0.0.1.
exec "$q" \
 -name "HP-UX 11.31 IA64 RX2660" \
 -M hp-rx2660,nvram=nvram.bin -m 4G \
 -vga ati -global ati-vga.guest_hwcursor=true \
 -use-usb-mouse-instead-of-tablet -serial mon:stdio \
 -drive file=hpux1131.qcow2,format=qcow2 \
 -drive media=cdrom,readonly=on \
 -nic user,hostfwd=tcp:127.0.0.1:6423-:23,hostfwd=tcp:127.0.0.1:6422-:22 \
 "$@"
