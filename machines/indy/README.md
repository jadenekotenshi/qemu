# SGI Indy (indy)

`-M indy` is an SGI Indy (IP24) with a 150 MHz R4400SC, or a 180 MHz R5000
(`-cpu R5000`), and Newport ("XL") graphics. IRIX 5.3 and 6.5 run with their
desktop, OpenGL, sound and network. `irix53/` and
`irix65/` hold the run scripts and READMEs of the kits
`indy-irix53-lemu.tar.lz` and `indy-irix65-lemu.tar.lz`;
`release/mkrelease.sh` packs them.

The device models are C ports of those in
[IRIS](https://github.com/techomancer/iris) by Dominik Behr (BSD-3-Clause).

## Quick start

    qemu-system-mips64 -M indy,nvram=nvram.bin -bios ip24prom.bin -m 128 \
        -drive file=irix53.img,format=raw,if=scsi,unit=1 \
        -drive if=scsi,unit=4,media=cdrom,readonly=on -nic user

- The PROM is not in this tree: give it with `-bios` (512 KB, big-endian).
- The PROM boots from SCSI ID 1. IRIX and its installer look for the CD-ROM
  drive at ID 4; the machine makes no drive of its own.

## Machine options

| Option | Default | Use |
|---|---|---|
| `-cpu` | `R4400SC` | `R5000`: for IRIX 6.5; runs MIPS IV programs too. IRIX 5.3 doesn't know this CPU |
| `-m` | 128 | 16 to 512 MB, made of at most four banks of 8, 16, 32, 64 or 128 MB |
| `nvram=` | none | file for the 8 KB of NVRAM: PROM settings and Ethernet address |
| `graphics=` | `on` | `off`: no Newport; the console is serial port 1 |
| `host-gl=` | `off` | `on`: programs in IRIX draw with the host's OpenGL. Needs the library in [`hostgl/`](hostgl/README.md); macOS and Linux |
| `irix-idle=` | `on` | halt the CPU in the idle loop of IRIX 5.3 and 6.5 on an R4400. On an R5000 IRIX 6.5 executes `wait` |
| `audiodev=` | default | the audio backend |

## Devices

| Device | Source |
|---|---|
| Board, bus errors, empty GIO slots | `hw/mips/sgi_indy.c` |
| MC: memory banks, GIO DMA, RPSS counter | `hw/mips/sgi_mc.c` |
| HPC3: DMA, DS1386 clock and NVRAM, SEEQ 80C03 Ethernet | `hw/mips/sgi_hpc3.c` |
| IOC2: INT3, 8254, serial ports (`-serial` 0 and 1), keyboard, mouse, power button | `hw/mips/sgi_ioc.c` |
| WD33C93A SCSI | `hw/scsi/wd33c93.c` |
| Newport: REX3, VC2, XMAP9, CMAP, RAMDAC | `hw/display/sgi_newport*.c` |
| OpenGL on the host: the guest's calls, the drawing | `hw/mips/sgi_hostcall.c`, `hw/display/hostgl/` |
| HAL2 sound | `hw/audio/sgi_hal2.c` |

## Installing IRIX 5.3

1. Put the CD in the drive and start with an empty disk (2 GB or more).
2. PROM menu 5, Enter Command Monitor. Label the disk:
   `boot -f dksc(0,4,8)sashARCS dksc(0,4,7)stand/fx.ARCS --x`, Return four
   times, then `label`, `create`, `all`, `/exit`, `yes`.
3. PROM menu 2, Install System Software, Local CD-ROM. Answer `yes` to make
   the file systems.
4. In `inst`: `install standard`, `go`, `quit`, `y`.

## Notes

- `system_powerdown` presses the power button: IRIX shuts down and QEMU ends,
  as after `shutdown -y -g0 -i0 -p`. `init 0` only halts IRIX.
- With `graphics=off` the PROM stops at its menu (type 1), unless its variable
  `console` is `d` (`setenv console d` in the Command Monitor).
- The Ethernet address is `mac=` of `-nic`, else the one in the NVRAM. IRIX
  calls addresses that do not start with 08:00:69 bad.
- Network: put the address in `/etc/hosts` before the host name, the default
  route in a script in `/etc/rc2.d`, and DNS in `/etc/resolv.conf`, with
  `hostresorder local bind` so that IRIX finds its own name.
- DHCP: IRIX 5.3's client, `proclaim`, sets the address only, not the route or
  DNS. It crashes if the server gives no host name: use
  `-nic user,hostname=IRIS`. In IRIX, once:

      touch /etc/ethers
      ln -s ../init.d/auto_ipaddress /etc/rc2.d/S31auto_ipaddress
      echo netmask 255.255.255.0 > /etc/config/ifconfig-1.options
      chkconfig autoconfig_ipaddress on

  The next boot asks for an address, saves it in `/etc/hosts` and turns
  `autoconfig_ipaddress` off again.
- The screen is 1282 pixels wide, as IRIX programs the chip; the first two
  columns are black.
- The PROM finds a 128 KB secondary cache on the R4400, as QEMU has no cache
  tags. The R5000 board is the one without a secondary cache.
- The R5000 is a rev 2.1. IRIX 6.5 replaces each `cvt.s.l` and `cvt.d.l` in
  programs with an emulated one on a rev 1.0.
- Not there: the VINO video input and the camera, ISDN, the parallel port,
  GIO option boards, and the R4600 CPU board.
- `-global sgi-newport.x-check=on` runs each drawing command a second time
  with the generic code and reports a difference.
- `host-gl=on` lets programs in IRIX call the host's OpenGL driver. Use it
  with guests you trust.
- Tests: `indy-test.c`, `wd33c93-test.c` and `slirp-dhcp-test.c` in
  `tests/qtest`.
