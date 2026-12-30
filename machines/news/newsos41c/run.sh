#!/bin/sh
# NEWS-OS 4.1C on the Sony NEWS NWS-1250. Needs newsos41c.img and the folder
# nws1250 with the files of MAME's nws1250.zip. See ../README.md.
cd "$(dirname "$0")" || exit 1
now=$(date -u -v-28y +%Y-%m-%dT%H:%M:%S 2>/dev/null ||
	date -u -d '28 years ago' +%Y-%m-%dT%H:%M:%S)
exec "${QEMU:-qemu-system-m68k}" \
	-name "NEWS-OS 4.1C 68030 NWS-1250" \
	-M nws1250,autoboot=on \
	-L nws1250 \
	-rtc base="$now" \
	-drive file=newsos41c.img,format=raw,if=none,id=hd \
	-device scsi-hd,drive=hd,scsi-id=0,vendor=HITACHI,product=DK516C,ver=CS01 \
	-nic user \
	-monitor stdio \
	"$@"
