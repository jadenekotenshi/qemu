# Sony NEWS

NEWS was Sony's line of UNIX workstations, sold from 1987. They run
NEWS-OS, Sony's UNIX: a 4.3BSD up to release 4, a System V Release 4 from
release 5 on.

| Machine | What it is | State |
|---|---|---|
| `nws3260` | NWS-3260, a laptop from 1991: R3000A at 20 MHz, LCD of 1120x780 in black and white | NEWS-OS 4.1R, 5.0.1U and 5.0.2U install and run: console, X11, Motif, network, floppy |
| `nws1250` | NWS-1250, a laptop from 1990: 68030 and 68882 at 25 MHz, the same LCD | NEWS-OS 4.1C installs and runs: console, X11, Motif, network, floppy, tape |
| `nws1580` | NWS-1580, a workstation from 1989: 68030 and 68882 at 25 MHz, POP-COLOR screen of 1024x768 in 256 colours | NEWS-OS 3.2 and 3.3 install and run: console, X11, network, floppy, tape |
| `nws5000x` | NWS-5000X, a workstation from 1994: R4400SC at 150 MHz, DSC-32 screen of 1280x1024 in 256 colours | NEWS-OS 4.2.1R installs and runs: console, X11, NEWS Desk, network, floppy, CD-ROM |
| `nws4000` | NWS-4000, a workstation of the mid-1990s: R4600, Power 9100 screen of 1280x1024 in up to 16.7 million colours | NEWS-OS 6.1.2 runs from a disk image: console, X11, NEWS Desk, network, floppy. With a monitor ROM of our own |

## The board of the NWS-3260

| Chip | Where | In LEMU |
|---|---|---|
| CXD1185 SCSI | 1fe00100 | `hw/scsi/cxd1185.c` |
| DMAC 0448, 4 channels: SCSI, floppy, audio, video | 1fe00000 | `hw/dma/news_dmac.c` |
| Keyboard and mouse ports | 1fd00000 | `hw/input/news_hid.c` |
| LCD | 10200000 | `hw/display/news_lcd.c` |
| Am7990 Ethernet with 16 KB of its own memory | 1ff80000, 1ffc0000 | `hw/net/news_lance.c` |
| Z85C30 serial ports | 1fec0000 | `hw/char/escc.c` |
| uPD72067 floppy | 1fe00200 | `hw/block/fdc.c` |
| M48T02 clock and NVRAM | 1ff40000 | `hw/rtc/m48t59.c` |
| Interrupts, interval timer, power, ID ROM | 1fc40000 to 1fe80000 | `hw/mips/news_r3k.c` |

There is no sound yet. RAM is 4 to 48 MB (`-m`, default 16).

## The board of the NWS-1250

The same chips at other addresses: the map is at the top of
`hw/m68k/news_68k.c`. What is different:

- The SCSI DMA is a DMAC 0266 with one channel (`hw/dma/news_dmac_0266.c`).
- The floppy controller is a 82077 with no DMA. Each byte is a level 7
  interrupt.
- RAM is 4, 8 or 12 MB (default 12).

## The board of the NWS-1580

The 68030 sees much the same board as in the NWS-1250, again at other
addresses: the map is in `hw/m68k/news_68k.c` too. What is different:

- SCSI is a CXD1180, a 5380 (`hw/scsi/ncr5380.c`).
- The screen is a POP-COLOR card, DSC-008 (`hw/display/news_popc.c`). Its
  chips do the drawing: the CPU can't see the video memory.
- RAM is 4, 8, 12 or 16 MB (default 16).
- One monitor ROM serves the whole 1500 series, and the ID PROM says which
  model it is. `-M nws1580,model=pws1560` makes it a PWS-1560: NEWS-OS 3.2 is
  from 1988 and stops on an NWS-1580 of 1989.

## The board of the NWS-5000X

Nothing here is like the older boards. The map is at the top of
`hw/mips/news_r4k.c`.

| Chip | In LEMU |
|---|---|
| CXD8403 DMAC3 with two SPIFI3 SCSI controllers | `hw/dma/news_dmac3.c`, `hw/scsi/spifi3.c` |
| CXD8452 SONIC3: a DP83932 Ethernet chip with 32 KB of its own memory | `hw/net/news_sonic3.c`, `hw/net/dp8393x.c` |
| CXD8442 FIFO for the DMA of the floppy | `hw/dma/news_fifo.c` |
| CXD8421 ESCC1: two serial ports | `hw/char/news_escc1.c` |
| APbus controller with its DMA map | `hw/misc/news_apbus.c` |
| DSC-32 display card (NWB-253) with a drawing engine | `hw/display/news_dsc32.c` |

There is no sound and no printer port. RAM is 32, 64, 128 or 256 MB
(default 64).
The card has a ROM of its own in LEMU: no dump of Sony's is known.

Two things in X11 of 4.2.1R look wrong and are not LEMU's. Drawing with a
plane mask gives a wrong colour: the X server chooses the wrong function for
it. Dashed lines with an offset start in the wrong place: it turns the
pattern the wrong way, as far as we can tell without a real card.

## The board of the NWS-4000

| Chip | In LEMU |
|---|---|
| "pastel": interrupts and DMA map of the APbus | `hw/misc/news_pastel.c` |
| "crayon": memory controller with a queue for the display | `hw/mips/news_r4k.c` |
| Weitek Power 9100 with an IBM RGB525 RAMDAC, 4 MB | `hw/display/news_p9100.c`, `hw/display/p9100.c` |
| LR4710: DMA for the floppy and sound | `hw/dma/news_lr4710.c` |
| SCSI, Ethernet, 82077 floppy, serial ports, keyboard | those of the NWS-5000X |

**The monitor ROM** of this machine is lost, as far as we know. So LEMU has a
monitor of its own, `pc-bios/nws4000-monitor.bin`, with its source in
`monitor/`. It loads the boot blocks of the disk and answers the calls of the
boot program and the kernel. NEWS-OS learns from it which devices there are
and where. That is why this machine has the devices of the NWS-5000X, at
addresses of our choice: the kernel has drivers for them.

There is no sound. RAM is 16 to 256 MB (default 64).

## Running it

The monitor ROM and the fonts of the console are not in LEMU. Unpack
MAME's `nws3260.zip`, `nws1250.zip`, `nws1580.zip` or `nws5000x.zip` and give
its folder with `-L` (`nws4000` needs nothing):

    qemu-system-mips64 -M nws3260,autoboot=on -L nws3260 \
        -rtc base="$(date -u -v-28y +%Y-%m-%dT%H:%M:%S)" \
        -device scsi-hd,drive=hd,scsi-id=0,vendor=HITACHI,product=DK516C,ver=CS01 \
        -drive file=newsos41r.img,format=raw,if=none,id=hd

| Machine option | What it does |
|---|---|
| `autoboot=on` | DIP switch 5: the ROM boots the disk by itself. Without it, type `bo` at `NEWS>` |
| `serial-console=on` | The console is the first serial port, not the screen |
| `diag=on` | DIP switch 6: the ROM runs its long tests |
| `machine-id=N` | `nws5000x` and `nws4000`: the number in the ID ROM, `hostid` in NEWS-OS. Licences are tied to it |
| `news-idle=off` | `nws3260` only: let the CPU spin in the idle loop of NEWS-OS 4 and 5 |

- **The year:** NEWS-OS 3 to 5 do not know the years from 2000 on. Give it the
  time of 28 years ago: the days of the week are the same. 6.1.2 knows them.
- **MAC address:** the monitor of the NWS-5000X and the boot program of
  NEWS-OS 3.3 take only one of Sony's, `08:00:46:...`. The machines give
  QEMU's own addresses (`52:54:00:...`) that prefix.
- **Power off:** in releases 3 and 4 `shutdown -x now` ends LEMU and
  `shutdown -h now` goes to `NEWS>`. In release 5 `shutdown -y -i0 -g0` ends
  LEMU, in release 6 `init 0`. On the NWS-5000X use `halt -x`, or `off` at the
  monitor's prompt.

- **3.2 with `serial-console=on`:** only `shutdown -x now` ends it well. The
  kernel wants a screen when it reboots or halts, and panics without one.

## The kits

The folders `newsos*` hold run.sh, run.cmd and README.txt of the portable
kits. `release/mkrelease.sh KIT VMDIR BINDIR OUT.tar.lz` packs one: VMDIR has
the disk `KIT.img` and the ROMs, BINDIR is the output of
`../release/buildall.sh`. The names are in `../release/README.md`.

## Installing NEWS-OS 3.2

The tape is `newsos32.01` to `newsos32.22`, one file each, in 512-byte
records. Unpack only the gzip layer: what is inside is compressed too, and
the installer wants it so. The biggest disk that 3.2 knows is `hd286`, 586764
blocks. The disk must be empty, else the copy fails without a word.

    truncate -s 300423168 newsos32.img
    qemu-system-m68k -M nws1580,model=pws1560 -L nws1580 \
        -device scsi-hd,drive=hd,scsi-id=0,vendor=CDC,product=94171-9,ver=5950 \
        -drive file=newsos32.img,format=raw,if=none,id=hd \
        -device scsi-tape,scsi-id=5,drive=t0 \
        -drive file=news32.tap,format=raw,if=none,id=t0,readonly=on

1. `NEWS> bo tu()`, machine type `nws1750`: this copies a small system from
   the tape into the swap partition. Then quit LEMU.
2. The kernel of this small system swaps on the whole disk from block 16384
   on. With a disk of this size that is over its own programs, and they
   crash. Let it begin at block 32768, behind them:

       printf '\000\001\000\000' | dd of=newsos32.img bs=1 seek=8746134 conv=notrunc
       printf '\062' | dd of=newsos32.img bs=1 seek=8746143 conv=notrunc

3. Start LEMU again, `NEWS> bo hd(0,0,1)`. Terminal type `news` is the
   screen; the machine type is NWS-1750 again.
4. All packages together do not fit into `/public`. The rest can go to the
   big partition `h`, which the installer mounts on `/mnt`: they are tar
   files on the tape, in the order of `/etc/rc` of the small system.

`xinit` starts X11. After the command `X10` it starts X10.

## Installing NEWS-OS 3.3

You need the installation floppy and the four tapes of the kit NWU-653. The
biggest disk that 3.3 knows is `hd639`, 1309896 blocks:

    truncate -s 670666752 newsos33.img
    qemu-system-m68k -M nws1580 -L nws1580 \
        -device scsi-hd,drive=hd,scsi-id=0,vendor=HITACHI,product=DK515C,ver=CS01 \
        -drive file=newsos33.img,format=raw,if=none,id=hd \
        -device scsi-tape,scsi-id=5,drive=t0 \
        -drive file=news33t1.tap,format=raw,if=none,id=t0,readonly=on \
        -drive file=install.img,format=raw,if=floppy

1. `NEWS> bo fh()copy` copies a small system from the tape to the disk and
   boots it. If it stops, `NEWS> bo hd(0,0,1)` boots it again.
2. Install on the screen, not on a serial console: only then the installer
   sets up X11.
3. All packages need 129 MB, more than the default `/public` has. In the
   partition menu press `n`, `f`, `h`, `5`, then `k` until `/public` is big
   enough, and `r`. Now `%` selects all.
4. For each next tape give the monitor `change t0 news33t2.tap raw read-only`,
   then type `next`.

`/etc/envtab` holds the time zone, but telnet logins do not read it. Give
them the same one with `/etc/chzone -l PST8PDT`. There is no DNS: the
programs of 3.3 read only `/etc/hosts`.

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

## Installing NEWS-OS 4.1C

You need the first installation floppy and the two QIC-120 tapes of the kit
NWF-671C. The tape drive has SCSI ID 5 and records of 512 bytes:

    qemu-system-m68k -M nws1250 -L nws1250 \
        -device scsi-hd,drive=hd,scsi-id=0,vendor=HITACHI,product=DK516C,ver=CS01 \
        -drive file=newsos41c.img,format=raw,if=none,id=hd \
        -device scsi-tape,scsi-id=5,drive=t0 \
        -drive file=tape1.tap,format=raw,if=none,id=t0,readonly=on \
        -drive file=install.img,format=raw,if=floppy

1. `NEWS> bo fh()copy/i` copies a small system from the tape to the disk.
   `NEWS> bo sd(0,0,1)` boots it.
2. The installer takes single keys: no Return after them. The kit type is
   `b`, two QIC-120 tapes.
3. All packages (187 MB) fit in the default partitions. When it asks for
   volume 2, give the monitor `change t0 tape2.tap raw read-only`, then type
   `next`.

## Installing NEWS-OS 4.2.1R

This one is for the NWS-5000X and comes on a CD-ROM. The drive has SCSI ID 6.

    truncate -s 1900M newsos421.img
    qemu-system-mips64 -M nws5000x -L nws5000x \
        -rtc base="$(date -u -v-28y +%Y-%m-%dT%H:%M:%S)" \
        -device scsi-hd,drive=hd,scsi-id=0 \
        -drive file=newsos421.img,format=raw,if=none,id=hd \
        -device scsi-cd,drive=cd,scsi-id=6 \
        -drive file=newsos421.iso,format=raw,if=none,id=cd,readonly=on

1. `> install` copies a small system to the disk. For the size of the root
   partition type `63M`.
2. The installer takes a letter, then `y`. Do not take the default
   partitions: put `/usr` on `f`, which has the rest of the disk. All
   packages need 484 MB.
3. It ends with "Halt" at the monitor's prompt: `bo` boots the disk.
4. `/usr/sony/etc/dmset` turns the NEWS Desk login on.

**DNS:** `/etc/resolv.conf` needs `resolver local` before `resolver bind`,
else the system does not read `/etc/hosts` any more, not even for its own
name.

## Installing NEWS-OS 5.0.1U and 5.0.2U

These come on QIC tapes (`-device scsi-tape,scsi-id=5`, records of 512
bytes). `NEWS> bo st(5)` labels the disk and copies a mini root to
partition `b`. The next step wants Sony's boot and root floppies. No dump of
them is known, so build a small installer disk from the mini root and the
package `core` of the tape, and start the installation from that.

**A bug in Sony's kernels** stops programs that write much to a pipe:
`setqsched()` (5.0.1) and `kmem_free()` (5.0.2) call `softcall()` before they
set `strbcflag`. The soft interrupt runs at once, sees the flag clear and
does not wake the process that waits for a STREAMS buffer. The fix is to
store the flag before the call: a few instructions in `/stand/unix`.

**DNS:** `/etc/netconfig` needs `tcpip.so,/usr/lib/resolv.so` in 5.0.1 and
`tcpip.so,resolv.so` in 5.0.2, and `/etc/inet/resolv.conf` needs a `domain`
line.

## NEWS-OS 6.1.2

No installation medium of it is known, only the image of a disk from an
NWS-4000. The kernel on it is the one for this machine, so it does not run on
the NWS-5000X.

    qemu-system-mips64 -M nws4000,autoboot=on,machine-id=0x... \
        -device scsi-hd,drive=hd,scsi-id=0,vendor=SEAGATE,product=ST12550N,ver=0014 \
        -drive file=newsos612.img,format=raw,if=none,id=hd

- **Licence:** `init` stops at the monitor if `/etc/licenses/license.dat` is
  not for this `machine-id`.
- **The disk's name** must be the one that the system was installed on.
- **Graphical login:** `DM=sxdm` in `/etc/rc.custom`.
- **Colours:** `/etc/X0.screens` has a line for the screen, `/dev/fb0` for 256
  colours, `/dev/fb0 depth:16` or `/dev/fb0 depth:24` for more.
