OpenVMS Alpha 8.4 on QEMU's AlphaServer ES40 (one 800 MHz EV68 CPU, 1 GB, Symbios SCSI disk, DE500 network, S3 Trio64 graphics)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
VMS boots by itself in about 1 minute, to the DECwindows (CDE) login at 1280x1024: log in as SYSTEM, password PASSWORD. Or telnet 127.0.0.1 18423.
Installed: HP OpenVMS Alpha V8.4 (UPDATE V12) with TCP/IP Services V5.7, DECwindows Motif V1.7, DECnet-Plus V8.4, SSL, Kerberos and CDSA, with licences.
Apps, as DCL commands in a DECterm: MOZILLA (HP Secure Web Browser 1.1-12), NETSCAPE (Navigator Gold 3.03), NEDIT and NC (NEdit 5.0), SNG, TENOXVNC (a VNC viewer), SOFTWIN (SoftWindows 1.0 with MS-DOS 6.21 and Windows 3.1: type win), NOTES (DEC Notes 2.5), and RUN SYS$SYSTEM:DECWRITE (DECwrite 3.1, samples in SYS$COMMON:[SYSHLP.EXAMPLES.DECWRITE]).
Click in the window to use the mouse. Ctrl-Alt-G lets it go.
Shut down: SHUTDOWN in a DECterm or over telnet, then answer YES. Wait for the P00>>> prompt, then close the window. REBOOT restarts VMS. To boot from P00>>>, type boot.
Network: a DEC DE500-BA card (EWA0) on QEMU user mode NAT. TCP/IP Services gets 10.0.2.15 by DHCP, the gateway 10.0.2.2 (this computer) and the DNS server 10.0.2.3. The telnet port listens on 127.0.0.1 only, so other computers can't reach it.
QEMU monitor: Ctrl-Alt-2 (back with Ctrl-Alt-1). The CD-ROM drive (DKA400) is empty: change cd0 file.iso.
The firmware is HP's SRM console V7.3-1 (fw/cl67srmrom.exe). flash.rom keeps its settings.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-alpha" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-alpha --version names the commit. Notes on the ES40 in QEMU: machines/es40/README.md there.
