/*
 * IDE bus
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 */

#ifndef HW_IDE_BUS_H
#define HW_IDE_BUS_H

#include "system/ioport.h"
#include "hw/ide/ide-dev.h"
#include "hw/ide/ide-dma.h"

struct IDEBus {
    BusState qbus;
    IDEDevice *master;
    IDEDevice *slave;
    IDEState ifs[2];
    QEMUBH *bh;

    int bus_id;
    int max_units;
    IDEDMA *dma;
    uint8_t unit;
    uint8_t cmd;
    /*
     * strict-ata: nIEN gates a pending INTRQ, SRST and reset clear it,
     * ATAPI DMA commands end with a BSY phase and the BMDMA keeps DMAING
     * until the PRD table ends.  The controller sets it, after
     * ide_bus_init().  Off: QEMU's older model.
     */
    bool strict_ata;
    /*
     * regs-during-drq: while a PIO transfer waits for the host (DRQ, not
     * BSY), the drives still take register writes, both latch the DEV
     * bit, and a new command ends the transfer, as real drives do.
     * ADFS 3.29 (RISC OS 3.7) leaves IDENTIFY's data unread on the master,
     * identifies the slave and then reads the master's sectors.
     */
    bool regs_during_drq;
    /*
     * atapi-sff8020: ATAPI drives also answer READ HEADER, MODE SELECT and
     * MODE SENSE for all pages (3Fh), as SFF-8020 drives do.  Acorn's
     * CDFSSoftATAPI needs them.
     */
    bool atapi_sff8020;
    /*
     * srst-busy: a drive stays busy (BSY) while the host holds SRST, as a
     * real one does. Sun's OpenBoot finds the drives so. Off: the reset
     * ends at once. The controller sets it, as strict_ata.
     */
    bool srst_busy;
    /*
     * float-high: a channel with no drive at all reads as FFh, as the
     * pull-ups of a real one do, instead of 0. Tru64 UNIX takes 0 for a
     * drive that does not come out of reset. The controller sets it, as
     * strict_ata.
     */
    bool float_high;
    /*
     * sync-pio: a PIO read has its data ready (DRQ) when the command is
     * written, from a buffer that reads 64 KB ahead; any other command to
     * the drive empties it. Sun's OpenBoot reads a sector a command and
     * waits 1 ms each time it finds the drive busy, and a millisecond of
     * its delay loop takes several on TCG: Solaris 10's boot archive took
     * half an hour. The controller sets it, as strict_ata.
     */
    bool sync_pio;
    bool irq_pending;       /* INTRQ asserted, nIEN aside (strict-ata) */
    qemu_irq irq; /* bus output */

    int error_status;
    uint8_t retry_unit;
    int64_t retry_sector_num;
    uint32_t retry_nsector;
    PortioList portio_list;
    PortioList portio2_list;
    VMChangeStateEntry *vmstate;
};

#define TYPE_IDE_BUS "IDE"
OBJECT_DECLARE_SIMPLE_TYPE(IDEBus, IDE_BUS)

void ide_bus_init(IDEBus *idebus, size_t idebus_size, DeviceState *dev,
                  int bus_id, int max_units);
IDEDevice *ide_bus_create_drive(IDEBus *bus, int unit, DriveInfo *drive);

int ide_get_geometry(BusState *bus, int unit,
                     int16_t *cyls, int8_t *heads, int8_t *secs);
int ide_get_bios_chs_trans(BusState *bus, int unit);

#endif
