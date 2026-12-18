# A/UX 2.0 on the Macintosh IIx (macii)

**TL;DR** `-M macii` is LEMU's Macintosh IIx: a 68030 and 68882, Apple's
ROM 97221136, and NuBus with the Apple Macintosh Display Card 8•24 in
slot 9. It boots System 6 and A/UX 2.0 from a SCSI disk. A/UX 2.0 does
not start on the q800 ("This startup disk will not work on this
Macintosh model").

    qemu-system-m68k -M macii -m 32 -bios 97221136.rom \
        -drive file=pram.img,format=raw,if=mtd \
        -device scsi-hd,scsi-id=0,drive=hd0 \
        -drive file=root.img,format=raw,if=none,id=hd0

Kit: aux20macii-lemu.tar.lz (aux20/: run.sh, run.cmd, README.txt; pack with
release/mkrelease.sh). It has a 1152x870 screen, and serial0 on telnet
port 32023.

## Files

| File | Option | What it is |
|---|---|---|
| `97221136.rom` | `-bios` | Apple's ROM of the IIx, IIcx and SE/30, 256 KB. Not in this tree. |
| `341-0868.bin` | `-M macii,vrom=FILE` | The 8•24 card's Declaration ROM, 32 KB. Not in this tree. |
| `pram.img` | `-drive if=mtd` | The PRAM, 256 bytes. An empty file works: Mac OS fills it. |
| `root.img` | `scsi-hd,scsi-id=0` | The disk |

## Machine

- RAM: 1, 4, 5, 8, 16, 17, 20, 32, 64, 65, 68, 80 or 128 MB (two banks
  of SIMMs). The default is 8 MB.
- `monitor=N`: the monitor on the 8•24 card. Tested: 6, the 13" 640x480
  colour monitor (the default), 3, the Two-Page 1152x870 B&W monitor,
  and 0, the 21" 1152x870 colour monitor. The card's ROM picks a gamma
  table from it: on the 21" monitor, white is cream.
- VIA1, VIA2, the SCC (serial0 is the modem port, serial1 the printer
  port), the 5380 SCSI with pseudo-DMA, the ASC, ADB keyboard and mouse,
  NuBus slots 9 to E. The IWM is a stub: no floppy.
- No Ethernet: the IIx has none, and LEMU has no NuBus Ethernet card.

## A/UX 2.0

- Power off: Special > Shut Down, or `/etc/powerdown` as root. VIA2 PB2
  turns the Mac off and QEMU ends. `/etc/shutdown` is the BSD one:
  `shutdown -h now`.
- Serial login: in `/etc/inittab`, change `00:2:off:/etc/getty tty0
  at_9600` to `respawn`, then `init q`. serial0 then has a login, for
  the lemu MCP's `serial-run`. Answer `TERM = (vt100)` with Return.
- Text console: in the login window, Options > Change Session Type
  (Cmd-S). Tab, Tab and the arrows pick Console Emulator; Return twice.
- Mouse: A/UX speeds up steps of 4 counts. The lemu MCP tools find that
  on the first move (about 15 s) and use steps of 2.
- Screen size: if the Finder uses only part of a bigger monitor, the
  System file keeps the old size in its 'scrn' resource (the login window
  uses another System file, so it fills the screen). Remove it as root:

  ```
  cd "/mac/sys/System Folder"; cp System /tmp/Sys
  echo "delete 'scrn' (0);" > /tmp/d.r
  /mac/bin/rez -a /tmp/d.r -o /tmp/Sys
  ```

  Then Special > Logout, and `cp /tmp/Sys System`. Mac OS then uses the
  size of the monitor, whichever it is.

## The 5380 (hw/m68k/macii-scsi.c)

- DMA send: DRQ is on while the output latch is empty, as on the chip,
  so drivers write one more byte at the end.
- DRQ and IRQ go to VIA2 CA2 and CB2, active high. VIA2 latches its
  flags, as a real 6522 does (`live-drq=false`).
- A status read while the target waits for QEMU's disk I/O waits for
  that I/O. sash gives up after 125000 polls ("Protocol Error
  Processing SCSI request"), which a fast host CPU passes before the
  disk answers.
