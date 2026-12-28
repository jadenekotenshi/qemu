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
# The hardware of a Dell OptiPlex 160 as Dell UNIX sees it: Atom N270,
# 2 GB, SATA (AHCI), Broadcom BCM5784 Gigabit Ethernet, Intel HD audio,
# VESA video. QEMU's NAT network is 192.168.1.0/24: Dell UNIX gets
# 192.168.1.15 by DHCP, DNS is 192.168.1.1 and this computer 192.168.1.10.
# Dell UNIX was installed with this disk geometry: keep it.
exec "$q" \
 -name "Dell UNIX SVR4 2.2.1 Ultimate" \
 -M pc-q35-11.2 -cpu n270 -m 2048 \
 -rtc base=localtime -vga std \
 -device ich9-ahci,id=sata,addr=05.0 \
 -drive file=dellunix221.qcow2,if=none,id=hd0,format=qcow2 \
 -device ide-hd,drive=hd0,bus=sata.1,cyls=1015,heads=16,secs=63,bios-chs-trans=none \
 -device pcie-root-port,id=rp1,bus=pcie.0,addr=03.0,chassis=1,slot=1 \
 -netdev user,id=n0,net=192.168.1.0/24,host=192.168.1.10,dns=192.168.1.1,hostfwd=tcp:127.0.0.1:22231-:23 \
 -device bcm5784,netdev=n0,bus=rp1 \
 -device ich9-intel-hda,addr=0f.0 -device hda-output \
 -boot menu=off \
 -monitor stdio \
 "$@"
