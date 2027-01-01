QNX 1.2 (Quantum Software Systems, 1984) with its C compiler, on QEMU's ISA PC, made to look like an IBM PC XT 5160 (640 KB, CGA, IBM/Xebec 10 MB fixed disk)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
QNX boots from the hard disk in a few seconds and asks for the date: day month year hour minute am or pm. The XT has no clock. QNX 1.2 knows the years 80 to 95: give a year with the same calendar, 93 for 2027. Example: 1 jan 93 3 30 pm. Enter alone skips it.
At Login: type / for the superuser. There are no passwords.
COM1: telnet localhost 10112 gives a second login. It starts after the date. The port listens on this computer only.
QNX 1 in short: ^ is the parent directory, files or ls lists files, cat shows a file, task shows the tasks, query 3 the free space, ed FILE is the editor, COMMAND ? shows the help of a command. 3:/ is the hard disk, 1:/ and 2:/ are the floppies. A text file ends its lines with RS (0x1e).
C: cc hello compiles hello.c and makes the program hello. The name has no .c. The samples are in /user/quantum: hanoi.c, life.c, clock.c, prtsc.c. Try: cd /user/quantum, then hanoi 5.
The disk has 10 MB (306 cylinders, 4 heads, 17 sectors, Xebec type 0). About 9 MB is free.
Floppies: type change fd0 FILE.img raw in the QEMU monitor (the terminal that started run.sh). FILE.img is a 360 KB image. In QNX: files 1:/
To stop, close your programs, wait a few seconds, then quit QEMU. There is no shutdown command.
The clock at the top right is a QNX program that never sleeps, so an idle VM uses about half of a host core. Its source is /user/quantum/clock.c.
The disk is the one that Mihai Gaitos made for a real XT, with the kernel on the hard disk: https://hawk.ro. Added here: two lines in /config/sys.init for the login on COM1.
The XT parts come from LEMU: the xt-hdc device (the IBM/Xebec fixed disk adapter at 0x320, IRQ 5, DMA 3; fw/ is IBM's BIOS 62X0822 for it), isa-pcspk.xt-switches (the XT's system board switches at port 0x62), isa-vga.cga-crtc (keeps 80x25 text when software programs the CGA's 6845), isa-fdc.fixed-rate (the XT floppy adapter has no data rate register) and isa-serial.thre-kick (COM1 as an INS8250: QNX 1.2 hangs at the start without it).
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit.
