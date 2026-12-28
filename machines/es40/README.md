# AlphaServer ES40 (Tsunami/Typhoon, EV68)

`-M es40` is Compaq's AlphaServer ES40: up to 4 CPUs, two PCI buses, an
ALi M1543C south bridge and the RMC. It runs HP's own SRM console
V7.3-1, Tru64 UNIX V5.1B, Digital UNIX V4.0G and OpenVMS Alpha V8.4, on
the serial console or on an S3 Trio64 with the CDE desktop.

| Folder | What |
|---|---|
| `tru64/` | an example `run.sh` for Tru64 UNIX V5.1B; there is no kit |
| `decunix40/` | the kit `decunix40es40-lemu`: Digital UNIX V4.0G |
| `openvms84/` | the kit `openvms84es40-lemu`: OpenVMS Alpha V8.4 |
| `release/` | `pack.sh` packs the two kits; build once with `../release` |

## Machine options

| Option | What it does |
|---|---|
| `cpu-mhz=800` | the CPU clock that the guest sees (default 500): SRM and Tru64 UNIX print it, and CC counts at this rate |
| `rtc-base-year=1952` | the year that the clock chip counts from: 1952 for Tru64 and Digital UNIX, 1980 for Windows NT, 2000 by default (OpenVMS). With the wrong one the date is wrong |
| `osf-idle=off` | let the idle loops of Tru64 UNIX V5.1B, Digital UNIX V4.0G and OpenVMS V8.4 spin; by default QEMU halts the CPU there, so an idle VM uses about 10 to 12% of a host core and not 100%. The OpenVMS one works with one CPU |

## Files

- `cl67srmrom.exe`: HP's firmware update file for the ES40, SRM V7.3-1.
  Give it with `-bios`; QEMU unpacks it.
- `flash.rom`: the 2 MB flash chip, `-drive if=pflash`. SRM keeps its
  settings in it.
- `86c764x1.bin`: the video BIOS of an S3 Trio64, for the graphics console.

## Devices for Tru64 UNIX

- Disks: `lsi53c810` in slot 3 (`pka0`, `psiop0`). With `scsi-id=0` the
  disk is `dka0` in SRM and `dsk0` in Tru64 UNIX.
- CD-ROM: `scsi-cd` with `quirk_mode_page_set_block_size=on`. SRM and
  Tru64 UNIX switch the drive to blocks of 512 bytes. Without the option
  SRM says "block size is not 512 bytes for dka400".
- Network: `tulip-de500` (DE500-BA, 21143) is `ewa0` in SRM and `tu0` in
  Tru64 UNIX.
- Graphics: `-vga none -device s3-trio64` in slot 2. With a VGA card SRM
  uses the screen and the PS/2 keyboard as its console, without one it
  uses COM1.

## Notes for OpenVMS

- VMS keeps local time in the clock chip: use `-rtc base=localtime` and
  not `rtc-base-year`.
- `SHUTDOWN` ends at `P00>>>`, as on the real machine.
- With DHCP, TCP/IP Services turns its name resolver on only when the server
  sends a host name and a domain: on user networking give `hostname=` and
  `domainname=`.
- The machine turns on `quirk_short_replies` of `scsi-hd` and `scsi-cd`.
  Without it VMS crashes in `SYS$XFCACHE` some minutes after the boot.

## Install Tru64 UNIX

`boot dka400` at `P00>>>` starts the installer. All 115 subsets of V5.1B
load in about 10 minutes. The installer sets `bootdef_dev`, reboots from
the disk and builds the kernel.

## Notes

- `-smp 2` works. SRM starts with 4 CPUs; Tru64 UNIX was not tested with
  more than 2.
- SRM prints "CPU 1 speed is 357 MHz" for all CPUs but the first. That is
  its own default. Tru64 UNIX shows the right speed (`psrinfo -v`).
- `show fru` has no part numbers: the RMC has no DIMM inventory.
- At `P00>>>` the CPU spins, so the VM uses a full host core until you
  boot.
- These come from Tru64 UNIX itself and are harmless: "autopush: Can't
  push requested modules on STREAM for entry 36", and about 30 seconds
  without output after "kernel console".
- A Linux kernel given with `-kernel` does not start.
- The behaviour of several devices was checked against the ES40 emulator
  (es40), which runs the same firmware and system.
