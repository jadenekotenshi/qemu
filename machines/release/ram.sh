#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Keep a container's files in memory, for a Docker disk that is full: an
# overlay on a tmpfs takes all that the container writes outside its volumes.
# The images must already be there. LEMU_BUILD_RAM=1 turns it on in
# build-linux.sh, build-windows.sh and ltest-ppc.sh. It is off by default: a
# build needs several GB of Docker's memory, and the mount needs SYS_ADMIN.
# usage: ram.sh --docker       print the options for docker run
#        ram.sh COMMAND ...    in the container: run COMMAND on the overlay
set -e
if [ "$1" = --docker ]; then
    echo "--tmpfs /r:exec,dev,size=32g --cap-add SYS_ADMIN --security-opt apparmor=unconfined"
    exit
fi
mkdir /r/upper /r/work /r/root
mount -t overlay overlay -o lowerdir=/,upperdir=/r/upper,workdir=/r/work /r/root
for d in /proc /sys /dev /src /work /out /kit; do
    [ -d $d ] || continue
    mkdir -p /r/root$d
    mount --rbind $d /r/root$d
done
# Docker mounts these files, so the overlay shows the image's empty ones
for f in resolv.conf hosts hostname; do
    cat /etc/$f > /r/root/etc/$f
done
exec chroot /r/root "$@"
