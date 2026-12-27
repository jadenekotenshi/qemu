# NCR Tower 32/200 (tower32)

**TL;DR** `-M tower32` is NCR's Tower 32/200: a UNIX system of 1987 with a
68020 and SCSI. NCR UNIX System V.3 1.01.00 (1988) installs from its tape
with all its packages (C compiler, curses, `vi`, manual pages, games), runs
multi-user on four serial ports and shuts down cleanly.

NCR's PROM is not needed, and no dump of it is known. `hw/m68k/ncr_tower32.c`
does what it did: it starts the kernel of a tape or NCR's own loader (the
ISL) of a disk, and answers the calls that both make to the PROM.

## Quick start

    qemu-system-m68k -M tower32 \
        -drive file=ncrunixv3.img,format=raw,if=scsi \
        -display none -serial mon:stdio

The console is the terminal; Ctrl-A C switches to the QEMU monitor. Log in as
`root`, no password. `va` is the Visual Administrator, NCR's menus.

`ncrunixv3/run.sh`, the start script of the kit, does the same with a qcow2
disk and with the tape in the drive. `../ncr-tower/release/mkrelease.sh` packs
the kit.

## Options

| Option | Default | Use |
|---|---|---|
| `-m` | 8 | 2, 4, 5, 6 or 8 MB |
| `-drive if=scsi` | none | the disk, SCSI ID 0: sd00 |
| `-device scsi-tape,scsi-id=3` | none | the tape drive, st03: a SIMH `.tap` image |
| `-serial`, up to four | the terminal | `/dev/tty00` (the console) to `/dev/tty03` |
| `-boot order=` | `cd` | `c` disk, `d` tape |
| `-boot menu=on` | off | the ISL asks for the path of the kernel |
| `-M tower32,kernel-path=PATH` | `/unix` | the file to start from the disk |

`/etc/shutdown -y -g0 -i6` shuts UNIX down and the machine goes off.
`system_powerdown` is the power switch and does the same, but not always: see
Use.

## Install NCR UNIX System V.3

The tape is `SysV.3_for_NCR_Tower_32_200`: 19 files, `tape01-file01` to
`tape01-file19`.

1. Make the tape image:

       tools/mktap.py unixv3.tap tape01-file*

2. Make the disk. The formatter knows a few drives by name and size. LEMU's
   disk says it is the largest, a Hitachi SC602E-1, and that one has
   151511040 bytes:

       qemu-img create -f raw ncrunixv3.img 151511040

3. Start with both. The disk is empty, so the tape starts:

       qemu-system-m68k -M tower32 -display none -serial mon:stdio \
           -drive file=ncrunixv3.img,format=raw,if=scsi \
           -drive file=unixv3.tap,format=raw,if=none,id=tape,readonly=on \
           -device scsi-tape,drive=tape,scsi-id=3

4. Phase I: item 1, `y` to format, `n` to bad blocks. It ends with a restart
   from the disk.
5. Phase II: item 1, and `y` to the optional files. Then it starts `/unix`.
6. Log in as `setterm` and give the terminal: `vt100`.
7. The packages: log in as `va`, then Configuration, Software, Install, `t`
   for tape and Return, keypad 9 to start. Select with the space bar, Return
   for the next one, keypad 0 at the end. On a terminal without a VT100
   keypad, Esc O y is 9, Esc O p is 0 and Esc O w (quit) is 7.

All of it takes about five minutes.

## Use

- After a stop without a shutdown UNIX does not go multi-user: log in as
  `root`, then `/etc/fsck -y /dev/dsk/60s1` and `/etc/init 1`.
- Multi-user mode is run level 1, and the default after `setterm`.
- The power switch can do nothing. That is a bug of NCR's kernel: when `init`
  was the last process that ran, often so after a pipeline, the interrupt takes
  the signal for `init` and does not wake it. Use `/etc/shutdown` then.
- The tape: `/dev/rstp/0yy` rewinds before and after, `/dev/rstp/0nn` never.
  `tar xvf /dev/rstp/0yy`. To change it, in the monitor:
  `change tape FILE.tap raw read-only`.
- File names have up to 14 characters.

## The hardware

| Address | Part | Model |
|---|---|---|
| `00000000` | paged memory: segments of 4 MB, pages of 4 KB (VMMU, PMMU) | `hw/m68k/ncr_tower32.c` |
| `40000000` | RAM, two banks | |
| `e0000000` | 8254: the clock interrupt | `hw/m68k/ncr_tower32.c` |
| `e2000000` | MSM6242 clock | `hw/rtc/msm6242.c` |
| `f6000010` | WD33C93 SCSI | `hw/scsi/wd33c93.c` |
| `fe000010` | two Z8530, 4 serial ports | `hw/char/escc.c` |
| `f4000000` to `fe000000` | three ByteRouters, each with a uPD71071: DMA | `hw/m68k/ncr_tower32.c` |

There is no manual of the board here. All of it comes from the kernel, its
headers, the loader and the programs on the tape.

Found out the hard way:

- SCSI has two DMA channels, and the driver uses them in turn: while one
  interrupts, the other goes on.
- A serial port opens only with a carrier: DCD for the open, the SYNC input
  for the modem interrupt.
- The formatter sends FORMAT TRACK (06), which disks before SCSI-2 had. The
  disk property `quirk_format_track` accepts it.
- The PROM keeps the error log. Its "read" must say -1 when there is no
  record, or the error daemon fills the disk.
- The installer lists the drives from a table that the PROM makes.
- The tape must be blank after the last file. In a `.tap` image that is the
  end marker, `ffffffff`: without it the Visual Administrator ends with
  "Invalid software index", although all packages are installed.
- The clock's digit of the ten years goes on after 9: the 2020s are 12.

## Not emulated

- The PROM's own menus and tests. Tape 2, NCR's diagnostics, is not tried.
- The drives of the Winchester controller, the floppy, the printer, the
  caches, the parity check and the MPCC communications processor.
- Ethernet: the kernel says "Not Present". So there is no network; files go
  in and out on tapes or a serial port.
- Only the SC602E-1 disk was tried, and only one disk.
- Guessed: the PROM release number (0x100).
