#!/bin/sh
# NEWS-OS 3.3 on the Sony NEWS NWS-1580. Needs newsos33.img and the folder
# nws1580 with the files of MAME's nws1580.zip. See ../README.md.
cd "$(dirname "$0")" || exit 1
now=$(date -u -v-28y +%Y-%m-%dT%H:%M:%S 2>/dev/null ||
	date -u -d '28 years ago' +%Y-%m-%dT%H:%M:%S)
exec "${QEMU:-qemu-system-m68k}" \
	-name "NEWS-OS 3.3 68030 NWS-1580" \
	-M nws1580,autoboot=on \
	-L nws1580 \
	-rtc base="$now" \
	-drive file=newsos33.img,format=raw,if=none,id=hd \
	-device scsi-hd,drive=hd,scsi-id=0,vendor=HITACHI,product=DK515C,ver=CS01 \
	-nic user \
	-monitor stdio \
	"$@"
