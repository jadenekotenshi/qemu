Oracle Solaris 11.4 for SPARC in QEMU's sun4v logical domain (-M sun4v-ldom: 4 UltraSPARC T2 CPUs, 4 GB, a virtual disk with a ZFS root, a virtual network device; QEMU is the hypervisor)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+) or run.cmd (Windows 10+ x64 or arm64).
There is no screen: a logical domain has no graphics. The terminal is the console: OpenBIOS, the boot and, after some minutes, the login prompt. Log in as user or root, password solaris11.
The terminal also holds the QEMU monitor: Ctrl-A c switches between the console and the monitor, Ctrl-A x quits QEMU at once, Ctrl-A b sends a BREAK.
ssh: ssh -p 41122 user@localhost, then su - for root (root cannot log in over ssh). The port listens on this computer only.

Installed:
- Oracle Solaris 11.4 SRU 90 (11.4.90.212.0, December 2025): installed from the 11.4.42 CBE text installer (the solaris-large-server group), then updated with pkg update from Oracle's free release repository. No desktop.
- Developer tools: GCC 15.2 (gcc, g++), gdb 16.3, GNU make 4.4.1 (gmake), git 2.50.1, cmake 3.24, autoconf, automake, libtool, flex, bison, pkg-config, vim 9.1. bash 5.2, Python 3.11, Perl 5.38.
More software: pkg search NAME and pkg install NAME, from http://pkg.oracle.com/solaris/release/ (needs the network). pkg update brings the next public SRU.
Network is QEMU user mode NAT: net0 (vnet0) gets 10.0.2.15 by DHCP, gateway 10.0.2.2, DNS 10.0.2.3.
CD-ROM: CD=/full/path/file.iso ./run.sh adds a CD as a second virtual disk; at the OpenBIOS 0 > prompt, boot cdrom boots it.
nvram.vars keeps the OpenBoot variables (boot-device, auto-boot?): eeprom in Solaris and setenv at the 0 > prompt change it.
The CPU is a T2, not the machine's default T1: Solaris 11.4 needs the T2's VIS 2 (gdb does not start on a T1). More than 4 GB RAM stops the boot loader.
Turned off: sendmail (and its FMA mail notices) and telnet.
Run init 5 as root: Solaris powers off and QEMU exits.
QEMU emulates the CPU: the boot takes some minutes and the CPUs are slow, but it works.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-sparc64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code use the console and the serial tools of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-sparc64 --version names the commit. The machine: docs/system/sparc/sun4v-ldom.rst.
Oracle Solaris is Oracle's software, under its own licence terms (the Oracle Technology Network licence for the free release repository).
