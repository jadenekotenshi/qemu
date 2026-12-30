#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# NetBSD/atari 6.1.4 on an Atari TT030 (ataritt): 68030, 68882, 10 MB ST-RAM,
# 64 MB TT-RAM, TT high resolution (1280 x 960 mono), EtherNEC network card on the cartridge port.
#   ./run.sh                    boot NetBSD
#   ./run-crazydots.sh          also a Crazy Dots II colour card (2 MB) in a second window:
#                               startcd2 starts X on it, 1600 x 1200 in 256 colours
#                               (the same: ./run.sh crazydots, VIDEO=crazydots ./run.sh)
#   MONITOR=color ./run.sh      colour monitor: 640 x 400 console (no X11)
#   FWD=... ./run.sh            other port forwards, QEMU hostfwd rules, comma separated
#                               (FWD= for none). Default: telnet 127.0.0.1 2339, rsh port
#                               2539 (the TT's 23 and 514)
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# TOS 3.06 (tos306us.img) starts the disk at SCSI ID 0. NetBSD wants UTC in the
# TT's clock (rtc-utc=on).
# The terminal holds the TT's serial port (Modem 1, a login) and the QEMU
# monitor: Ctrl-A C switches.
# Network: QEMU user networking (NAT). NetBSD ne0 is 10.0.2.15, gateway 10.0.2.2.
# Log in as root, no password. Shut down with shutdown -h now.
case "${1-}" in
crazydots) VIDEO=$1 && shift ;;
esac
case "${VIDEO-}" in
"") v= d= ;;
crazydots) v=,vme-video=crazydots2,vme-video-mb=2 d="-display sdl" ;;
*) echo "VIDEO must be crazydots or empty" >&2; exit 1 ;;
esac
FWD=${FWD-tcp:127.0.0.1:2339-:23,tcp:127.0.0.1:2539-:514}
nic=user,model=atari-ethernec
for f in $(echo "$FWD" | tr , ' '); do nic="$nic,hostfwd=$f"; done
exec "$q" \
	-name "NetBSD 6.1.4 68030 ATARI TT" \
	-M "ataritt,rtc-utc=on,monitor=${MONITOR:-mono}$v" -m 64 -bios tos306us.img \
	$d -serial mon:stdio \
	-drive file=netbsd614.qcow2,format=qcow2,if=scsi,index=0 \
	-nic "$nic" \
	"$@"
