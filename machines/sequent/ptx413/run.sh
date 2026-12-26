#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# DYNIX/ptx V4.1.3 on LEMU's Sequent EISA machine. There is no kit: this is
# an example. The window is the console. telnet 127.0.0.1 23413 logs in.
# ./run.sh -drive if=none,id=t0,format=raw,file=X.tap -device scsi-tape,scsi-id=6,drive=t0
# adds a tape: /dev/rmt/tm0.
cd "$(dirname "$0")" || exit 1
exec "${QEMU:-qemu-system-i386}" \
 -name "DYNIX/ptx V4.1.3 i486 Sequent EISA" \
 -M sequent-els -m 64 \
 -drive if=scsi,index=0,format=raw,file=dynixptx.img \
 -nic user,model=wd8003,hostfwd=tcp:127.0.0.1:23413-:23,hostfwd=udp:127.0.0.1:10177-:177 \
 -monitor stdio \
 "$@"
