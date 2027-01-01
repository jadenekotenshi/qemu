# OMRON LUNA-88K

`qemu-system-m88k -M luna88k`: the first LUNA-88K, with one MC88100 at
25 MHz, two MC88200, 64 MiB RAM, a 1280x1024 screen, SCSI and Ethernet.
It runs NetBSD 3.1/luna88k with the X server.

## Start

The ROM chips are not in this tree. Put `l122hi.ic92` and `l122lo.ic102`
(version 1.22) in one folder and give it with `-L`, or give both as one
file, in the CPU's byte order, with `-bios`.

    truncate -s 2048 nvram.bin
    qemu-system-m88k -M luna88k -L roms \
        -drive file=nvram.bin,format=raw,if=mtd \
        -drive file=netbsd.img,format=raw,if=none,id=hd \
        -device scsi-hd,drive=hd,scsi-id=6 \
        -nic user

At the ROM's prompt: `b sd(0,0,0)boot`. To boot without that, once type
`nvram boot_filename boot` and answer `Y`.

The ROM boots from the disk with SCSI ID 6. NetBSD counts from the lowest
ID, so a second hard disk takes the name `sd0` from it.

| Option of `-M luna88k` | |
|---|---|
| `serial-console=on` | console on the serial port; also with `-nographic` |
| `autoboot=off` | the ROM stays at its prompt |
| `planes=1`, `4`, `8` | depth of the screen; the X server of NetBSD needs 1 |
| `dipsw2=N` | the second row of DIP switches, 8 bits |

The keyboard is Japanese: `(` is Shift-8, and `:` is the key right of `;`.

## Not there

- The HD647180 I/O processor, so no PC-9801 slots, no sound and no parallel
  port. Only its "I run" answer to the ROM is there, without which the ROM
  does not autoboot; with `autoboot=off` the ROM warns about it.
- More than one CPU, and the LUNA-88K² with its MC88110.
- The caches: the CMMU takes the commands, but memory is always up to date.

## Notes on the CPU

- A NaN, infinite or denormalized operand, and a result which overflows or
  underflows, is an exception: the kernel computes the result, as on the
  chip. NetBSD 3.1 has small errors there (a NaN gets a part of the other
  operand). The nono emulator does not show them: it computes the result.
- `div` with a negative operand is an exception too.
- A loop of the kernel which only looks at one word of RAM is its idle loop:
  the host sleeps until an interrupt. `-global mc88100-m88k-cpu.idle-detect=off`
  turns that off.

Test: `tests/qtest/m88k-test.c`.
