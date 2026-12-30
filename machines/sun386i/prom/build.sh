#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build pc-bios/sun386i-prom.bin.  Needs clang and lld with the i386 target;
# LLVM=/dir/bin/ says where they are.

set -e
src=$(cd "$(dirname "$0")" && pwd)
out=${1:-$src/../../../pc-bios/sun386i-prom.bin}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cflags="-target i386-elf -march=i386 -mno-sse -mno-mmx -msoft-float -Os \
    -std=gnu11 -ffreestanding -fno-pic -fno-stack-protector -fno-builtin \
    -fno-asynchronous-unwind-tables -Wall -Wextra -Wno-unused-parameter \
    -Werror -I$src"

for f in start.S prom.c screen.c keyboard.c disk.c idle.c; do
    ${LLVM}clang $cflags -c "$src/$f" -o "$tmp/$f.o"
done
${LLVM}ld.lld -m elf_i386 -T "$src/prom.ld" -Map "$tmp/prom.map" \
    -o "$tmp/prom.elf" "$tmp"/*.o
${LLVM}llvm-objcopy -O binary --gap-fill 0xff -R .bss "$tmp/prom.elf" "$out"
[ -z "$KEEP" ] || cp "$tmp/prom.elf" "$tmp/prom.map" "$KEEP"
ls -l "$out"
