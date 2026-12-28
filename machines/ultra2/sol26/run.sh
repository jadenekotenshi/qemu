#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Solaris 2.6 on a Sun Ultra 2 (sun4u, SBus): UltraSPARC-II, 1 GB RAM, SCSI disk and a Creator3D
# at 1280x1024. The disk is sol26.qcow2 in this folder. Notes: machines/ultra2/README.md in
# the QEMU source.
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-sparc64 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-sparc64 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-sparc64 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-sparc64 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# QEMU=/path/to/qemu-system-sparc64 ./run.sh   another QEMU, such as a build of this tree.
# Screen: the Creator with a Sun type 5 keyboard and a Sun mouse. The console is there: the
#   ok prompt, the boot, then the desktop login.
# Terminal: ttya and the QEMU monitor. Ctrl-A c switches between them, Ctrl-A x quits.
#   NOGRAPHIC=1 ./run.sh   no screen: the console is on ttya in this terminal.
#   CD=/full/path/file.iso ./run.sh   a CD in a drive at SCSI target 6 (c0t6d0).
#   ./run.sh -smp 2   a second CPU. An idle guest then keeps almost two host cores busy.
# Network: QEMU user networking (NAT). Solaris has the fixed address 10.0.2.15, gateway
#   10.0.2.2. Telnet: port 42026 on this host.
if [ -n "$NOGRAPHIC" ]; then
	set -- -M ultra2 -nographic "$@"
else
	set -- -M ultra2,creator=on -serial mon:stdio "$@"
fi
exec "${QEMU:-$q}" \
	-name "Solaris 2.6 SPARC ULTRA2" \
	-m 1024 \
	-drive file=sol26.qcow2,if=scsi,bus=0,unit=0,format=qcow2 \
	${CD:+-drive "file=$CD,if=scsi,bus=0,unit=6,media=cdrom,readonly=on,format=raw"} \
	-nic user,hostname=sol26,hostfwd=tcp:127.0.0.1:42026-:23 \
	"$@"
