NCR UNIX SVR4 MP-RAS 3.02.05 (NCR/Teradata, 2009: UNIX System V Release 4.0 for Intel servers) on QEMU's PC (Pentium III, 256 MB, i440FX with a PIIX4 IDE controller, IDE disk, VGA (Bochs VBE), PS/2 mouse, Intel e1000 Ethernet)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The boot menu waits 10 seconds, then MP-RAS boots to the graphical login. Log in as root, password root.
CPUs: one. ./run.sh -smp 4 (run.cmd -smp 4) starts it with four: MP-RAS finds them by itself. pinfo lists them, offline N and online N switch one off and on.
X: X.org 6.8.2, 1024x768 with 24-bit colour, Motif window manager (mwm). Hold the right mouse button on the background for the menu: terminal, Archaic, SimCity, tools; Log out ends it. /.xsession and /.mwmrc set this up.
UnixWare desktop: useradd -m NAME, passwd NAME, /usr/X/adm/dtadduser -m NAME, then log in as NAME.
The disk is a new install of 2026 from the MP-RAS 3.02.05 Core CD (August 2009):
- 104 NCR packages: all of the CD that can go together, such as Motif and X11R5 with their development files, the UnixWare desktop, STREAMware TCP 6.2, NFS, PPP, VxFS, the volume manager, NCR's C/C++ Development Toolkit 3.03 (cc, make, lint, sdb, gdb 4 with mxgdb, in /usr/ccs/bin), perl 5.003, a web server, and dosfs from the Maintenance CD (Edition 13, 2003).
- GNU software in /usr/local, built on MP-RAS: gcc 2.95.3 (C and C++), make, bash, coreutils, tar, sed, grep, gawk, findutils, diffutils, patch, bison, m4, autoconf, texinfo, less, nano, screen, wget, gzip, bzip2, indent, sharutils, ncurses, readline, termcap, zlib, libpng. man gcc and others work.
- Archaic 0.15, a web browser. It needs WRP, https://github.com/tenox7/wrp, on this computer: start wrp, and Archaic finds it at 192.168.1.10:8080. In Archaic, https://github.com/tenox7/archaic.
- SimCity for X11, from https://github.com/tenox7/micropolis-legacy.
Not on the disk: rfs (the kernel can't hold it together with ppp), OMdriver (breaks the SCSI driver), xpm (needs a Micro Channel bus), secure (needs MP-RAS 3.03), sat, csp, mls and mlsxwin (they change the system to B1 security).
Changed for QEMU:
- The kernel never halted the CPU: its idle loop spun, and used a whole host core. Four bytes in idle_loop are now hlt and three nops (85 db 75 55 became f4 90 90 90), in /etc/conf/pack.d/gendisp/Driver.o, so a rebuilt kernel has them too. An idle VM uses about 2% of a host core.
- The kernel has the VxFS driver of the base system. The one of the vxfs package (Driver.o.adv in /etc/conf/pack.d/vxfs) fails some writes of 46 KB and more with "not enough memory".
- The UPS driver and service are off. BDEV_RESERVE, CDEV_RESERVE and FMOD_RESERVE are higher, for the many drivers.
- /usr/lib/libOlit.so.1: three bytes. With an X server that has key code 255, a loop over the key codes never ended, and the UnixWare desktop crashed. libOlit.so.1.orig is the old one.
- /etc/X11/xdm: Xsession lets X11R5 programs of this machine in (xhost +local:), GiveConsole makes a missing ~/.Xauthority, without which xdm ended a user's first session; the time zone for the login clock.
- /opt/vmf/bin/vmf_mount (VM&F, a second copy of the system on another disk): it mounted VxFS with nolog, which the VxFS driver of the base system does not take. Now it does not use nolog. vmf_mount.orig is the old one.
- The terminal type xterm: F1 to F4 are what xterm sends, so they work in sysadm and the other menu tools.
- /etc/default/login: the CONSOLE line is off, so root can log in on the serial port and over telnet.
- /etc/X11/xorg.conf: 1024x768, 24-bit. /etc/profile: /usr/local/bin and the X11 programs are in PATH.
The installer of MP-RAS takes only NCR and Teradata servers. For a new install in QEMU, make /usr/sbin/machinetype print 3520 for -C and -M in the shell that the installer opens, then press Ctrl-D. The disk must be 8 GB or more.
Serial port: this terminal. Press Enter for a login prompt. Ctrl-A C switches to the QEMU monitor and back.
In a terminal # is the erase key and @ kills the line, as in old UNIX: stty erase '^H' kill '^U' changes that.
Network: an Intel e1000 PCI card, QEMU user mode NAT. MP-RAS keeps its address 192.168.1.115 (host name mpras); this computer is 192.168.1.10, the gateway and DNS server are 192.168.1.1. telnet localhost 25323 reaches MP-RAS; the port listens on this computer only. tcpconfig in MP-RAS changes the address.
Floppy: QEMU monitor (Ctrl-A C), change floppy0 disk.img; in MP-RAS mount -F dosfs /dev/dsk/f03ht /mnt. CD: add -cdrom image.iso to run.sh, mount -F cdfs -o ro /dev/cdrom/cdrom1 /cdrom.
Mouse: PS/2. QEMU grabs it when you click in the window; Ctrl-Alt-G lets it go.
The clock is the host's local time. The time zone is US Eastern: change it in /etc/TIMEZONE.
Shut down as root with cd /; shutdown -y -g0 -i0. Quit QEMU when the screen says "The system is down. Reboot the system now."
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit. LEMU changed for this kit: the local APIC takes a byte write to its EOI register, and gives the right byte to a byte read, which MP-RAS needs to start more than one CPU; dma-busy, a disk that shows BSY during DMA; the e1000 ignores the data bits when the guest writes its EEPROM register.
