IRIX 6.5.22 on LEMU's SGI Indy (IP24: R5000 at 180 MHz, 256 MB, Newport 24-bit graphics at 1280x1024, SCSI disk and CD-ROM, Ethernet, HAL2 sound)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
Boot: it starts by itself. The login window comes up in less than a minute.
Log in as root: type root and press Return, or double-click the root icon. No account has a password.
Desktop: IRIX Interactive Desktop (4Dwm). The Toolchest at the top left holds the menus, winterm is a shell.

On the disk (Find in the Toolchest shows most of it as icons: Adobe, Applications, Demos, Freeware, MediaTools...):
  SGI's compilers     MIPSpro 7.4.4m: cc, CC, f77 and f90, with the X11, Motif 1.2 and 2.1, OpenGL, Inventor and digital media headers
  GNU compilers       gcc 4.6.4 (C, C++, Fortran, Objective-C), binutils 2.23, make 4.2.1 and coreutils in /opt/nekomimiware/bin
  SGI Freeware        about 150 packages in /usr/freeware/bin: vim, emacs, perl, python, tcl, gdb, cvs, TeX, ghostscript, GIMP, ImageMagick, xfig, povray, gnuplot, xmms, mpg123, sox, lynx, wget, rsync, ncftp, screen, zsh, mysql, cups, windowmaker, nethack, bzflag, Maelstrom, xmahjongg...
  3D                  LightWave 3D 5.6 (/usr/lightwave/Bin/LW), IRIS Showcase 3.4.3, Cosmo Player 2.1.6, OpenGL Performer 3.0.2
  Pictures and video  Adobe Photoshop 3.0.1, Illustrator 5.5, Premiere 4.2 and Acrobat Reader 4 (/usr/adobe), SGI's Media Tools
  Office and web      OpenOffice.org 1.0.3 (/usr/OpenOffice/program), Mozilla 1.0.2, Netscape 4.8, SlickEdit, NEdit
  Windows 95          SoftWindows 95 5.0: type SoftWindows95 in a shell
  Demos and games     Find > Demos in the Toolchest, and /usr/demos (General_Demos, IndiZone, Performer); Doom is one of them
  Manuals             man, and IRIS InSight in the Toolchest (Help > Online Books)
Photoshop, Illustrator and OpenOffice ask for their licence or a short setup on the first start.
The GNU compilers and the freeware come after IRIX's own folders in PATH. Services of the freeware (cups, mysql...) are installed but off: chkconfig lists them.

3D on your graphics card (macOS and Linux): programs that use OpenGL or IRIS GL draw with this computer's OpenGL. sgigl PROGRAM runs one program with SGI's own library on the emulated graphics, HOSTGL=off ./run.sh all of them, and so does everything on Windows or without OpenGL on this computer.

CPU: CPU=R4400SC ./run.sh gives the 150 MHz R4400. It can't run MIPS IV programs, such as the GNU compilers here.
Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
CD: CD=file.iso ./run.sh (Windows: set CDISO=file.iso, then run.cmd) puts a CD in the drive, and IRIX mounts it on /CDROM. Later, eject in a shell opens the tray, and change scsi0-cd4 file.iso raw in the QEMU monitor puts in another CD.
No window: NOGRAPHIC=1 ./run.sh gives the console in the terminal. At the PROM's menu, type 1. Ctrl-A C switches to the QEMU monitor.
Network is QEMU user mode NAT: IRIX asks DHCP and gets 192.168.0.15, the gateway is 192.168.0.1, DNS is 192.168.0.3. telnet localhost 45365 reaches IRIX, and so do rsh and rcp as root on port 45366. Both ports listen on this computer only, but root has no password: any user of this computer can log in.
Shut down with System > Shut Down System in the Toolchest, or in a shell: shutdown -y -g0 -i0 -p. system_powerdown in the QEMU monitor presses the Indy's power button. QEMU ends when IRIX is down. Do not close the window while IRIX runs.
irix65.qcow2 is the disk (8 GB, 3.3 GB free). nvram.bin keeps the PROM's settings, the Ethernet address and the clock. ip24prom.bin is SGI's PROM.
Not there yet: the video input and camera, ISDN and the parallel port.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-mips64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
The Indy's device models are C ports of those in IRIS by Dominik Behr (https://github.com/techomancer/iris, BSD 3-clause license, bin/LICENSE-IRIS.txt). The OpenGL library in IRIX is iris-guest-tools (https://github.com/atomchild411/iris-guest-tools, BSD 3-clause license, bin/LICENSE-iris-guest-tools.txt) with changes.
QEMU source: https://github.com/tenox7/lemu (GPLv2, see bin/COPYING). qemu-system-mips64 --version names the commit. Notes: machines/indy/README.md and machines/indy/hostgl/README.md.
