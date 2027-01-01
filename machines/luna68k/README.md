# OMRON LUNA-68K

`qemu-system-m68k -M luna68k`: the OMRON LUNA SX-9100 of 1989, a UNIX
workstation with a 68030 at 20 MHz, a 1280x1024 screen and SCSI. It runs
UniOS-U 1.40, OMRON's UNIX System V, with X11.

Three CPUs run their own firmware: the 68030, a 68000 on the I/O board and a
68020 on the graphics board, which is the console's terminal.

## Start

The ROM chips are not in this tree. Put the five files of MAME's ROM set
`luna` in one folder and give it with `-L`:
`0283__ac__8117__1.05.ic88`, `8145__h__3.24.ic108`, `8145__l__3.24.ic100`,
`jaw-2500__rom0__v1.21.rom0`, `jaw-2500__rom1__v1.21.rom1`.

    qemu-system-m68k -M luna68k,nvram=nvram.bin -m 16 -L roms \
        -drive if=scsi,bus=0,unit=6,file=unios140.img,format=raw

The machine boots from the disk with SCSI ID 6. UniOS needs about 25 seconds
to the login: about 11 of them it waits for the Ethernet board, which is not here.

| Option of `-M luna68k` | |
|---|---|
| `nvram=FILE` | keeps the settings of the ROM and the graphics board; made at the first stop |
| `autoboot=off` | the ROM stays at its prompt |
| `diag=on` | the ROM tests the machine first |
| `serial-console=on` | the ROM and the kernel talk on the serial port, also with `-nographic`. The login of UniOS stays on the screen. |

`-m` is 4 to 256, in steps of 4. Only 16 is tested. The serial ports are `-serial`
0 and 1; 2 is the one of the graphics board, where its firmware talks.

## UniOS

- Log in as `root`. Type the next command only when you see the prompt:
  text that you type during the login stays in the line, unseen.
- Stop: `cd /; /etc/shutdown -y -g0 -i0`. That turns the machine off.
  Start again: `cd /; sync; /etc/uadmin 2 1`.
- X11: `/usr/bin/X11/xinit /usr/bin/X11/kterm -- /usr/bin/X11/Xsx :0`. The
  pointer must be over a window to type there.
- The keyboard is Japanese: `:` is the key right of `;`. For the MCP tools the
  layout is `ja`.
- The clock is right: UniOS takes the year 2027.

## Not there

- The Ethernet board (CMC), the floppy controller and the printer port.
- The drawing pipeline of the graphics board, but for the clearing of a box.
  The console and the X server of UniOS do not need more.
- A SCSI command that runs during `savevm`. The guest does it again.

## Notes

- The CPUs take turns in one thread. While more than one of them has work, a
  turn is 2 ms. The two boards sleep when their firmware has nothing to do, so
  an idle UniOS needs less than 1% of a host CPU.
- exec() of UniOS gives the user a new stack page without a PFLUSH. The 68030
  forgets the old one in time, as it has only 22 translations, so here it has
  only 22 too (`atc_limit`).
- The delay loop of the ROM counts 16 of its 32 bits, which was long enough for
  the real CPU. The machine puts a loop with all 32 in its place when it loads
  the ROM: or else the ROM measures its speed wrong and stops at times.
- RUN LED off (bit 24 of 78000000) is the power off.

Test: `tests/qtest/luna68k-test.c`. Written with the help of MAME's
`luna_68k.cpp`.
