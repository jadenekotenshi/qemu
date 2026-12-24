IRIX 5.3 on LEMU's SGI Indy (IP24: R4400 at 150 MHz, 256 MB, Newport 24-bit graphics at 1280x1024, SCSI disk and CD-ROM, Ethernet, HAL2 sound)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
Boot: it starts by itself. The login window comes up in less than a minute.
Log in as root: type root and press Return, or double-click the root icon. No account has a password.
Desktop: Indigo Magic (4Dwm). Double-click Console for a shell. The Toolchest at the top left holds the menus.

3D software of 1991-1994, in the Toolchest (Alias, Softimage and Wavefront menus):
  Alias > 3.1.1            Alias 3.1.1 tape: Animator 2.0, Designer 2.0, Power Animator 3.1.1 and Studio 3.1.1
  Alias > 3.2              Alias 3.2 (October 1992)
  Alias > 4.1              Alias 4.1, Eclipse 1.0.2 (October 1993)
  Alias > 5.0.1            Alias 5.0.1, Eclipse 1.1, StudioPaint 1.0.1 (March 1994)
  Alias > 5.1              Alias 5.1 MR, StudioPaint 1.1 (July 1994)
  Alias > 5.1.1            Alias 5.1.1, StudioPaint 1.1 (September 1994)
  Alias > Full Color 3.2.6 Alias Full Color Publisher (Prepress) 3.2.6
  Softimage > 2.61, 2.62, 2.66   Softimage Creative Environment 2.61, 2.62 and 2.66, with sample scenes
  Wavefront > TAV 3.0.1    Wavefront TAV 3.0.1 (Director, Model, PreView, Image, Composer...)
Alias, the Softimage versions, Full Color Publisher and TAV were made for IRIX 4. They run on IRIX 5.3.
They are licensed: the keys are installed, and the menus have the License Generators that made them.
The keys of Alias 4.1 to 5.1.1 fit the system number 1776201150 (/etc/sysinfo -s), which comes from the Ethernet address 08:00:69:de:ad:be in nvram.bin: keep nvram.bin.
Alias asks to continue with the 4Dwm X resources it does not like: answer yes. On the first start it asks to create a user_data folder: answer yes.
Softimage samples: Get > Scene, double-click .. and open SI_animation_demos (Bike, Walker, kang, City...) or SI_dynamic_demos (MerryGoRound, Windmill...).
Wavefront > TAV 3.0.1 > Stop TAV ends a TAV that hangs.

Also on the disk: IRIX 5.3 with the development tools (C 3.19, GL, X11 and Motif headers and libraries, 4Dgifts), IRIS Showcase 3.3, IRIS Explorer 2.2.2, Inventor 2.0.1 (run time), IRIS InSight, Netscape 4.08 (/usr/netscape), Corel 3.5 (/usr/corel3.5), SimCity (/usr/SimCity) and the tgcware GNU tools in /usr/tgcware/bin (gcc 4.5.3, binutils 2.22, make 3.82, bash 4.0, perl 5.8.8, vim 7.2, nano, less, screen, mc, curl 7.38, wget 1.12, rsync 3.0.6, openssl 1.0.0r, tar, gzip, bzip2, zip, unzip), XEmacs 19.13 and GDB 4.14 from SGI freeware.
SGI's 3D demos are in /usr/demos/bin: in a shell, cd /usr/demos/bin and then ./atlantis, ./flight, ./newton, ./ideas or ./buttonfly. Log in as demos to have them in the Toolchest (More Demos).

3D on your graphics card (macOS and Linux): programs that use OpenGL or IRIX 5's IRIS GL draw with this computer's OpenGL. That is the demos, Inventor, Showcase and Explorer.
Alias, Softimage and Wavefront draw with SGI's own library on the emulated graphics, and so does everything on Windows or without OpenGL on this computer. sgigl PROGRAM runs one program that way, HOSTGL=off ./run.sh all of them. If a demo's colours are wrong after another one, run makemap in a shell.

Click in the QEMU window to grab the mouse; Ctrl-Alt-G (Ctrl-Option-G on a Mac) lets it go.
Extra QEMU options are passed through, e.g. ./run.sh -display vnc=127.0.0.1:1.
CD: CD=file.iso ./run.sh (Windows: set CDISO=file.iso, then run.cmd) puts a CD in the drive, and IRIX mounts it on /CDROM. Later, eject in a shell opens the tray, and change scsi0-cd4 file.iso raw in the QEMU monitor puts in another CD.
No window: NOGRAPHIC=1 ./run.sh gives the console in the terminal. At the PROM's menu, type 1. Ctrl-A C switches to the QEMU monitor.
Network is QEMU user mode NAT: IRIX is 192.168.0.2 (IRIS), the gateway is 192.168.0.1, DNS is 192.168.0.3. telnet localhost 45323 reaches IRIX, and so do rsh and rcp as root on port 45314. Both ports listen on this computer only, but root has no password: any user of this computer can log in.
Shut down with System > System Shutdown in the Toolchest: tick "Power off the system", then click Ok. Without the tick IRIX stops at "Okay to power off the system now", and you close the QEMU window then. In a shell: /etc/shutdown -y -g0 -i0 -p. system_powerdown in the QEMU monitor presses the Indy's power button. QEMU ends when IRIX is down. Do not close the window while IRIX runs.
irix53.qcow2 is the disk (6 GB, 0.85 GB free in /usr). nvram.bin keeps the PROM's settings, the Ethernet address and the clock. ip24prom.bin is SGI's PROM.
Not there yet: the video input and camera, ISDN and the parallel port.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-mips64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
The Indy's device models are C ports of those in IRIS by Dominik Behr (https://github.com/techomancer/iris, BSD 3-clause license, bin/LICENSE-IRIS.txt). The OpenGL library in IRIX is iris-guest-tools (https://github.com/atomchild411/iris-guest-tools, BSD 3-clause license, bin/LICENSE-iris-guest-tools.txt) with changes.
QEMU source: https://github.com/tenox7/lemu (GPLv2, see bin/COPYING). qemu-system-mips64 --version names the commit. Notes: machines/indy/README.md and machines/indy/hostgl/README.md.
