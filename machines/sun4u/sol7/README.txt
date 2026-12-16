Solaris 7 on QEMU's Ultra 5 (sun4u: UltraSPARC-IIi, 1 GB, 64-bit kernel, ATI Rage Pro graphics, IDE disk, hme network)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The QEMU window shows the boot (Sun's OpenBoot 3.31 and its self-test, then Solaris) and, after a minute or two, the CDE login. Log in as root, no password.
Telnet: telnet localhost 40723, root without a password. The port listens on this computer only.
The terminal holds ttya and the QEMU monitor: Ctrl-A c switches between them, Ctrl-A x quits QEMU at once. NOGRAPHIC=1 ./run.sh starts Solaris without the screen, with the console on ttya in the terminal.
Screen: 1280x1024 with 256 colours (the Rage Pro has 4 MB). Programs that load their own colours (FrameMaker, Photoshop) make the other windows show wrong colours while they have the focus.
Keyboard and mouse: a Sun type 5 keyboard (US layout) and a Sun mouse. Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go. A window taller than the screen goes under the CDE front panel: Alt-F7, then the arrow keys and Return, moves it.

Installed:
- Solaris 7 11/99 with the Recommended patch cluster (kernel Generic_106541-44).
- 70 SunFreeware packages in /usr/local: GCC 3.4.6, bash 4.1, Perl 5.12.3, Vim 7.3, OpenSSH 5.6, OpenSSL, curl, wget, rsync, screen, sudo, zsh, GNU make, binutils, gdb, autoconf, automake, libtool, bison, flex, mutt, lynx and more.
- /dev/random and /dev/urandom from ANDIrand 0.7 (Andreas Maier), which OpenSSL and OpenSSH need: Solaris 7 has none.
- Java 2 SDK 1.4.2 in /usr/java.
- The Supplement CD: OpenGL, Java 3D, SunForum, PC file viewer, ShowMe TV and SunVTS.
- StarOffice 5.2 (soffice).
- Adobe FrameMaker 7.1 (maker). Its licence server starts at boot.
- Adobe Acrobat Reader 5 (acroread) and Adobe Photoshop 3.0.1 (photoshop).
- Apple's Macintosh Application Environment 3.0.4 (mae): System 7.5 in a window. Special > Shut Down quits it.
- Insignia RealPC (RealPC): a PC in a window. Its licence server starts at boot.
- Axene Office 2.01: AxeneOffice, XAllWrite, XQuad, Xclamation and XMayday.
- StuffIt 5.2: stuff and unstuff.
- Also on the disk, but they do not start on Solaris 7: Internet Explorer 5 (iexplorer) and the SimCity 2.17 demo (simcity).
/usr/local/bin and /usr/ccs/bin are on everyone's PATH (/etc/profile, /etc/.login and CDE).
Network is QEMU user mode NAT: hme0 gets 10.0.2.15 by DHCP, gateway 10.0.2.2, DNS 10.0.2.3.
CD-ROM: CD=/full/path/file.iso ./run.sh puts a CD on the IDE secondary master (c0t2d0). The volume manager mounts it on /cdrom.
Run init 5 as root: Solaris powers off and QEMU exits.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-sparc64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-sparc64 --version names the commit.
