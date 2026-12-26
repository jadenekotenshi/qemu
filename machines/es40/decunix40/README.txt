Digital UNIX V4.0G for DEC Alpha on QEMU's AlphaServer ES40 (one 800 MHz EV68 CPU, 1 GB, Symbios SCSI disk, DE500 network, S3 Trio64 graphics)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
Digital UNIX boots by itself in about 1 minute, to a graphical login at 1280x1024: log in as root, no password. The DECwindows desktop starts with a DECterm. Or telnet, see below.
Installed: Digital UNIX V4.0G (Rev. 1530, later named Tru64 UNIX) with the DEC C compiler, the CDE desktop, the Advanced File System utilities, Performance Manager, Visual Threads and Advanced Server for UNIX, all with licences.
Apps: FrameMaker (maker), CorelDRAW 3.5 (CORELHOME=/usr/corel3.5/corel; export CORELHOME; $CORELHOME/osf1_alpha/coreldraw), Netscape 4.76 (netscape). In /usr/local/bin: NEdit (nedit), TenoxVNC (tenoxvnc), SNG (sng), xosview, top, bash and gmake.
Click in the window to use the mouse. Ctrl-Alt-G lets it go.
Shut down: shutdown -h now as root, wait for the P00>>> prompt, then close the window. Reboot: shutdown -r now. To boot from P00>>>, type boot.
Network: a DEC DE500-BA card (tu0) on QEMU user mode NAT. Digital UNIX has the fixed address 192.168.1.218 (du40). QEMU answers as 192.168.1.1 (gateway and DNS), and this computer is 192.168.1.10.
telnet: telnet 127.0.0.1 14023. rsh: 127.0.0.1:14014 goes to the guest's rshd, e.g. rsh-mcp (github.com/tenox7/rsh-mcp) with host 127.0.0.1, port 14014, user root. Both listen on 127.0.0.1 only, so other computers can't reach them.
QEMU monitor: Ctrl-Alt-2 (back with Ctrl-Alt-1). The CD-ROM drive is empty: change cd0 file.iso.
The firmware is HP's SRM console V7.3-1 (fw/cl67srmrom.exe). flash.rom keeps its settings.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-alpha" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-alpha --version names the commit. Notes on the ES40 in QEMU: machines/es40/README.md there.
