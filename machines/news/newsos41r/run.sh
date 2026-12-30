#!/bin/sh
# NEWS-OS 4.1R on the Sony NEWS NWS-3260. Needs newsos41r.img and the folder
# nws3260 with the files of MAME's nws3260.zip. See ../README.md.
cd "$(dirname "$0")" || exit 1
now=$(date -u -v-28y +%Y-%m-%dT%H:%M:%S 2>/dev/null ||
	date -u -d '28 years ago' +%Y-%m-%dT%H:%M:%S)
exec "${QEMU:-qemu-system-mips64}" \
	-name "NEWS-OS 4.1R MIPS NWS-3260" \
	-M nws3260,autoboot=on \
	-L nws3260 \
	-rtc base="$now" \
	-drive file=newsos41r.img,format=raw,if=none,id=hd \
	-device scsi-hd,drive=hd,scsi-id=0,vendor=HITACHI,product=DK516C,ver=CS01 \
	-nic user \
	-monitor stdio \
	"$@"
