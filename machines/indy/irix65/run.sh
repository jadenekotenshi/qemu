#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# IRIX 6.5.22 on an SGI Indy (IP24): R5000 180 MHz, 256 MB RAM, Newport graphics at 1280x1024
# with 24-bit colour, HAL2 sound.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-mips64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-mips64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-mips64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-mips64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The machine starts from SGI's PROM, ip24prom.bin (512 KB, not in the QEMU source). nvram.bin
# holds the clock chip's NVRAM: the PROM's settings and the Ethernet address.
# Notes: machines/indy/README.md in the QEMU source.
# The disk is SCSI ID 1, the CD-ROM drive ID 4. CD=file.iso ./run.sh puts a CD in the drive;
#   IRIX mounts it on /CDROM.
# NOGRAPHIC=1 ./run.sh   no screen: the console is serial port 1, in this terminal.
# host-gl=on: IRIX programs draw with this computer's OpenGL (machines/indy/hostgl in the QEMU
#   source). HOSTGL=off ./run.sh leaves all drawing to SGI's library and the emulated graphics.
# CPU=R4400SC ./run.sh   the 150 MHz R4400. It can't run MIPS IV programs, such as gcc.
# Network: QEMU user networking (NAT). IRIX asks DHCP and gets 192.168.0.15, gateway
#   192.168.0.1, DNS 192.168.0.3. telnet port 45365 and rsh port 45366 on this host
#   reach the guest.
# Shut down with "shutdown -y -g0 -i0 -p", or "system_powerdown" in the monitor (the power
#   button); QEMU ends when IRIX is down. "init 0" only halts IRIX.
# The terminal holds the QEMU monitor (NOGRAPHIC: Ctrl-A c switches to it).
if [ -n "$NOGRAPHIC" ]; then
	set -- -machine graphics=off -display none -serial mon:stdio "$@"
else
	set -- -monitor stdio "$@"
fi
exec "$q" \
	-name "IRIX 6.5 MIPS INDY" \
	-M "indy,nvram=nvram.bin,host-gl=${HOSTGL:-on}" -cpu "${CPU:-R5000}" \
	-bios ip24prom.bin -m 256 \
	-drive file=irix65.qcow2,format=qcow2,if=scsi,unit=1 \
	-drive "if=scsi,unit=4,media=cdrom,readonly=on${CD:+,format=raw,file=$CD}" \
	-nic user,net=192.168.0.0/24,host=192.168.0.1,dns=192.168.0.3,hostfwd=tcp:127.0.0.1:45365-192.168.0.15:23,hostfwd=tcp:127.0.0.1:45366-192.168.0.15:514 \
	"$@"
