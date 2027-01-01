# One build for all kits

<!-- Copyright (c) 2026 Natalia Portillo <claunia@claunia.com> -->

These scripts build QEMU once for all the kits: the sixteen binaries the
kits use, for macOS, Linux and Windows, each on x86-64 and on ARM64.
Each machine's own `release/`
folder then packs its kits from that one build. Without them, each of
the five release folders builds its own QEMU, so a full set of kits
compiles the same code 15 times, with slightly different features.

| Binary | Kits (`<name>-lemu.tar.lz`) | Pack script |
|---|---|---|
| qemu-system-ppc | aix415rs6k, aix433rs6k, aix51rs6k, nt351powerpc, nt40powerpc, os2powerpc, os2powerpc-beta1, sol251powerpc | `../40p/release/mkrelease.sh` |
| qemu-system-ppc | aix325rs6000 | `../7006/release/mkrelease.sh` |
| qemu-system-ppc | aos40amigaone | `../amigaone/release/mkrelease.sh` |
| qemu-system-ppc | aos41sam440ep | `../sam440ep/release/mkrelease.sh` |
| qemu-system-ppc | aos41feu1pegasos2, morphos321pegasos2 | `../pegasos2/release/mkrelease.sh` |
| qemu-system-ppc | machten414mac99 | `../mac99/release/mkrelease.sh` |
| qemu-system-ppc | beos11d7bebox, beos11d71bebox, beosdr8bebox, beosprbebox, beospr2bebox, beosr3bebox, beosr4bebox, beosr45bebox, beosr5bebox | `../bebox/release/mkrelease.sh` |
| qemu-system-ppc64 | aix53pseries, aix61pseries, aix71pseries, aix72pseries, aix73pseries | `../pseries/release/mkrelease.sh` |
| qemu-system-alpha | nt31axp, nt351axp, nt40axp, vms15axp, osf20axp, osf30axp, osf32baxp, osf32caxp, osf32gaxp | `../jensen/release/pack.sh` |
| qemu-system-alpha | tru6451es40, decunix40es40, openvms84es40 | `../es40/release/pack.sh` |
| qemu-system-mips64el | nt31mips, nt351-jazz, nt351-rm200, nt4-jazz, nt4-rm200, nt4-rm200-smp, nt4srv-rm300-smp4 | `../rm200/release/pack.sh` |
| qemu-system-mips64 | sinixn545 | `../rm200/release/pack.sh` |
| qemu-system-mips64 | indy-irix53, indy-irix65 | `../indy/release/mkrelease.sh` |
| qemu-system-mips64 | newsos41r-nws3260, newsos421-nws5000x, newsos501-nws3260, newsos502-nws3260, newsos612-nws4000 | `../news/release/mkrelease.sh` |
| qemu-system-hppa | hpux1020b160l, hpux905-715, hpux907-715, hpux1100b160l, hpux11v1b160l, hpux11v2c3700, hpux11v3a400 | `../hppa/release/mkrelease.sh` |
| qemu-system-i386 | nt31x86, nt351x86, nt40x86, aix13ps2, aix13ps2-tcf, dellunix22, dgux420x86, mpras30205x86, sinixz542, unixware10x86, icldrsnx77x86, qnx215x86, qnx221x86, qnx425x86, xenix234x86, 386ix20x86, sol7-x86, sol8-x86, sol9-x86, dynixptx413x86 | `../pc/release/pack.sh` |
| qemu-system-i386 | sunos402-sun386i | `../sun386i/release/mkrelease.sh` |
| qemu-system-sparc | sunos414, sol21-ss20 to sol26-ss20, sol7-ss20, sol8-ss20, sol9-ss20 | `../sun4m/release/mkrelease.sh` |
| qemu-system-sparc64 | sol7-ultra, sol8-ultra, sol9-ultra | `../sun4u/release/mkrelease.sh` |
| qemu-system-sparc64 | sol11-ldom | `../sun4v-ldom/release/mkrelease.sh` |
| qemu-system-m68k | aux311q800, machten23q800, macos753q800, macminix15q800 | `../q800/release/mkrelease.sh` |
| qemu-system-m68k | aux20macii, aux11macii, aux07macii | `../macii/release/mkrelease.sh` |
| qemu-system-m68k | hpux910-hp9k370, hpux70-hp9k370, hpux70tape-hp9k370 | `../hp300/release/mkrelease.sh` |
| qemu-system-m68k | ataritt-asv1106-ultimate, ataritt-asv1106-crazydots, ataritt-tos306-ultimate, ataritt-freemint119, ataritt-netbsd162, ataritt-netbsd614 | `../ataritt/release/mkrelease.sh` |
| qemu-system-m68k | ns08computer, ns09computer, ns10computer, ns10acomputer, ns20cube, ns21color, ns22computer, ns30station, ns31turbo, ns32cube, ns33station, ns33turbocolor, os40cubeturbo, os42color | `../next/release/mkrelease.sh` |
| qemu-system-m68k | lisaos-1.0-lisa, lisaos-1.2-lisa, lisaos-2.0-lisa2, lisaos-3.1-lisa2, lisaos-3.0-lisa210, lisabasic-2.0-lisa2, lisaworkshop-2.0-lisa210, lisaworkshop-3.0-lisa210, uniplus-1.4-lisa210, xenix-3.0-lisa210, macworksxl-3.0-macxl | `../lisa/release/mkrelease.sh` |
| qemu-system-m68k | ncrunix301-tower1632, ncrunixv3-tower32 | `../ncr-tower/release/mkrelease.sh` |
| qemu-system-m68k | unistride21-stride440 | `../stride/release/mkrelease.sh` |
| qemu-system-m68k | luna68k-unios140 | `../luna68k/release/mkrelease.sh` |
| qemu-system-m68k | newsos32-pws1560, newsos33-nws1580, newsos41c-nws1250 | `../news/release/mkrelease.sh` |
| qemu-system-m88k | luna88k-openbsd80, luna88k-netbsd31 | `../luna88k/release/mkrelease.sh` |
| qemu-system-ia64 | hpux11v3rx2660, openvms84rx2660, w2k3ia64, w2k8ia64, aix51i2000, hpux1120i2000 | `../ia64/release/mkrelease.sh` |
| qemu-system-arm | ar120a420, ro200a3000, riscix121r140, riscix121a540, ro310a5000, ro350rpc600, ro360rpc700, ro371rpcsa | `../acorn/release/mkrelease.sh` |
| qemu-system-x86_64 | vms923x86 (private: not for osarchive), sol10-x86, sol11-x86, serenityos-x86_64, xv6-x86_64 | `../pc/release/pack.sh` |
| qemu-system-aarch64 | pixp-arm64 | `../virt/release/mkrelease.sh` |
| qemu-system-riscv64 | xv6-riscv64 | `../riscv-virt/release/mkrelease.sh` |

Run them on an Apple Silicon Mac with Homebrew, Rosetta and Docker. The
Linux and Windows builds run in Docker. The Intel Mac build is
cross-built on the Mac itself.

## Build

Commit first: the scripts build the working tree. Linux and Windows copy
it without .git and pass the git id, so `--version` still names the
commit.

    sh buildall.sh ../.. OUT

- It runs six builds, one after the other: `build-mac.sh`,
  `build-linux.sh` and `build-windows.sh`, each with `arm64` and with
  `amd64`. Each can also run alone, e.g.
  `sh build-windows.sh arm64 ../.. OUT`.
- A build uses 4 CPUs, so the computer stays usable. For more, set
  `LEMU_BUILD_CPUS`, e.g. `LEMU_BUILD_CPUS=8 sh buildall.sh ../.. OUT`.
- If Docker's disk is full, set `LEMU_BUILD_RAM=1`: the Linux and Windows
  builds and `ltest-ppc.sh` then keep the container's files in memory
  (`ram.sh`). The container gets the `SYS_ADMIN` capability for it, and the
  images must already be there.
- For the kits of one machine only, name the binaries in `LEMU_BINS`, e.g.
  `LEMU_BINS=qemu-system-aarch64 sh buildall.sh ../.. OUT`. `stage.sh` then
  stages only those.
- Each first runs `get-libaaruformat.sh`, which fetches libaaruformat
  (AaruFormat images) into `subprojects/libaaruformat` at the commit
  `subprojects/libaaruformat.wrap` pins, with its submodules. The Docker
  builds fetch nothing. A checkout already there must be at that commit,
  or the build stops: remove it and run again.
- The binaries and their libraries land in the platform folders
  `OUT/macos-arm64`, `OUT/macos-x86_64`, `OUT/linux-x86_64`,
  `OUT/linux-aarch64`, `OUT/windows-x86_64` and `OUT/windows-arm64`.
- `OUT/rc` must show exit code 0 for all six. Each build's log is
  `OUT/<platform>.log`.
- macOS arm64 links Homebrew's libraries. Homebrew on Apple Silicon has
  no x86_64 ones, so for macOS x86_64 `build-deps-mac.sh` builds glib,
  pixman, libslirp, SDL3 and sdl2-compat from source (Homebrew's
  versions, checked by sha256) for macOS 13 and up. It keeps them in
  `~/Library/Caches/lemu-release/macos-x86_64` (or `$LEMU_DEPS`) and
  builds them again only when the script changes (about 5 min).
- Windows arm64 is built with the llvm-mingw toolchain (pinned by
  sha256) and the libraries of MSYS2's CLANGARM64 environment: the
  newest packages, checked against the sha256 in MSYS2's package list.
  `OUT/windows-arm64-packages.log` names them. Windows x64 uses
  Fedora's MinGW packages.
- Each binary has every feature that any of the five machine builds had,
  and the RDP server (`-rdp`, see `ui/rdp/README.md`).
  qemu-system-hppa, qemu-system-i386, qemu-system-sparc,
  qemu-system-sparc64, qemu-system-m68k, qemu-system-m88k, qemu-system-ia64,
  qemu-system-x86_64, qemu-system-arm, qemu-system-aarch64 and
  qemu-system-riscv64 get the same set. For macOS arm64, qemu-system-aarch64 also has HVF.
- `build-mac.sh` prints the oldest macOS the binaries run on
  (`needs macOS ... (arm64)`, `needs macOS ... (x86_64)`). The kit
  READMEs must say the same.

## Sign (macOS)

`build-mac.sh` signs the binaries and libraries in `OUT/macos-arm64` and
`OUT/macos-x86_64` with the Developer ID and has Apple notarize them (`sign-mac.sh`), so macOS
runs a downloaded kit without asking. It needs the network, and Apple
takes a few minutes.

- The identity is in `.env` in this folder: copy `.env.example` and fill
  it in. Git ignores `.env`, and the Linux and Windows builds leave it
  out of their copy of the tree. The key and the notary password stay in
  the keychain.
- `OUT/macos-arm64.log` and `OUT/macos-x86_64.log` must each show
  `notarize: Accepted` and `check mac: OK`.
- The pack scripts run `sign-mac.sh -c` on both macOS folders first, and
  stop if they are not signed and notarized.
- To sign binaries from an older build or an unpacked kit (no rebuild):
  `sh sign-mac.sh DIR`, where DIR is `OUT/macos-arm64`, `OUT/macos-x86_64`
  or the same folder in a kit's `bin/` (the MIPS kits: `qemu/`). Then
  pack.
- `SIGN=adhoc` signs ad hoc, as before, for a build that never goes into
  a kit. The pack scripts refuse those binaries.
- A downloaded kit's binaries cannot carry their ticket (only apps,
  disk images and installers can), so the first start looks it up online.
  Offline, macOS may still block them: the kit READMEs keep the
  `xattr -cr .` hint.

## Feature check

`features.sh`, the same as in `rm200/release` and `jensen/release`, lists
what each binary has in `OUT/<platform>-<binary>.features`, e.g.
`OUT/macos-x86_64-qemu-system-ppc.features`. The macOS x86_64 lists come
from Rosetta. Check both macOS lists against the macOS baseline.

- MIPS and Alpha: run the machine's `check.sh` on each list, for example
  `sh ../rm200/release/check.sh macos qemu-system-mips64el OUT/macos-arm64-qemu-system-mips64el.features`.
- NeXT: `sh ../next/release/check.sh macos OUT/macos-arm64-qemu-system-m68k.features`
  (and `linux` with the Linux lists) checks what the NeXT kits need.
- BeBox: `sh ../bebox/release/check.sh macos OUT/macos-arm64-qemu-system-ppc.features`
  (and `linux` with the Linux lists) checks what the BeBox kits need.
- Lisa and Mac XL: `sh ../lisa/release/check.sh macos OUT/macos-qemu-system-m68k.features`
  (and `linux` with the Linux lists) checks what the Lisa kits need.
- The other PowerPC kits have no saved lists yet. Run `features.sh` on
  the binaries of the last kits and compare: `comm -23 OLD NEW` must
  print nothing.
- The Windows builds are not run. `build-windows.sh` checks the
  configure summary, the git id, and that every DLL it leaves out comes
  with Windows.

## Stage and pack

    sh stage.sh OUT STAGE

`stage.sh` makes `STAGE` new. `STAGE/i386`, `STAGE/ppc`, `STAGE/ppc64`, `STAGE/alpha`,
`STAGE/hppa`, `STAGE/sparc`, `STAGE/sparc64`, `STAGE/m68k`, `STAGE/m88k`, `STAGE/ia64`, `STAGE/x86_64`, `STAGE/arm`, `STAGE/aarch64` and `STAGE/riscv64` each hold only their own binary, in the six
platform folders. `STAGE/mips` links to the six platform folders of
`OUT`. Give the pack scripts
these folders in place of their own build, for example:

    sh ../40p/release/mkrelease.sh nt VMDIR STAGE/ppc nt40powerpc-lemu.tar.lz
    sh ../7006/release/mkrelease.sh VMDIR STAGE/ppc aix325rs6000-lemu.tar.lz
    sh ../amigaone/release/mkrelease.sh aos40 VMDIR STAGE/ppc aos40amigaone-lemu.tar.lz
    sh ../sam440ep/release/mkrelease.sh aos41 VMDIR STAGE/ppc aos41sam440ep-lemu.tar.lz
    sh ../pegasos2/release/mkrelease.sh morphos VMDIR STAGE/ppc morphos321pegasos2-lemu.tar.lz
    sh ../pegasos2/release/mkrelease.sh aos41feu1 VMDIR STAGE/ppc aos41feu1pegasos2-lemu.tar.lz
    sh ../bebox/release/mkrelease.sh r45 VMDIR STAGE/ppc beosr45bebox-lemu.tar.lz
    sh ../pseries/release/mkrelease.sh aix53 VMDIR STAGE/ppc64 aix53pseries-lemu.tar.lz
    sh ../jensen/release/pack.sh nt40 SRCDIR STAGE/alpha nt40axp-lemu.tar.lz
    sh ../pc/release/pack.sh nt31 VMDIR STAGE/i386 nt31x86-lemu.tar.lz
    sh ../pc/release/pack.sh nt351 VMDIR STAGE/i386 nt351x86-lemu.tar.lz
    sh ../pc/release/pack.sh nt40 VMDIR STAGE/i386 nt40x86-lemu.tar.lz
    sh ../pc/release/pack.sh aix13 VMDIR STAGE/i386 aix13ps2-lemu.tar.lz
    sh ../pc/release/pack.sh aix13tcf VMDIR STAGE/i386 aix13ps2-tcf-lemu.tar.lz
    sh ../pc/release/pack.sh dellunix VMDIR STAGE/i386 dellunix22-lemu.tar.lz
    sh ../pc/release/pack.sh dgux VMDIR STAGE/i386 dgux420x86-lemu.tar.lz
    sh ../pc/release/pack.sh sinixz VMDIR STAGE/i386 sinixz542-lemu.tar.lz
    sh ../pc/release/pack.sh unixware10 VMDIR STAGE/i386 unixware10x86-lemu.tar.lz
    sh ../pc/release/pack.sh mpras VMDIR STAGE/i386 mpras30205x86-lemu.tar.lz
    sh ../pc/release/pack.sh qnx215 VMDIR STAGE/i386 qnx215x86-lemu.tar.lz
    sh ../pc/release/pack.sh qnx221 VMDIR STAGE/i386 qnx221x86-lemu.tar.lz
    sh ../pc/release/pack.sh xenix234 VMDIR STAGE/i386 xenix234x86-lemu.tar.lz
    sh ../pc/release/pack.sh vms923 VMDIR STAGE/x86_64 vms923x86-lemu.tar.lz
    sh ../pc/release/pack.sh sol7 VMDIR STAGE/i386 sol7-x86-lemu.tar.lz
    sh ../pc/release/pack.sh sol8 VMDIR STAGE/i386 sol8-x86-lemu.tar.lz
    sh ../pc/release/pack.sh sol9 VMDIR STAGE/i386 sol9-x86-lemu.tar.lz
    sh ../pc/release/pack.sh sol10 VMDIR STAGE/x86_64 sol10-x86-lemu.tar.lz
    sh ../pc/release/pack.sh sol11 VMDIR STAGE/x86_64 sol11-x86-lemu.tar.lz
    sh ../pc/release/pack.sh ptx413 VMDIR STAGE/i386 dynixptx413x86-lemu.tar.lz
    sh ../pc/release/pack.sh serenity VMDIR STAGE/x86_64 serenityos-x86_64-lemu.tar.lz
    sh ../rm200/release/pack.sh KITDIR qemu-system-mips64el STAGE/mips nt4-rm200-lemu.tar.lz
    sh ../indy/release/mkrelease.sh irix53 VMDIR STAGE/mips indy-irix53-lemu.tar.lz
    sh ../indy/release/mkrelease.sh irix65 VMDIR STAGE/mips indy-irix65-lemu.tar.lz
    sh ../hppa/release/mkrelease.sh hpux1020 VMDIR STAGE/hppa hpux1020b160l-lemu.tar.lz
    sh ../hppa/release/mkrelease.sh hpux905 VMDIR STAGE/hppa hpux905-715-lemu.tar.lz
    sh ../hppa/release/mkrelease.sh hpux907 VMDIR STAGE/hppa hpux907-715-lemu.tar.lz
    sh ../hppa/release/mkrelease.sh hpux1100 VMDIR STAGE/hppa hpux1100b160l-lemu.tar.lz
    sh ../hppa/release/mkrelease.sh hpux11v1 VMDIR STAGE/hppa hpux11v1b160l-lemu.tar.lz
    sh ../hppa/release/mkrelease.sh hpux11v2 VMDIR STAGE/hppa hpux11v2c3700-lemu.tar.lz
    sh ../hppa/release/mkrelease.sh hpux11v3 VMDIR STAGE/hppa hpux11v3a400-lemu.tar.lz
    sh ../sun386i/release/mkrelease.sh VMDIR STAGE/i386 sunos402-sun386i-lemu.tar.lz
    sh ../sun4m/release/mkrelease.sh sunos414 VMDIR STAGE/sparc sunos414-lemu.tar.lz
    sh ../sun4m/release/mkrelease.sh sol9 VMDIR STAGE/sparc sol9-ss20-lemu.tar.lz
    sh ../sun4m/release/mkrelease.sh sol251 VMDIR STAGE/sparc sol251-ss20-lemu.tar.lz
    sh ../sun4u/release/mkrelease.sh sol9 VMDIR STAGE/sparc64 sol9-ultra-lemu.tar.lz
    sh ../sun4v-ldom/release/mkrelease.sh sol11 VMDIR STAGE/sparc64 sol11-ldom-lemu.tar.lz
    sh ../q800/release/mkrelease.sh aux311 VMDIR STAGE/m68k aux311q800-lemu.tar.lz
    sh ../q800/release/mkrelease.sh machten23 VMDIR STAGE/m68k machten23q800-lemu.tar.lz
    sh ../q800/release/mkrelease.sh macos753 VMDIR STAGE/m68k macos753q800-lemu.tar.lz
    sh ../q800/release/mkrelease.sh macminix VMDIR STAGE/m68k macminix15q800-lemu.tar.lz
    sh ../macii/release/mkrelease.sh aux20 VMDIR STAGE/m68k aux20macii-lemu.tar.lz
    sh ../macii/release/mkrelease.sh aux11 VMDIR STAGE/m68k aux11macii-lemu.tar.lz
    sh ../macii/release/mkrelease.sh aux07 VMDIR STAGE/m68k aux07macii-lemu.tar.lz
    sh ../hp300/release/mkrelease.sh hpux910 VMDIR STAGE/m68k hpux910-hp9k370-lemu.tar.lz
    sh ../hp300/release/mkrelease.sh hpux70 VMDIR STAGE/m68k hpux70-hp9k370-lemu.tar.lz
    sh ../hp300/release/mkrelease.sh hpux70tape VMDIR STAGE/m68k hpux70tape-hp9k370-lemu.tar.lz
    sh ../mac99/release/mkrelease.sh machten414 VMDIR STAGE/ppc machten414mac99-lemu.tar.lz
    sh ../next/release/mkrelease.sh ns33station VMDIR STAGE/m68k ns33station-lemu.tar.lz
    sh ../lisa/release/mkrelease.sh los31 VMDIR STAGE/m68k lisaos-3.1-lisa2-lemu.tar.lz
    sh ../ataritt/release/mkrelease.sh asv VMDIR STAGE/m68k ataritt-asv1106-ultimate-lemu.tar.lz
    sh ../ataritt/release/mkrelease.sh asvcd VMDIR STAGE/m68k ataritt-asv1106-crazydots-lemu.tar.lz
    sh ../ataritt/release/mkrelease.sh tos VMDIR STAGE/m68k ataritt-tos306-ultimate-lemu.tar.lz
    sh ../ataritt/release/mkrelease.sh mint VMDIR STAGE/m68k ataritt-freemint119-lemu.tar.lz
    sh ../ataritt/release/mkrelease.sh netbsd162 VMDIR STAGE/m68k ataritt-netbsd162-lemu.tar.lz
    sh ../ataritt/release/mkrelease.sh netbsd614 VMDIR STAGE/m68k ataritt-netbsd614-lemu.tar.lz
    sh ../ncr-tower/release/mkrelease.sh ncrunix301 VMDIR STAGE/m68k ncrunix301-tower1632-lemu.tar.lz
    sh ../ncr-tower/release/mkrelease.sh ncrunixv3 VMDIR STAGE/m68k ncrunixv3-tower32-lemu.tar.lz
    sh ../stride/release/mkrelease.sh VMDIR STAGE/m68k unistride21-stride440-lemu.tar.lz
    sh ../luna68k/release/mkrelease.sh VMDIR STAGE/m68k luna68k-unios140-lemu.tar.lz
    sh ../luna88k/release/mkrelease.sh openbsd80 VMDIR STAGE/m88k luna88k-openbsd80-lemu.tar.lz
    sh ../luna88k/release/mkrelease.sh netbsd31 VMDIR STAGE/m88k luna88k-netbsd31-lemu.tar.lz
    sh ../ia64/release/mkrelease.sh hpux1131 VMDIR STAGE/ia64 hpux11v3rx2660-lemu.tar.lz
    sh ../ia64/release/mkrelease.sh hpux1120 VMDIR STAGE/ia64 hpux1120i2000-lemu.tar.lz
    sh ../virt/release/mkrelease.sh pixp VMDIR STAGE/aarch64 pixp-arm64-lemu.tar.lz
    sh ../riscv-virt/release/mkrelease.sh xv6 VMDIR STAGE/riscv64 xv6-riscv64-lemu.tar.lz
    sh ../pc/release/pack.sh xv6 VMDIR STAGE/x86_64 xv6-x86_64-lemu.tar.lz

- `VMDIR`, `SRCDIR` and `KITDIR` hold the guest files: disk, NVRAM and
  firmware. See each machine's notes.
- Pack one kit at a time: each pack runs `plzip -9`, which uses all
  cores. The SunOS pack script names the kit's folder after the file, and
  packs with gzip when the name ends in `.tar.gz`.

## Test

- Boot each kit on the Mac. Move the mouse, click something, check that
  the monitor answers, and look at every screen, not only the main one.
- macOS x86_64: Rosetta runs it on the same Mac. `arch -x86_64 /bin/sh
  run.sh` makes run.sh pick `bin/macos-x86_64`. A boot to the login is
  enough.
- Linux: `../rm200/release/ltest.sh amd64|arm64 IMAGE KITCOPY`,
  `../jensen/release/ltest.sh` and, for the PowerPC, HP-UX, SunOS,
  A/UX, MachTen and MacMinix kits, `ltest-ppc.sh amd64|arm64 KITCOPY BINARY`. Use
  copies of the unpacked kits: a boot writes to the disk.
- The Windows builds are not run.
