OpenVMS x86-64 V9.2-3 (VSI) on QEMU's q35 PC (4 CPUs with TCG, 8 GB, SATA disk and CD-ROM, e1000 network, standard VGA, UEFI)

A private kit: the disk holds VSI software and VSI community licences (PAKs) that are for one person only. Do not share it.

Run ./run.sh (macOS 26+ arm64 or 13+ x86_64, Linux x86_64/aarch64 with glibc 2.34+ and X11/XWayland) or run.cmd (Windows 10+ x64 or arm64).
UEFI starts the VSI Boot Manager, which boots VMS after a 5 second countdown (a key in the countdown gives BOOTMGR>). VMS boots in about 2 minutes. The window is the VMS console (OPA0): log in there as SYSTEM, with the password of the VSI community kit. Or ssh -p 9822 SYSTEM@127.0.0.1, or telnet 127.0.0.1 9823. The terminal shows only the Boot Manager and the boot text: VMS has no login there.
Installed: VSI OpenVMS x86-64 V9.2-3 with the patches VMS923X_PCSI V1.0, UPDATE V2.0, RTL V10.0, SORT V2.1 and CXXFIXUP V1.0. TCP/IP Services V6.0-29A, OpenSSH V9.9-2A, SSL3 V3.0-18, SSL111, Kerberos, DECnet-Plus V9.2-H (not configured), DECwindows Motif V1.8-2, Perl 5.40-2, Availability Manager.
Compilers and tools: C V7.7-3, C++ V10.1-3U1 (link with LINK: there is no CXXLINK), Fortran V8.7-1, Pascal V6.5-148, BASIC V1.11-1, COBOL V3.4-3, DECset V13.0-3 (CMS, DTM, LSE, MMS, SCA), GNV V3.0-2F (bash), Git V2.44-1B, curl V8.13-0.
Not installed, kits ready in DKA0:[KITS.UNZ]: Apache, Tomcat, OpenJDK 8, Samba, LDAP, librabbitmq, VSP. $ PRODUCT INSTALL name /SOURCE=DKA0:[KITS.UNZ]
VSI community licences (EVAL-X86COMMUNITY) are loaded. They end on 31-JAN-2027. Then load new community PAKs from VSI.
Ctrl-A c switches to the QEMU monitor and back. Ctrl-A x stops QEMU at once.
Network: EIA0 (e1000) on QEMU user mode NAT. TCP/IP Services gets 10.0.2.15 by DHCP, the gateway 10.0.2.2 (the host) and the DNS server 10.0.2.3. SSH: 127.0.0.1 port 9822. TELNET: 127.0.0.1 port 9823. Both listen on 127.0.0.1 only.
SSH starts about 30 seconds after TELNET: on NAT, SSH$STARTUP runs before DHCP gives the address and fails, so SYS$MANAGER:SSH_WAIT.COM (called at the end of SYSTARTUP_VMS.COM) waits for the address, then starts SSH again.
To halt: @SYS$SYSTEM:SHUTDOWN, and give the shutdown option POWER_OFF. QEMU then ends by itself.
The CD-ROM drive (DKA100) is empty. To use a CD: in the QEMU monitor, change cd0 file.iso.
The firmware is OVMF (EDK II, bin/share/qemu/edk2-x86_64-code.fd). nvram.fd keeps its boot options and the Boot Manager's settings.
QEMU needs LEMU commit 1e65be3fb4 (the BT instruction keeps the O, S, A and P flags). Without it OpenVMS x86 fails under TCG with RMS-F-BUG at boot.
macOS: if the binary is blocked, run xattr -cr . in this folder.

AI agents (macOS, Linux): in this folder, claude mcp add lemu -s user -- "$PWD/bin/macos-arm64/qemu-system-x86_64" -mcp-bridge (on an Intel Mac bin/macos-x86_64, on Linux bin/linux-x86_64 or bin/linux-aarch64) lets an agent such as Claude Code see the screen and use the keyboard, mouse and serial ports of the running VM. See MCP.md in the QEMU source.
QEMU source: https://github.com/tenox7/lemu branch master (GPLv2, see bin/COPYING). qemu-system-x86_64 --version names the commit.
