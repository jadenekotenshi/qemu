#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Print how many CPUs one build may use: $LEMU_BUILD_CPUS, or 4, so the
# computer stays usable during a build. The builds give the number to
# ninja -j. With "docker" it is also good for docker run --cpus: no more
# than Docker has.
# usage: cpus.sh [docker]
c=${LEMU_BUILD_CPUS:-4}
case $c in
''|*[!0-9]*|0*) echo "LEMU_BUILD_CPUS must be a whole number, 1 or more" >&2; exit 1 ;;
esac
if [ "$1" = docker ]; then
    n=$(docker info -f '{{.NCPU}}')
    [ -n "$n" ] && [ "$c" -gt "$n" ] && c=$n
fi
echo "$c"
