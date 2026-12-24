QNX 2.21 (Quantum Software Systems) with QNX Windows 2.3.5 at 2048x1536, on QEMU's PC (486, 16 MB, IBM 8514/A, IDE disk, WD8003EB Ethernet, Microsoft serial mouse)

There is no kit: run.sh is an example, for a disk with QNX 2.21 (protected mode) of 978 cylinders, 4 heads and 32 sectors.

QNX 2 notes
- A text file ends its lines with RS (0x1e). The parent directory is ^, not "..".
- The system boots with /config/sys.init.0. With sysup without +p there are no passwords: at Login: type / for the root directory, or the name of a folder in /user.
- os.2.21 has its idle task, tid 4, on "jmp $". TCG halts the CPU there, so the idle VM uses about 1% of a host core.
- date and ls show the year 2026 as 126.
- tools/qnx2fs.py reads and writes QNX 2 disks and floppies on the host: ls, extract, put, rm, check.

QNX Windows
- The server is /windows/drivers/qw.*, one for each card. qw.8514 drives the IBM 8514/A at 640x480 or 1024x768 in 16 or 256 colours.
- QEMU's ibm8514 device has a 2048x2048 drawing map and shows any size that fits. tools/patch8514.py makes a driver for another size, up to 2048x1984: patch8514.py qw.8514 qw.2048x1536 2048x1536. It changes the mode table, the scissors and a line limit at pixel 1500. It knows one qw.8514, of 70949 bytes (v2.11).
- The same patch, also without a size, repairs a driver bug: an image with an even width was sent as words in an 8-bit command, and half of its pixels were lost.
- Start: mdrv microsoft serial mouse +com1 &+; qw.2048x1536 g=4 &+; /windows/bin/wnd. g=2 is 16 colours.
- Do a cd 3:/ in sys.init before you start it. Without a current directory the first Shell window shows a prompt but never runs a command.
- qw.vga16 works on -vga cirrus and -vga std in 640x480.

TCP/IP
- SpiderTCP 5.1 for QNX 2.15. Its drivers are emul.8003 (WD8003EB, WD8003EP) and emul.3c507. emul.8003 reads the card's setup from the WD83C583 chip, so it does not find a jumpered WD8003E: use model=8003eb.
- The address is in /etc/netconf, the router in /etc/gateways. For QEMU's user network: 10.0.2.15, router 10.0.2.2.
- Start emul.8003, netd, routed, inetd and telnetd with &+.
- ftpd asks the passadmin task for users: without it nobody can log in. ftpd has no passive mode, so its transfers do not work through QEMU's user network.
