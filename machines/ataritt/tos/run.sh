#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# TOS 3.06 on an Atari TT030 (ataritt): 68030, 68882, 10 MB ST-RAM, 256 MB TT-RAM,
# EtherNEC network, Geneva and NeoDesk.
#   ./run.sh                    the Crazy Dots II colour card (up to 1280x800 in
#                               256 colours) and the TT's own mono screen: 2 windows
#   ./run.sh high               TT high, 1280x960 mono
#   ./run.sh mid                TT medium, 640x480 in 16 colours
#   ./run.sh low                TT low, 320x480 in 256 colours
#   VIDEO=low ./run.sh          the same as ./run.sh low
#   FWD=... ./run.sh            port forwards, QEMU hostfwd rules, comma separated,
#                               such as FWD=tcp:127.0.0.1:2121-:21 (default: none)
#   BBS_DIR=/path ./run.sh      the serial gateway's folder for file transfers
#                               (default: the files folder here)
#   BAUD=on ./run.sh            the serial gateway sends at the speed set in the
#                               terminal program, as a real line (default: off, fast)
#   MOUSE=grab ./run.sh         a relative mouse: click in the window to grab
#                               it (default: seamless, no grab while GEM runs)
#   HOST_DIR=/path ./run.sh     a folder of your computer as drive H: in TOS:
#                               files, folders and programs (default: none)
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
case "${1-}" in
crazydots | high | mid | low) VIDEO=$1 && shift ;;
esac
# rez= puts the mode in the NVRAM; C:\AUTO\CD2CHECK.PRG sets Geneva's
# resolution to it at boot. TT low and medium are a TT colour monitor.
case "${VIDEO:-crazydots}" in
crazydots) m=rez=high,vme-video=crazydots2,vme-video-mb=2 d="-display sdl" ;;
high | mid | low) m=rez=$VIDEO d= ;;
*) echo "VIDEO must be crazydots, high, mid or low" >&2; exit 1 ;;
esac
case "${MOUSE:-seamless}" in
seamless) ;;
grab) m=$m,seamless=off ;;
*) echo "MOUSE must be seamless or grab" >&2; exit 1 ;;
esac
if [ -n "${HOST_DIR-}" ]; then
	[ -d "$HOST_DIR" ] || { echo "HOST_DIR $HOST_DIR is not a folder" >&2; exit 1; }
	m="$m,hostfs=$(printf %s "$HOST_DIR" | sed 's/,/,,/g')"
fi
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
	-name "Atari TOS 3.06 68030 ATARI TT" \
	-M "ataritt,$m,stram=10,nvram=tt.nvram" -m 256 -bios tos306us.img \
	$d -monitor stdio \
	-drive file=tos.qcow2,format=qcow2,if=scsi,index=0 \
	-nic "$nic" \
	-chardev "bbs,id=modem1,dir=$dir,baud=${BAUD:-off}" -serial chardev:modem1 \
	"$@"
