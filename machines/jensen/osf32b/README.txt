DEC OSF/1 V3.2B for DEC Alpha on QEMU's DEC 2000 Model 300 AXP (Jensen)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
OSF/1 boots by itself to the CDE login: log in as root, no password. Extra QEMU options are passed through, e.g. ./run.sh -display vnc=:1.
Installed: DEC OSF/1 V3.2 (Rev. 214), all subsets of the 3.2B CD, updated to V3.2B (Rev. 214.61) from the same CD, with the DEC C compiler, the X11/Motif worksystem, CDE (the CDE Advanced Developers' Kit 1.0 from the CD), the OSF-BASE and OSF-USR hobbyist licences and these patches: the V3.2B patch set of 1996-10-10 (328 files), the bad ping panic (OSF325-320293), rpc.pcnfsd, mountd, rpc.statd and the leap year clock fix (CLOCKV32B). /usr/patches/INSTALLED lists them; the files they replaced end in .orig.
GNU and other free software in /usr/local (sources in /usr/local/src): bash 1.14.7, make 3.75, gzip 1.2.4, bzip2 1.0.1, tar 1.14, grep 2.0, bison 1.28, termcap 1.3.1, screen 3.7.6, wget 1.5.3, zip 2.31, unzip 5.52, gnuplot 3.7.2, GNU Emacs 19.34 and gcc 2.7.2.3.
Shut down: shutdown -h now as root, wait for "halting", then close the window. Reboot: shutdown -r now.
The clock runs 28 years behind, in US Pacific time: the firmware rejects current years.
Graphics: an ATI Mach32 ISA card at 1280x1024 with 256 colours.
Console: the firmware (SRM) is on the screen, and the UNIX console on the first serial port. In the QEMU window, View (or Ctrl-Alt-3) shows the serial port.
Network: a DEC DE422 EISA card (ln0) on QEMU user mode NAT. OSF/1 has the fixed address 192.168.1.132 (du32b). QEMU answers as 192.168.1.1 (gateway and DNS), and this computer is 192.168.1.10 (qemuhost).
telnet: telnet 127.0.0.1 13223. rsh: 127.0.0.1:13714 goes to OSF/1's rshd, e.g. rsh-mcp (github.com/tenox7/rsh-mcp) with host 127.0.0.1, port 13714, user root. Both listen on 127.0.0.1 only, so other computers can't reach them.
QEMU monitor: Ctrl-Alt-2 (back with Ctrl-Alt-1). The CD-ROM (rz4, an RRD42) and the floppy (fd0: 1.44 MB or 2.88 MB images) are empty: change cd0 file.iso, change fd0 file.img.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-alpha" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-alpha --version names the commit.
