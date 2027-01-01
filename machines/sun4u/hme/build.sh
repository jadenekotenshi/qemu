#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Make pc-bios/QEMU,hme.bin, the expansion ROM of a sunhme in a PCI slot of
# sun4u, from hme.fth with toke, the FCode tokenizer of fcode-utils.
# Uses toke if it is installed, else a Debian container (Docker).
# The image may be 2048 bytes at most: QEMU writes the card's VPD at 0x800.
cd "$(dirname "$0")" || exit 1
out=../../../pc-bios/QEMU,hme.bin
if command -v toke >/dev/null; then
    toke -o hme.rom hme.fth || exit 1
else
    docker run --rm -v "$PWD":/work -w /work debian:13 sh -c '
        apt-get update -qq >/dev/null && apt-get install -y -qq fcode-utils >/dev/null &&
        toke -o hme.rom hme.fth' || exit 1
fi
if [ "$(wc -c < hme.rom)" -gt 2048 ]; then
    echo "hme.rom is larger than 2048 bytes" >&2
    rm -f hme.rom
    exit 1
fi
mv hme.rom "$out" && ls -l "$out"
