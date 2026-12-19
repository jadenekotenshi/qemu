#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
# Pack an Acorn kit: the ROM, the CMOS, the OS's own floppies, run.sh, run.cmd,
# README.txt and qemu-system-arm for macOS, Linux and Windows.
# ro200a3000: RISC OS 2.00 on the BBC A3000. MEDIADIR holds riscos200.rom, cmos.bin,
# the ICS ideA card's ROM ics-ide.rom, the hard disc hd.qcow2 (formatted with
# ICS's !IDEFormat), the RISC OS 2.00 floppies apps1.adf, apps2.adf, extras.adf and
# support.adf, and ICS's utilities disc icsutils.adf. It is only read. The media are
# never kept in the QEMU source tree. Hard discs are compressed qcow2.
# riscix121a540: RISC iX 1.21 on the A540. MEDIADIR holds riscos310.rom, cmos.bin,
# the AKA31 SCSI card's ROM aka31.rom and the SCSI disc hd.qcow2, set up for
# the kit: network, root password, X11 and the boot into RISC iX.
# BINDIR is STAGE/arm from ../../release/stage.sh.
# OUT names the kit: the folder inside is its file name without .tar.lz.
# riscix121r140: RISC iX 1.21 on the R140. MEDIADIR holds riscos310.rom, cmos.bin
# and the two ST506 discs st0.qcow2 and st1.qcow2, set up for the kit.
# ro310a5000: RISC OS 3.10 on the A5000. MEDIADIR holds riscos310.rom, cmos.bin,
# the IDE hard disc hd.qcow2 (formatted with HForm) and the RISC OS 3.10
# floppies apps1.adf, apps2.adf and support.adf, and the AEH54 Ethernet card's ROM
# ether3.rom; the disc holds the Internet 5 stack (see ../net).
# ro350rpc600, ro360rpc700, ro371rpcsa: RISC OS 3.50, 3.60 and 3.71 on the Risc PC
# 600, 700 and StrongARM. MEDIADIR holds the ROM (riscos350.rom, riscos360.rom or
# riscos371.rom), cmos.bin and the IDE hard disc hd.qcow2 (formatted with HForm
# and holding that version's boot sequence and the Internet 5 set-up of ../net), and
# the AEH54 Ethernet card's ROM ether3.rom. No floppies or CDs go in these kits:
# Acorn's boot sequence archives are installed on the disc, not shipped.
# ar120a420: Arthur 1.20 on the A420. MEDIADIR holds arthur120.rom (512 KB), cmos.bin,
# the ST506 hard disc hd.qcow2 (615/4/32 x 256 bytes, formatted with HFORM 1.72)
# and the Arthur 1.20 Welcome disc welcome.adf.
# usage: mkrelease.sh KIT MEDIADIR BINDIR OUT.tar.lz
set -e
kits="ar120a420|ro200a3000|riscix121a540|riscix121r140|ro310a5000|ro350rpc600|ro360rpc700|ro371rpcsa"
[ $# -eq 4 ] || { echo "usage: $0 $kits MEDIADIR BINDIR OUT.tar.lz" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
os=$1 media=$2 bin=$3
case $os in
ar120a420)
    rom=arthur120.rom
    extra=
    disc=hd.qcow2
    floppies=welcome.adf
    ;;
ro200a3000)
    rom=riscos200.rom
    extra=ics-ide.rom
    disc=hd.qcow2
    floppies="apps1.adf apps2.adf extras.adf support.adf icsutils.adf"
    ;;
riscix121a540)
    rom=riscos310.rom
    extra=aka31.rom
    disc=hd.qcow2
    floppies=
    ;;
riscix121r140)
    rom=riscos310.rom
    extra=
    disc="st0.qcow2 st1.qcow2"
    floppies=
    ;;
ro310a5000)
    rom=riscos310.rom
    extra=ether3.rom
    disc=hd.qcow2
    floppies="apps1.adf apps2.adf support.adf"
    ;;
ro350rpc600|ro360rpc700|ro371rpcsa)
    case $os in
    ro350rpc600) rom=riscos350.rom ;;
    ro360rpc700) rom=riscos360.rom ;;
    ro371rpcsa) rom=riscos371.rom ;;
    esac
    extra=ether3.rom
    disc=hd.qcow2
    floppies=
    ;;
*) echo "unknown OS: $os" >&2; exit 1 ;;
esac
for f in $rom $extra $disc cmos.bin $floppies; do
    [ -f "$media/$f" ] || { echo "$0: no $media/$f" >&2; exit 1; }
done
plats="macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64 windows-x86_64 windows-arm64"
for p in $plats; do
    [ -d "$bin/$p" ] || { echo "$0: no $bin/$p" >&2; exit 1; }
done
case $4 in
*.tar.lz) name=$(basename "$4" .tar.lz) ;;
*) echo "OUT must end in .tar.lz" >&2; exit 1 ;;
esac
out=$(cd "$(dirname "$4")" && pwd)/$(basename "$4")
# the macOS binaries must be signed with the Developer ID and notarized
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-arm64"
sh "$here/../../release/sign-mac.sh" -c "$bin/macos-x86_64"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
r=$t/$name
mkdir -p "$r/bin/share/qemu/keymaps"
[ -z "$floppies" ] || mkdir -p "$r/floppies"

cp "$media/$rom" "$media/cmos.bin" "$r/"
for f in $extra; do
    cp "$media/$f" "$r/"
done
# the discs are compressed qcow2 already: they go in as they are
for d in $disc; do
    cp "$media/$d" "$r/"
    chmod 644 "$r/$d"
done
for f in $floppies; do
    cp "$media/$f" "$r/floppies/"
done
cp "$here/../$os/run.sh" "$here/../$os/README.txt" "$r/"
sed 's/$/\r/' "$here/../$os/run.cmd" > "$r/run.cmd"
cp "$top/COPYING" "$top/COPYING.LIB" "$r/bin/"
find "$top/pc-bios/keymaps" -type f ! -name meson.build \
    -exec cp {} "$r/bin/share/qemu/keymaps/" \;
for p in $plats; do
    cp -a "$bin/$p" "$r/bin/"
done
chmod 644 "$r/$rom" "$r/cmos.bin"
for f in $floppies; do chmod 644 "$r/floppies/$f"; done
for f in $extra; do chmod 644 "$r/$f"; done

COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname root -C "$t" -cf - "$name" | plzip -9 > "$out.tmp"
lzip -t "$out.tmp"
mv "$out.tmp" "$out"
