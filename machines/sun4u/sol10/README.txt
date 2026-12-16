Solaris 10 on QEMU's Ultra 5 (sun4u: UltraSPARC-IIi, 1 GB, 64-bit kernel, ATI Rage Pro graphics with 8 MB, IDE disk, hme network)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The QEMU window shows the boot (Sun's OpenBoot 3.31 and its self-test, then Solaris) and, after a few minutes, the desktop login. Log in as root, no password: the Java Desktop System (GNOME) starts. Options > Session on the login screen picks CDE. The screen saver locks the screen: press Return to unlock it.
Telnet: telnet localhost 41023, root without a password. The port listens on this computer only.
The terminal holds ttya and the QEMU monitor: Ctrl-A c switches between them, Ctrl-A x quits QEMU at once. NOGRAPHIC=1 ./run.sh starts Solaris without the screen, with the console on ttya in the terminal.
Screen: 1280x1024 with 24-bit colour (the Rage Pro has 8 MB, as Sun's PGX64). Axene Office needs 256 colours: as root, m64config -depth 8, then reboot; m64config -depth 24 goes back.
Keyboard and mouse: a Sun type 5 keyboard (US layout) and a Sun mouse. Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go. The pointer does not reach the bottom 60 rows of the screen: move a window up (Alt-F7, then the arrow keys and Return) to reach buttons there.

Installed:
- Solaris 10 1/13 with the Recommended patch set of July 2026 (kernel Generic_153153-09), Entire Distribution plus OEM support.
- The Software Companion CD in /opt/sfw: KDE, KOffice, Xfce, Window Maker, Emacs, Vim, Ruby, OCaml, teTeX, xpdf and more.
- 64 SunFreeware packages in /usr/local: GCC 3.4.6, bash 4.2, Perl 5.12.3, Vim 7.3, OpenSSH 5.9, OpenSSL, curl, wget, rsync, screen, sudo, GNU make, binutils, gdb, autoconf, automake, libtool, bison, flex, mutt, lynx and more. Solaris's own GCC 3.4.3 and GNU make 3.82 (gmake) are in /usr/sfw/bin; gmake is also in /usr/local/bin.
- Oracle Solaris Studio 12.3 in /opt/solarisstudio12.3 (also /opt/SUNWspro): cc, CC, f95, dbx, dmake.
- Java 6 (java), and JDK 7u51 in /usr/jdk/jdk1.7.0_51.
- Firefox 52 ESR (/opt/sfw/bin/firefox). Solaris's own Firefox 24 (/usr/bin/firefox) and Thunderbird 10 (thunderbird) are there too.
- StarOffice 8 (soffice).
- Adobe FrameMaker 7.1 (maker). Its licence server starts at boot.
- Adobe Acrobat Reader 5 (acroread) and Adobe Photoshop 3.0.1 (photoshop).
- Axene Office 2.01: AxeneOffice, XAllWrite, XQuad, Xclamation and XMayday (256 colours only, see Screen).
- StuffIt 5.2: stuff and unstuff.
/usr/local/bin, /opt/sfw/bin, /opt/SUNWspro/bin and /usr/ccs/bin are on everyone's PATH (/etc/profile, /etc/.login and CDE).
Network is QEMU user mode NAT: hme0 has the fixed address 10.0.2.15 (the address NAT gives), gateway 10.0.2.2, DNS 10.0.2.3. Not DHCP: Solaris's DHCP rewrites /etc/inet/hosts at boot, and sendmail then waits a minute for a domain name.
CD-ROM: CD=/full/path/file.iso ./run.sh puts a CD on the IDE secondary master (c0t2d0). The volume manager mounts it on /cdrom.
Turned off so that Solaris boots faster and then idles: the Java Web Console, WBEM, Oracle Configuration Manager, service tag registration, the SNMP and DMI agents and the PPD cache update. svcadm enable NAME turns one on again (svcs -a lists them).
Run init 5 as root: Solaris powers off and QEMU exits.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-sparc64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-sparc64 --version names the commit.
