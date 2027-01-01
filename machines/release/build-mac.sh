#!/bin/sh
# One macOS build of every kit binary, for Apple Silicon (arm64, into
# OUT/macos-arm64) or Intel Macs (amd64, into OUT/macos-x86_64): SDL (the
# default display) and Cocoa, Core Audio, vmnet, libssh (ssh in the serial
# BBS). Bundles the libraries into lib/, signs it all with the Developer
# ID and has Apple notarize it (sign-mac.sh), and lists each binary's
# features.
# arm64 links Homebrew's libraries. amd64 is cross-built on an Apple
# Silicon Mac with libraries that build-deps-mac.sh builds for macOS 13 and
# up (kept in $LEMU_DEPS, by default ~/Library/Caches/lemu-release); its
# feature lists and tests run under Rosetta.
# Feature set = everything the 40p, 7006, pseries, jensen and rm200 builds had;
# qemu-system-hppa (HP B160L), qemu-system-i386 (PC), qemu-system-sparc
# (SPARCstation 5), qemu-system-sparc64 (Ultra 5), qemu-system-m68k
# (Quadra 800), qemu-system-m88k (LUNA-88K), qemu-system-ia64 (Itanium),
# qemu-system-x86_64 (PC, q35), qemu-system-arm (Acorn Archimedes),
# qemu-system-aarch64 (virt) and qemu-system-riscv64 (virt) get the same.
# usage: build-mac.sh arm64|amd64 SRC OUT
set -e
[ $# -eq 3 ] || { echo "usage: $0 arm64|amd64 SRC OUT" >&2; exit 1; }
R=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$2" && pwd)
OUT=$(mkdir -p "$3" && cd "$3" && pwd)
J=$(sh $R/cpus.sh)
# LEMU_BINS="qemu-system-ARCH ..." builds only those binaries, for the kits of one machine
BINS=${LEMU_BINS:-"qemu-system-i386 qemu-system-ppc qemu-system-ppc64 qemu-system-alpha qemu-system-mips64el qemu-system-mips64 qemu-system-hppa qemu-system-sparc qemu-system-sparc64 qemu-system-m68k qemu-system-m88k qemu-system-ia64 qemu-system-x86_64 qemu-system-arm qemu-system-aarch64 qemu-system-riscv64"}
TARGETS=$(for b in $BINS; do printf '%s-softmmu,' "${b#qemu-system-}"; done)
# libaaruformat (AaruFormat images) is built with CMake
command -v cmake >/dev/null || { echo "cmake is needed: brew install cmake" >&2; exit 1; }
case $1 in
arm64)
    A=arm64 O=$OUT/macos-arm64 B=$OUT/build-mac-arm64
    export MACOSX_DEPLOYMENT_TARGET=15.0
    L=/opt/homebrew
    # ARM64 guests run on the Mac's own CPU (qemu-system-aarch64)
    HVF=--enable-hvf
    [ -e $L/opt/libssh/lib/libssh.dylib ] || { echo "libssh is needed: brew install libssh" >&2; exit 1; }
    ;;
amd64)
    A=x86_64 O=$OUT/macos-x86_64 B=$OUT/build-mac-x86_64 HVF=
    export MACOSX_DEPLOYMENT_TARGET=13.0
    L=${LEMU_DEPS:-$HOME/Library/Caches/lemu-release}/macos-x86_64
    sh $R/build-deps-mac.sh x86_64 $MACOSX_DEPLOYMENT_TARGET $L
    L=$(cd $L && pwd -P)
    # only the libraries built for x86_64; the cross file sends the
    # compilers -arch x86_64
    export PKG_CONFIG_LIBDIR=$L/lib/pkgconfig PKG_CONFIG_PATH= SDL2_CONFIG=$L/bin/sdl2-config
    ;;
*) echo "usage: $0 arm64|amd64 SRC OUT" >&2; exit 1 ;;
esac
sh $R/get-libaaruformat.sh $SRC
mkdir -p $B && cd $B
if [ $A = x86_64 ]; then
    set -- --cross-prefix= --cc="clang -arch x86_64" --cxx="clang++ -arch x86_64" \
        --objcc="clang -arch x86_64" --cpu=x86_64
else
    set --
fi
$SRC/configure "$@" --target-list=${TARGETS%,} \
  --without-default-features --enable-system --enable-tcg --enable-hmp \
  --enable-sdl --enable-cocoa --enable-coreaudio --enable-vmnet --enable-slirp --enable-pixman \
  --enable-fdt=internal --enable-vnc --enable-rdp --enable-vvfat --enable-qcow1 --enable-vdi --enable-vmdk \
  --enable-vpc --enable-vhdx --enable-qed --enable-bochs --enable-cloop --enable-dmg --enable-parallels \
  --enable-aaruformat --enable-libssh $HVF \
  --disable-docs --disable-werror --disable-capstone > configure.log
ninja -j$J $BINS > ninja.log
rm -rf $O && mkdir -p $O/lib && cp $BINS $O/ && cd $O
todo=$BINS
while [ -n "$todo" ]; do
  f=${todo%% *}; [ "$f" = "$todo" ] && todo= || todo=${todo#* }
  for d in $(otool -L "$f" | awk 'NR>1 {print $1}' | grep "^$L/"); do
    n=$(basename $d)
    [ -e lib/$n ] || { cp $d lib/ && chmod u+w lib/$n && todo="$todo lib/$n"; todo=${todo# }; }
    install_name_tool -change $d @executable_path/lib/$n "$f" 2>/dev/null
  done
done
# sdl2-compat loads SDL3 at run time from its own directory
if [ $A = arm64 ]; then
  install -m 644 "$(brew --prefix sdl3)/lib/libSDL3.0.dylib" lib/libSDL3.dylib
else
  install -m 644 "$L/lib/libSDL3.0.dylib" lib/libSDL3.dylib
fi
for l in lib/*; do install_name_tool -id @executable_path/$l $l 2>/dev/null; done
if otool -L $BINS lib/*.dylib | grep -q -e '/opt/homebrew' -e "$L/"; then
  echo "MISSING: a library is still linked from /opt/homebrew or $L"
  exit 1
fi
for f in $BINS lib/*.dylib; do
  [ "$(lipo -archs $f)" = $A ] || { echo "WRONG CPU: $f is $(lipo -archs $f), not $A"; exit 1; }
done
# so that macOS runs the kits without asking; SIGN=adhoc for builds that never go into a kit
sh $R/sign-mac.sh $O
# the newest macOS any of the files needs; README.txt says which macOS the kit runs on
for f in $BINS lib/*.dylib; do
  otool -l $f | awk '/LC_BUILD_VERSION/ {v=1} v && $1 == "minos" {print $2; exit}'
done | sort -t. -k1,1n -k2,2n | tail -1 | sed "s/^/needs macOS /; s/\$/ ($A)/"
for b in $BINS; do
  sh $R/features.sh $O/$b > $OUT/macos-$A-$b.features
done
echo "build macos-$A: OK"
