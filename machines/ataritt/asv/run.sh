#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Atari System V 1.1-06 on an Atari TT030 (ataritt): 68030, 68882, 10 MB ST-RAM,
# 256 MB TT-RAM (the disk has the Service Pack 1 TT-RAM patch), TT high resolution
# (1280 x 960 mono), Riebl network card.
#   ./run.sh                    boot ASV
#   FWD=... ./run.sh            other port forwards, QEMU hostfwd rules, comma separated
#                               (FWD= for none). Default: telnet 127.0.0.1 2337, rsh port
#                               2537 (the TT's 23 and 514)
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# TOS 3.06 (tos306us.img) starts the disk at SCSI ID 0. asv.nvram holds the
# TT's NVRAM. The Riebl card RAM is at VME 0xC10000, as ASV wants it.
# -icount shift=auto: the guest clock counts instructions. ASV times its
# delay loop with the MFP timer at boot; on the host clock a moment that
# QEMU or the host held the CPU back could spoil it, and the boot hung.
# The terminal holds the TT's serial port (the boot loader and the console
# messages) and the QEMU monitor: Ctrl-A C switches.
# Network: QEMU user networking (NAT). ASV en0 is 10.0.2.15, gateway 10.0.2.2.
# Log in as root, no password. Shut down with init 0.
FWD=${FWD-tcp:127.0.0.1:2337-:23,tcp:127.0.0.1:2537-:514}
nic=user,model=atari-riebl
for f in $(echo "$FWD" | tr , ' '); do nic="$nic,hostfwd=$f"; done
exec "$q" \
	-name "Atari System V 68030 ATARI TT" \
	-M ataritt,nvram=asv.nvram,riebl-addr=0xc10000 -m 256 -bios tos306us.img \
	-icount shift=auto \
	-serial mon:stdio \
	-drive file=asv.qcow2,format=qcow2,if=scsi,index=0 \
	-nic "$nic" \
	"$@"
