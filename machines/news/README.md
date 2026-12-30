# Sony NEWS

NEWS was Sony's line of UNIX workstations, sold from 1987. They run
NEWS-OS, Sony's UNIX: a 4.3BSD up to release 4, a System V Release 4 from
release 5 on.

| Machine | What it is | State |
|---|---|---|
| `nws3260` | NWS-3260, a laptop from 1991: R3000A at 20 MHz, LCD of 1120x780 in black and white | NEWS-OS 4.1R installs and runs: console, X11, Sony's Motif desktop, network, floppy |

## The board of the NWS-3260

| Chip | Where | In LEMU |
|---|---|---|
| CXD1185 SCSI | 1fe00100 | `hw/scsi/cxd1185.c` |
| DMAC 0448, 4 channels: SCSI, floppy, audio, video | 1fe00000 | `hw/dma/news_dmac.c` |
| Keyboard and mouse ports | 1fd00000 | `hw/input/news_hid.c` |
| LCD | 10200000 | `hw/display/news_lcd.c` |
| Am7990 Ethernet with 16 KB of its own memory | 1ff80000, 1ffc0000 | `hw/net/pcnet.c` |
| Z85C30 serial ports | 1fec0000 | `hw/char/escc.c` |
| uPD72067 floppy | 1fe00200 | `hw/block/fdc.c` |
| M48T02 clock and NVRAM | 1ff40000 | `hw/rtc/m48t59.c` |
| Interrupts, interval timer, power, ID ROM | 1fc40000 to 1fe80000 | `hw/mips/news_r3k.c` |

There is no sound yet. RAM is 4 to 48 MB (`-m`, default 16).

## Running it

The monitor ROM and the fonts of the console are not in LEMU. Unpack
MAME's `nws3260.zip` and give its folder with `-L`:

    qemu-system-mips64 -M nws3260,autoboot=on -L nws3260 \
        -rtc base="$(date -u -v-28y +%Y-%m-%dT%H:%M:%S)" \
        -device scsi-hd,drive=hd,scsi-id=0,vendor=HITACHI,product=DK516C,ver=CS01 \
        -drive file=newsos41r.img,format=raw,if=none,id=hd

| Machine option | What it does |
|---|---|
| `autoboot=on` | DIP switch 5: the ROM boots the disk by itself. Without it, type `bo` at `NEWS>` |
| `serial-console=on` | The console is the first serial port, not the LCD |
| `diag=on` | DIP switch 6: the ROM runs its long tests |
| `news-idle=off` | Let the CPU spin in NEWS-OS's idle loop |

- **The year:** NEWS-OS 4 does not know the years from 2000 on. Give it the
  time of 28 years ago: the days of the week are the same.
- **Power off:** `shutdown -x now` ends LEMU. `shutdown -h now` goes to
  `NEWS>`.

## Installing NEWS-OS 4.1R

You need the installation floppy and the magneto-optical disk of the
release (MO, 297 MB). The MO goes to SCSI ID 4.

**The size of the disk matters.** The installer knows Sony's disks by their
number of blocks and crashes with others. 2621604 blocks (1342261248 bytes)
is the biggest one of the 4.1R list, `hd1280`:

    truncate -s 1342261248 newsos41r.img
    qemu-system-mips64 -M nws3260 -L nws3260 \
        -device scsi-hd,drive=hd,scsi-id=0,vendor=HITACHI,product=DK516C,ver=CS01 \
        -drive file=newsos41r.img,format=raw,if=none,id=hd \
        -device scsi-hd,drive=mo,scsi-id=4,vendor=SONY,product=SMO-C501,ver=1.00 \
        -drive file=mo.img,format=raw,if=none,id=mo,snapshot=on \
        -drive file=install.img,format=raw,if=floppy

1. `NEWS> bo fh()copy/i` copies a small system to the disk. The source is
   `mo`, ID 4; the target is `hd`, ID 0. Label the disk (`l`) when it asks.
2. The small system boots and shows the installer's menus. Take the default
   partitions, then move space from `f` (`/export`) to `h` (`/usr`) if you
   want all packages: they need about 260 MB.
3. All 37 packages take about a minute.
