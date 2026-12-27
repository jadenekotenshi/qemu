Sequent DYNIX/ptx V4.1.3 (Sequent Computer Systems, 1996: UNIX System V Release 4 for Intel servers) on LEMU's Sequent Symmetry, a multiprocessor (4 i486 processors, 128 MB, SCSI disk and tape, Interphase Eagle Ethernet, serial console)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
The window is the console, a serial terminal. It boots to "Console Login:". Log in as root, password root. A second user is sequent, password sequent.
One login at a time: this copy has no Sequent license code. Log out on the console before you log in on the desktop or over telnet. If not, the desktop says "No ptys left" and telnet closes.
In the console window the Delete key stops a program: PTX wants DEL, not Ctrl-C. For vi and monitor type TERM=vt100; export TERM first. At the "Login:" prompt # erases, not Backspace.

Processors: run.sh starts 4. ./run.sh -smp 8 starts 8 (1 to 30). With more, calculations finish sooner, but programs start slower. Do not use more than this computer has cores.
- showprocs lists them. As root, offline 2 3 takes two out while the system runs, and online -a brings them back. If offline says "has process bound to it", try again.
- monitor shows the load of each one (q ends it). onproc ties a program to one, rqcreat and rqadmin make run queues.
- m_fork() in the C library -lpps runs one function on many processors: man 3pps m_fork.
- /usr/service/ol_diag/ol_diag tests the processors and the memory while the system runs. Of the tests of the Ethernet board, 11 and 12 fail: LEMU's card makes no collisions and no bad frames.

Desktop (Motif): Sequent shipped X programs and xdm for PTX, but no X server and no mouse driver, so the desktop needs an X server on your computer.
- macOS: install XQuartz. Linux: install Xephyr (Debian and Ubuntu: xserver-xephyr, Fedora: xorg-x11-server-Xephyr). The text looks better with the old X fonts (Debian and Ubuntu: xfonts-75dpi and xfonts-100dpi).
- Start run.sh, wait for "Console Login:", then run ./desktop.sh. SIZE=1600x1100 ./desktop.sh makes it bigger. It has 256 colors, because SimCity starts only with 256 or 2; DEPTH=24 ./desktop.sh has more.
- Any mouse button on the background opens the menu: terminal, Emacs, Archaic, Mosaic, tools, games, SimCity, Motif demos. Log Out in the menu, then OK, ends the session.
- PTX connects back to the X server at your computer's own network address, so the computer must be on a network, and its firewall must let the X server listen.
- Windows: not tested. An X server with XDMCP, such as VcXsrv, can do it: vcxsrv.exe :1 -screen 0 1152x900 -listen tcp -port 23413 -query 127.0.0.1

The disk is a new install of 2026 from Sequent's tapes:
- DYNIX/ptx V4.1.3 with the C compiler, ptx/LAN V4.1.1, ptx/TCP/IP V4.2.0, ptx/WINDOWS V4.0.3 (X11R5, Motif 1.2, xdm), ptx/WINDOWS Contributed V4.0.3 (Mosaic, xfig, tgif, games), Public Software V4.1.3 (less and GNU Emacs 18.57, compiled here), Encryption V4.1.3, Online Diagnostics V1.4.0 (/usr/service/ol_diag/ol_diag), file system patch V2.0.0.
- PTX has two kernels, one for a small EISA machine and one for the Symmetry. This is the Symmetry's. The installation ran on the EISA machine (LEMU has it too: -M sequent-els), so these were set by hand after it: the kernel, the disk name wd0 (/etc/vfstab, /etc/init.d/bootflags) and the network card eg0 (/etc/net_conf/iftab, netd.inst).
- Not installed: ptx/NFS V4.0.1 and ptx/SVM V1.2.6 (their drivers are too old for this kernel), ptx/RPC V1.0.0 and ptx/CDFS V1.1.2 (older than what the base system has).
Added in 2026, compiled on this system:
- In /usr/local/bin: gcc 2.95.3 (C), gmake 3.79.1, bash 2.05b, gtar 1.13, gzip 1.2.4. "man gcc" and the others work. The sources are on https://ftp.gnu.org/gnu/; the changes to gcc are in gcc-2.95.3-ptx4.diff.
- Archaic 0.15, a web browser (https://github.com/tenox7/archaic). It shows today's web through WRP (https://github.com/tenox7/wrp): start WRP on this computer, port 8080. For another address change WRP= in .xsession.
- SimCity: Micropolis, DUX Multi Player SimCity 4.0 for X11 (https://github.com/tenox7/micropolis-legacy), in /usr/SimCity. No sound. "simcity cities/kowloon.cty" opens a city.
Changed Sequent files:
- /usr/bin/X11/xdm: 2 bytes, so that root can log in on the desktop. The original is xdm.orig.
- /unix: linked again with the network drivers and the file system patch, in /usr/conf/uts/symmetry.smp. The original from the tape is /unix.base.
- /usr/admin.ptx/etc/base.dir: .mwmrc has a bigger menu (the original is mwmrc.orig), .xsession a blue background.
- /etc/inittab: no login on the second console port.
Nothing on the disk was changed for the emulator. The machine changes the idle loop of the kernel in memory, so that an idle processor sleeps: an idle VM uses about 2% of a host core, and not 4 cores. -M sequent-symmetry,idle-sleep=off runs the kernel as it is.

Network: QEMU user mode NAT. PTX is 10.0.2.15 (host name dynixptx); this computer is 10.0.2.2. telnet localhost 23413 reaches PTX; the port listens on this computer only. Log in as sequent there, then su: root can log in only on the console and the desktop.
Network files: /etc/hosts, /etc/net_conf/iftab, /etc/net_conf/routetab, /etc/resolv.conf.
Tape: type change t0 FILE.tap raw in the terminal where run.sh runs (the QEMU monitor). In PTX it is /dev/rmt/tm3.
In a terminal @ deletes the whole line. A line can have 256 characters at most.
The time zone is US Pacific: change it in /etc/TIMEZONE.
Shut down as root with cd /; init 0. QEMU ends when PTX has stopped.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit. The Symmetry is in hw/i386/symmetry.c, with notes in machines/sequent/SYMMETRY.md; the memory layout and the tape commands come from the MAME driver of https://github.com/ajfa/mame-dynix-ptx.
