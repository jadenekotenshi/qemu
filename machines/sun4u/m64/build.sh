#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Make pc-bios/QEMU,m64B.bin, the expansion ROM of the ati-rage-pro device,
# from m64.fth with toke, the FCode tokenizer of fcode-utils.
# Uses toke if it is installed, else a Debian container (Docker).
cd "$(dirname "$0")" || exit 1
out=../../../pc-bios/QEMU,m64B.bin
if command -v toke >/dev/null; then
    toke -o m64.rom m64.fth || exit 1
else
    docker run --rm -v "$PWD":/work -w /work debian:13 sh -c '
        apt-get update -qq >/dev/null && apt-get install -y -qq fcode-utils >/dev/null &&
        toke -o m64.rom m64.fth' || exit 1
fi
mv m64.rom "$out" && ls -l "$out"
