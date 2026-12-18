# Rage Pro FCode (SUNW,m64B)

**TL;DR** [m64.fth](m64.fth) is the FCode in the expansion ROM of
`-device ati-rage-pro` (`-vga ati` on `-M sun4u`):
`pc-bios/QEMU,m64B.bin`. [build.sh](build.sh) makes it again.

## Where it comes from

- It is `firmware/rage/m64.fth` of UltraViolet, a Sun Ultra 5/10 emulator
  by Andy Taylor (github.com/MW0MWZ/UltraViolet), under the MIT licence:
  [LICENSE](LICENSE).
- It was written from the open documentation of the chip (X.Org's mach64
  driver, Linux's atyfb). It holds none of Sun's or ATI's FCode.
- LEMU took out its logo: the logo is not under the MIT licence. The rest
  is as UltraViolet has it, with its version string
  (`pgx_version`) changed to say so.

## What it does

- Makes the node `SUNW,m64B` with the properties of an Ultra 10's onboard
  Rage Pro (`ATY,GT-C`), brings up the chip, sizes its memory, reads the
  monitor's EDID and sets the console mode (1152x900, 8 bits a pixel).
- Gives OpenBIOS's `fb8` console its frame buffer. Solaris's `m64` driver
  and Xsun take the chip from there.
- OpenBIOS runs it only with patch 0046
  ([../../openbios/README.md](../../openbios/README.md)).

## Rebuild

```sh
machines/sun4u/m64/build.sh
```

It uses `toke` (fcode-utils) if there is one, else a `debian:13`
container, and writes `pc-bios/QEMU,m64B.bin`.
