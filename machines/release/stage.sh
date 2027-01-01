#!/bin/sh
# Make per-binary folders for the kit pack scripts from one build (OUT of
# buildall.sh). i386, ppc, ppc64, alpha, hppa, sparc, sparc64, m68k, m88k, ia64, x86_64, arm, aarch64, riscv64: STAGE/<bin>/<platform> holds only that
# binary and lib/ (macOS, Linux), or that .exe, the DLLs and share/
# (Windows), as cp -c clones. mips: links to the six platform folders;
# rm200/release/pack.sh copies only the binary it is given.
# usage: stage.sh OUT STAGE
set -e
[ $# -eq 2 ] || { echo "usage: $0 OUT STAGE" >&2; exit 1; }
ONE=$(cd "$1" && pwd); T=$2
PLATFORMS="macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64 windows-x86_64 windows-arm64"
for p in $PLATFORMS; do
    [ -d "$ONE/$p" ] || { echo "$0: no $ONE/$p: did its build fail?" >&2; exit 1; }
done
rm -rf "$T"; mkdir -p "$T/mips"
# only the binaries that the build made (LEMU_BINS)
ARCHS=
for b in i386 ppc ppc64 alpha hppa sparc sparc64 m68k m88k ia64 x86_64 arm aarch64 riscv64; do
    [ ! -f "$ONE/macos-arm64/qemu-system-$b" ] || ARCHS="$ARCHS $b"
done
for b in $ARCHS; do
    for p in $PLATFORMS; do
        mkdir -p "$T/$b/$p"
        for f in "$ONE/$p"/*; do
            case ${f##*/} in
            qemu-system-$b|qemu-system-$b.exe) ;;
            qemu-system-*) continue ;;
            esac
            cp -cR "$f" "$T/$b/$p/"
        done
    done
done
for p in $PLATFORMS; do
    ln -s "$ONE/$p" "$T/mips/$p"
done
for b in $ARCHS; do
    for p in $PLATFORMS; do
        printf '%s/%s: %s files  ' $b $p "$(find "$T/$b/$p" -type f | wc -l | tr -d ' ')"
    done
    echo
done
