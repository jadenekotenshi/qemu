OS/2 for PowerPC Beta 1 (OS24PPC, build of 1994-12-15) on LEMU's IBM 40P (PReP)

Run ./run.sh (macOS 26+ arm64, Linux x86_64/aarch64 with glibc 2.34+, X11/XWayland
and nc) or run.cmd (Windows 10+ x64). Put fw/P12H0456.IMG (the "PPS" firmware, same
as the os2 kit), nvram.bin and os2-ppc-b1-cd1-os.iso in this folder first.

Two scripts are available:

- ./install.sh (once, or install.cmd on Windows): installs the OS from the CD
  into a new empty hd0.img (540 MiB) and makes cd-nb.iso, a copy of the CD with
  its boot block zeroed. The "OS/2 for the PowerPC Beta Release CD-ROM Blast
  Utility" asks on the SCREEN (keyboard): "Press <Enter> to continue", then
  "Do you want to run fdisk and format (Y or N)?" and a WARNING - answer y
  then Enter to both (the prompts are line-based; a lone keypress is not
  enough). The scripts watch COM1 for you: every kernel db> prompt (the beta's
  vm_map.c wiring assertion, benign) gets a c - see install.md. When the
  screen says "Install complete, Please turn computer off.", quit QEMU; the
  install script checks the disk and tells you when something went wrong.

- ./run.sh: boots the installed OS/2 from hd0.img all the way to the Workplace
  Shell desktop. It attaches cd-nb.iso, because the installed config lists the
  CD too (devices/scsi03) but the firmware boots a bootable CD before the HD.
  After the POST, the "PowerPC" logo remains displayed and seems to be frozen.
  Unlike the beta 2, there is no OS/2 logo during the boot. The source of truth
  is logs/com1.log, which contains the debug output. It takes a minute or two
  before the Workplace Shell is displayed.

The bootloader prints "Press ENTER for manual boot" on COM1 and then auto-boots
after a short countdown; the scripts do not touch it (an early Enter would
enter the bootloader's interactive mode and stall the boot). They only watch
COM1 for the beta kernel's db> debugger prompts and send c (the PowerShell
helper on Windows, a nc loop on macOS and Linux). The COM1 log of the running
VM is always logs/com1.log (tail -f logs/com1.log to watch it; if the screen
does not change, check this log first).

The CD's BOOT.CFG names the disk devices/scsi06 and the CD devices/scsi03, so
the VM always puts hd0.img on scsi-id 6 and the CD on scsi-id 3 - no config
editing needed. The VM needs a 601 CPU: with the default 604 the firmware's
page tables leave the LSI SCSI I/O BAR (PCI port 0x20000000, CPU 0xA0000000)
unmapped and it page-faults. The S3 video is emulated as a Vision864 with 2 MB,
like the real 40p adapters (FRU 8185291).

Extra QEMU options are passed through, e.g. ./run.sh -display vnc=:1. The QEMU
monitor is in the terminal. macOS: if the binary is blocked, run xattr -cr . in
this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-ppc" -mcp-bridge (on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-ppc --version names the commit.

KNOWN ISSUES

This beta is closer to an alpha than a beta - IBM's own README on the CD
(OS24PPC/README, Dec 1994) calls the code "early in the development cycle"
and is essentially a catalogue of hangs: applications launched and quit
several times "will cause the system to hang", closing apps from the Task
List "might cause your system to hang", copying program objects "may hang
the system", too many active threads makes it hang, hung DOS sessions are
a documented normal occurrence... The system hangs readily, in many
places, for its own reasons. None of the hangs below are problems of the
emulator; they are defects of the 1994 binaries and they will not be fixed
here. During the BOOT, the black wait cursor (the big hourglass block)
is the quickest tell: when it stays forever instead of turning into the
normal mouse pointer, the boot is dead - reboot. (This tell is for the
boot only; a DOS session that hangs is announced differently - see
below.)

1. Startup freeze: about one boot in two never reaches the desktop (see
notes.md; a completion interrupt of the beta's SCSI interrupt path parks
mid-handler and a Workplace Shell page-in never completes). Quit QEMU and
boot again.

2. DOS Full Screen sessions: the beta's own README documents hung DOS full
screen sessions (their tell: a blue screen with a yellow line). Empirically
on this kit: after the desktop appears, WAIT ONE OR TWO MINUTES before
opening a DOS Full Screen session - launching one immediately after boot
almost always stalls or freezes the switch (again IBM's bug: a lost wakeup
in the session-switch chain, see notes.md). If the switch does freeze, quit
and reboot; sometimes the system unstalls by itself after a few minutes.
