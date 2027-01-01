# IBM PC XT

LEMU's `isapc` machine, made to look like an IBM PC XT (5160) for software
that knows only the XT: PC/IX 1.0, QNX 1.1 and QNX 1.2.

## The XT parts

| Option | What it does |
|---|---|
| `-global isa-pcspk.xt-switches=0x6d` | Port 0x62 gives the system board switches SW1, 8..1 as bits 7..0 (1 = off): bit 1 = 8087, bits 3-2 = memory banks, bits 5-4 = display (10 = CGA 80x25, 11 = MDA), bits 7-6 = floppy drives - 1. 0x6d: 640 KB, CGA 80x25, 2 drives, no 8087. Without it port 0x62 reads 0xff and XT software picks the MDA. |
| `-device xt-hdc,drive0=hd0[,drive1=hd1]` | The IBM/Xebec fixed disk adapter: ports 0x320-0x323, IRQ 5, DMA 3. `type0`/`type1` = the Xebec jumper type (0: 306/4, 1: 612/4, 2: 615/4, 3: 306/8, all 17 sectors); 0xff (default) picks it from the image size. |
| `-option-rom ibm-xebec-62x0822-1985.bin` | IBM's BIOS for the adapter (4 KB). SeaBIOS runs it, and boots from the disk through it. |
| `-vga std -global isa-vga.cga-crtc=on` | XT software sets the CGA's 6845 for 8-line characters. With cga-crtc, the VGA keeps its 80x25 timing while CR0-7 are locked, stretches CGA cursor lines to the 16-line cell, and wraps the text screen at 16 KB, with the CGA mirror at 0xbc000. |
| `-global isa-fdc.fallback=120 -global isa-fdc.fixed-rate=on` | 5.25" drives (a drive that starts empty takes the fallback type: 144 makes a 360 KB image single-sided). The XT adapter has no data rate register, so fixed-rate turns the rate check off. |
| `-global isa-serial.thre-kick=off` | COM1 and COM2 as an INS8250: turning on the transmit interrupt while THR is empty does not raise it. QNX 1.2 needs that. |
| `-global isa-fdc.no-wrap-seek=on` | A transfer that ends on the last sector of a track does not set Seek End in ST0. MINIX 1.x and 2.0 take that bit for an error and print "Unrecoverable disk error" at the end of each track. |

## Guests

| Folder | Guest | Kit | Notes |
|---|---|---|---|
| pcix10 | PC/IX 1.0 (1984) | pcix10xt-lemu | Installed from the 19 floppies, see below. |
| qnx11 | QNX 1.1 (1983) | qnx11xt-lemu | The free demo floppy, see below. |
| qnx12 | QNX 1.2 (1984) | qnx12xt-lemu | On a hard disk, with the C compiler, see below. |

Pack: `sh release/pack.sh pcix10 VMDIR STAGE/i386 OUT/pcix10xt-lemu.tar.lz`,
the same with qnx11 and qnx12.

## PC/IX 1.0

- Install from the 19 floppies (1 Maintenance, 2-9 Core, 10-19 add-ons):
  boot disk 1, `install` at the `$$` prompt, choice 3, then 5 and 7.
  The add-on disks are `backup` archives: `cd /; /priv/restore -xv`.
- PC/IX knows only 305 cylinders: 10 MB, Xebec type 0.
- Its kernel reads a 17-sector track into one 512-byte DMA buffer with
  autoinit, and checks the disk with DMA verify: xt-hdc handles both.
- No year 2000: give 98 for 2026 at the date prompt.
- COM2 is the LEMU serial gateway (`-serial bbs:share`). The kit's
  `/usr/lib/INnet/connect.con` has an entry for it, so `connect lemu` opens
  it with `type=terminal`. `connect device=/dev/tty1` alone leaves the line
  in echo mode: PC/IX echoes the gateway's output back, and the gateway
  takes it for commands.

## QNX 1.1

- The only QNX 1.1 that we know of is the demo floppy (360 KB,
  https://virtuallyfun.com/2020/10/05/qnx-1-1-demo-disk/). Log in as `demo`.
- Its boot sector sets no stack: `qnx11/tools/fixboot.py` repairs that.
- It reads the 9th sector of each track with an EOT of 8. LEMU's floppy
  controller gives the sector, as the uPD765 does.

## QNX 1.2

- The disk is Mihai Gaitos' image, which boots from the hard disk
  (https://hawk.ro): the kernel is behind the partition, at cylinder 301.
- The kernel turns on all interrupts of COM1 before its device table is
  ready. With an interrupt at that moment it hangs: use `thre-kick=off`.
- COM1 is `$mdm` (`$tty3`). Two lines in `/config/sys.init` start a login there:
  `stty baud=9600 >$mdm` and `ontty 3 login <$mdm &`. They must come before
  `pri 15`, or the login gets the lowest priority, next to the clock.
- `../pc/qnx221/tools/qnx2fs.py` reads and writes this disk too.
