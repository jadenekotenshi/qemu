#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Make pc-bios/QEMU,cgsix.bin from cgsix.fs with toke, the FCode tokenizer of fcode-utils.
# Uses toke if it is installed, else a Debian container (Docker).
cd "$(dirname "$0")" || exit 1
out=../../../pc-bios/QEMU,cgsix.bin
if command -v toke >/dev/null; then
    toke -o cgsix.bin cgsix.fs || exit 1
else
    docker run --rm -v "$PWD":/work -w /work debian:12 sh -c '
        apt-get update -qq >/dev/null && apt-get install -y -qq fcode-utils >/dev/null &&
        toke -o cgsix.bin cgsix.fs' || exit 1
fi
mv cgsix.bin "$out" && ls -l "$out"
