ICL DRS/NX Version 7 Level 7 Increment 8 (ICL, 1995: UNIX System V Release 4.2 for ICL i-series servers) on QEMU's ISA PC (Pentium, 32 MB, IDE disk, Adaptec AHA-1542 SCSI with an empty CD drive, Tseng ET4000, PS/2 mouse, WD8003E Ethernet)

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
DRS/NX boots to the graphical login of the Desktop Manager. Log in as owner, password icl4nx: type the Login ID, press Enter, type the password, press Enter. root (password icl4nx) is not a desktop user: log in as root on the text console. Alt-SysRq-H shows the console (VT 0), Alt-SysRq-N the next VT.
The ICL boot floppies are lost. This was installed in 2026 from the ICL CD "NX V7L7 for i-series Servers" (publication 5512439, February 1995) with the UnixWare 1.0 boot floppies. icl-nxv7l7.rar (in os/unixware/inst/icl, where this kit came from) has the CD, the floppies and the install recipe.
- All packages of the CD are installed, with the Recommended Repair Packages to V7L7I8.
- The SDK too: the Optimizing C Compilation System (CCS 2.0, cc in /usr/ccs/bin), the enhanced debugger, kdb, MooLIT and X development. Its packages want a FLEXlm "SDK" licence at install time, and remove their files without one. Only the install checks it: no program checks a licence later. So the licence test was taken out of their install scripts.
- Licences: DRS/NX's licence daemon (/sbin/sysmon) found no FLEXlm licence for TCP/IP and then turned TCP off ("Network is down"). Its inittab entry (gc) is off. And the FLEXlm boot script (/etc/init.d/flexlm) stopped all later boot scripts when there was no licence: that kill -2 0 is taken out, so the default route and the rest start again.
- X: 1024x768 with 256 colours, with the ICL X server's ET4000 ("SPEEDSTAR") mode.
- The keyboard is a UK keyboard (the repair packages set it).
Network: a Western Digital WD8003E ISA card (I/O 0x280, IRQ 3, memory 0xD8000) with the ICL wd driver. QEMU user mode NAT: DRS/NX is 10.0.2.15 (host name iclnx), the default route is 10.0.2.2 and DNS 10.0.2.3. telnet localhost 27023 reaches it; the port listens on this computer only. Log in as owner, answer n to "Display Desktop", then su - (password icl4nx).
CD: the drive is empty. Type change cd0 FILE.iso in the QEMU monitor (the terminal that started run.sh), then as root mount -F cdfs -r /dev/cdrom/c1t2l0 /cdrom.
Mouse: PS/2. QEMU grabs it when you click in the window; Ctrl-Alt-G lets it go.
The clock starts at 1 June 1995 at each boot. With today's date the passwords count as expired (password aging).
Notices at boot that are expected: no 8-port async board, RFS not configured, NIS not bound, no licence files, FLEXlm not started, Backup Manager (NetWorker) licence messages and demo mode, Print Manager not started, no TSTTY ports.
Auditing is on (the audit package): logs in /var/audit. auditoff stops it.
Shut down as root with cd /; shutdown -y -g0 -i0. Quit QEMU when the screen says "The system is down". Do not use shutdown -i6 (reboot): the reset loops in the ICL system dump program. If that happens, quit QEMU and start it again; answer n (do not save the dump), then y (clear it).
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-i386" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-i386 --version names the commit. LEMU changed for DRS/NX: the aha154x gives one mailbox in per interrupt, as the board does (the SVR4 adsc driver takes one per interrupt, and lost SCSI commands); cmd-during-drq on the IDE disk (the ICL IDE driver sends SPECIFY before it reads the IDENTIFY data). LEMU also has the ISA ET4000 and the WD8003E card.
