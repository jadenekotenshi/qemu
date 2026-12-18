Solaris 10 for x86 on QEMU's PC (i440FX, x86-64 CPU, 2 GB, 64-bit kernel, standard VGA graphics, IDE disk, Intel PRO/1000 network)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The QEMU window shows the boot (GRUB, then Solaris) and, after a few minutes, the desktop login. Log in as root, no password: the Java Desktop System (GNOME) starts. Options > Session on the login screen picks CDE. The screen saver locks the screen: press Return to unlock it.
Telnet: telnet localhost 45023, root without a password. The port listens on this computer only.
The terminal holds ttya (with a login prompt) and the QEMU monitor: Ctrl-A c switches between them, Ctrl-A x quits QEMU at once.
Screen: 1280x1024 with 24-bit colour (Xorg with the VESA driver, /etc/X11/xorg.conf).
Keyboard and mouse: a PC keyboard (US layout) and a PS/2 mouse. Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.

Installed:
- Solaris 10 1/13 with the Recommended patch set of July 2026 (kernel Generic_153154-09).
- The Software Companion CD in /opt/sfw: KDE, Xfce, Window Maker, Emacs, Vim 6.3, Ruby, OCaml, teTeX, xpdf and more.
- 63 SunFreeware packages in /usr/local: GCC 3.4.6, GNU make 3.82 (make), bash 4.2, Perl 5.12.3, OpenSSH 5.9, OpenSSL, curl, wget, rsync, screen, sudo, binutils, gdb 6.8, autoconf, automake, libtool, bison, flex, mutt, lynx and more.
- Solaris's own GCC 3.4.3 and GNU make 3.82 (gmake) are in /usr/sfw/bin; gmake is also in /usr/local/bin. /usr/bin has bash 3.2, Perl 5.8.4 and Python 2.6.
/usr/local/bin, /opt/sfw/bin and /usr/ccs/bin are on everyone's PATH (/etc/profile, /etc/.login and the desktop).
Network is QEMU user mode NAT: e1000g0 has the fixed address 10.0.2.15 (the address NAT gives), gateway 10.0.2.2, DNS 10.0.2.3. Not DHCP: Solaris's DHCP rewrites /etc/inet/hosts at boot, and sendmail then waits a minute for a domain name.
CD-ROM: CD=/full/path/file.iso ./run.sh puts a CD on the IDE secondary master. The volume manager mounts it on /cdrom.
Turned off so that Solaris boots faster and then idles: the Java Web Console, WBEM, Oracle Configuration Manager, service tag registration, the SNMP and DMI agents and the PPD cache update. svcadm enable NAME turns one on again (svcs -a lists them).
Run init 5 as root: Solaris powers off and QEMU exits.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-x86_64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-x86_64 --version names the commit.
