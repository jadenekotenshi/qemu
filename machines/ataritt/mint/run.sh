#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# FreeMiNT 1.19 on an Atari TT030 (ataritt): 68030, 68882, 10 MB ST-RAM,
# 256 MB TT-RAM, EtherNEC network, XaAES and TeraDesk, SpareMiNT 2.
#   ./run.sh                    the Crazy Dots II colour card (1024x768 in
#                               65K colours) and the TT's own mono screen
#   ./run.sh high               TT high, 1280x960 mono
#   VIDEO=high ./run.sh         the same as ./run.sh high
#   FWD=... ./run.sh            port forwards, QEMU hostfwd rules, comma separated,
#                               such as FWD=tcp:127.0.0.1:2222-:22 (default: none)
#   BBS_DIR=/path ./run.sh      the serial gateway's folder for file transfers
#                               (default: the files folder here)
#   BAUD=on ./run.sh            the serial gateway sends at the speed set in the
#                               terminal program, as a real line (default: off, fast)
#   MOUSE=grab ./run.sh         a relative mouse: click in the window to grab
#                               it (default: seamless, no grab while GEM runs)
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
case "${1-}" in
crazydots | high) VIDEO=$1 && shift ;;
esac
# rez= puts the mode in the NVRAM; C:\AUTO\CD2CHECK.PRG turns the card's
# programs on with the card and off without it.
case "${VIDEO:-crazydots}" in
crazydots) m=rez=high,vme-video=crazydots2,vme-video-mb=2 d="-display sdl" ;;
high) m=rez=high d= ;;
*) echo "VIDEO must be crazydots or high" >&2; exit 1 ;;
esac
case "${MOUSE:-seamless}" in
seamless) ;;
grab) m=$m,seamless=off ;;
*) echo "MOUSE must be seamless or grab" >&2; exit 1 ;;
esac
# TOS 3.06 (tos306us.img) starts the disk at SCSI ID 0; tt.nvram keeps the
# TT's NVRAM. The terminal holds the QEMU monitor.
# Network: QEMU user networking (NAT) on a net that fits the TT's fixed
# address: the TT is 192.168.1.124, the gateway (your computer) 192.168.1.1,
# DNS 192.168.1.3.
# Modem 1: the LEMU serial gateway (-chardev bbs): a "lemu>" prompt with file
# transfers (ZMODEM, YMODEM, XMODEM, Kermit), telnet, ssh and AT commands.
nic=user,model=atari-ethernec,net=192.168.1.0/24,host=192.168.1.1,dns=192.168.1.3
for f in $(echo "${FWD-}" | tr , ' '); do nic="$nic,hostfwd=$f"; done
dir=${BBS_DIR:-files}
mkdir -p files
exec "$q" \
	-name "FreeMiNT 1.19 68030 ATARI TT" \
	-M "ataritt,$m,stram=10,nvram=tt.nvram" -m 256 -bios tos306us.img \
	$d -monitor stdio \
	-drive file=mint.qcow2,format=qcow2,if=scsi,index=0 \
	-nic "$nic" \
	-chardev "bbs,id=modem1,dir=$dir,baud=${BAUD:-off}" -serial chardev:modem1 \
	"$@"
