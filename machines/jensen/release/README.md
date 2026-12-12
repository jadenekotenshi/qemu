# Jensen kit release

Scripts that build the portable QEMU for the Jensen kits on macOS, Linux
and Windows, check that nothing is missing, and pack the kits. One build
serves all the kits:

| Kit | Guest | Disk |
|---|---|---|
| nt31axp-lemu | Windows NT 3.1 (build 511, SP3) | nt31.qcow2 |
| nt40axp-lemu | Windows NT 4.0 Workstation (build 1381, SP6a) | nt40.qcow2 |
| nt351axp-lemu | Windows NT 3.51 Workstation (build 1057, SP5) | nt351.qcow2 |
| vms15axp-lemu | OpenVMS AXP V1.5-1H1, UCX V3.0, DECwindows Motif V1.1 | vms15.qcow2 |
| osf20axp-lemu | DEC OSF/1 AXP V2.0 (Rev. 240), patches, GNU tools | osf20.qcow2 |
| osf30axp-lemu | DEC OSF/1 AXP V3.0 (Rev. 347), patches, GNU tools | osf30.qcow2 |
| osf32baxp-lemu | DEC OSF/1 V3.2B (Rev. 214.61), CDE, patches, GNU tools | osf32b.qcow2 |
| osf32caxp-lemu | Digital UNIX V3.2C, CDE, all patches of DUV32CAS00004, GNU tools | osf32c.qcow2 |
| osf32gaxp-lemu | Digital UNIX V3.2G (Rev. 62), all patches of DUV32GAS00005, GNU tools | osf32g.qcow2 |

A kit has run.sh, run.cmd and README.txt from `../nt31`, `../nt40`, `../nt351`, `../vms15`, `../osf20`, `../osf30`, `../osf32b`, `../osf32c` or `../osf32g`, the
disk, the flash (feprom0.bin, feprom1.bin), the NVRAM (rtc.bin), the
firmware (fw/: the V2.2 firmware, and for NT the S3 card's BIOS) and the binaries in bin/.

## Build

Commit first: the scripts build the working tree. Linux and Windows copy it
without .git and pass the git id, so `--version` still names the commit.

Kits come from the one build in `../../release` (`buildall.sh`, then
`stage.sh`; give pack.sh `STAGE/alpha`). It makes all six platforms:
macOS arm64 and x86_64, Linux x86_64 and aarch64, Windows x64 and arm64.

The scripts here build qemu-system-alpha alone, for four of them (no
macOS x86_64, no Windows arm64), so pack.sh no longer takes their output.
They stay for quick tests and the feature check:

    OUT=/path/to/relbin
    sh build-mac.sh ../../.. $OUT
    sh build-linux.sh amd64 ../../.. $OUT
    sh build-linux.sh arm64 ../../.. $OUT
    sh build-windows.sh ../../.. $OUT

- The binaries land in `$OUT/macos-arm64`, `$OUT/linux-x86_64`,
  `$OUT/linux-aarch64` and `$OUT/windows-x86_64`.
- Each script ends with the feature check and fails if the check fails.
- `build-mac.sh` also prints the newest macOS that the binary and its
  Homebrew libraries need. The README.txt files must say the same.

## Feature check

It works as for the MIPS kits (see `machines/rm200/release/README.md`):

- `features.sh` lists what a binary has.
- `check.sh` compares the list with `required.txt` and with `features/`
  (what the last tested kit had).
- `not-needed.txt` says why something other builds have is left out.

What each platform gets:

- macOS: SDL window, Cocoa (`-display cocoa`), Core Audio, vmnet. The
  kits come from the one build in `../../release`, like the other kits.
  `build-mac.sh` here leaves SDL out, so Cocoa is its window.
- Linux: SDL window, PulseAudio and ALSA.
- Windows: SDL window, DirectSound. The Windows builds are not run;
  `build-windows.sh` checks the configure summary and the git id.

## Pack and test

    sh pack.sh nt31 VMDIR STAGE/alpha nt31axp-lemu.tar.lz
    sh pack.sh nt40 VMDIR STAGE/alpha nt40axp-lemu.tar.lz
    sh pack.sh nt351 VMDIR STAGE/alpha nt351axp-lemu.tar.lz
    sh pack.sh vms15 VMDIR STAGE/alpha vms15axp-lemu.tar.lz
    sh pack.sh osf20 VMDIR STAGE/alpha osf20axp-lemu.tar.lz
    sh pack.sh osf30 VMDIR STAGE/alpha osf30axp-lemu.tar.lz
    sh pack.sh osf32b VMDIR STAGE/alpha osf32baxp-lemu.tar.lz
    sh pack.sh osf32c VMDIR STAGE/alpha osf32caxp-lemu.tar.lz
    sh pack.sh osf32g VMDIR STAGE/alpha osf32gaxp-lemu.tar.lz
    sh verify.sh WORKDIR nt31axp-lemu.tar.lz nt40axp-lemu.tar.lz
    sh ltest.sh amd64 ubuntu:24.04 KITCOPY

- `VMDIR` holds the guest's disk, flash, NVRAM and fw/. `pack.sh` only
  reads it and compacts the disk with `qemu-img convert`. Use a copy
  (`cp -c`) of a VM that is shut down.
- `verify.sh` runs the feature check on the Mac binary from the tarball.
- `ltest.sh` runs the Linux binary in a clean container: the feature check,
  then a 40 s boot. Use a copy of an unpacked kit, because the boot writes
  to the disk. Run it for amd64 and arm64.
- Then boot each kit on the Mac to the desktop, or for VMS to the
  `Username:` prompt.
