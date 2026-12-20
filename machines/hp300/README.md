# HP 9000/300 (hp9k370, hp9k380)

**TL;DR** `-M hp9k370` or `-M hp9k380` runs HP-UX 9.10 from HP's boot
ROM, with a 98550 colour display (1280 x 1024) as the console.
`hpux910/run.sh` starts it. `release/mkrelease.sh` packs the
hpux910-hp9k370-lemu kit. HP-UX 7.0 runs on the hp9k370 too: `hpux70/run.sh`,
kit hpux70-hp9k370-lemu, and `hpux70tape/run.sh`, kit hpux70tape-hp9k370-lemu (a new
install from the tapes).

## Machines

| Machine | CPU | Boot ROM | State |
|---|---|---|---|
| `hp9k370` | 68030 + 68882, 33 MHz | `hp9k370.rom` (1818-4416/4417) | HP-UX 9.10 runs, with VUE |
| `hp9k380` | 68040, 25 MHz | `hp9k380.rom` (1818-5062) | HP-UX 9.10 runs, with VUE |

RAM: up to `-m 256`, in whole MB (default 32). It ends at 0xffffffff.

## Graphics

`-M hp9k370,gfx=MODEL` picks the internal graphics card, at 0x200000 (frame
buffer) and 0x560000 (ROM and registers):

| `gfx=` | Card | Screen |
|---|---|---|
| `98550` (default) | catseye, 8 planes, colour | 1280 x 1024 |
| `98544` | topcat, 1 plane, mono | 1024 x 768 |
| `98543` | topcat, 4 planes, colour | 1024 x 400 |
| `none` (default with `-nographic`) | none: the 98644 serial card is the console | |

The keyboard and mouse are HP-HIL. In HP-UX, `init 4` starts VUE.

## ROMs

None are in this source tree. `mkrom.sh` makes them from MAME's ROM sets:

    sh mkrom.sh ROMDIR OUTDIR

ROMDIR holds `hp9k370.zip`, `hp9k380.zip` and, for graphics, `dio98543.zip`,
`dio98544.zip` and `dio98550.zip`. Give QEMU the folder with `-L OUTDIR`.

## Devices

| Address | Device | Source |
|---|---|---|
| 0x000000 | Boot ROM, 128 KB | `hp300.c` |
| 0x200000 | Graphics frame buffer | `hp300-topcat.c`, `hp300-catseye.c` |
| 0x400000 | 380 only: a register HP-UX writes; it takes writes | `hp300.c` |
| 0x420000 | Human interface: 8042 (runs HP's own firmware), HIL keyboard and mouse, MSM58321 clock, beeper | `hp300-hi.c`, `upi41.c` |
| 0x470000 | Internal HP-IB, TMS9914, select code 7 (no devices) | `hp300-hi.c` |
| 0x500000 | 98620C DMA, two channels | `hp98620.c` |
| 0x560000 | Graphics ROM, registers, nereid colour map | `hp300-topcat.c`, `hp300-catseye.c`, `hp300-nereid.h` |
| 0x5f8000 | MC6840 timer, level 6 | `hw/timer/mc6840.c` |
| 0x690000 | 98644 serial (8250), select code 9, level 5 | `hp98644.c` |
| 0x6e0000 | 98265A SCSI (MB87030), select code 14, level 4 | `hp98265a.c` |
| 0x750000 | 98643 LAN (AM7990 LANCE), select code 21, level 5 | `hp98643.c` |

Disks and CD-ROMs: `-device scsi-hd,scsi-id=N` or `scsi-cd`. HP-UX names
SCSI ID N on select code 14 `/dev/dsk/cEdNs0` (minor 0x0eN000).

Network: `-nic user,model=hp98643`. HP-UX calls it `lan0`. With QEMU's
user network, give it 10.0.2.15 and the gateway 10.0.2.2. The MAC starts
with HP's 08:00:09.

## Notes

- Written from MAME's hp9k_3xx driver and its DIO cards (Sven Schnelle
  and others), the TI TMS9914, Fujitsu MB87030 and Motorola MC68030 manuals.
- The 98644 holds each byte it sends for one character time. With an
  8250 that is empty again at once, HP-UX's tty driver stops output after
  about 256 bytes.
- HP-UX uses the 68030's and the 68040's indirect page descriptors.
- The 98643 self-tests (ROM and kernel) loop frames back through the
  LANCE. The PCnet core does that as the LANCE does only with
  `lance_loop` set: no padding, the FCS as on the wire, forced collisions.
  The kernel also tests all 64 nibbles of the NOVRAM.
- HP-UX on the 68040 runs timer 3 every 0.8 ms and keeps time by
  counting its pulses on timer 2.
- The boot ROMs execute RESET to reset the bus: the DIO cards, the timer
  and the 8042. After a reset the 8042's firmware starts warm and posts
  0x8E at once, which the ROMs wait for. At power-on the 8042 waits in
  reset until the first bus reset, so that its warm start keeps the
  keyboard it found.
- HP-UX turns the 68040's MMU off without a PFLUSH to reboot: changing
  TC or a TTR drops QEMU's TLB.
