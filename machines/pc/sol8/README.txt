Solaris 8 for x86 on QEMU's PC (i440FX, 1 GB, 32-bit kernel, Cirrus Logic GD5446 graphics, IDE disk, Intel 82557 network)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The QEMU window shows the boot (Solaris's Device Configuration Assistant, then the kernel) and, after about two minutes, the CDE login. Log in as root, no password.
Telnet: telnet localhost 44823, root without a password. The port listens on this computer only.
The terminal holds ttya and the QEMU monitor: Ctrl-A c switches between them, Ctrl-A x quits QEMU at once.
Screen: 1280x1024 with 256 colours (kdmconfig set it up; run kdmconfig as root to change it).
Keyboard and mouse: a PC keyboard (US layout) and a PS/2 mouse. Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.

Installed:
- Solaris 8 10/01 with the Recommended patch cluster (kernel Generic_117351-51).
- The Software Companion CD in /opt/sfw: GNU tools, GCC 2.95.3, GNU make 3.79.1 (gmake), Vim 6.0, Python, Samba, KDE, GIMP and more.
- 73 SunFreeware packages in /usr/local: GCC 3.4.6, GNU make 3.82 (make), bash 4.2, Perl 5.12.3, OpenSSH 5.9, OpenSSL, curl, wget, rsync, screen, sudo, binutils, gdb, autoconf, automake, libtool, bison, flex, mutt, lynx and more.
/usr/local/bin, /opt/sfw/bin and /usr/ccs/bin are on everyone's PATH (/etc/profile, /etc/.login and CDE).
Network is QEMU user mode NAT: iprb0 gets 10.0.2.15 by DHCP, gateway 10.0.2.2, DNS 10.0.2.3. The card is an Intel 82557: Solaris's driver for the AMD PCnet (pcn) stops under load.
CD-ROM: CD=/full/path/file.iso ./run.sh puts a CD on the IDE secondary master. The volume manager mounts it on /cdrom.
Run init 5 as root: Solaris halts at "Type any key to continue"; then close the window, or press Ctrl-A x in the terminal.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit.
