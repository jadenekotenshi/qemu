# OS/2 for PowerPC Beta 1 - the startup freeze (a bug in the guest, not in the emulator)

## Symptom

About one boot in two never reaches the Workplace Shell. The screen stays
teal, and the wait cursor (the big black hourglass block) never turns into
the normal mouse pointer - that is the quickest way to tell a dead boot from
a healthy one, faster than reading COM1. In a healthy boot the wait cursor
disappears within a minute or so; in a dead boot it stays forever.

logs/com1.log of a dead boot stops just after the Workplace Shell startup
messages ("Ready to receive VDM create messages...", a few "*DP*" lines and
task_convert_priority traces, ending mid-line with "@@"). No further output
is ever printed: the machine is not looping, it is idle, with every thread
blocked.

## What it is not

- Not the LSI 53C810 emulation. Tracing the emulator side (QEMU -trace
  enable=lsi_*, pic_interrupt) shows a good boot asserting the SCSI IRQ
  2492 times and delivering it to the CPU 2492 times - a perfect 1:1. No
  duplicate, no lost interrupt, no completion left unflagged.
- Not the frozen boot's last cycle either: up to its final interrupt the
  trace is structurally identical to every healthy cycle - IRQ asserted,
  delivered, acknowledged by the guest (ISTAT0 = 0x04), line dropped. The
  machine dies right AFTER the guest acknowledges the interrupt.
- Not the pager swap partition (never used - "*DP* space/free" stays
  equal), not a stuck SCSI chip (it idles parked in both healthy and dead
  boots), not missing disk I/O (block counts freeze at idle in healthy
  boots too).

## What it is

A memory dump of a frozen boot (128 MB, taken from the live VM) shows the
kernel-side remains of one SCSI page-in that never completed:

- an io request still carrying the resumption of the VM page-in
  (memory_object_establish_common+0x1b0) - the Workplace Shell was paging
  in one of its classes and never got the page;
- the saved context of the SCSI completion interrupt (vector 13, the LSI
  line): the two nested return addresses of the dispatch chain
  (interruptvec+0x2c, interrupt+0xa0) parked inside the io layer;
- no waiter anywhere: the completion semaphore never reached its "done"
  state, the thread that should have consumed the interrupt is gone, and
  nothing references the whole cluster anymore. Nobody will ever wake it.

So: the completion interrupt arrives while the driver/pager is mid-flight
with its own bookkeeping; the handler parks part-way through, a wakeup is
lost, and the page-in - and with it the whole Workplace Shell startup -
waits forever. Everything else in the machine (timer, syscall traffic,
console) is still alive; the microkernel just sits idle.

The same race has three observable outcomes, depending on where exactly
the completion lands:

1. GOOD (the common case): the interrupt lands outside any window, the
   boot reaches the desktop in about 76 seconds;
2. the crawl (rarer): the wakeup leaks but a ~2 ms timer recovers the
   request - the desktop is still reachable in principle, but the
   startup runs about 50x slower and looks dead (the wait cursor stays);
3. the hard freeze (about one boot in two historically): the leak has no
   recovery, the interrupt handler parks forever - the case above.

The emulator's own timing only shifts the window: the engine-side
lsi53c810.select-latency-us property (200 us in this kit) already mitigates
a first, simpler part of the race (the driver checks "already done?" before
sleeping on a request; a completion landing in between leaks - see the
comment in hw/scsi/lsi53c895a.c). Sweeping the property (0, 200, 1000 us)
changes the mix of outcomes but no value eliminates them, so the kit keeps
the historical 200 us.

## Recovery

Quit QEMU and boot again. The disk is not corrupted - the freeze is pure
deadlock, and the next boot's CHKDSK is only the normal dirty-flag check
(the beta's README says CHKDSK runs at every startup anyway).

## The DOS Full Screen freeze - same disease, other organ

Opening a DOS Full Screen session, or switching back to the desktop from
one (Ctrl+Esc), can stall or freeze the system the same way. Captures taken
live on the frozen machine (info registers twice, a few seconds apart):

- the CPU sits in the kernel's idle loop (idle_thread_continue) with
  MSR EE = 1 - interrupts NOT masked;
- the timebase advances between the two reads and the decrementer is
  re-armed: the timer is being delivered, the machine is alive, the
  emulator is doing its job;
- nothing becomes runnable again: a lost wakeup in the session-switch
  chain (EWS/PMSRV/HRM/VIO shield). No io request is involved (the
  kernel io page is bit-identical between the stall and the healthy
  state captured minutes later in the same boot);
- the stall sometimes releases by itself after minutes (a long recovery
  timer eventually walks the chain) and sometimes never - the difference
  between "stalled" and "dead" is only whether that timer arrives.

IBM's own README on the CD (OS24PPC/README) documents the family: hung
DOS full screen sessions (their tell: a blue screen with a yellow line -
use Ctrl+Esc to switch back), a DOS full screen session hanging after a
WIN-OS/2 session started from it exits, and hangs from "too many active
threads" (75-175). Practical rule from testing on this kit: after the
desktop appears, wait one or two minutes for the startup to settle
before opening a DOS Full Screen session; launching one immediately
after boot almost always stalls or freezes the switch.

## What IBM said about this beta

The CD's README calls the code "early in the development cycle without
benefit of customer feedback", and its defect list reads like a catalogue
of hangs: closing applications from the Task List "might cause your
system to hang", executing and quitting applications multiple times
"will cause the system to hang", copying program objects "may hang the
system", the system "appears to hang after too many active threads" (a
blanket entry, 75-175 threads - one more symptom of the same general
rot, not necessarily our startup race), the digital clock does not work.
The system of this beta hangs readily and in many places; the two
freezes documented here are two faces of that: lost wakeups (SCSI io
path at startup, session-switch chain for DOS full screen) that the
1994 code leaves unrecovered. This is an alpha that shipped as a beta.
It will not be fixed here - there is nothing to fix in the emulator,
and patching IBM's binaries is out of scope.
