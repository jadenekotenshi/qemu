# Acorn Archimedes and Risc PC

<!-- Copyright (c) 2026 Natalia Portillo <claunia@claunia.com> -->

**TL;DR** `ar120a420/run.sh` boots Arthur 1.20 on `-M a420`, the
Archimedes 420, to the Arthur desktop with its 20 MB ST506 hard disc.
`ro200a3000/run.sh` boots RISC OS 2.00 on `-M a3000`, the BBC
A3000, to the desktop from its hard disc. `riscix121a540/run.sh` boots
RISC iX 1.21 on `-M a540` to a multi-user login with X11 and the network;
`riscix121r140/run.sh` does the same on `-M r140` from its ST506 discs.
`ro310a5000/run.sh` boots RISC OS 3.10 on `-M a5000` to the desktop from
a 512 MB IDE disc. `ro350rpc600`, `ro360rpc700` and `ro371rpcsa` boot RISC OS
3.50, 3.60 and 3.71 on the Risc PC 600, 700 and StrongARM (`-M riscpc600`,
`riscpc700`, `riscpcsa`) to the desktop from IDE discs holding Acorn's boot
sequences; the 700 and StrongARM also have an IDE CD-ROM drive.

## The machines

| Machine | CPU | Chips | State |
|---|---|---|---|
| `a3000` | `arm2` (also `arm250`, `arm3`) | MEMC1a, IOC, VIDC1a, WD1772, 6551, printer latch, PCF8583; ICS ideA IDE card (`ics-ide-rom=`) | RISC OS 2.00: desktop, floppy, hard disc, sound, serial, printer |
| `a420` | `arm2` (also `arm3`) | as the A3000, 2 MB, four slots, the HD63463 ST506 controller with 4-head discs (`st506-heads=4`) | Arthur 1.20: desktop, floppy, 20 MB ST506 disc, sound |
| `r140` | `arm2` (also `arm3`) | as the A3000, four slots, the HD63463 ST506 controller (`-drive if=ide,index=0|1`, `st506-heads=`, `st506-secs=`) | RISC OS 3.10; RISC iX 1.21 from ST506, X11, network |
| `a5000` | `arm3` | MEMC1a, IOC, VIDC1a, IOEB, 82C710 (uPD72065 floppy, IDE `-drive if=ide`, 16450 serial, printer), PCF8583, four slots | RISC OS 3.10: desktop, floppy (DD and HD), IDE up to 512 MB, serial |
| `riscpc600`, `riscpc700`, `riscpcsa` | `arm610`, `arm710`, `sa110` | IOMD (PS/2 keyboard, quadrature mouse, timers, video and sound DMA), VIDC20, FDC37C665 (uPD72065 floppy, IDE and ATAPI CD `-drive if=ide`, 16550 serial, printer), PCF8583; `-m` 4 to 128 MB, `vram=` 1 or 2 MB | RISC OS 3.50, 3.60, 3.70 and 3.71: desktop, floppy, IDE up to 2 GB, CD-ROM (3.6 on), 8-bit sound |
| `a540` | `arm3` (also `arm2`) | as the A3000, up to 16 MB on four MEMCs, four slots; AKA31 SCSI card (`scsi-rom=`, slot 0), AKA25 Ethernet (`-nic`, slot 1) | RISC OS 3.10; RISC iX 1.21 multi-user, X11, network |

The CPUs are new in `target/arm`: `arm2`, `arm250` and `arm3` have only
the 26-bit modes and no MMU of their own (the MEMC translates, through
`include/hw/arm/ext-mmu.h`); `arm610`, `arm710` and `sa110` add the
32-bit modes. In a 26-bit mode R15 holds the PSR: see the commit
`target/arm: add the 26-bit Acorn-era cores` for what that changes.

## icount

RISC OS times the CPU at start (a delay loop against IOC timer 0) and
works out VIDC and memory settings from it. Under plain TCG the loop takes
3 or 4 timer ticks instead of about 500, and if the host stalls during it
the result is 0 and RISC OS hangs setting the screen mode. The kits run
with `-icount shift=N,align=on,sleep=on` (7 for the ARM2, 6 for the ARM3),
which gives the CPU a fixed pace and keeps time with the host; without
`align=on` the idle loop makes guest time run ahead.

## Kit

[ro200a3000/run.sh](ro200a3000/run.sh) and [run.cmd](ro200a3000/run.cmd)
start the kit `ro200a3000-lemu` (see [README.txt](ro200a3000/README.txt));
[release/mkrelease.sh](release/mkrelease.sh) packs it from the one build of
[../release](../release/README.md):

    sh release/mkrelease.sh ar120a420 MEDIADIR STAGE/arm ar120a420-lemu.tar.lz
    sh release/mkrelease.sh ro200a3000 MEDIADIR STAGE/arm ro200a3000-lemu.tar.lz
    sh release/mkrelease.sh riscix121a540 MEDIADIR STAGE/arm riscix121a540-lemu.tar.lz
    sh release/mkrelease.sh riscix121r140 MEDIADIR STAGE/arm riscix121r140-lemu.tar.lz
    sh release/mkrelease.sh ro310a5000 MEDIADIR STAGE/arm ro310a5000-lemu.tar.lz
    sh release/mkrelease.sh ro350rpc600 MEDIADIR STAGE/arm ro350rpc600-lemu.tar.lz
    sh release/mkrelease.sh ro360rpc700 MEDIADIR STAGE/arm ro360rpc700-lemu.tar.lz
    sh release/mkrelease.sh ro371rpcsa MEDIADIR STAGE/arm ro371rpcsa-lemu.tar.lz

`MEDIADIR` holds the ROMs, the CMOS, the hard disc and the floppies. They
are never committed: the kit gets them from there.

## Files

| File | Option | What it is |
|---|---|---|
| `riscos200.rom` | `-bios` | RISC OS 2.00, 512 KB (`ROM200` in the arcarc.nl archive) |
| `ics-ide.rom` | `-M a3000,ics-ide-rom=` | ICS ideA A3000 internal IDE card, IDEFS 3.06 (22 Apr 1993) |
| `cmos.bin` | `-drive if=mtd` | The PCF8583's 256 bytes: the `*Configure` settings |
| `hd.qcow2` | `-drive if=ide,index=0` | 500 MB IDE disc (1015/16/63), IDEFS drive 4, "IDEDisc4" |
| `floppies/apps1.adf` | | RISC OS 2.00 Applications Disc 1 (ADFS D) |
| `floppies/apps2.adf` | | Applications Disc 2 (ADFS D) |
| `floppies/extras.adf` | | Extras (ADFS E) |
| `floppies/support.adf` | | Support (ADFS D) |
| `floppies/icsutils.adf` | | ICS "IdeA Utilities 1991": !IDEFormat, !IDEIdent and others (ADFS E) |

The kit's CMOS is RISC OS 2's defaults, then `*Configure NoCaps`,
`FontSize 64K`, `Floppies 1`, `IDEFSDiscs 1`, `FileSystem IDEFS`,
`IDEFSDrive 4` and `Boot`. The desktop starts by itself (Language 3) in
mode 12, after `$.!Boot` on the hard disc has run.

The hard disc was made in LEMU with ICS's own tools: `!IDEFormat` from
the utilities disc, `*Configure IDEFSDiscs 1`, then the four RISC OS
floppies and the utilities copied on, laid out as RISC OS 2 hard discs
were: one `!System` and `!Fonts` in the root (the Extras disc's `!System`
merged into it), the rest of each disc in `Apps1`, `Apps2`, `Extras`,
`Support`, the utilities in `ICSUtils`, and `$.!Boot` (an Obey file that
runs `!System` and `!Fonts`) with the disc's boot option set to Run.

## Floppies

- Plain sector images (`.adf`): ADFS D and E (800 KB), F (1.6 MB), L
  (640 KB), M and S, DOS 720 KB and Atari ST 360 KB, and on the A5000
  and Risc PC DOS 1.44 MB and 1.2 MB, told apart by size.
- Change discs with `change floppy0 FILE` in the monitor or the MCP
  `media` tool. A disc change shows on IOC IRQ B bit 4 and clears when
  the head moves with a disc in, as on the real drive.
- Copy-protected originals in other formats (APD, FDI, HFE) do not work.
- A disc takes the format the guest writes on it, as a real floppy
  does. Make a blank disc as an empty file (`: > blank.adf`); `*Format`
  grows the image to the format's size, and formatting a disc again
  in another format grows or shrinks it to the new one. A blank disc
  reads as unformatted ("Disc not formatted"), not as an empty drive.
- Formats tested on blank images, one of each size (all read back
  after taking the image out and putting it in again):

  | Format | Image size | A420 (Arthur) | A3000 (2.00) | R140, A540 (3.10) | A5000 (3.10) | Risc PC (3.50–3.71) |
  |---|---|---|---|---|---|---|
  | ADFS F 1.6 MB | 1,638,400 | – | – | "Density not supported" | yes | yes |
  | ADFS E, D 800K | 819,200 | D | E, D | yes | yes | yes |
  | ADFS L 640K | 655,360 | yes | yes | yes | yes | yes |
  | DOS/Q 1.44 MB | 1,474,560 | – | – | – | yes | yes |
  | DOS/H 1.2 MB | 1,228,800 | – | – | – | yes | yes |
  | DOS/M, Atari/M 720K | 737,280 | – | – | yes | yes | yes |
  | Atari/N 360K (one side) | 368,640 | – | – | yes | yes | yes |

  Arthur offers only L and D, RISC OS 2.00 only L, D and E. `*Format`
  is an ADFS command: on the A3000 kit, which starts in IDEFS, type
  `*ADFS` first.

## Arthur on the A420

- Arthur 1.20 is `ROM120` in the arcarc.nl archive, with one stray byte at
  the end: the kit's `arthur120.rom` is its first 512 KB.
- Arthur's ADFS checks for a floppy differently from RISC OS 2: it turns
  the motor on, reads IOC IRQ B bit 4 (disc changed), and if it is set
  pulses latch A bit 7 low to reset it and looks again. The machine now
  resets the drive's disc changed line on that pulse when a disc is in.
  It also reads the drive's READY on IOC control bit 2 (high when ready).
- The disc: Acorn's 20 MB ST506 shape (Miniscribe 8425, Kalok KL320 in
  HForm's list), 615 cylinders, 4 heads, 32 sectors of 256 bytes:
  20,152,320 bytes, 20,148,736 free when empty. It was formatted under
  Arthur with HFORM 1.72, the BASIC formatter from the RISC OS 2.00
  Support disc (`Acorn.HFORM`): without FileCore it makes an old map
  disc, the only kind Arthur reads. The Welcome disc was copied on, and
  HFORM put in `Library`, as on the A440's disc.
- A blank CMOS has no filing system, no drives, no sprite or font memory
  and the sound off. The kit's: `Floppies 1`, `HardDiscs 1`,
  `FileSystem ADFS`, `Drive 4`, `NoCaps`, `Mode 12`, `Language 3` (the
  desktop, as the Welcome disc's `UseDeskTop` sets), `SpriteSize 32K`,
  `FontSize 64K`, `RMASize 96K`, `SoundDefault 1 7 1`. Sizes are in K;
  `ScreenSize 160K` is too big on 2 MB.
- Arthur's `*Status` stops in paged mode at the bottom of the screen:
  Shift goes on.
- The Archimedes keyboard has @ over 2 and " over ': type with a US
  layout.

## The A5000

The IOEB and the 82C710 replace the older machines' WD1772, 6551 and
bank 5 latches:

- The 82C710's parts sit at PC ports, at &3010000 + port * 4 (bank 1,
  with or without address bit 21: RISC OS reads the IDE data register
  at &33107C0). Floppy DMA acknowledges are at &3012000, the one with
  terminal count at &302A000; ADFS's FIQ handler moves each byte.
- The floppy controller is a uPD72065 (`hw/block/upd72065.c`), as the
  82C710 has. ADFS finds a disc's density by trying the data rates, so
  a read at the wrong rate fails; it counts index pulses (IOC IRQ A bit
  2) to see that a disc is in.
- IDE is QEMU's `mmio-ide` with `strict-ata`: ADFS writes the next
  sector with nIEN set, and a drive keeps that interrupt pending until
  nIEN clears. Without it, a write now and then waits 30 s and fails
  with disc error 23.
- RISC OS 3.10 uses the 82C711's configuration sequence (&55 twice at
  &3F0); the 82C710's own works too.
- The IOEB's ID reads 5 (IOEB), the monitor ID a multisync; its control
  register picks VIDC's clock (24, 25.175 or 36 MHz).

The kit's disc:

- RISC OS 3.10's FileCore addresses a disc in bytes (29 bits, the top 3
  bits are the drive), so 512 MB is the most it takes. The kit's disc
  is 1040 cylinders, 16 heads, 63 sectors: 536,739,840 bytes.
- HForm (Applications Disc 2) asks for the large file allocation unit:
  it must be large enough that 2^idlen exceeds the number of fragments
  the map can hold (FileCore's `SanityCheckEDiscRecord`), or FileCore
  falls back to an old map at address 0 and says "Disc not understood".
  512 bytes is too small past about 120 MB; the kit's disc uses 2048.
- A disc FileCore cannot identify (blank, or with such a map) takes
  about 30 s to give up, while it tries each format.
- `*Configure RMASize`, `SpriteSize`, `FontSize` and `ScreenSize`
  without a K count pages (32 KB on 4 MB): `RMASize 64` takes 2 MB.

## The Risc PC

- Memory: ROM at 0 (mirrored to 16 MB), VRAM at &2000000, I/O at
  &3000000 (bank 0 IOMD, banks 1 and 2 the Super I/O, &3310000 the mouse
  buttons, low when pressed), VIDC20 at &3400000, EASI at &8000000, and
  the DRAM split over the two SIMM banks at &10000000 and &14000000.
  Unmapped addresses read 0, so RISC OS sizes the memory without aborts.
- The keyboard is PS/2 through IOMD. RISC OS 3.5 resets it and wants only
  &AA, half a second later; the status register's bit 2 is the odd
  parity of the byte held, or it asks for the byte again.
- VIDC20 plays 16-bit serial sound and the 8-bit log mode with its
  stereo image registers, which RISC OS 3.5 uses. A blank CMOS has the
  sound off: the kits set `*Configure SoundDefault 1 7 1`.
- The CPUs run RISC OS in the 32-bit modes as well as the 26-bit ones:
  TEQP and friends work in both, and a 32-bit exception clears the
  26-bit state.
- From RISC OS 3.6, the kernel looks for the FDC37C665 by reading its
  device id (&65, configuration register &0D) before it tells ADFS
  there is IDE. 3.50's ADFS does not ask.
- CD-ROM: CDFS and its ATAPI driver are in the 3.60 and 3.7x ROMs, not
  in 3.50. They need `*FX 162,138,1` (one CD drive, CMOS &8A) and the
  modules plugged in (`*RMReInit CDFSDriver`, `CDFS`, `CDFSFiler`) on a
  blank CMOS. The driver uses READ HEADER, MODE SENSE of all pages and
  MODE SELECT, which `hw/ide/atapi.c` now has. ADFS 3.29 (RISC OS 3.7)
  leaves IDENTIFY's data unread on the master while it probes the slave;
  under `strict-ata` the drives now accept that.
- CDFS 2.28/2.29 show ISO 9660 names in capitals. Discs with the
  ARCHIMEDES extension keep the RISC OS file types: `mkmedia.py iso`
  makes them.

### Ethernet: the AEH54 (Ether3)

`-nic user,model=ether3` (the default model on the Risc PC) puts Acorn's
AEH54 Ethernet card in slot 0 on the Risc PC, or slot 2 on the
Archimedes (`-M a5000 -nic user,model=ether3`; there `-nic` alone still
gives the Ether1). It needs the card's 128 KB ROM, `ether3.rom` (AEH54 in
the arcarc.nl archive: Acorn and Atomwide's AUN client ROM with the
Ether3 1.08 driver), next to the other ROMs.

- The card (`hw/arm/acorn_ether3.c`): the ROM in IOC space in 4 KB pages
  (a write picks the page), and the SEEQ 8005 in MEMC space, its
  registers on address lines 6-8. Writes come on data lines 16-31 on
  both machines. On the Risc PC, MEMC space is at &3000000 (bit 21
  clear; IOMD is at &3200000), and the interrupt is IOMD IRQ B bit 5.
- The card writes QEMU's MAC address into the ROM's description,
  "Acorn Ether3 (52:54:00:12:34:56)", where the drivers read it.
- The chip (`hw/net/seeq8005.c`): a 64 KB buffer split into a transmit
  area and a receive ring, frames chained by 4-byte headers, reached
  through the Buffer Window. It works out CRCs as the wire has them: the
  newer driver's self-test loops frames back with its own CRC (and a
  wrong one on purpose) and checks what comes back.
- The card ROM's Ether3 1.08 driver is an old (DCI 2) one, for its own
  InternetA; Acorn's Internet 5 stack needs the DCI 4 driver,
  `!System.310.Modules.Network.Ether3-16` in the RISC OS 3.71 boot
  sequence. That boot sequence's `310` modules (Internet 5.04, Mbuf
  Manager 0.17, Resolver 0.49, Ether3 4.23) are made for RISC OS 3.10 and
  later, which gives every kit with the card the same stack.
- The kits `ro310a5000`, `ro350rpc600`, `ro360rpc700` and `ro371rpcsa`
  start with `-nic user,model=ether3` and ship `ether3.rom`. Their discs
  start TCP/IP at boot with QEMU's user network defaults (10.0.2.15,
  gateway 10.0.2.2, name server 10.0.2.3), from the files in [net](net):
  - `Startup,feb` is `Choices:Internet.Startup`, the file Acorn's
    InetSetup would write: `ifconfig`, `route`, `Inet$Resolvers`.
  - `SetUpNet,feb` (Risc PC, in `!Boot.Choices.Boot.PreDesk`) and
    `SetUpNetA5000,feb` (A5000, `$.Choices.SetUpNet`) kill the card ROM's
    Ether3 and InternetA, load `Ether3-16` and run `!Internet`. Without
    the card (`-nic none`) they do nothing. A bare `*Obey` to stop would
    end the whole boot sequence, so they test with `SetEval` instead.
  - On 3.50 and 3.60 the 3.71 `!Internet` goes in `!Boot.Resources`
    and the five modules in `!System.Modules.Network` (3.50's `!System`
    is flat) or `!System.310.Modules.Network` (3.60). On 3.60 the
    pre-desktop stage runs before `!System` and `BootResources$Path` are
    set up, so `SetUpNet` runs `!System` itself and uses `Boot:Resources`.
    3.60's ROM Mbuf Manager is too old: `!Internet` unplugs it once and
    asks for a restart, and the kit's CMOS keeps that.
  - The A5000 has no Boot application: `!Internet` is in the root, the
    modules in `$.!System.Modules.Network`, and `A5000Boot,feb` is its
    `$.!Boot`. RISC OS 3.10 has no `*IfThere`, which `!Internet` uses, so
    the boot sequence's `Library.IfThere` goes in `$.Library` on
    `Run$Path`. A program run from the boot file (`ifconfig`) leaves 3.10
    at the `*` prompt when it ends, so the boot file ends with `Desktop`.
  - The files reach a disc on an ADFS floppy made with `mkmedia.py`
    (`zip#path` takes single files from Acorn's boot sequence zip).
- By hand, on RISC OS 3.71:

      *RMKill InternetA
      *RMKill Ether3
      *RMLoad System:310.Modules.Network.Ether3-16
      *RMReInit Internet
      *Boot:Resources.!Internet.bin.IfConfig ea0 10.0.2.15 netmask 255.255.255.0 up
      *Boot:Resources.!Internet.bin.Route add default 10.0.2.2
      *Boot:Resources.!Internet.bin.Ping 10.0.2.2

  Tested 2026-12-04 on the StrongARM with RISC OS 3.71: `*E3Info`
  shows "ea0: 8005 16 bit MEMC1a, slot 0, up" with no failed self-test,
  and 30 pings of 1472 bytes to QEMU's gateway all come back. On the
  A5000 (RISC OS 3.10) the card ROM's driver starts ("ea0: bussize 16,
  slot 2"); 3.10 has no TCP/IP in ROM.
  Tested 2026-12-04 from the kits' discs: on RISC OS 3.10 (A5000), 3.50,
  3.60 and 3.71 the boot sequence brings up ea0, `*ping 10.0.2.2`
  answers and `*gethost www.google.com` resolves through QEMU's name
  server; with `-nic none` each still boots to the desktop.

The kits' discs:

- RISC OS 3.50's FileCore is the 512 MB one (as 3.10): the 600's disc is
  512 MiB with a 2048-byte large file allocation unit. From RISC OS 3.6
  FileCore takes larger discs: the 700 and StrongARM discs are 2 GB
  (4161/16/63, 2,147,475,456 bytes), formatted with RISC OS 3.60's HForm
  2.44 with an 8192-byte unit.
- The boot sequences are Acorn's: RISC OS 3.50 and 3.60 from the
  "boot sequence" archives (riscos.com, 3QD), unpacked in the guest with
  the !SparkPlug they come with; RISC OS 3.71 from the J233 !Boot. The
  kits hold the installed discs only, never the archives or floppies.
- `mkmedia.py` makes an 800K ADFS D floppy or a CD from zips that carry
  RISC OS types (SparkFS's ARC0 field) or host folders (`,xxx` names):

      python3 mkmedia.py adfs -n Unarc unarc.adf unarc.zip
      python3 mkmedia.py iso -n Boot360 boot.iso part2.zip unarc.zip@Rebuild

## RISC iX on the A540

The kit `riscix121a540` (`riscix121a540/run.sh`) starts RISC OS 3.10,
which runs `$.!Boot` on the SCSI disc: it loads RISCiXFS from
`$.!RISCiX` and `*Boot`s RISC iX. The disc is a RISC iX 1.21 install from
a real machine, set up for the kit:

- Network for QEMU's user network: `/etc/hosts` 10.0.2.15, `/etc/netmasks`
  10.0.2.0, `/etc/rc.net` broadcast 10.0.2.255 and `ETHERNET=et0` (the
  Ether1; `en0` is the Ether2), `/etc/rc.config` `NIS=FALSE`,
  `/etc/resolv.conf` (the disc had only `resolve.conf`) 10.0.2.3,
  `/etc/rc.local` `route add default 10.0.2.2 1`. As in
  <https://4corn.co.uk/articles/riscixhints/>.
- Root's password is `password`; `/etc/ttys` lists the network ttys as
  secure, though root logins over telnet are still refused.
- CMOS: `MonitorType 1` and `Mode 27` (RISC iX's `rc.X` will not run X on
  monitor type 0), `SCSIFSDiscs 1`, `FileSystem SCSI`, `SCSIFSDrive 4`,
  `Boot`, `NoCaps`, and RISCiXFS's `Device sd0` (the major digit is
  needed), `Unit 0`, `Partition 0`.
- X11: type `x` at the console `login:` prompt (xdm, then a Motif or MIT
  session), as RISC iX intends.

What the guest needed from the hardware:

- AKA31: the card's RAM is read on data lines 0-15 and written from lines
  16-31; drivers count on a disc's pace (DMA in 512-byte bursts each
  100 us, the disconnection reported 2.5 ms after Select-and-Transfer):
  they copy the last command's data out while the next one starts.
- Ether1: the same lines for its RAM; each control write with CA set
  strobes it; transmissions report the heartbeat (SQE).
- PCF8583: the hundredths must count. RISC iX watches them to tell a
  machine with a working clock (R140 class, type 3) from its A500
  prototype (type 2): as an A500 it read the date wrong and could not
  reboot ("Unable to reboot with this rom").
- ARM3: LDM/STM write their base back even when they abort.

## RISC iX on the R140

The kit `riscix121r140` boots RISC iX from the R140's own ST506 discs.
They were made from the A540's SCSI install, on an R140 with an AKA31
card fitted for the move:

- The HD63463 takes at most 8 heads (heads 8 and up fail the verify), so
  each disc is 1024 cylinders, 8 heads, 32 sectors of 256 bytes: 64 MB.
  The 55 MB install needs two.
- `st0`: HForm (RISC OS 2.00's Support disc, `$.Acorn.HFORM`, "OTHER")
  formatted ADFS on 64 cylinders; the ADFS disc record then gives the
  whole disc's size (in the boot block and in zone 0 of both map copies,
  with their check bytes), as RISCiXFS reads the partition table through
  ADFS. The word at boot block +&1FC is 1 + (64 << 8): format type 1 and
  the ADFS size in cylinders. Cylinder 64 holds the partition table
  (`dev/partition.h`, magic `0x70617274`, twice) and the bad block map
  (`'Bad!'`); the kernel insists partition 6 is the ADFS size and every
  disc has a partition 0. Partitions: 0 root (65-767), 1 swap
  (768-1023), 6 RISC OS (0-63), 7 the whole disc.
- `st1`: the same boot block with 1 ADFS cylinder, the table on cylinder
  1, partition 0 (2-1023) for `/usr`.
- `newfs` with a disktab entry `st64` (ns 32, nt 8, nc 1024, se 256);
  `/usr` without `lib` on `st1a`, root and `/usr/lib` (as `/usr.lib`,
  linked from `/usr/lib`) on `st0a`. Copied with `tar` (and `cpio` for
  `/dev`): this `cpio` copies the targets of symbolic links.
- `/etc/fstab`: `st0a` /, `st1a` /usr, `st0b` swap. `/bin` is a link to
  `/usr/bin`, so `/etc/rc` makes `/etc/mtab` with `: >` instead of `cat`.
- RISC OS 3.10, as RISCiXFS crashes RISC OS 2.00 when it mounts root.
  `$.!RISCiX` and `$.!Boot` are on ADFS::4; CMOS: `FileSystem ADFS`,
  `Drive 4`, `Boot`, `MonitorType 1`, `Mode 27`, RISCiXFS `Device st0`.
- RISC iX's st driver issues command &FF at start; the controller takes
  it as a no-op, as Arculator does.

## The ICS ideA IDE card

ICS (Ian Copestake Software) made ideA IDE cards for the A3000's internal
slot ("A3IN"). The ROM holds IDEFS and IDEFiler, so RISC OS 2 needs no
drivers on disc; `*Podules` shows it as podule 1, "IDE Interface". MAME
lacks it; Arculator has it (`ide_a3in.c`). The hardware was worked out
from the ROM's code:

- ROM: 2 KB pages shown one byte a word at the start of the card's IOC
  space (bank 4, slot 1); writes to +0 and +4 latch the page.
- IDE registers in the card's MEMC space at +&2000, &40 apart; the
  control block (alternate status) at +&2380; IRQ status bit 0 at +0.
- The data register is 8 bits wide on D16-D23: reading +0 reads the IDE
  word and gives its low byte, +4 the high byte; writing +4 holds the
  high byte, writing +0 the low byte and writes the word.
- Format with `!IDEFormat` from ICS's utilities disc (found on stardot:
  "IdeA Utilities 1991 ICS"), then `*Configure IDEFSDiscs 1` (IDEFS 3.06
  calls it that; the manual says `IDEDiscs`). The card takes discs up to
  1024 cylinders, 16 heads, 63 sectors (about 504 MB).
- ROMs of the card are in arcarc.nl's `ROMS/Podule/Baildon Electrions
  (unsorted)` (ICS A3IN 3v5 IDEFS 3.06, 3v6 IDEFS 3.14, A3IN3 IDEFS 3.13).

## Clock

The PCF8583 counts only the year modulo 4; RISC OS keeps the year in
CMOS &80 (RAM &C0, &C1) and steps it while the machine has power. At
power on LEMU loads the host's year there, as if the clock had kept
running.

## Serial and printer ports

- The 6551 (`hw/char/mos6551.c`) is in IOC bank 3 (`&033B0000`); its IRQ
  is IRQ B bit 2. It takes `-serial`, paced at the programmed baud rate.
- The printer port: data latch `&03350010`, strobe latch B bit 4, BUSY on
  IRQ A bit 0 (reads not busy), ACK on IRQ A bit 2 and control bit 6. A
  strobe sends the byte to `-parallel` and pulses ACK for 5 us.
- Checked with `*FX 3,1` (output copied to serial), `*FX 2,1` (input from
  serial) and `*FX 5,1` with Ctrl-B/Ctrl-C (printing). Bit layouts from
  RISC OS's `Hdr:IO.IOC-A1`.

## Known problems

- RISC OS 2 misses a key that is up again within a few centiseconds; the
  keyboard holds a release back until a key has been down for 50 ms.
- The MCP `debug-run` stops (breakpoints, exceptions) do not trigger on
  this machine yet; `debug-step` works. `-d exec,cpu -dfilter A..B` with
  `-accel tcg,one-insn-per-tb=on` shows the same.
- No Econet. The A3000 has no expansion cards to model.
- A5000: HForm's "Press Return to continue" after an error ignores
  Return; reset instead.
- The 40-track 5.25-inch DOS formats (DOS/N, P, T, U) fail: DOSFS
  steps twice per track on an 80-track drive, and the floppy models
  place the head by step count.
- Risc PC: LEMU's relative
  mouse moves the RISC OS pointer about half as far as it calibrates:
  the MCP mouse tools need `pointer-locate` between moves.

## Tested

2026-12-04, Linux x86_64, from a copy of the kit's files:

- The desktop comes up a few seconds after QEMU starts.
- The Filer opens Applications Disc 1; `*Cat` lists the Extras disc
  after `change floppy0 floppies/extras.adf`.
- Zarch (Superior Software, 1987, an ADFS E disc) loads and runs its
  demo with 256 colours and sound. Ctrl-G beeps.
- The kit's hard disc boots: `$.!Boot` runs `!System` and `!Fonts` from
  IDEFS::4; 8 KB of random data saved to it reads back intact.

## Ground truth

- MAME `aa3000` (ROMs in "MAME 0.278 ROMs (merged)") runs the same ROM. It
  boots to the desktop; type into it from a Lua script through
  `manager.machine.ioport.ports[":keyboard:ROW.n"].fields[...]:set_value()`
  (`natkeyboard:post` does not reach this keyboard). A write tap on
  0x3200000-0x33fffff logs the IOC banks: bank 1 is the WD1772, bank 5 the
  latches.
- Arculator and RPCEmu sources describe the chips; RISC OS's own ADFS
  sources (the 1772 driver is `ADFS/s/Adfs15`) say what it expects.
