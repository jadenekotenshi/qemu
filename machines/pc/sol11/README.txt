Oracle Solaris 11.4 for x86 on QEMU's PC (Q35, x86-64 CPU, 4 CPUs, 4 GB, SATA disk with a ZFS root, standard VGA graphics, vmmouse, Intel PRO/1000 network)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The QEMU window shows GRUB, the boot and, after a few minutes, the GNOME login (GDM). Log in as user or root, password solaris11.
Mouse: vmmouse. Click once in the QEMU window and move the mouse: the pointer then follows the host's, with no grab. If the mouse stays grabbed, Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
The terminal holds ttya (with a login prompt) and the QEMU monitor: Ctrl-A c switches between them, Ctrl-A x quits QEMU at once.
ssh: ssh -p 45122 user@localhost, then su - for root (root cannot log in over ssh). The port listens on this computer only.
Screen: 1280x800 with 24-bit colour (Xorg with the VESA driver and vmmouse, /etc/X11/xorg.conf).

Installed:
- Oracle Solaris 11.4 SRU 90 (11.4.90.212.0, December 2025): installed from the 11.4.42 CBE text installer, then updated with pkg update from Oracle's free release repository.
- The Solaris desktop: GNOME 45 (GNOME Shell 45.9), Firefox 140.5 ESR, Thunderbird 140.5.
- Developer tools: GCC 15.2 (gcc, g++), gdb 16.3, GNU make 4.4.1 (gmake), git 2.50.1, cmake 3.24, autoconf 2.71, automake 1.16, libtool 2.4.6, flex, bison, pkg-config, vim 9.1. bash 5.2, Python 3.11, Perl 5.38.
More software: pkg search NAME and pkg install NAME, from http://pkg.oracle.com/solaris/release/ (needs the network). pkg update brings the next public SRU.
Network is QEMU user mode NAT: net0 (e1000g0) gets 10.0.2.15 by DHCP, gateway 10.0.2.2, DNS 10.0.2.3.
CD-ROM: CD=/full/path/file.iso ./run.sh puts a CD on the second SATA port.
Turned off: the screen blank, the screen lock and suspend (/etc/dconf/db/local.d/00-vm), sendmail and telnet.
Run init 5 as root: Solaris powers off and QEMU exits.
QEMU emulates the CPU (no KVM, HVF or WHPX): the boot takes a few minutes and the desktop is slow, but it works.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-x86_64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-x86_64 --version names the commit.
Oracle Solaris is Oracle's software, under its own licence terms (the Oracle Technology Network licence for the free release repository).
