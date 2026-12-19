#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Installs OS/2 for PowerPC Beta 1 from the CD into hd0.img (540 MiB) and makes
# cd-nb.iso (the same CD with its boot block zeroed) so that run.sh boots the
# installed HD and not the CD. The Blast utility's questions are on the SCREEN
# and yours to answer (y then Enter, twice - see install.md); the bootloader
# auto-boots from the CD after a short countdown, and COM1 is only watched for
# the kernel's db> prompts (the beta's vm_map.c wiring assertion, benign), which
# each get a c.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-ppc ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-ppc ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-ppc ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
ISO=os2-ppc-b1-cd1-os.iso
HD=hd0.img
NB=cd-nb.iso
for f in fw/P12H0456.IMG nvram.bin "$ISO"; do
	[ -f "$f" ] || { echo "$f not found in this folder (see README.txt)" >&2; exit 1; }
done
if [ -f $HD ]; then
	echo "$HD already exists - it may hold an installed system." >&2
	echo "Move it away first if you really want to reinstall." >&2
	exit 1
fi

# 540 MiB is the validated size: the Blast fdisk needs 521 MiB for its fixed
# 300+200+20 MiB layout plus one spare cylinder, and silently skips the boot
# partition below that (the install then "completes" but the disk never boots).
echo "$HD: creating a new empty 540 MiB disk"
case "$(uname -s)" in
Darwin) mkfile -n 540m $HD ;;
*) truncate -s 540M $HD ;;
esac

echo "$NB: creating a non-bootable copy of the CD (first 32 KB zeroed)"
cp -c "$ISO" "$NB" 2>/dev/null || cp --reflink=auto "$ISO" "$NB"
dd if=/dev/zero of="$NB" bs=512 count=64 conv=notrunc 2>/dev/null

mkdir -p logs
LOG=logs/com1.log
SOCK=logs/com1.sock
rm -f $LOG $SOCK

# COM1 babysitter: the bootloader auto-boots from the CD after a short countdown
# (pressing ENTER early would enter its interactive manual mode and stall), so
# nothing is sent to it. The only intervention is one c per kernel assertion -
# counting them keeps old db> prompts from being answered twice.
babysit() (
	export LC_ALL=C
	while [ ! -S $SOCK ]; do sleep 0.2; done
	asserts=0
	while :; do
		a=$(grep -c 'Assertion failed' $LOG 2>/dev/null)
		a=${a:-0}
		if [ "$a" -gt "$asserts" ]; then
			sleep 1
			printf 'c\n'
			asserts=$a
		fi
		sleep 0.4
	done | nc -U $SOCK > /dev/null 2>&1
)
babysit &
BB=$!
trap 'kill $BB 2>/dev/null' EXIT INT TERM

echo
echo "The screen will ask (type the key, then press Enter - the prompts are"
echo "line-based, a lone keypress is not enough):"
echo "  'Do you want to run fdisk and format (Y or N)?'   ->  y"
echo "  'WARNING: ... completely erase your hard disk ...' ->  y"
echo "IMPORTANT: due to a bug, the installer treats any answer other than"
echo "y as a no, and the installation then fails with 'FS Mount failed'."
echo "COM1 (logs/com1.log) is watched automatically; kernel db> prompts get c."
echo "When the screen says 'Install complete, Please turn computer off.',"
echo "quit QEMU (type quit in this terminal)."
echo
# SDL on macOS drops the click that focuses a window
export SDL_MOUSE_FOCUS_CLICKTHROUGH=1
"$q" \
 -name "OS/2 Beta 1 POWERPC 40P" \
 -M 40p,vga-bar=on -cpu 601 -m 128 \
 -bios fw/P12H0456.IMG \
 -drive file=nvram.bin,if=none,id=nvram,format=raw -global isa-m48t59.drive=nvram \
 -global mc146818rtc.base_year=1900 \
 -vga none -device s3-trio,model=1,vram_size_mb=2 \
 -global lsi53c810.select-latency-us=200 -global lsi53c810.select-timeout=on \
 -global raven-pcihost.prep-non-contiguous-io=on \
 -monitor stdio \
 -chardev socket,id=com1,path=$SOCK,server=on,wait=off,logfile=$LOG -serial chardev:com1 \
 -drive file=$HD,if=none,id=hd0,format=raw \
 -device scsi-hd,drive=hd0,scsi-id=6 \
 -drive file=$ISO,if=none,id=cd0,format=raw,readonly=on \
 -device scsi-cd,drive=cd0,scsi-id=3 \
 "$@"
kill $BB 2>/dev/null

echo
sig=$(LC_ALL=C dd if=$HD bs=1 skip=510 count=2 2>/dev/null | LC_ALL=C od -An -tx1 | tr -d ' \n')
if [ "$sig" != "55aa" ]; then
	echo "$HD: no MBR signature - the install did not complete." >&2
	echo "Delete $HD and $NB and start over." >&2
	exit 1
fi
p3=$(LC_ALL=C dd if=$HD bs=1 skip=482 count=1 2>/dev/null | LC_ALL=C od -An -tx1 | tr -d ' \n')
if [ "$p3" != "41" ]; then
	echo "$HD: the PReP boot partition (type 0x41) is MISSING." >&2
	echo "The install disk is too small or the fdisk was skipped - see install.md." >&2
	exit 1
fi
echo "$HD: MBR ok (55 AA), PReP boot partition present."
if command -v mdir >/dev/null 2>&1; then
	echo "FAT root of the installed disk:"
	mdir -i $HD@@32s ::/ 2>/dev/null | sed -n '2,12p'
fi
LC_ALL=C ls -l $HD
echo "Install done. Run ./run.sh to boot the installed OS/2."
