#!/bin/sh
# One Windows build of every kit binary, cross-built on Fedora 43 in
# Docker, for x64 (amd64, into OUT/windows-x86_64) or ARM64 (arm64, into
# OUT/windows-arm64): bundle the DLLs and keymaps.
# amd64: Fedora's MinGW gcc and libraries, and libssh built from source.
# arm64: the llvm-mingw toolchain (clang, lld) and the libraries of MSYS2's
# CLANGARM64 environment, which use the same C runtime (UCRT). The newest
# MSYS2 packages are used, checked against the sha256 in MSYS2's package
# list; the log names them.
# The Windows builds are not run, so the check reads the configure summary,
# looks for the git id in each binary, and checks that each DLL left out
# comes with Windows.
# usage: build-windows.sh amd64|arm64 SRC OUT
set -e
# LEMU_BINS="qemu-system-ARCH ..." builds only those binaries, for the kits of one machine
BINS=${LEMU_BINS:-"qemu-system-i386 qemu-system-ppc qemu-system-ppc64 qemu-system-alpha qemu-system-mips64el qemu-system-mips64 qemu-system-hppa qemu-system-sparc qemu-system-sparc64 qemu-system-m68k qemu-system-m88k qemu-system-ia64 qemu-system-x86_64 qemu-system-arm qemu-system-aarch64 qemu-system-riscv64"}
TARGETS=$(for b in $BINS; do printf '%s-softmmu,' "${b#qemu-system-}"; done)
if [ "$1" != --container ]; then
    [ $# -eq 3 ] && { [ "$1" = amd64 ] || [ "$1" = arm64 ]; } ||
        { echo "usage: $0 amd64|arm64 SRC OUT" >&2; exit 1; }
    mkdir -p "$3"
    sh "$(dirname "$0")/get-libaaruformat.sh" "$2"
    c=$(sh "$(dirname "$0")/cpus.sh" docker)
    # LEMU_BUILD_RAM=1: the container's files in memory, for a full Docker disk
    opts= ram=
    if [ "$LEMU_BUILD_RAM" = 1 ]; then
        opts=$(sh "$(dirname "$0")/ram.sh" --docker) ram="sh /work/ram.sh"
    fi
    exec docker run --rm $opts --cpus "$c" -e "LEMU_BUILD_CPUS=$c" -e "LEMU_BINS=$LEMU_BINS" -e "WIN=$1" \
        -e "PKGVERSION=$(git -C "$2" describe --match 'v*' --dirty 2>/dev/null)" \
        -v "$(cd "$2" && pwd):/src:ro" -v "$(cd "$(dirname "$0")" && pwd):/work:ro" \
        -v "$(cd "$3" && pwd):/out" registry.fedoraproject.org/fedora:43 \
        $ram sh /work/build-windows.sh --container
fi
case $WIN in
amd64) out=/out/windows-x86_64 t=x86_64-w64-mingw32 ;;
arm64) out=/out/windows-arm64 t=aarch64-w64-mingw32 ;;
esac
exec 2>$out-err.log
set -x
j=${LEMU_BUILD_CPUS:+-j$LEMU_BUILD_CPUS}
dnf -y -q install gcc make ninja-build python3 git bzip2 diffutils findutils \
    tar cmake >/dev/null
if [ $WIN = amd64 ]; then
    dnf -y -q install mingw64-gcc mingw64-glib2 mingw64-pixman \
        mingw64-sdl2-compat mingw64-SDL3 mingw64-pkg-config \
        mingw64-openssl mingw64-zlib xz curl >/dev/null
    # Fedora has no MinGW libssh: build the client into the MinGW root
    # (the version and sha256 are Homebrew's, 2026-12-21)
    curl -fsSL -o /tmp/libssh.tar.xz https://www.libssh.org/files/0.12/libssh-0.12.2.tar.xz
    echo "49560f677d96e3706a904ac2de1116e25f3680937d51e5c92198fcba4a1c1e9f  /tmp/libssh.tar.xz" |
        sha256sum -c -
    tar -C /tmp -xf /tmp/libssh.tar.xz
    mingw64-cmake -S /tmp/libssh-0.12.2 -B /tmp/libssh -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DWITH_SERVER=OFF -DWITH_GSSAPI=OFF -DWITH_EXAMPLES=OFF -DUNIT_TESTING=OFF >/dev/null
    ninja $j -C /tmp/libssh install >/dev/null
    mb=/usr/x86_64-w64-mingw32/sys-root/mingw/bin
    objdump=$t-objdump
    cross="--cross-prefix=$t-"
else
    dnf -y -q install xz zstd pkgconf-pkg-config curl >/dev/null
    # llvm-mingw 20261202 for this container's CPU
    case $(uname -m) in
    aarch64) lm=llvm-mingw-20261202-ucrt-ubuntu-22.04-aarch64
        sum=b2cf20bc5e8ca2a1c9a15b4d060ab8de51cde47df4c98dd3eb4e7fab755bf4b7 ;;
    x86_64) lm=llvm-mingw-20261202-ucrt-ubuntu-22.04-x86_64
        sum=a6e2251b0e80035795726afe6b8f5be7c095826ff28434188ce18c4b82f0802b ;;
    esac
    curl -fsSL -o /tmp/lm.tar.xz \
        https://github.com/mstorsjo/llvm-mingw/releases/download/20261202/$lm.tar.xz
    echo "$sum  /tmp/lm.tar.xz" | sha256sum -c -
    tar -C /opt -xf /tmp/lm.tar.xz
    export PATH=/opt/$lm/bin:$PATH
    # MSYS2 CLANGARM64 libraries into /clangarm64, the prefix their .pc
    # files name. Only these packages: glib2 would also pull in Python.
    r=https://repo.msys2.org/mingw/clangarm64
    mkdir -p /tmp/db /tmp/pkg
    curl -fsSL -o /tmp/clangarm64.db $r/clangarm64.db
    tar -C /tmp/db --zstd -xf /tmp/clangarm64.db
    # "package-name desc-file" for every package in the list
    awk 'x {print $0, FILENAME; x = 0} /^%NAME%$/ {x = 1}' /tmp/db/*/desc > /tmp/names
    for p in glib2 gettext-runtime libiconv libffi pcre2 zlib pixman libslirp \
             sdl3 sdl2-compat libwinpthread libc++ libunwind libssh openssl; do
        n=mingw-w64-clang-aarch64-$p
        d=$(awk -v n="$n" '$1 == n {print $2; exit}' /tmp/names)
        [ -n "$d" ] || { echo "no MSYS2 package $n" >&2; exit 1; }
        f=$(sed -n '/^%FILENAME%$/{n;p}' $d)
        s=$(sed -n '/^%SHA256SUM%$/{n;p}' $d)
        curl -fsSL -o /tmp/pkg/$f $r/$f
        echo "$s  /tmp/pkg/$f" | sha256sum -c -
        tar -C / --zstd -xf /tmp/pkg/$f clangarm64
        echo "msys2: $f" >> $out-packages.log
    done
    mb=/clangarm64/bin
    objdump=llvm-objdump
    export PKG_CONFIG=pkg-config PKG_CONFIG_LIBDIR=/clangarm64/lib/pkgconfig
    cross="--cross-prefix=$t- --cc=$t-clang --cxx=$t-clang++"
fi
mkdir -p /b/build
tar -C /src --exclude=./.git --exclude='./build*' --exclude=.env -cf - . | tar -C /b -xf -
cd /b/build
# the source is copied without .git, so pass the git id for --version
../configure ${PKGVERSION:+--with-pkgversion=$PKGVERSION} $cross \
    --target-list=${TARGETS%,} \
    --without-default-features --enable-system --enable-tcg --enable-hmp --enable-sdl \
    --enable-dsound --enable-pixman --enable-slirp --enable-fdt=internal --enable-vnc --enable-rdp \
    --enable-vvfat --enable-qcow1 --enable-vdi --enable-vmdk --enable-vpc --enable-vhdx \
    --enable-qed --enable-bochs --enable-cloop --enable-dmg --enable-parallels \
    --enable-aaruformat --enable-libssh \
    --enable-stack-protector --disable-docs > $out-configure.log
exes=
for b in $BINS; do exes="$exes $b.exe"; done
ninja $j $exes > $out-ninja.log

rm -rf "$out"
mkdir -p "$out/share/keymaps"
install -m 755 $exes "$mb/SDL3.dll" "$out/"
for e in $exes; do
    $t-strip "$out/$e"
done
find ../pc-bios/keymaps -type f ! -name meson.build \
    -exec cp {} "$out/share/keymaps/" \;
todo="$out/SDL3.dll"
for e in $exes; do todo="$todo $out/$e"; done
: > $out-system-dlls.log
while [ -n "$todo" ]; do
    next=
    for f in $todo; do
        for d in $($objdump -p "$f" |
                   sed -n 's/^[[:space:]]*DLL Name: //p'); do
            [ -f "$out/$d" ] && continue
            s=$mb/$d
            [ -f "$s" ] || s=$(find . -name "$d" | head -1)
            [ -n "$s" ] || { echo "$d" >> $out-system-dlls.log; continue; }
            cp "$s" "$out/"
            next="$next $out/$d"
        done
    done
    todo=$next
done
set +x
fail=0
for f in 'SDL support' 'DirectSound support' 'slirp support' 'RDP support' \
         'AaruFormat support' 'libssh support'; do
    grep -q "^ *$f *: YES" $out-configure.log ||
        { echo "MISSING: $f"; fail=1; }
done
for e in $exes; do
    if [ -z "$PKGVERSION" ] || ! grep -a -q -F "($PKGVERSION)" "$out/$e"; then
        echo "MISSING: git id in $e"
        fail=1
    fi
done
# every DLL left out must come with Windows
sort -u -o $out-system-dlls.log $out-system-dlls.log
for d in $(cat $out-system-dlls.log); do
    case $(echo "$d" | tr A-Z a-z) in
    api-ms-win-*|advapi32.dll|bcrypt.dll|cfgmgr32.dll|comdlg32.dll|crypt32.dll|\
    d3d*.dll|dbghelp.dll|dinput8.dll|dnsapi.dll|dsound.dll|dwmapi.dll|dxgi.dll|\
    gdi32.dll|hid.dll|imm32.dll|iphlpapi.dll|kernel32.dll|msvcrt.dll|ntdll.dll|\
    ole32.dll|oleaut32.dll|opengl32.dll|powrprof.dll|setupapi.dll|shell32.dll|\
    shlwapi.dll|user32.dll|userenv.dll|uxtheme.dll|version.dll|winmm.dll|\
    winusb.dll|ws2_32.dll|xinput*.dll|mswsock.dll|dwrite.dll|usp10.dll|\
    secur32.dll|ncrypt.dll|rpcrt4.dll|comctl32.dll|winhttp.dll|wtsapi32.dll) ;;
    *) echo "MISSING: $d, which Windows may not have"; fail=1 ;;
    esac
done
if [ $fail = 0 ]; then
    echo "check windows-$WIN: OK"
else
    echo "check windows-$WIN: FAILED"
    exit 1
fi
