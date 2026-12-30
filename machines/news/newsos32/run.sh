#!/bin/sh
# NEWS-OS 3.2 on the Sony NEWS PWS-1560. Needs newsos32.img and the folder
# nws1580 with the files of MAME's nws1580.zip. See ../README.md.
cd "$(dirname "$0")" || exit 1
now=$(date -u -v-28y +%Y-%m-%dT%H:%M:%S 2>/dev/null ||
	date -u -d '28 years ago' +%Y-%m-%dT%H:%M:%S)
exec "${QEMU:-qemu-system-m68k}" \
	-name "NEWS-OS 3.2 68030 PWS-1560" \
	-M nws1580,model=pws1560,autoboot=on \
	-L nws1580 \
	-rtc base="$now" \
	-drive file=newsos32.img,format=raw,if=none,id=hd \
	-device scsi-hd,drive=hd,scsi-id=0,vendor=CDC,product=94171-9,ver=5950 \
	-nic user \
	-monitor stdio \
	"$@"
