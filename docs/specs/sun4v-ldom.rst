.. _sun4v-ldom-internals:

Sun4v Logical Domain machine: design notes
==========================================

This document describes how the ``sun4v-ldom`` machine is put together and
what its guest-visible interfaces look like.  For how to run it see
:ref:`sun4v-ldom`.

The machine is a *paravirtual* platform.  The guest is a logical domain and
talks to a hypervisor through the sun4v hypervisor API (the public
"UltraSPARC Virtual Machine Specification" interface); QEMU plays the
hypervisor, and also the control and service domains that a real logical
domain's virtual devices are served from.

Source map
----------

.. list-table::
   :header-rows: 1
   :widths: 38 62

   * - File
     - Role
   * - ``hw/sparc64/sun4v_ldom.c``
     - The machine: creates the CPUs, loads the firmware, finds the virtual
       devices, builds the machine description at every reset, wires power
       control (``system_powerdown``, ``inject-nmi``).
   * - ``target/sparc/hv_native.c``
     - The CPU side of the hypervisor: guest-only CPU mode, entry state,
       trap model, interrupt queues, the MMU (TSBs, permanent mappings, the
       fault status area).
   * - ``hw/sparc64/sun4v_hv.c``
     - The hypervisor API: hypercall dispatch, API groups and versions,
       interrupt sources (sysino/devino/cookie), console, TOD, CPU
       start/stop and mondos, soft state, watchdog, private firmware services.
   * - ``hw/sparc64/sun4v_ldc.c``
     - Logical Domain Channels: queues, map tables, the peer interface.
   * - ``hw/sparc64/sun4v_ds.c``
     - Domain Services (the control domain side).
   * - ``hw/sparc64/sun4v_snmp.c``
     - The minimal SNMP agent behind the ``snmp`` Domain Service.
   * - ``hw/sparc64/sun4v_vds.c``, ``hw/block/sun4v_vdisk.c``
     - The virtual disk server and the ``sun4v-vdisk`` device.
   * - ``hw/sparc64/sun4v_vnet.c``
     - The ``sun4v-vnet`` device and its virtual switch.
   * - ``hw/sparc64/sun4v_md.c``, ``hw/sparc64/sun4v_ldom_md.c``
     - The machine description binary writer, and the machine's description.
   * - ``hw/sparc64/sun4v_vars.c``
     - The OpenBoot variable store.

Boot and reset
--------------

The firmware image is copied to the start of the partition RAM (the machine
property ``ra-base``, default 0) at every reset, and the machine description
is rebuilt at every reset, once the virtual devices exist.

Only the boot CPU starts.  Its entry state is that of a guest entered by the
hypervisor:

* ``TL`` = ``MAXPTL`` = 2, ``GL`` = ``MAXPGL`` = 2, ``PIL`` = 0xf,
  ``%asi`` = ``ASI_REAL``, MMU off.
* ``%i0`` = real address base of the partition RAM, ``%i1`` = its size.
* Entry at ``RTBA + 32 * tt`` (the power-on-reset vector).

The firmware links at a fixed virtual address (``FW_VA``, 0xffc00000), maps
the first 4 MB of RAM there with a permanent mapping, enables the MMU, asks
for the machine description (``mach_desc``), builds its device tree from it,
starts the other CPUs and loads the client (``boot``).  The client then takes
over the trap table; Solaris also takes over the firmware client interface
once Domain Services is up (``domaining``, see :ref:`sun4v-ldom`).

CPU model
---------

The CPU never enters hyperprivileged mode and ``HPSTATE`` stays 0.  Hypercalls
are software traps ``Tcc >= 0x80`` (trap types 0x180 to 0x1ff); a call resumes
at the next instruction, as ``done`` does.  A trap taken at ``TL = MAXPTL`` is
delivered as a guest ``watchdog_reset``.  The four interrupt queues (CPU mondo,
device mondo, resumable error, non-resumable error) and their registers
(``ASI_QUEUE``, 0x3c0 to 0x3f8) are implemented in the CPU model.

The MMU follows the sun4v model: TSB configuration (``mmu_tsb_ctx0``,
``mmu_tsb_ctxnon0``), permanent mappings (``mmu_map_perm_addr``), the fast
mapping traps (``mmu_map_addr``, ``mmu_unmap_addr``) and the fault status
area.  Real addresses outside the partition RAM fault, except for the window
used by ``ldc_mapin`` (see `Logical domain channels`_).  QEMU's softmmu keeps
8 KB TLB granules whatever the guest page size; a page larger than 8 KB filled
from a TSB is not recorded in the map of explicit mappings, so TLB
invalidation for such pages flushes the whole TLB of the CPU.

``%tick`` and ``%stick`` run at 100 MHz.  The platform node of the machine
description publishes ``stick-frequency``, which the Solaris kernel takes its
time base from, and the CPU node ``clock-frequency`` (also 100 MHz).  The
kernel derives its tick-to-nanosecond scale from ``clock-frequency`` and
expects it to equal the tick rate, so the two must be changed together.

The ``SOFTINT`` register is written both by the vCPU thread (``set_softint``,
``clear_softint`` and ``write_softint`` helpers) and by the timer callbacks of
the tick and stick compare registers (main loop thread), so every update is a
single atomic operation.

Hypervisor API
--------------

The API groups offered, with the version the machine answers to
``api_set_version``:

.. list-table::
   :header-rows: 1
   :widths: 25 15 60

   * - Group
     - Version
     - Notes
   * - SUN4V (0x000)
     - 1.0
     -
   * - CORE (0x001)
     - 1.2
     - Console, TOD, CPU control, MMU, mach services.  Solaris 10 1/13
       negotiates 1.2.
   * - INTR (0x002)
     - 1.0
     - The ``sysino`` calls.  The cookie-based ``vintr_*`` calls are also
       available here, as on the real hypervisor (workaround for a Solaris
       virtual-channel-nexus bug that only accepts INTR major 1 or 3).
   * - LDC (0x101)
     - 1.1
     - Channels, see below.
   * - GLOBAL_DEMAP (0x20e)
     - 1.0
     - Offered only when the domain has one CPU.
   * - DIAG (0x300)
     - 1.0
     - ``diag_ra2pa`` and ``diag_hexec`` answer ``ENOACCESS``: the guest is not
       a diagnostic partition.

Fast-trap function numbers implemented (``%o5``):

* machine and domain: ``mach_exit`` (0x00), ``mach_desc`` (0x01),
  ``mach_sir`` (0x02), ``mach_set_watchdog`` (0x05), ``mach_suspend`` (0x181, answers
  ``ENOTSUPPORTED``: no suspend state exists);
* CPUs: ``cpu_start`` (0x10), ``cpu_stop`` (0x11), ``cpu_yield`` (0x12),
  ``cpu_qconf`` (0x14), ``cpu_qinfo`` (0x15), ``cpu_myid`` (0x16),
  ``cpu_state`` (0x17), ``cpu_set_rtba`` (0x18), ``cpu_get_rtba`` (0x19),
  ``cpu_mondo_send`` (0x42), ``cpu_tick_npt`` (0x182), ``cpu_stick_npt``
  (0x183);
* MMU: ``mmu_tsb_ctx0`` (0x20), ``mmu_tsb_ctxnon0`` (0x21),
  ``mmu_demap_page`` (0x22), ``mmu_demap_ctx`` (0x23), ``mmu_demap_all``
  (0x24), ``mmu_map_perm_addr`` (0x25), ``mmu_fault_area_conf`` (0x26),
  ``mmu_enable`` (0x27), ``mmu_unmap_perm_addr`` (0x28), the three ``*_info``
  calls (0x29 to 0x2b), and the global demap calls (0x1a2 to 0x1a5);
  ``mmu_map_addr`` and ``mmu_unmap_addr`` are the hyper-fast traps 0x83 and
  0x84;
* memory: ``mem_scrub`` (0x31), ``mem_sync`` (0x32);
* time and console: ``tod_get`` (0x50), ``tod_set`` (0x51), ``cons_getchar``
  (0x60), ``cons_putchar`` (0x61), ``cons_read`` (0x62), ``cons_write``
  (0x63);
* soft state: ``soft_state_set`` (0x70), ``soft_state_get`` (0x71);
* interrupts: ``intr_devino2sysino`` ... ``intr_settarget`` (0xa0 to 0xa6) and
  ``vintr_getcookie`` ... ``vintr_settarget`` (0xa7 to 0xae);
* LDC: 0xe0 to 0xe7 (queue configuration, state, tail and head),
  0xea to 0xef (map table, ``ldc_copy``, ``ldc_mapin``, ``ldc_unmap``,
  ``ldc_revoke``).

``api_set_version``, ``api_get_version`` and the ``api_putchar``/``api_exit``
aliases are the core traps (``Tcc 0xff``).  An unassigned function returns
``EBADTRAP``.

**Private firmware services** (0xf000 range, no API group): the firmware of
this machine has no LDC client, so it uses

* ``fw_disk_info(handle)``, ``fw_disk_read(handle, offset, len, ra)``,
  ``fw_disk_write(handle, offset, len, ra)`` to read the virtual disks
  directly; ``handle`` is the disk's ``cfg-handle``, offsets and lengths are
  in bytes and multiples of the block size, and a transfer is at most 1 MB;
* ``fw_nvram_set(name_ra, name_len, value_ra, value_len)`` and
  ``fw_nvram_del(name_ra, name_len)`` to change a variable in the variable
  store; the result is the ``var-config`` result code.

**Test-only calls** (``hv-debug=on``, otherwise ``EBADTRAP``): queue a report
on an interrupt queue of the calling CPU (0xf0f0), feed a character or BREAK
into the console input (0xf0f1), and raise or drop the interrupt pin of a test
channel (0xf0f2).

Interrupts
----------

A device interrupt source is a (devhandle, devino) pair; its ``sysino`` is
``devhandle | devino`` and must stay below 2048, because Solaris indexes a
table of that size with it.  Up to 64 sources exist.  Delivery is by the
device mondo queue: a report is placed on the queue of the target CPU (set
with ``intr_settarget``) when the source is enabled and its pin is asserted.
A source's state is idle, received (pending, not yet queued because the queue
is full) or delivered (report on the queue).

The queue sizes published in the machine description are 2^8 entries for the
CPU and device mondo queues, 2^6 for resumable errors and 2^2 for
non-resumable errors.

Logical domain channels
-----------------------

A channel endpoint of the guest has a transmit and a receive queue of 64-byte
packets in guest memory, an export map table for shared memory, and two
interrupt sources (transmit and receive), named by the ``channel-endpoint``
node of the machine description.  The other end of every channel is an object
inside QEMU that plugs in through a small peer interface and sees whole
messages: the disk servers, the virtual switch and the Domain Services.

LDC identifiers and interrupt numbers:

.. list-table::
   :header-rows: 1
   :widths: 40 60

   * - Endpoint
     - LDC id
   * - Virtual disk with ``cfg-handle`` *h*
     - *h* + 1
   * - Virtual network device with ``cfg-handle`` *h*
     - 0x41 + *h*
   * - Domain Services
     - 0x81

The transmit interrupt of channel *id* is devino ``0x10 + 2 * id`` and the
receive interrupt ``0x11 + 2 * id``.  At most 16 endpoints exist
(``SUN4V_LDC_MAXEP``).

Queue semantics follow the API: head and tail are byte offsets, the
transmit tail only moves forward and the receive head only toward the tail.
The peer consumes the transmit queue as soon as the tail moves; what it
sends is placed in the receive queue, or held while that is full.

The link layer is the one the Solaris LDC driver speaks: ``VER`` (info,
ack), ``RTS``, ``RTR`` and ``RDX``, then data messages cut into 56-byte
payloads (48 bytes in reliable mode, where every message is acknowledged with
a ``DATA/ACK`` packet carrying its sequence number).

Shared memory.  The guest exports pages through its map table (16-byte
entries); a cookie names an entry and an offset, and the peer reads or writes
the page directly.  In the other direction the peer exports QEMU memory (a
descriptor ring and buffers): ``ldc_copy`` copies from or to it, and
``ldc_mapin`` gives the guest a real address in a window above the partition
RAM, which the MMU accepts in a TTE only while the page is mapped in.
``ldc_unmap`` ends the mapping; ``ldc_revoke`` is not supported, as on the real
hypervisor.  With ``ldc-mapin=off``, ``ldc_mapin`` answers ``ENOTSUPPORTED``
and the guest falls back to ``ldc_copy``.

Machine description
-------------------------

The machine description (MD) is built at every reset by ``sun4v_md.c`` (the
binary writer: node, name and data blocks laid out as the reference ``mdgen``
tool does, so every consumer of the format accepts it) from the description in
``sun4v_ldom_md.c``.  The firmware builds its device tree from it, and the
guest kernel reads it too (the ``mach_desc`` hypercall and the ``pri``
Domain Service return the same binary).  Its content:

* ``root``: ``content-version``, ``reset-reason``, ``md-generation#``.
* ``cpus``: one ``cpu`` node per virtual CPU with the MMU and
  interrupt-queue sizing properties and ``hwcap-list``; a cache hierarchy
  (private L1 caches per CPU and one shared L2) reached through ``exec-unit``
  nodes.
* ``memory`` with one ``mblock``: ``base`` (``ra-base``) and ``size``.
* ``platform``: ``name`` (``QEMU,sun4v-ldom``), banner, ``hostid``
  (0x84000001), ``mac-address``, ``serial#``, ``stick-frequency``,
  ``max-cpus``, ``inter-cpu-latency``, and the optional ``domaining-enabled``
  and watchdog properties.
* ``openboot``: a ``devalias`` node (``virtual-console``, then the aliases of
  the virtual devices) and a ``variables`` node with the OpenBoot variables
  of the store.
* ``virtual-devices``: the console (device mondo interrupt 0x11) and
  ``channel-devices`` with one node per virtual disk (name ``disk``,
  ``cfg-handle``, the alias) and per virtual network device
  (name ``network``, MAC, MTU, ``linkprop``), each with its channel
  endpoint, and the Domain Services endpoint.

Domain Services
---------------

Domain Services (DS) is the control channel between a logical domain and its
manager.  The machine plays the manager over LDC id 0x81, as the Solaris
``ds`` driver speaks it: messages are an 8-byte header ``{type, payload_len}``
and a payload, all big endian.

* ``INIT_REQ {major, minor}`` is answered with ``INIT_ACK {minor}``.
* The guest's services register with ``REG_REQ {handle, major, minor, id}``
  and are usable once ``REG_ACK`` is sent; their ``DATA`` messages and the
  replies carry the guest-chosen handle.  Services registered by a *client*
  (handle with bit 31 set) are refused.

Services:

.. list-table::
   :header-rows: 1
   :widths: 25 75

   * - Service
     - Behaviour
   * - ``pri``
     - The request ``{seq, type 0}`` is answered with ``{seq, type 1}`` and the
       machine description (the same binary format as the PRI).
   * - ``domain-shutdown``
     - QEMU asks ``{req_num, delay_ms}`` and the guest answers
       ``{req_num, result, reason}``.  Wired to ``system_powerdown``.  The
       Solaris handler honours the delay, then calls
       ``kadmin(A_SHUTDOWN, AD_POWEROFF)``; it has no reboot variant.
   * - ``domain-panic``
     - QEMU asks ``{req_num}``.  Wired to ``inject-nmi``.
   * - ``md-update``
     - QEMU would ask ``{req_num}`` after changing the machine description
       (nothing does yet).
   * - ``domain-suspend``
     - Registered by the guest but never requested: migration is not
       supported.
   * - ``var-config``, ``var-config-backup``
     - The guest changes an OpenBoot variable: ``{cmd, ...}`` with
       ``cmd 0`` = set (``name\0value\0``) and ``cmd 1`` = delete
       (``name\0``); the answer is ``{cmd + 2, result}``.  Registered only
       when the guest is a logical domain (``domaining=on``).
   * - ``snmp``
     - The guest's PICL plug-in queries the service processor's SNMP agent
       (SNMPv1 and v2c GET, GETNEXT and GETBULK).  The agent serves the
       ENTITY-MIB reduced to one chassis entity and one object of the Sun
       platform MIB (``sunPlatEquipmentOperationalState``); other tables are
       empty.

The OpenBoot variable store
---------------------------

The variable store holds the OpenBoot variables.  It lives as long as the
QEMU process, so it survives guest resets, and, with the ``nvram`` machine
property, a file.  The file holds one ``name=value`` per line; backslash,
newline and carriage return in a value are written as ``\\``, ``\n`` and ``\r``,
and the file is replaced atomically (temporary file and rename) on every
change.  A name is 1 to 63 printable characters without ``=``, a value at most
1023 characters, and names and values together at most 8192 bytes.

The ``var-config`` result codes are 0 (done), 1 (no space), 2 (invalid
variable), 3 (invalid value) and 4 (not present).  At every reset the
variables are passed to the firmware through the ``variables`` node of the
machine description; a variable not in the store keeps the OpenBIOS default
(``auto-boot?`` true, ``boot-device`` disk).

Virtual disk server
-------------------

The server speaks VIO version 1.1 in descriptor ring mode with the Solaris
``vdc`` driver: ``VER``, ``ATTR``, ``DRING_REG``, ``RDX``, then
``DRING_DATA``; every control message is answered with the same message
turned into an ACK or NACK.

Disk labels are those of the image.  The slices of an SMI (VTOC) or EFI label
translate slice-relative block numbers; ``GET/SET_VTOC``, ``GET/SET_DISKGEOM``
and ``GET/SET_EFI`` read and write the label.  An image without a label shows
the default geometry and a VTOC with the "backup" slice only.  A CD or DVD is
read-only, addressed in its own block size (2048 bytes) and always has a
single-slice VTOC.

The device id of a hard disk image is kept in the image: a "fabricated" id
(host id, time, generation number) in the block Solaris uses for it (VTOC:
the track next to the last cylinder; EFI: the first block of the reserved
slice).  It is read when the server is created, made up if the image has none
(and stored once the image has a label that gives it a place) and rewritten
after every label change.  Read-only media answer ``GET_DEVID`` with ``ENOENT``.

I/O is asynchronous.  The ring elements of a ``DRING_DATA`` message become
jobs, started from a bottom half so that the guest's ``ldc_tx_set_qtail``
returns at once.  Block reads and writes run in the block layer, several at a
time, and finish in any order, but elements are marked done and messages
acknowledged in arrival order, as the ``vdc`` sequence numbers require.  Label,
geometry and device-id operations wait for the I/O in front of them.

Virtual switch
--------------

The Solaris ``vnet`` driver talks to the switch over an LDC channel using the
VIO network protocol, which is symmetric: both ends run the same handshake
(version, attributes, descriptor ring registration, RDX) and both own a
transmit ring that the other end reads.

* guest to switch: the guest's ring is read through its LDC cookies, and the
  frames go to the network backend;
* switch to guest: the switch's ring and data buffers are QEMU memory exported
  to the guest, which maps the ring (copying when ``ldc_mapin`` is refused) and
  copies the frames out with ``ldc_copy``.

Descriptors are ``vnet_public_desc_t`` (state and ack byte, ``nbytes``,
``ncookies``, two cookies); a data buffer holds 6 bytes of padding and then
the frame.  Descriptor ring messages carry start and end indices: a receiver
processes the ready descriptors from the start index up to one that is not
ready, then acknowledges with the "stopped" state, and the sender sends a new
message whenever the receiver has stopped and descriptors are ready.  Every
message carries the sender's own session id; the first version message of the
peer fixes the id expected from then on.  The switch has a single port and its
own MAC address (``52:54:00:12:34:99``).
