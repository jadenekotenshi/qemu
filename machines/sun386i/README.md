# Sun386i (sun386i)

`-M sun386i` is the Sun386i ("Roadrunner", 1988), Sun's first workstation with
an Intel processor: a 386, an Intel 82380, AT slots, and the SCSI, Ethernet,
serial ports, keyboard, mouse and frame buffer of a Sun. It runs SunOS 4.0.1
and 4.0.2 with SunView, and MS-DOS in a window (virtual 8086 mode).

## Quick start

    qemu-img create -f raw sun386i.img 327702528
    truncate -s 2048 nvram
    qemu-system-i386 -M sun386i -m 16 \
        -drive if=scsi,unit=2,format=raw,file=sun386i.img \
        -drive if=floppy,format=raw,file=app-01.img \
        -drive if=mtd,format=raw,file=nvram \
        -nic user -monitor stdio

The system disk is SCSI ID 2. The PROM boots the diskette if it has a boot
block, else the disk. The first diskette starts the installer. Change the
diskette in the monitor: `change floppy0 app-02.img raw`. The installer knows
three disks: 91 MB (1022 cylinders, 5 heads, 35 sectors), 155 MB (967, 9, 35)
and 327 MB (1546, 9, 46).

## Machine options

| Option | Default | Use |
|---|---|---|
| `-m` | 16 | 4 MB to 64 MB |
| `mono=` | `off` | `on`: the monochrome frame buffer (`bwtwo0`), not the colour one (`cgthree0`) |
| `console=` | none | write the console to the NVRAM: `screen`, `ttya` or `ttyb` |
| `sunos-idle=` | `on` | halt the processor in SunOS's idle loop |
| `-bios FILE` | `sun386i-prom.bin` | another boot PROM, 128 KB |

## Devices

| Device | Address | In SunOS |
|---|---|---|
| 82380: DMA, interrupts, timers (`hw/dma/i82380.c`) | 0xb0000000 | |
| WD33C93 SCSI | 0xfb000000, IRQ 16, DMA 7 | `wds0`: `sd0` is ID 0, `sd1` ID 1, `sd2` ID 2; tape `st4`, ID 4 |
| 82586 Ethernet (`sun386i-ether`) | 0xd0000000, IRQ 21 | `ie0` |
| Two Z8530 | 0xfc000000, 0xa0000020, IRQ 9 | `ttya`, `ttyb`; keyboard, mouse |
| Frame buffer, 1152 x 900 (`hw/display/sun386i_fb.c`) | 0xa0400000 | `cgthree0` or `bwtwo0` |
| Diskette, AT bus | 0x3f0, IRQ 6, DMA 2 | `fd0` |
| Printer, AT bus | 0x378, IRQ 7 | `pp0` |
| MK48T02 NVRAM and clock | 0xfd000000 | |

There is no Weitek 1167 and no sound but the beeper's registers.

## Boot PROM

`pc-bios/sun386i-prom.bin` is our own ([prom/](prom)): it loads Sun's boot
blocks and gives them, `/boot` and the kernel the services of Sun's vector
table. Build it with `prom/build.sh`.

`-bios FILE` runs a dump of Sun's PROM, which LEMU does not include. Revision
4.4 works: self-tests, disk, diskette, `>` prompt (`h` lists its commands).
NVRAM byte 492 is 7 for a normal start, 6 for the long self-tests, with their
names on `ttya`.

The self-tests count loops for their time limits, so LEMU runs the code of this
PROM at 1 us for each instruction, about as fast as the 8-bit EPROM
(`target/i386/tcg/system/slow_code.c`). SunOS runs at full speed.

In our PROM, Esc stops the boot. At its `>` prompt:

| Command | Use |
|---|---|
| `b` | boot. `b sd(0,2,0)vmunix -s`: this disk, this file, single user. `b fd(0,0,0)`: the diskette |
| `c` | continue SunOS after `halt` |
| `k` | reset |
| `q 1f 10` | an NVRAM byte: 1f is the console, 12 screen, 10 `ttya` |
| `e 1000 10` | show memory |

SunOS never halts the processor when it is idle. LEMU knows its idle loop
(`target/i386/tcg/system/sunos_idle.c`), so an idle guest uses little of the
host. At the `>` prompt of Sun's PROM it uses a full host processor.

## Notes

- The clock goes to the year 2069: SunOS keeps the years since 1900 with the
  tens above 9 in one digit, and the `year-overflow` option of the MK48T02
  does the same.

## Sources

Sun's headers in the SunOS 4.0.1 Developer's Toolkit, the kernel, and the
hardware notes and the MAME driver of <https://github.com/ajfa/sun386i-mame>
(BSD-3-Clause), which got SunOS to run without the PROM first.
