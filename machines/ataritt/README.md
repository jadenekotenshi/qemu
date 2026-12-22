# Atari TT030 (ataritt)

`-M ataritt` is an Atari TT030. It runs TOS 3.06 and Atari System V R4.0 (ASV).
TOS sees an EtherNEC with `-nic model=atari-ethernec` (STinG: ENEC.STX).
The MCP mouse tools read TOS's pointer position (Line-A GCURX/GCURY), so clicks land exactly (closed loop).
`asv/run.sh` starts ASV. The device logic comes from Hatari; Hatari is not linked in.
Kits: `release/mkrelease.sh asv VMDIR STAGE/m68k ataritt-asv1106-ultimate-lemu.tar.lz`;
`release/mkrelease.sh tos VMDIR STAGE/m68k ataritt-tos306-ultimate-lemu.tar.lz` (TOS 3.06, Geneva, NeoDesk,
`tos/run.sh`; Modem 1 is the serial gateway, `-chardev bbs`).

## Quick start

    qemu-system-m68k -M ataritt,nvram=asv.nvram,riebl-addr=0xc10000 -m 64 \
        -bios tos306us.img -drive file=hd0.img,format=raw,if=scsi \
        -nic user,model=atari-riebl

## Machine options

| Option | Default | Use |
|---|---|---|
| `-m` | 32 | TT-RAM in MB |
| `stram=` | 10 | ST-RAM in MB, 1 to 14 |
| `monitor=` | `mono` | `mono` (TT high, 1280 x 960) or `color` |
| `nvram=` | none | file for the 50 NVRAM bytes (Hatari's `hatari.nvram` works) |
| `riebl-addr=` | `0x10000` | VME address of the Riebl card RAM. ASV 1.1-06 wants `0xc10000` |
| `fastboot=` | `on` | TOS skips its memory test and its 80 s wait, as Hatari's `--fast-boot` |

## Devices

| Device | Source |
|---|---|
| Board: ST-RAM, TT-RAM, ROM, SCU, VME window, YM2149 and sound registers | `hw/m68k/atari-tt.c` |
| Two MC68901 MFPs (ST and TT); the ST MFP serial port is `-serial` 0 | `atari-mfp.c` |
| ACIA and IKBD: keyboard, mouse, clock | `atari-ikbd.c` |
| TT video | `atari-ttvideo.c` |
| MC146818 clock and NVRAM, 128 Hz interrupt | `atari-rtc.c` |
| NCR5380 and TT SCSI DMA, on the QEMU SCSI bus | `atari-scsi.c` |
| WD1772 and ST DMA (no floppy yet) | `atari-fdc.c` |
| Z85C30 SCC: `-serial` 1 and 2 | QEMU `escc` |
| Riebl VME Ethernet card (Am7990 LANCE): `-nic model=atari-riebl` | `atari-riebl.c` |
| EtherNEC (NE2000 on the cartridge port, polled): `-nic model=atari-ethernec` | `hw/net/atari-ethernec.c` |

## ASV

- The disk boots from TOS: SCSI ID 0, raw image.
- The boot loader goes to `-serial` 0 (Modem 1, `/dev/term/m1`). The kit disk has a login there: SAC port monitor `ttymon1`.
- The network driver is `la` (en0). Set the guest to 10.0.2.15, gateway 10.0.2.2 for `-nic user`.
- Shut down with `init 0`. Wait for "System secured for powering down".
