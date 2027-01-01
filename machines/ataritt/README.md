# Atari TT030 (ataritt)

`-M ataritt` is an Atari TT030. It runs TOS 3.06, Atari System V R4.0 (ASV),
NetBSD/atari 1.6.2 and 6.1.4, and FreeMiNT 1.19 (its SCC driver needs the ESCC's BRG zero count and WR9 MIE,
which the machine turns on).
TOS sees an EtherNEC with `-nic model=atari-ethernec` (STinG: ENEC.STX).
Seamless mouse (`seamless=on`, the default): while GEM runs, the mouse is absolute, so the host pointer moves in and out of
the window with no grab, and the IKBD sends relative packets until TOS's pointer (Line-A GCURX/GCURY) is there, also with
an accelerator CPX. A click waits until the pointer is there. Before the desktop, and in programs with a mouse handler of
their own (games, ASV), the mouse is relative again. `seamless=off`: always relative. Trace: `-trace 'atari_ikbd_seamless*'`.
The MCP mouse tools then send absolute positions; with the relative mouse they read GCURX/GCURY, on the TT's screen and
on the Crazy Dots II, so clicks land exactly (closed loop).
`asv/run.sh` starts ASV. The device logic comes from Hatari; Hatari is not linked in.
Kits: `release/mkrelease.sh asv VMDIR STAGE/m68k ataritt-asv1106-ultimate-lemu.tar.lz`;
`release/mkrelease.sh asvcd VMDIR STAGE/m68k ataritt-asv1106-crazydots-lemu.tar.lz` (ASV with the Crazy Dots II,
`asvcd/run.sh`; VMDIR as for asv);
`release/mkrelease.sh tos VMDIR STAGE/m68k ataritt-tos306-ultimate-lemu.tar.lz` (TOS 3.06, Geneva, NeoDesk,
`tos/run.sh`; Modem 1 is the serial gateway, `-chardev bbs`);
`release/mkrelease.sh mint VMDIR STAGE/m68k ataritt-freemint119-lemu.tar.lz` (FreeMiNT 1.19, XaAES, TeraDesk,
SpareMiNT 2 on an ext2 F:, `mint/run.sh`; VMDIR as for tos);
`release/mkrelease.sh netbsd162|netbsd614 VMDIR STAGE/m68k ataritt-netbsd162|netbsd614-lemu.tar.lz` (VMDIR: `netbsd162.img`
or `netbsd614.img`, and `tos306us.img`).

## Quick start

    qemu-system-m68k -M ataritt,nvram=asv.nvram,riebl-addr=0xc10000 -m 256 \
        -bios tos306us.img -drive file=hd0.img,format=raw,if=scsi \
        -nic user,model=atari-riebl -icount shift=auto

## Machine options

| Option | Default | Use |
|---|---|---|
| `-m` | 32 | TT-RAM in MB |
| `stram=` | 10 | ST-RAM in MB, 1 to 14 |
| `monitor=` | `mono` | `mono` (TT high, 1280 x 960) or `color` |
| `rez=` | none | `low`, `mid` or `high`: the TT mode a boot program should set (see below); `low` and `mid` imply `monitor=color` |
| `nvram=` | none | file for the 50 NVRAM bytes (Hatari's `hatari.nvram` works) |
| `riebl-addr=` | `0x10000` | VME address of the Riebl card RAM. ASV 1.1-06 wants `0xc10000` |
| `fastboot=` | `on` | TOS skips its memory test and its 80 s wait, as Hatari's `--fast-boot` |
| `vme-video=` | `none` | `crazydots2`: the Crazy Dots II VME graphics card (below) |
| `rtc-utc=` | `off` | the clock starts at the host's local time, for TOS; `on`: at UTC, for NetBSD |
| `seamless=` | `on` | the mouse is absolute while GEM runs (no grab); `off`: always relative |

## Devices

| Device | Source |
|---|---|
| Board: ST-RAM, TT-RAM, ROM, SCU, VME window, YM2149 and sound registers | `hw/m68k/atari-tt.c` |
| Two MC68901 MFPs (ST and TT); the ST MFP serial port is `-serial` 0, the TT MFP one (Serial 1) is `-serial` 3 | `atari-mfp.c` |
| ACIA and IKBD: keyboard, mouse, clock | `atari-ikbd.c` |
| TT video | `atari-ttvideo.c` |
| MC146818 clock and NVRAM, 128 Hz interrupt | `atari-rtc.c` |
| NCR5380 and TT SCSI DMA, on the QEMU SCSI bus | `atari-scsi.c` |
| WD1772 and ST DMA (no floppy yet) | `atari-fdc.c` |
| Z85C30 SCC: `-serial` 1 and 2 | QEMU `escc` |
| Riebl VME Ethernet card (Am7990 LANCE): `-nic model=atari-riebl` | `atari-riebl.c` |
| EtherNEC (NE2000 on the cartridge port, polled): `-nic model=atari-ethernec` | `hw/net/atari-ethernec.c` |
| Crazy Dots II (Tseng ET4000, 1 MB, HiColor/TrueColor DAC): `vme-video=crazydots2` | `hw/display/tseng_et3000.c` |

## Crazy Dots II

`vme-video=crazydots2` puts a TKR Crazy Dots II on the VME bus: ports at 0xfebf0000 (port 3C0h is 0xfebf03c0),
memory at 0xfec00000. Its screen is console 0, the TT's own screen console 1: `-display sdl` shows both,
one window each; with cocoa, View picks one. The MCP tools take `console`.

- TOS: the NVDI 5 ET4000 package. `AUTO\REDIRECT.PRG` first (boot text on the card, needs a 640x400 mono mode),
  `AUTO\SLCT_DEV.PRG` last (a resolution menu for 5 s each boot; left Shift skips it), `XVGA*.SYS` in `GEMSYS`
  and in `ASSIGN.SYS`. `VMG-4000.PRG` makes the modes in `AUTO\NVDIVGA.INF` (card "Crazy Dots II").
- 1 MB is enough for 1152x864 in 256 colours, 800x600 in 32K/65K, 640x480 in 16M, 1280x1024 in 16 colours.
- `vme-video-mb=2` (not real hardware: the ET4000AX addresses 1 MB) gives 2 MB with the ET4000/W32's segment
  bits (port 3CBh) and a 2 MB window (0xfec00000-0xfedfffff): 1280x1024 and 1600x1200 in 256, 1024x768 in
  32K/65K. 16M stays at 640x480: the CRTC shows at most 2048 bytes a line. NVDI's `XVGA256/32K/65K/16M.SYS`,
  `SLCT_DEV.PRG` and `VMG-4000.PRG` have 1 MB in their code; the kit's are patched. File offsets,
  00100000 -> 00200000 unless said: VMG-4000.PRG 0x1090 0x31cc 0x83ac; SLCT_DEV.PRG 0x8e0 0x9ae; XVGA256.SYS
  0x10ee (0003ffff -> 0007ffff), 0x10f4, 0x1aba (000ffffc -> 001ffffc); XVGA32K.SYS and XVGA65K.SYS 0x145e
  (0003ffff -> 0007ffff), 0x1464; XVGA16M.SYS 0x19e8 (0003ffff -> 0007ffff), 0x19ee; NVDIVGA.INF long 0x40.
  Without the 0003ffff ones a 4-pixel dash stays at video byte 0xffffc.
- After VMG-4000 saves `NVDIVGA.INF`, the next boot crashes once (2 bombs, XVGA with no card address):
  SLCT_DEV then fills in its choices. Words 0x26-0x32 of the file set to 0 do the same.
- `tos/cd2check.S` (`m68k-atari-mint-gcc -nostdlib -s -o CD2CHECK.PRG cd2check.S`), first in `AUTO`, turns
  REDIRECT and SLCT_DEV on or off by whether the card answers, so one disk boots with and without it.
  It also sets Geneva's start resolution (`GENEVA.CNF` line 3) from the monitor and `rez=`.
- NetBSD 6.1.4: `et4k0 at vme0`; X with XF68_SVGA (`netbsd614/run-crazydots.sh`, then `startcd2`: 1600x1200 in
  256 colours with 2 MB). Its probe writes planar memory without setting SR02 and GR08, and checks the word it
  wrote at 1 MB - 4: the card starts with all planes and bits open, and planar addresses wrap. The NetBSD
  kernel (all releases since the et to et4k rename) has no cdevsw for major 40 (`/dev/etvme`), and et4kmmap
  stops at the card's 1 MB: the kit's /netbsd is patched (cdevsw0[40] = &et4k_cdevsw at file 0x20bc6c;
  `move.l #0x800000,d1; nop; nop` at file 0x2ad2a, et4kmmap+130). X runs without its `crazy_dots` option,
  which maps 1 MB, and with `dac_8_bit` (the palette takes 8 bits).
- ASV: `asvcd/run.sh` (kit `ataritt-asv1106-crazydots`). ASV has no driver; its disk has Xcd2, a new X11R6.3
  server (Slaapliedje's sp1 xserver-r6 tree plus `hw/cd2`; source in the guest's /usr/local/src/xcd2). It maps
  the ports and the memory through /dev/mem and sets every VGA and ET4000 register itself (the card has no
  BIOS), 8 bpp, `-mode` up to 1600x1200. The stock LA (Riebl) row of /stand/edt_data probes 0xfec0fff0, inside
  the card's memory, and lainit hangs: the row moves to 0xfee0fff0/0xfee10000 and LEMU gets
  `riebl-addr=0xe10000`. buildsys links the kernel with the addresses of the running boot's EDT, so: edit
  edt_data, boot (without the card), then buildsys, then boot with the card. Run buildsys on the serial console:
  from rsh its ld stopped ("load failed"). The X libraries have only TCP, so Xservers names `localhost:0`.

## Start resolution

TOS 3.06 starts in TT medium on a colour monitor and TT high on a mono one; it reads nothing else. The desktop
then sets its own resolution. `rez=` puts `'T'` and the TT mode (7 low, 4 medium, 6 high) in NVRAM bytes 14
and 15, which TOS 3.06 does not use on the TT (the Falcon keeps its video mode there), for a boot program to
read. `cd2check.S` does: it writes `09`, `06` or `08` into `\GENEVA\GENEVA.CNF`. `08` (TT high) on a colour
monitor makes Geneva pick ST medium, where NVDI 5 crashes (4 bombs).

## ASV

- The disk boots from TOS: SCSI ID 0, raw image.
- More than 64 MB of TT-RAM needs Slaapliedje's Service Pack 1 TT-RAM patch in the kernel (`asv-ultimate+sp1`, up to 256 MB). The stock 1.1-06 kernel resets right after "Loading unix" with `-m 256`.
- Run ASV with `-icount shift=auto`. The boot loader and the kernel time their delay loop with MFP Timer A, which wraps after 21 ms. On the host clock, a moment the host held the vCPU back can spoil the count: the loop then never ends, and the boot hangs after "Loading unix" (garbage on the screen).
- The boot loader goes to `-serial` 0 (Modem 1, `/dev/term/m1`). The kit disk has a login there: SAC port monitor `ttymon1`.
- The network driver is `la` (en0). Set the guest to 10.0.2.15, gateway 10.0.2.2 for `-nic user` (the +sp1 disk gets them by DHCP).
- Shut down with `init 0`. Wait for "System secured for powering down".

## NetBSD

    qemu-system-m68k -M ataritt,rtc-utc=on -m 64 -bios tos306us.img \
        -drive file=netbsd614.img,format=raw,if=scsi -nic user,model=atari-ethernec

- The ATARITT kernel boots from a NetBSD-only disk at SCSI ID 0, started by TOS. `netbsd162/run.sh` and
  `netbsd614/run.sh` start the kits.
- 1.6.2: `-nic user,model=atari-riebl` is `le0`, at the default `riebl-addr`. It has no EtherNEC driver.
- 6.1.4: `-nic user,model=atari-ethernec` is `ne0` (polled at 64 Hz: ping takes about 18 ms). The Riebl card is `le0`.
- The stock 1.6.2 ATARITT kernel puts its console on Modem 1, and its ST-RAM pool is too small for TT high. The kit's
  kernel has 3 bytes changed: st_pool_size (file offset 0x1f81e4) 0002c000 -> 00100000, and sercnprobe's moveq (0x1845c7) 3 -> 1.
- "leprobe: cannot map memory-area" in the boot messages only means that there is no Riebl card.
- Shut down with `shutdown -h now`. Wait for "halted".
- `reboot` clears low memory, so TOS starts cold: `fastboot` does not apply and TOS waits 80 s for the disk.
- X11 (XF68_FBDev) needs `monitor=mono`; it crashes in TT medium.
