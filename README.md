# LEMU

LEMU is a fork of [QEMU](https://www.qemu.org/).
It emulates **old computers**, and it is made to be used **with AI agents**.

## How LEMU differs from QEMU

- **Old machines.** The focus is complete system emulation of legacy
  platforms and their operating systems. Modern systems, KVM and cloud
  virtualization are not the goal.
- **Made for AI.** QEMU does not accept AI-generated code. LEMU is the
  opposite: it is written with AI agents and built for them.
- **Built-in MCP server.** An AI agent can see the screen, type, use the
  mouse and serial ports, change disks, power the VM and take snapshots.
  See [MCP.md](MCP.md).
- **Agent guides and skills.** [AGENTS.md](AGENTS.md) is for agents that
  work on LEMU. Skills are in [.agents/skills](.agents/skills).
- **Ready-to-run kits.** One portable folder per guest: LEMU for macOS,
  Linux and Windows, the disk, the firmware and `run.sh` / `run.cmd`.
  The scripts that build the kits are in [machines/](machines).
- **Bridged networking without sudo (macOS).** Install the setuid helper
  `lemu-vmnet` once, and VMs can use `vmnet-bridged`, `vmnet-shared` and
  `vmnet-host` without sudo or a password. See
  [MCP.md](MCP.md#networking).
- **Seamless mouse for Windows NT.** [machines/vmmouse](machines/vmmouse)
  is a mouse driver for NT 3.1 to 4.0 on the PC, the Magnum, the RM200,
  the Jensen and the 40P. The window stops grabbing the mouse, and
  NT 4.0 gets a scroll wheel.
- **RDP server.** Next to VNC, `-rdp localhost:3389` lets Remote Desktop
  clients see and use the guest. TLS and a password are optional. The
  protocol code comes from [ntrdps](https://github.com/tenox7/ntrdps);
  see [ui/rdp](ui/rdp/README.md).
- **Serial gateway (experimental).** A `lemu>` prompt on a serial port
  gives guests without a network file transfers, telnet and ssh. See
  [Serial gateway](#serial-gateway).

## Machines

Each guest links to its `run.sh`, which shows the QEMU options it needs.
Windows NT 3.1 and QNX 2.21 on the PC, HP-UX 11i v1 on the C3700,
Tru64 UNIX, DYNIX/ptx, SunOS 4.0.2 and A/UX 2.0 on the Mac IIx have no
kit, so their `run.sh` is an example.

| Machine | Guests |
|---|---|
| Siemens Nixdorf RM200 and RM300 (MIPS) | [Windows NT 3.51](machines/rm200/nt351/run.sh), [Windows NT 4.0](machines/rm200/nt40/run.sh) ([2 CPUs](machines/rm200/nt40smp/run.sh), [Server with 4 CPUs](machines/rm200/nt40srv/run.sh)), [SINIX-N 5.45](machines/rm200/sinix545/run.sh) |
| MIPS Magnum (Jazz) | [Windows NT 3.1](machines/jazz/nt31/run.sh), [Windows NT 3.51](machines/jazz/nt351/run.sh), [Windows NT 4.0](machines/jazz/nt40/run.sh) |
| SGI Indy (IP24, R4400) | [IRIX 5.3](machines/indy/irix53/run.sh) |
| Sony NEWS NWS-3260 (R3000A) | [NEWS-OS 4.1R](machines/news/newsos41r/run.sh) |
| Sony NEWS NWS-1250 (68030) | [NEWS-OS 4.1C](machines/news/newsos41c/run.sh) |
| Sony NEWS NWS-1580 (68030) | [NEWS-OS 3.2](machines/news/newsos32/run.sh), [3.3](machines/news/newsos33/run.sh) |
| DEC Jensen (DECpc AXP 150, Alpha) | [Windows NT 3.1](machines/jensen/nt31/run.sh), [Windows NT 3.51](machines/jensen/nt351/run.sh), [Windows NT 4.0](machines/jensen/nt40/run.sh), [OpenVMS AXP 1.5-1H1](machines/jensen/vms15/run.sh), [DEC OSF/1 2.0](machines/jensen/osf20/run.sh), [DEC OSF/1 3.0](machines/jensen/osf30/run.sh), [DEC OSF/1 3.2B](machines/jensen/osf32b/run.sh), [Digital UNIX 3.2C](machines/jensen/osf32c/run.sh), [Digital UNIX 3.2G](machines/jensen/osf32g/run.sh) |
| Compaq AlphaServer ES40 (EV68, Alpha) | [Tru64 UNIX 5.1B](machines/es40/tru6451/run.sh) |
| Intel PC (PCI) | [Windows NT 3.1](machines/pc/nt31/run.sh), [Windows NT 3.51](machines/pc/nt351/run.sh), [Windows NT 4.0](machines/pc/nt40/run.sh), [AIX PS/2 1.3](machines/pc/aix13/run.sh) ([TCF cluster of 2](machines/pc/aix13tcf/run.sh)), [Dell UNIX SVR4 2.2](machines/pc/dellunix/run.sh), [2.2.1](machines/pc/dellunix221/run.sh) ([with apps](machines/pc/dellunix221apps/run.sh)), [DG/UX R4.20](machines/pc/dgux/run.sh), [SINIX-Z 5.42](machines/pc/sinixz/run.sh), [UnixWare 1.0](machines/pc/unixware10/run.sh), [QNX 2.21](machines/pc/qnx221/run.sh), [NeXTSTEP 3.3](machines/pc/ns33/run.sh), [OPENSTEP 4.2](machines/pc/os42/run.sh) |
| Intel 486 PC AT (ISA) | [386/ix 2.0](machines/pc/ix20/run.sh), [INTERACTIVE UNIX 2.2](machines/pc/isc22/run.sh), [3.0](machines/pc/isc30/run.sh), [4.0](machines/pc/isc40/run.sh), [4.1](machines/pc/isc41/run.sh), [SCO XENIX 386 2.3.4](machines/pc/xenix234/run.sh) |
| Sequent EISA machine (486) | [DYNIX/ptx V4.1.3](machines/sequent/ptx413/run.sh) |
| Sun386i (386) | [SunOS 4.0.2](machines/sun386i/sunos402/run.sh) |
| IBM PC XT (5160) | [PC/IX 1.0](machines/xt/pcix10/run.sh) |
| IBM 40P (7020-40P, PReP, PowerPC 601/604) | [AIX 4.1.5](machines/40p/aix41/run.sh), [AIX 4.3.3](machines/40p/aix43/run.sh), [AIX 5.1](machines/40p/aix51/run.sh), [Windows NT 3.51](machines/40p/nt351/run.sh), [Windows NT 4.0](machines/40p/nt/run.sh), [OS/2 Warp](machines/40p/os2/run.sh), [Solaris 2.5.1](machines/40p/solaris/run.sh) |
| IBM RS/6000 7006-41T (PowerPC 601) | [AIX 3.2.5](machines/7006/aix325/run.sh) |
| Be Inc. BeBox (2 PowerPC 603e) | [BeOS 1.1d7](machines/bebox/1.1d7/run.sh), [BeOS 1.1d7.1](machines/bebox/1.1d7.1/run.sh), [BeOS DR8](machines/bebox/dr8/run.sh), [BeOS Preview Release](machines/bebox/pr/run.sh), [BeOS Preview Release 2](machines/bebox/pr2/run.sh), [BeOS R3](machines/bebox/r3/run.sh), [BeOS R4](machines/bebox/r4/run.sh), [BeOS R4.5](machines/bebox/r45/run.sh), [BeOS R5](machines/bebox/r5/run.sh) |
| AmigaOne (PowerPC 7457 G4) | [AmigaOS 4.0](machines/amigaone/aos40/run.sh) |
| Genesi/bPlan Pegasos II (PowerPC 7457 G4) | [MorphOS 3.21](machines/pegasos2/morphos/run.sh), [AmigaOS 4.1 Final Edition Update 1](machines/pegasos2/aos41feu1/run.sh) |
| ACube Sam440ep (PowerPC 440EP) | [AmigaOS 4.1](machines/sam440ep/aos41/run.sh) |
| IBM pSeries (POWER7 to POWER9) | [AIX 5.3](machines/pseries/aix53/run.sh), [AIX 6.1](machines/pseries/aix61/run.sh), [AIX 7.1](machines/pseries/aix71/run.sh), [AIX 7.2](machines/pseries/aix72/run.sh), [AIX 7.3](machines/pseries/aix73/run.sh) |
| HP B160L (PA-RISC 1.1, PA-7300LC, 4 CPUs) | [HP-UX 10.20](machines/hppa/hpux1020/run.sh) ([with OpenView NNM](machines/hppa/hpux1020nnm/run.sh)), [HP-UX 11.00](machines/hppa/hpux1100/run.sh), [HP-UX 11i v1](machines/hppa/hpux11v1/run.sh) |
| HP C3700 (PA-RISC 2.0, PA-8700, 64-bit) | [HP-UX 11i v1](machines/hppa/hpux64/run.sh), [HP-UX 11i v2](machines/hppa/hpux11v2/run.sh) |
| HP A400 (PA-RISC 2.0, PA-8700, 64-bit) | [HP-UX 11i v3](machines/hppa/hpux11v3/run.sh) |
| HP 9000/715 (PA-RISC 1.1, PA-7100LC) | [HP-UX 9.05](machines/hppa/hpux905/run.sh), [HP-UX 9.07](machines/hppa/hpux907/run.sh) ([with OpenView NNM](machines/hppa/hpux907nnm/run.sh)) |
| OMRON LUNA-68K (68030) | [UniOS-U 1.40](machines/luna68k/unios140/run.sh) |
| OMRON LUNA-88K (MC88100) | [NetBSD 3.1](machines/luna88k/netbsd31/run.sh), [OpenBSD 8.0](machines/luna88k/openbsd80/run.sh) |
| HP 9000/370 (68030) | [HP-UX 9.10](machines/hp300/hpux910/run.sh) |
| HP i2000 (Itanium) | [AIX 5.1](machines/ia64/aix51/run.sh), [HP-UX 11.20](machines/ia64/hpux1120/run.sh) |
| HP Integrity rx2660 (Itanium 2) | [HP-UX 11i v3](machines/ia64/hpux1131/run.sh), [OpenVMS 8.4](machines/ia64/vms84/run.sh) |
| Itanium 2 virtual PC (itanium2-vpc) | [Windows Server 2003](machines/ia64/w2k3/run.sh), [Windows Server 2008](machines/ia64/w2k8/run.sh) |
| NCR Tower 1632 (68010) | [NCR UNIX 3.01](machines/ncr-tower/ncrunix301/run.sh) |
| NCR Tower 32/200 (68020) | [NCR UNIX System V.3](machines/ncr-tower32/ncrunixv3/run.sh) |
| Stride 440 (68010) | [UniStride 2.1](machines/stride/unistride21/run.sh) |
| Atari TT030 (68030) | [Atari System V 1.1-06](machines/ataritt/asv/run.sh) ([Crazy Dots II](machines/ataritt/asvcd/run.sh)) |
| Apple Macintosh IIx (68030) | [A/UX 2.0](machines/macii/aux20/run.sh) |
| Apple Quadra 800 (68040) | [A/UX 3.1.1](machines/q800/aux311/run.sh), [MachTen 2.3](machines/q800/machten23/run.sh) |
| Apple Power Mac G4 (mac99) | [Power MachTen 4.1.4](machines/mac99/machten414/run.sh) |
| NeXT Computer (68030) | [NeXTSTEP 0.8](machines/next/ns08computer/run.sh), [0.9](machines/next/ns09computer/run.sh), [1.0](machines/next/ns10computer/run.sh), [1.0a](machines/next/ns10acomputer/run.sh), [2.2](machines/next/ns22computer/run.sh) |
| NeXTcube, NeXTcube Turbo, NeXTstation, NeXTstation Color, NeXTstation Turbo, NeXTstation Turbo Color (68040) | [NeXTSTEP 2.0](machines/next/ns20cube/run.sh), [2.1](machines/next/ns21color/run.sh), [3.0](machines/next/ns30station/run.sh), [3.1](machines/next/ns31turbo/run.sh), [3.2](machines/next/ns32cube/run.sh), [3.3](machines/next/ns33station/run.sh) ([Turbo Color](machines/next/ns33turbocolor/run.sh)), [OPENSTEP 4.0](machines/next/os40cubeturbo/run.sh), [4.2](machines/next/os42color/run.sh) |
| Sun SPARCstation 5 (sun4m, microSPARC II) | [SunOS 4.1.4](machines/sun4m/sunos414/run.sh) |
| Sun SPARCstation 20 (sun4m, SuperSPARC-II) | [NeXTSTEP 3.3](machines/sun4m/ns33/run.sh), [OPENSTEP 4.2](machines/sun4m/os42/run.sh) |

## Build

    ./configure --target-list=mips64el-softmmu,mips64-softmmu,alpha-softmmu,i386-softmmu,ppc-softmmu,ppc64-softmmu,hppa-softmmu,sparc-softmmu,m68k-softmmu,ia64-softmmu
    make

- You need the same tools as for QEMU, and Python 3.12 or newer.
- Leave out `--target-list` to build every target.

## Serial gateway

The serial gateway is a BBS inside LEMU, on a serial port of the guest.
The guest's terminal program gets a `lemu>` prompt. Type `help` there.

![The lemu> prompt and its help in a guest terminal program](docs/lemu/serial-gateway.png)

    -serial bbs:/host/folder

| Feature | How |
|---|---|
| Files to and from the host folder | ZMODEM `sz` `rz`, YMODEM `sb` `rb`, XMODEM `sx` `rx`, Kermit `kermit` |
| Log in to other computers | `telnet HOST [PORT]`, `ssh [USER@]HOST` |
| TCP/IP for the guest | SLIP or PPP, with NAT. Starts by itself, or with `slip`, `ppp`, `ATDT PPP`. PPP gives the address, SLIP takes any |
| Hayes modem commands | `ATDT HOST:PORT` dials telnet. `+++` stops a command, `ATO` goes back, `ATH` hangs up |
| Flow control | RTS/CTS (on by default), XON/XOFF, `flow` |
| Line speed | Any speed works. With `baud=on`, text comes at the speed the guest set |

More options need `-chardev bbs,id=b,dir=/host/folder,baud=on -serial chardev:b`.
All of them are under `-chardev bbs` in [qemu-options.hx](qemu-options.hx).

## Use it with an agent

1. Build LEMU, or take a kit made from November 2026 on. Every LEMU
   binary is also the MCP bridge when its first option is `-mcp-bridge`.
2. Add the bridge to your agent once. For Claude Code:
   `claude mcp add lemu -s user -- /path/to/qemu-system-ppc -mcp-bridge`
3. Start a VM from a shell, for example a kit's `./run.sh`.
4. Ask the agent to list the VMs and take a screenshot.

The MCP server works on macOS and Linux. All the details are in
[MCP.md](MCP.md).

## Farms and labs: many VMs at once

Agents run 10 or more VMs at once to build or test software on many systems:

1. Copy each kit or VM (while it is off) to its own folder: `cp -c -R` on macOS.
2. Start each one in the background with its own name:
   `./run.sh -name nt40axp -display none -audio none < /dev/null > nt40axp.log 2>&1 &`
3. `vm-wait` for its rsh or ssh port (see its `run.sh`), then run commands with
   [rsh-mcp](https://github.com/tenox7/rsh-mcp) or [ssh-mcp](https://github.com/tenox7/ssh-mcp)
   on 127.0.0.1. Stop it with `vm-power` `quit`.

## Rules

- LEMU code does not go back to QEMU.
- Please don't send LEMU patches or LEMU bug reports to the QEMU project.

## License

GPL version 2, like QEMU. See [COPYING](COPYING).
QEMU's own README is [README.rst](README.rst).
