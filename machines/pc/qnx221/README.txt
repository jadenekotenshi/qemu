QNX 2.21 (Quantum Software Systems) with QNX Windows 2.3.5 in 256 colours at up to 2048x1536, on QEMU's PC (486, 16 MB, IBM 8514/A, 64 MB IDE disk, WD8003EB Ethernet, Microsoft serial mouse)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
QNX boots by itself to QNX Windows (OPEN LOOK) at 1280x1024 in about 12 seconds, with a Shell window. There are no passwords.
Click in the QEMU window to use the mouse. Ctrl-Alt-G lets it go.
Menu: right-click the desktop. Programs has the File Manager, Shell, the QWEdit editor, the Archaic web browser, Calculator, Clock, Symbol Editor, Interface Editor, Mandelbrot, Gnuplot, Chess, Othello, Solitaire, Video Poker, Hypertext, slides and more. Click the pin to keep a menu open.
Text consoles: Exit in the menu ends QNX Windows. Press Enter. At Login: type / for the superuser, or guest. win starts QNX Windows again.
Screen size: 1280x1024 at the start. For another size: Exit in the menu, press Enter, log in as /, then type win and the size, such as win 2048x1536. Sizes: 1024x768 1280x1024 1600x1200 1920x1080 1920x1200 2048x1536. To keep a size, put it in the last line (win) of /config/sys.init and /config/sys.init.0.
Web: run WRP (https://github.com/tenox7/wrp) on this computer; it listens on port 8080. Then start Web Browser Archaic in the Programs menu, or type archaic HOST:PORT in a Shell window for a WRP somewhere else. Ctrl-Q quits. Its source is at https://github.com/tenox7/archaic (sh mkqnx2 builds it on QNX).
QNX in short: ^ is the parent directory, files is ls (files +v: ls -l), tsk is ps, slay NAME kills, query 3 is df, locate is grep, COMMAND ? shows its help. cc hello.c makes the program hello.
/free2 has text games, music, demos and QNX Windows C samples from the QNX 2 user library (/usr/free2 of ftp.qnx.com).
Network: SpiderTCP 5.1 on a Western Digital WD8003EB ISA card. QEMU user mode NAT: QNX is 10.0.2.15, this computer is 10.0.2.2. telnet localhost 22123 logs in (type / at Login:); the port listens on this computer only. FTP transfers do not work through NAT: ftpd has no passive mode.
Floppies: type change fd0 FILE.img raw in the QEMU monitor (the terminal that started run.sh). QNX 2 has its own file system: https://github.com/tenox7/lemu has machines/pc/qnx221/tools/qnx2fs.py, which reads and writes it on the host (Python 3). In QNX: files 1:/
There is no shutdown command: close your programs, wait a few seconds, then quit QEMU.
An idle VM uses about 1% of a host core.
macOS: if the binary is blocked, run xattr -cr . in this folder.

QNX 2 notes
- The disk comes from a QNX 2.21 hard disk with the C86 compiler, plus the QNX Windows distribution and the C86 dyna libraries. It has 978 cylinders, 4 heads and 32 sectors.
- A text file ends its lines with RS (0x1e). The parent directory is ^, not "..". The shell has no single quotes: use double quotes.
- The system boots with /config/sys.init.0. With sysup without +p there are no passwords: at Login: type / for the root directory, or the name of a folder in /user.
- os.2.21 has its idle task, tid 4, on "jmp $". TCG halts the CPU there, so the idle VM uses about 1% of a host core.
- The login banner shows the year 2026 as 126. date and files show 26.

QNX Windows
- The server is /windows/drivers/qw.*, one for each card. qw.8514 drives the IBM 8514/A at 640x480 or 1024x768 in 16 or 256 colours.
- QEMU's ibm8514 device has a 2048x2048 drawing map and shows any size that fits. tools/patch8514.py (in the LEMU source) makes a driver for another size, up to 2048x1984: patch8514.py qw.8514 qw.2048x1536 2048x1536. It changes the mode table, the scissors and a line limit at pixel 1500. It knows one qw.8514, of 70949 bytes (v2.11).
- The same patch, also without a size, repairs a driver bug: an image with an even width was sent as words in an 8-bit command, and half of its pixels were lost.
- Start: mdrv microsoft serial mouse +com1 &+; qw.1280x1024 g=4 &+; /windows/bin/wnd. g=2 is 16 colours.
- Do a cd 3:/ in sys.init before you start it. Without a current directory the first Shell window shows a prompt but never runs a command.
- The Programs menu is /windows/apps/Olwm/olwm.list: a name on one line, its command on the next. A program that opens its terminal ($tty0) for reading takes the keyboard from QNX Windows when the menu starts it.
- qw.vga16 works on -vga cirrus and -vga std in 640x480.

TCP/IP
- SpiderTCP 5.1 for QNX 2.15. Its drivers are emul.8003 (WD8003EB, WD8003EP) and emul.3c507. emul.8003 reads the card's setup from the WD83C583 chip, so it does not find a jumpered WD8003E: use model=8003eb.
- The address is in /etc/netconf, the router in /etc/gateways. For QEMU's user network: 10.0.2.15, router 10.0.2.2.
- Start emul.8003, netd, routed, inetd and telnetd with &+.
- ftpd asks the passadmin task for users: without it nobody can log in. ftpd has no passive mode, so its transfers do not work through QEMU's user network.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit. LEMU added for QNX: the IBM 8514/A, the WD8003EB, and the idle halt on a jump to itself.
