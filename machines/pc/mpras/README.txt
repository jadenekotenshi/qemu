NCR UNIX SVR4 MP-RAS 3.02.05 (NCR/Teradata, 2009: UNIX System V Release 4.0 for Intel servers) on QEMU's PC (Pentium III, 256 MB, i440FX with a PIIX4 IDE controller, IDE disk, VGA (Bochs VBE), PS/2 mouse, Intel e1000 Ethernet)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The boot menu waits 10 seconds, then MP-RAS boots to the graphical login. Log in as root, password root.
X: X.org 6.8.2, 1024x768 with 24-bit colour, twm. Hold the left mouse button on the background for the menu; Exit logs out. /.xsession starts the windows.
The disk is a new install of 2026 from the MP-RAS 3.02.05 Core CD (August 2009), with these packages from the same CD:
- scde and its patches PSCDEA to PSCDEE: the NCR C/C++ Development Toolkit 3.03 (cc, make, lint, sdb, gdb 4 with the X front end mxgdb), in /usr/ccs/bin.
- NCRxsdk: the X.org headers and libraries, in /usr/X11R6.
- mouse (PS/2), e1000, inet (STREAMware TCP 6.2), osutils, diskutil. perl 5.003 is in /usr/bin.
Not on the disk: Motif and the old X11 Release 5 clients. Their packages on the CD refuse this base version.
Changed for QEMU:
- The kernel never halted the CPU: its idle loop spun, and used a whole host core. Four bytes in idle_loop are now hlt and three nops (85 db 75 55 became f4 90 90 90), in /etc/conf/pack.d/gendisp/Driver.o, so a rebuilt kernel has them too. An idle VM uses about 2% of a host core.
- /etc/default/login: the CONSOLE line is off, so root can log in on the serial port and over telnet.
- /etc/X11/xorg.conf: 1024x768, 24-bit. /etc/X11/xdm: the time zone for the login clock. /etc/X11/twm/system.twmrc: windows place themselves.
The installer of MP-RAS takes only NCR and Teradata servers. For a new install in QEMU, make /usr/sbin/machinetype print 3520 for -C and -M in the shell that the installer opens, then press Ctrl-D. The disk must be 8 GB or more.
Serial port: this terminal. Press Enter for a login prompt. Ctrl-A C switches to the QEMU monitor and back.
In a terminal # is the erase key and @ kills the line, as in old UNIX: stty erase '^H' kill '^U' changes that.
Network: an Intel e1000 PCI card, QEMU user mode NAT. MP-RAS keeps its address 192.168.1.115 (host name mpras); this computer is 192.168.1.10, the gateway and DNS server are 192.168.1.1. telnet localhost 25323 reaches MP-RAS; the port listens on this computer only. tcpconfig in MP-RAS changes the address.
Mouse: PS/2. QEMU grabs it when you click in the window; Ctrl-Alt-G lets it go.
The clock is the host's local time. The time zone is US Eastern: change it in /etc/TIMEZONE.
Shut down as root with cd /; shutdown -y -g0 -i0. Quit QEMU when the screen says "The system is down. Reboot the system now."
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit. LEMU changed for this kit: the local APIC takes a byte write to its EOI register, which MP-RAS uses; dma-busy, a disk that shows BSY during DMA; the e1000 ignores the data bits when the guest writes its EEPROM register.
