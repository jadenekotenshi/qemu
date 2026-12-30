#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build pc-bios/nws4000-monitor.bin. Needs GCC and binutils for big-endian
# MIPS; CROSS=mips-linux-gnu- is the prefix of their names. LEMU's container
# debian-all-test-cross has them.

set -e
src=$(cd "$(dirname "$0")" && pwd)
out=${1:-$src/../../../pc-bios/nws4000-monitor.bin}
cross=${CROSS-mips-linux-gnu-}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cflags="-EB -mips2 -mabi=32 -G0 -mno-abicalls -fno-pic -msoft-float -Os \
    -std=gnu11 -ffreestanding -fno-builtin -fno-stack-protector \
    -fno-asynchronous-unwind-tables -fno-common -fno-tree-loop-distribute-patterns \
    -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
    -Werror -I$src -I$src/../../.."

"${cross}gcc" -EB -mips3 -mabi=32 -msoft-float -G0 -mno-abicalls \
    -fno-pic -c "$src/start.S" -o "$tmp/start.o"
for f in monitor.c screen.c disk.c tables.c ../../../ui/vgafont.c; do
    "${cross}gcc" $cflags -c "$src/$f" -o "$tmp/$(basename "$f").o"
done
"${cross}ld" -EB -T "$src/monitor.ld" -Map "$tmp/monitor.map" \
    -o "$tmp/monitor.elf" "$tmp"/*.o
"${cross}objcopy" -O binary --gap-fill 0xff -R .bss "$tmp/monitor.elf" "$out"
[ -z "$KEEP" ] || cp "$tmp/monitor.elf" "$tmp/monitor.map" "$KEEP"
chmod 644 "$out"
ls -l "$out"
