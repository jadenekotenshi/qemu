#!/bin/sh
# Build every kit binary for the six platforms, one after the other: macOS
# arm64 and x86_64, Linux x86_64 and aarch64, Windows x86_64 and arm64. Each
# lands in OUT/<platform>, its log in OUT/<platform>.log and its exit code
# in OUT/rc. A build uses 4 CPUs, or $LEMU_BUILD_CPUS (cpus.sh).
# usage: buildall.sh SRC OUT
[ $# -eq 2 ] || { echo "usage: $0 SRC OUT" >&2; exit 1; }
SRC=$1 OUT=$2 D=$(cd "$(dirname "$0")" && pwd)
mkdir -p $OUT; : > $OUT/rc
# get libaaruformat first: without it no build can start
sh $D/get-libaaruformat.sh $SRC || exit 1
# run PLATFORM SCRIPT ARGS: one build
run() {
    p=$1; shift
    sh "$@" > $OUT/$p.log 2>&1; echo "$p $?" >> $OUT/rc
}
run macos-arm64 $D/build-mac.sh arm64 $SRC $OUT
run macos-x86_64 $D/build-mac.sh amd64 $SRC $OUT
run linux-x86_64 $D/build-linux.sh amd64 $SRC $OUT
run linux-aarch64 $D/build-linux.sh arm64 $SRC $OUT
run windows-x86_64 $D/build-windows.sh amd64 $SRC $OUT
run windows-arm64 $D/build-windows.sh arm64 $SRC $OUT
cat $OUT/rc
