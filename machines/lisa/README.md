# Apple Lisa and Macintosh XL

<!-- Copyright (c) 2026 Natalia Portillo <claunia@claunia.com> -->

**TL;DR** LEMU emulates the Lisa (1983, with Twiggy drives), the Lisa 2/5,
the Lisa 2/10 and the Macintosh XL, with Apple's own ROMs. The Lisa Office
System from 1.0 to 3.1, the Lisa Workshop, UniPlus, XENIX and MacWorks XL
install from their diskettes and start from the hard disk. `*/run.sh`
starts the kits below.

`hw/m68k/lisa.c` is the board: the MMU, memory and parity, the VIAs and the
SCC. The rest are devices: `hw/display/lisa_video.c` (the video, run by
its video state ROM), `hw/input/lisa_cops.c` (keyboard, mouse, clock and
soft power), `hw/block/lisa_fdc.c` (the 6504 floppy controller running the
real I/O ROM, with the Twiggy and Sony drives), `hw/block/lisa_profile.c`
(the ProFile and the 2/10's internal Widget) and `hw/audio/lisa_speaker.c`
(the speaker).

## Machines

| Machine | `-M` | Drives | Hard disk | Screen | ROMs |
|---|---|---|---|---|---|
| Lisa | `lisa` | two Twiggy (860K) | ProFile | 720x364 | boot ROM H (`341-0175-h`, `341-0176-h`), Twiggy I/O ROM `341-0138f.bin`, `vidstate.rom` |
| Lisa 2/5 | `lisa2` | one Sony 400K | ProFile | 720x364 | boot ROM H, I/O ROM A8 `341-0290-b`, `vidstate.rom` |
| Lisa 2/10 | `lisa210` | one Sony 400K (IWM) | internal Widget | 720x364 | boot ROM H, I/O ROM 88 `341-0281-d`, `vidstate.rom` |
| Macintosh XL | `macxl` | one Sony 400K (IWM) | internal Widget | 608x431, square pixels | boot ROM 3A (`341-0347-a`, `341-0346-a`), I/O ROM 88, screen kit `341-0348-a` |

- The ROMs are not in this tree: QEMU looks for them where `-L` points,
  under those names (MAME's), or takes the 16 KB boot ROM with `-bios`.
- `-m` is up to 2 MB, in 128 KB steps; the kits use 1 MB.
- The video takes its size and timing from the video state ROM. Bit 7 of
  the Lisa's holds the machine's serial number, which the Office System
  tools and UniPlus are bound to: `tools/vidstate-serial.py` shows or sets
  it. The Mac XL's screen kit ROM has none.
- The hard disk is `-drive if=ide` (the ProFile on the parallel port, or
  the 2/10's Widget). The floppy drives are `-drive if=floppy`: index 0 is
  the Lisa's upper Twiggy, index 1 the lower one or the Sony.
- `-global lisa-fdc.pram=pram.bin` keeps the parameter memory (what the
  battery keeps) in a 64-byte file.
- The speaker plays what the keyboard VIA's shift register sends out while
  it runs free, at the volume of the VIA's PB1-PB3: the beeps of the boot
  ROM, the Office System and MacWorks. `-audiodev` picks where it goes.
- The VIAs run at 20.37504 MHz / 40 (509 kHz), and at / 16 (1.27 MHz) on
  the 2/10 and the Mac XL, as their I/O ROM 88 tells the software. Their
  beeps are an octave higher than the 2/5's.
- The kits run `-icount shift=11,align=on`: the 68000 runs at about 0.5
  MIPS, as the ROMs' timing loops want, and align holds it to real time.
  Without align, UniPlus and XENIX, which wait in a loop, run their clocks
  about twelve times too fast.
- `system_powerdown` presses the power button. The soft power off of the
  Lisa OS, UniPlus, XENIX and MacWorks turns the machine off and QEMU
  exits.

### Disks

- Hard disks are AaruFormat images (`.aif`), which keep the 20-byte tag of
  every block beside its 512 bytes of data. Make one with
  `qemu-img create -f aaruformat -o media_type=apple-profile` (5 or 10 MB)
  or `apple-widget`. Raw 532-byte-block images and DiskCopy 4.2 images
  with tags work too; `tools/raw2blu.py` turns a raw one into a BLU image
  for Aaru. `qemu-img convert` loses the tags.
- A Widget sends its blocks data first; UniPlus and XENIX drive it as a
  ProFile, tag first. Their kits set `-global lisa-profile.tags-first=on`,
  so the image keeps their own data and tag in place.
- Diskettes are DiskCopy 4.2 images (with or without tags), raw images
  (409,600 bytes for the Sony, 871,424 for the Twiggy) or AaruFormat ones
  of 400K diskettes.
  Twiggy DiskCopy images are in Sigma Seven's order (side 0, then side 1).
- A Twiggy holds its disk until the Lisa lets it go: `eject floppy0`
  presses the drive's eject button (QEMU answers that the drive is
  locked) and the Lisa throws the disk out; `eject -f` pulls it at once.

### LisaTest

- Apple's LisaTest 3.0 diskette starts on the `lisa2` machine and runs its
  short test. The memory boards, the I/O board, the diskette drive and the
  ProFile pass.
- The CPU board fails one check: the video test counts turns of a
  five-instruction loop between two vertical retraces, and wants a count
  within 0.1%. QEMU gives every instruction the same time, not the 68000's
  cycles, so the count comes out about 25% short.
- The CPU board's other tests pass. They time the VIAs (the 68000 waits for
  their E clock), the bus timeout and the clock's alarm.
- LisaTest writes its error log to the diskette (block 771): the test's file
  name, then the error and the step.

## Kits

| Kit (`<name>.tar.lz`) | Guest | Machine | Disk | Starts at |
|---|---|---|---|---|
| [lisaos-1.0-lisa-lemu](los10/run.sh) | Lisa Office System 1.0, LisaWrite, LisaDraw, LisaGraph and LisaProject 1.0; LisaGuide 1.0 diskette | `lisa` | `profile.aif` (5 MB) | Office System desktop |
| [lisaos-1.2-lisa-lemu](los12/run.sh) | Lisa Office System 1.2, the same 1.0 tools; LisaGuide 1.0 diskette | `lisa` | `profile.aif` (5 MB) | Office System desktop |
| [lisaos-2.0-lisa2-lemu](los20/run.sh) | Lisa Office System 2.0, the seven 2.0 tools; LisaGuide diskette | `lisa2` | `profile.aif` (5 MB) | Office System desktop |
| [lisaos-3.1-lisa2-lemu](los31/run.sh) | Lisa Office System 3.1, the seven tools | `lisa2` | `profile.aif` (5 MB) | Office System desktop |
| [lisaos-3.0-lisa210-lemu](los30/run.sh) | Lisa Office System 3.0, the seven tools | `lisa210` | `widget.aif` | Office System desktop |
| [lisabasic-2.0-lisa2-lemu](basic20/run.sh) | Lisa Workshop 2.0 with BASIC-Plus | `lisa2` | `profile.aif` (5 MB) | Workshop command line |
| [lisaworkshop-2.0-lisa210-lemu](lpw20/run.sh) | Lisa Pascal Workshop 2.0 | `lisa210` | `widget.aif` | Workshop command line |
| [lisaworkshop-3.0-lisa210-lemu](lpw30/run.sh) | Lisa Workshop 3.0 with BASIC 3.0 | `lisa210` | `widget.aif` | Workshop command line |
| [uniplus-1.4-lisa210-lemu](uniplus14/run.sh) | UniPlus+ UNIX System V 1.4 | `lisa210` | `widget.aif` (tags first) | boot program prompt; root login on the console and Serial B |
| [xenix-3.0-lisa210-lemu](xenix30/run.sh) | SCO XENIX 3.0 with the development and text systems, Multiplan, LYRIX | `lisa210` | `widget.aif` (tags first) | boot prompt; root login on the console and Serial B |
| [macworksxl-3.0-macxl-lemu](macxl/run.sh) | MacWorks XL 3.0, MacWrite 2.2, MacPaint 1.5; MacWorks diskettes | `macxl` | `widget.aif` | Macintosh Finder |

- Every kit was installed in LEMU from the original diskettes, as their
  manuals say. Each kit's README tells how to use it.
- LisaGuide runs from its diskette when the Lisa starts from the hard disk
  with the diskette in the drive. The LisaGuide 1.0 diskette is not a
  startup disk: started from it, the Lisa ejects it and stops with error 10735
  (the loader finds no SYSTEM.LLD).
- MacWorks keeps 20 events in its queue, and MacWrite takes about 30 ms to
  draw each character. Keys sent faster than that, by a tool or a paste,
  fill the queue and later ones are lost; the COPS delivers them all.
- UniPlus's root diskette was damaged: its `/bin`, `/etc` and `/dev` were
  relinked from the files still on it. Its boot program is serialized to
  one Lisa, whose serial number the kit's `vidstate.rom` holds.
- LisaWrite and LisaProject 1.0 came serialized to other Lisas; their file
  serial (the LisaFS file label at `0x42`) was cleared on working copies,
  so the installer serialized them to the kit's Lisa.
- The Multiplan and LYRIX activation keys were made for the kit (serial
  LEM-000001): the originals are lost.

[release/mkrelease.sh](release/mkrelease.sh) packs a kit from the one build
of [../release](../release/README.md), with the folder that holds the kit's
disk, ROMs and diskettes:

    sh release/mkrelease.sh los31 VMDIR STAGE/m68k lisaos-3.1-lisa2-lemu.tar.lz

[release/check.sh](release/check.sh) checks a feature list of the build
against [release/required.txt](release/required.txt).
