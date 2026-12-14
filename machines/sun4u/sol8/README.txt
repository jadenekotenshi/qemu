Solaris 8 on QEMU's Ultra 5 (sun4u: UltraSPARC-IIi, 1 GB, 64-bit kernel, ATI Rage Pro graphics, IDE disk, hme network)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The QEMU window shows the boot (Sun's OpenBoot 3.31 and its self-test, then Solaris) and, after a minute or two, the CDE login. Log in as root, no password.
Telnet: telnet localhost 40823, root without a password. The port listens on this computer only.
The terminal holds ttya and the QEMU monitor: Ctrl-A c switches between them, Ctrl-A x quits QEMU at once. NOGRAPHIC=1 ./run.sh starts Solaris without the screen, with the console on ttya in the terminal.
Screen: 1280x1024 with 256 colours (the Rage Pro has 4 MB). Programs that load their own colours (FrameMaker, Firefox, Photoshop) make the other windows show wrong colours while they have the focus.
Keyboard and mouse: a Sun type 5 keyboard (US layout) and a Sun mouse. Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go. A window taller than the screen goes under the CDE front panel: Alt-F7, then the arrow keys and Return, moves it.

Installed:
- Solaris 8 2/04 with the Recommended patch cluster (kernel Generic_117350-51).
- The Software Companion CD in /opt/sfw: GNU tools, GCC 2.95.3, Python, Samba, KDE 3, GNOME 1.4, GIMP and more.
- 74 SunFreeware packages in /usr/local: GCC 3.4.6, bash 4.2, Perl 5.12.3, Vim 7.3, OpenSSH 5.9, OpenSSL, curl, wget, rsync, screen, sudo, GNU make, binutils, gdb, autoconf, automake, libtool, bison, flex, mutt, lynx and more.
- Sun Studio 11 in /opt/SUNWspro: cc, CC, f95, dbx, dmake and the sunstudio IDE.
- Java 6 (java), JDK 5 in /usr/jdk/jdk1.5.0_22, and J2SE 1.3.1 in /usr/j2se.
- The Supplement CD: OpenGL 1.3, Java 3D 1.3.1, SunForum 3.1, the XML libraries and cdrw.
- Firefox 2 (firefox) and Thunderbird 2 (thunderbird).
- StarOffice 7 (soffice).
- Adobe FrameMaker 7.1 (maker). Its licence server starts at boot.
- Adobe Acrobat Reader 5 (acroread) and Adobe Photoshop 3.0.1 (photoshop).
- Apple's Macintosh Application Environment 3.0.4 (mae): System 7.5 in a window. Its first start asks you to accept the licence. Special > Shut Down quits it.
- Axene Office 2.01: AxeneOffice, XAllWrite, XQuad, Xclamation and XMayday.
- StuffIt 5.2: stuff and unstuff.
- Insignia RealPC (RealPC): a PC in a window. Its licence server starts at boot.
/usr/local/bin, /opt/sfw/bin, /opt/SUNWspro/bin and /usr/ccs/bin are on everyone's PATH (/etc/profile, /etc/.login and CDE).
Network is QEMU user mode NAT: hme0 gets 10.0.2.15 by DHCP, gateway 10.0.2.2, DNS 10.0.2.3.
CD-ROM: CD=/full/path/file.iso ./run.sh puts a CD on the IDE secondary master (c0t2d0). The volume manager mounts it on /cdrom.
Run init 5 as root: Solaris powers off and QEMU exits.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-sparc64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-sparc64 --version names the commit.
