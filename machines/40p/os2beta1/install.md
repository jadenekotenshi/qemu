# Installing OS/2 for PowerPC Beta 1 (piloted install)

The beta kernel (build of 1994-12-15) is buggy: during the file copy phase it can trip the
assertion `vm_map.c:4773` and stop at its kernel debugger `db>` **on COM1**, while the
screen just freezes on the current "Installing ..." line. This is benign: sending `c`
(continue) to the debugger resumes the install. It can happen several times per install
(so far 0 to 2, around `os2/ansi.exe`), and it does not happen on every install. This
guide describes the full install with that pitfall handled.

## Requirements

Same as README.txt: `fw/P12H0456.IMG`, `nvram.bin` and `os2-ppc-b1-cd1-os.iso` in this
folder, plus `nc` (netcat) for the COM1 socket. The run scripts only launch the machine:
`install.sh` (macOS/Linux) or `install.cmd` (Windows) does the install into a new
`hd0.img` and also makes `cd-nb.iso`; `run.sh`/`run.cmd` then boots the installed system.
Note: the install's own fdisk needs at least 521 MiB (its fixed 300+200+20 MiB layout
plus one spare cylinder); the scripts create a 540 MiB disk, do not shrink it.

## Step by step

1. Start the install:

       ./install.sh        (Windows: install.cmd)

   A QEMU window opens. POST takes a few minutes, then the bootloader prints
   "Press ENTER for manual boot" on COM1 and auto-boots from the CD after a
   short countdown (do NOT press Enter early: that enters the bootloader's
   interactive manual mode). The script's COM1 babysitter sends c at every
   kernel db> prompt by itself (counting them, so old prompts are never
   answered twice).

2. The "OS/2 for the PowerPC Beta Release CD-ROM Blast Utility" appears on the SCREEN.
   Its prompts are **line-based**: type the answer, then press Enter. Do not just tap a
   key - a lone keystroke stays in the input buffer (the screen shows `last > yy`), and
   an invalid answer line makes the utility silently skip fdisk; the copy then fails
   with "FS Mount failed" and "ERROR: Could not copy file from the CD to the HD".

   - "Press <Enter> to continue"          -> Enter
   - "Do you want to run fdisk and
      format (Y or N)?"                    -> y, Enter
   - "WARNING: fdisk and format will completely erase your hard disk -
      Do you want to continue (Y or N)?"   -> y, Enter

3. fdisk and format run, then files copy with "Installing ..." lines on screen. Watch
   COM1 in a second terminal if you want to follow along:

       tail -f logs/com1.log

4. If COM1 shows the kernel debugger:

       Assertion failed: file "/usr/home/surra/sbs/i9438_2/src/mk/kernel/vm/vm_map.c", line 4773
       Stopped at  Debugger:   tw         0x4,r1,r1
       db>

   the babysitter sends `c` by itself within a second. If you prefer to drive it
   manually (or the script could not run its babysitter), send `c` yourself:

       printf 'c\n' | nc -U -w 2 logs/com1.sock

   (macOS: do not use `nc -N`, it is broken on current systems; use `-U -w N`. On
   Linux `nc -U -N` works too. On Windows the helper os2beta1-com1.ps1 does it.)
   Repeat for **every** `db>` prompt - the assertion fires once per affected page,
   so several `c` may be needed. Each one is safe: the code after the assert just
   clears the map entry's wiring counters and unwires the page, which actually
   repairs the inconsistent state.

5. The screen ends with "Install complete, Please turn computer off." Quit QEMU (type
   `quit` in the terminal that runs the script). install.sh then checks hd0.img (MBR
   signature, PReP boot partition of type 0x41, FAT root) and tells you if anything
   is wrong. Run `./run.sh` again: the installed OS/2 starts to the Workplace Shell
   desktop.

## Troubleshooting

- Screen frozen, nothing on COM1 for a long while: the kernel's serial log pauses
  during driver init; give it a few minutes before concluding anything. COM1
  (`logs/com1.log`) is the priority log, check it first.
- "FS Mount failed (rc=9000000B)" + "ERROR: Could not copy file from the CD to the HD"
  during the copy: the fdisk questions were not answered with `y` + Enter (step 2);
  quit, delete hd0.img and cd-nb.iso and start over.
- install.sh refuses to start because hd0.img exists: that disk may hold an
  installed system; move it away first if you really want to reinstall.
- install.sh ends with "the PReP boot partition (type 0x41) is MISSING": the disk was
  too small (see the 521 MiB minimum above) or the fdisk was skipped.
- Install stops again at `db>` with a different `vm_map.c` line: same treatment - `c`,
  and note the line number (other wiring assertions are possible in the same code).
