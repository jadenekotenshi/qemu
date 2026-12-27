#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# NCR UNIX 3.01 on an NCR Tower 1632 (tower1632): 68010, 4 MB RAM.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-m68k ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-m68k ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-m68k ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-m68k ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# The console is this terminal; Ctrl-A C switches to the QEMU monitor.
# Log in as root, no password. Stop UNIX first: log in as shutdown, item 3.
# BATTERY=1 keeps the RAM in ram.img, as the Tower's battery does. In the
# monitor, system_powerdown and quit; the next BATTERY=1 ./run.sh goes on
# from there. A start without BATTERY deletes ram.img: an old one must never
# meet a newer disk.
# WINDOW=1 opens a window with the console; the monitor is then this terminal.
console="-display none -serial mon:stdio"
[ -n "$WINDOW" ] && console="-display sdl -serial vc:80Cx25C -monitor stdio"
machine=tower1632
if [ -n "$BATTERY" ]; then
    machine=tower1632,memory-backend=ram
    set -- -object memory-backend-file,id=ram,size=4M,mem-path=ram.img,share=on "$@"
else
    rm -f ram.img
fi
exec "$q" \
	-name "NCR UNIX 3.01 Tower 1632" \
	-M "$machine" -m 4 \
	-drive file=ncrunix301.qcow2,format=qcow2,if=ide \
	-drive if=floppy \
	$console \
	"$@"
