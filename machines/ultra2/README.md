# Ultra 2 (sun4u with SBus)

**TL;DR** `-M ultra2` is a Sun Ultra 2: one or two UltraSPARC-II, SBus, no
PCI, and Sun's own OpenBoot 3.25. Solaris 8, 9 and 10 install from their DVDs
and boot from disk, on a cg6, a Creator3D (`-M ultra2,creator=on`) or ttya
(`-nographic`), with network and sound.

```
qemu-system-sparc64 -M ultra2,creator=on -m 1024 \
    -drive file=sol8.qcow2,if=scsi,bus=0,unit=0 \
    -drive file=cd.iso,if=scsi,bus=0,unit=6,media=cdrom,readonly=on,format=raw \
    -nic user
```

`sol8/run.sh`, `sol9/run.sh` and `sol10/run.sh` start an installed disk.

## Options

- `-m 512`, 1024, 1536 or 2048: OpenBoot counts memory in groups of 512 MB.
- `-smp 2`: the second CPU. Solaris keeps an idle CPU spinning, as on the
  real machine: with two, an idle guest takes about 1.7 host cores.
- With one CPU LEMU halts it in the idle loop, as on sun4u: under 3% of a
  host core. `-M ultra2,idle-halt=off` turns that off. It is not done with two
  CPUs: a halted one could miss the work the other gives it.
- Screen: `-vga cg6` (the default, 1152x900, 8 bits; `-g` takes the other
  sizes of the card) or `-M ultra2,creator=on` (1280x1024, 24 bits). With a
  screen the console is there, with a Sun type 5 keyboard and mouse.
- `-nographic`, or `-vga none`: no screen and no keyboard, so OpenBoot and
  Solaris use ttya. To have the console on ttya with a screen:
  `-prom-env input-device=ttya -prom-env output-device=ttya`.
- `-audiodev coreaudio,id=snd -machine audiodev=snd`: the CS4231.
- `-prom-env name=value` sets an OpenBoot variable for this start.
- NVRAM: without a file each start gets OpenBoot's defaults. To keep
  `setenv` and `nvalias`, give it 8 KB of zeros (`truncate -s 8192 nvram.bin`):
  `-drive file=nvram.bin,if=none,id=nv,format=raw -global sysbus-m48t59.drive=nv`.
- `boot cdrom` in OpenBoot is SCSI target 6, `boot disk` target 0.

## The machine

| Part | Where | Source |
|---|---|---|
| UPA-to-SBus bridge (SYSIO): IOMMU, streaming buffer, interrupts, two timers | UPA port 0x1f, 0x1fe00000000 | `hw/sparc64/sun4u_sysio.c` |
| Board: OpenBoot, NVRAM, `zs` ports, keyboard, floppy, system controller, auxio, LED | SBus slot 0xf | `hw/sparc64/ultra2.c` |
| FAS366 SCSI (`fas`) | slot 0xe | `hw/scsi/fas366.c` over `esp.c` |
| Happy Meal Ethernet (`hme`), 10/100 | slot 0xe | `hw/net/sunhme-onboard.c` |
| Parallel port (`bpp`), FEPS revision 2.2 | slot 0xe | `hw/char/sun-bpp.c` |
| CS4231 audio | slot 0xd | `hw/audio/cs4231.c` |
| cg6 | an SBus slot | `hw/display/cg6.c` |
| Creator3D (`SUNW,ffb`) | UPA port 0x1e | `hw/display/sun_ffb.c`, FCode in `ffb/` |

- Firmware: `pc-bios/ultra2-obp-3.25.bin`, from Sun's flash update patch
  104169-08 (`pc-bios/README`).
- The Creator's FCode (`ffb/ffb.fs`) is LEMU's own, not Sun's.
- Two CPUs leave the reset together on the board and settle through the LED
  register which is the master. Here they are two host threads, so the
  register keeps the order; without that most starts with `-smp 2` failed.

## Installing Solaris

- Boot the DVD with `boot cdrom` and use the installer as usual.
- An install by hand (`boot cdrom -s`, then `pfinstall`) of Solaris 10 leaves
  the fonts out: ten packages (`SUNWxwfnt` and others) run `mkfontdir` from
  `/usr/openwin`, which is not there in the single-user miniroot. X then
  stops with `could not open default font 'fixed'` and the screen stays white.
  `pkgadd` of the packages that have an `!I-Lock!` in `/var/sadm/pkg` puts it
  right.
- While root is logged in on the console Solaris 10 holds the desktop login
  back.

## Tested

On an Apple M-series Mac:

| | Solaris 8 2/04 | Solaris 9 | Solaris 10 1/13 |
|---|---|---|---|
| Install from DVD, boot from disk | yes | yes | yes |
| Two CPUs | yes, with four tar and compress jobs | boot, login | boot, login |
| Creator: login and desktop | yes | yes | yes (Java Desktop) |
| cg6: login and desktop | yes | no | no |
| Network (`hme`, user mode) | yes | yes | yes |
| Sound | yes (played to a WAV file) | device found | device found |

- The disks were installed by hand from the DVD's shell, as above; the
  installer's own screens were not gone through.
- Floppy: a 1.44 MB image read on Solaris 9 matches. Not written to.
- NVRAM file: a variable set in Solaris is there at the next start.
- `migrate` to a file and back, with Solaris 9 on two CPUs and ttya.
- 30 starts with `-smp 2`, up to eight at a time.
- cg6 is shared with sun4m: Solaris 8's installer on `-M SS-20 -vga cg6`.
- qtests: `tests/qtest/ultra2-test.c`, `QTEST_QEMU_BINARY=./qemu-system-sparc64
  tests/qtest/ultra2-test`.

## Not there, or not tested

- OpenBSD 8.0 installs from its CD and boots from disk: disk, network, two CPUs
  (`bsd.mp`) and the Creator's console work. X and sound are not tried.
- NetBSD 11.1 installs from its CD and boots from disk: disk, network, the
  Creator's console and the Sun keyboard work with one CPU. The one start with
  two CPUs stopped in OpenBoot (next point). X and sound are not tried.
- With two CPUs, 2 of about 26 starts on a busy host stopped in OpenBoot before
  the banner. The cause is not known.
- Linux: the installer of Debian's sparc64 port runs; no installed system tried.
- Creator: 2D only. No 3D pipeline (OpenGL), no vertical retrace interrupt.
- Sound: recording is not tested.
- Parallel port: Solaris finds it, nothing was printed.
- Other SBus cards: there is no way to add one.
- Bridged networking: not tested.
- The mouse may stay still for its first 50 or so moves after X starts:
  Solaris' `ms` module drops them.
