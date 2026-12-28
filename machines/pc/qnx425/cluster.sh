#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
cd "$(dirname "$0")" || exit 1
case "$(uname -s)-$(uname -m)" in
Darwin-arm64) q=bin/macos-arm64/qemu-system-i386 ;;
Darwin-x86_64) q=bin/macos-x86_64/qemu-system-i386 ;;
Linux-x86_64) q=bin/linux-x86_64/qemu-system-i386 ;;
Linux-aarch64) q=bin/linux-aarch64/qemu-system-i386 ;;
*) echo "No QEMU binary for $(uname -sm)" >&2; exit 1 ;;
esac
# Four QNX 4.25 nodes on a private LAN, one window each: a QNX network
# (FLEET). Node 1 is the PC of run.sh, from its disk qnx425.qcow2. Nodes 2
# to 4 boot node2.qcow2 to node4.qcow2: overlays of qnx425.qcow2 that hold
# only their own boot image (/.boot, with the node number). All four run as
# snapshots, so none writes qnx425.qcow2, which the others read: what they
# write is gone when they stop. Install things with run.sh: then every node
# has them.
# Node 1 is the hub: QEMU's user network (telnet 127.0.0.1:22425, as in
# run.sh) and a TCP stream on 127.0.0.1:22442 to 22444 for each other node.
# Close the windows, or press Ctrl-C here, to stop them.
pc="-nodefaults -M pc,vmport=on -cpu pentium3 -m 256 -rtc base=localtime
 -vga vmware -global piix3-ide.bios-bus-master=on
 -global pcnet.bios-bus-master=on -device ide-hd,drive=hd0,bus=ide.0,unit=0"
n1="-netdev user,id=u,hostfwd=tcp:127.0.0.1:22425-:23
 -netdev hubport,id=hu,hubid=0,netdev=u
 -netdev hubport,id=hn,hubid=0 -device pcnet,netdev=hn,mac=52:54:00:04:25:11"
for n in 2 3 4; do
	n1="$n1 -netdev stream,id=s$n,server=on,addr.type=inet,addr.host=127.0.0.1,addr.port=2244$n
 -netdev hubport,id=h$n,hubid=0,netdev=s$n"
done
"$q" -name "QNX 4.25 node 1" $pc $n1 \
 -drive file=qnx425.qcow2,if=none,id=hd0,format=qcow2,snapshot=on \
 -drive "if=none,id=cd0,media=cdrom,readonly=on${CD:+,file=$CD}" \
 -device ide-cd,drive=cd0,bus=ide.1,unit=0 "$@" &
pids=$!
sleep 1
for n in 2 3 4; do
	"$q" -name "QNX 4.25 node $n" $pc \
	 -drive file=node$n.qcow2,if=none,id=hd0,format=qcow2,snapshot=on \
	 -netdev stream,id=s,server=off,addr.type=inet,addr.host=127.0.0.1,addr.port=2244$n,reconnect-ms=1000 \
	 -device pcnet,netdev=s,mac=52:54:00:04:25:1$n "$@" &
	pids="$pids $!"
done
trap 'kill $pids 2>/dev/null' INT TERM
wait
