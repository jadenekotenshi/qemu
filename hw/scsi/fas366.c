/*
 * FAS366 wide SCSI controller with the SBus DMA engine next to it ("SCSI
 * channel engine"), the SUNW,fas node of the Ultra 1 Creator and Ultra 2
 *
 * The FAS366 itself is the ESP core with 16 target IDs, a FIFO that counts
 * 16-bit words in wide mode and a second status register. The DMA engine's
 * registers are those in illumos' fasdma.h.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/scsi/fas366.h"
#include "migration/vmstate.h"
#include "system/dma.h"
#include "trace.h"

#define DMA_CSR             0x0
#define DMA_ADDR            0x4
#define DMA_COUNT           0x8
#define DMA_TEST            0xc
#define DMA_REGS_SIZE       0x10

#define CSR_INTPEND         0x00000001U
#define CSR_ERRPEND         0x00000002U
#define CSR_INTEN           0x00000010U
#define CSR_RESET           0x00000080U
#define CSR_WRITE           0x00000100U
#define CSR_ENDVMA          0x00000200U
#define CSR_REQPEND         0x00000400U
#define CSR_REV             0x00007800U
#define CSR_RESET_FAS       0x08000000U
#define CSR_DEV_ID          0xf0000000U
#define CSR_READ_ONLY       (CSR_INTPEND | CSR_ERRPEND | 4 | CSR_REQPEND | \
                             CSR_REV | CSR_DEV_ID)
#define CSR_ID              0xb0000000U

#define FAS_REGS_SIZE       0x40
/* family 0x0a in bits 7-3, revision 5 */
#define FAS366_CHIP_ID      0x55
#define FAS366_TARGETS      16

static void fas366_update_irq(SunFAS366State *s)
{
    qemu_set_irq(s->irq, (s->csr & CSR_INTEN) &&
                         (s->fas_irq || (s->csr & CSR_ERRPEND)));
}

static void fas366_set_fas_irq(void *opaque, int n, int level)
{
    SunFAS366State *s = opaque;

    s->fas_irq = level;
    fas366_update_irq(s);
}

static void fas366_dma(SunFAS366State *s, uint8_t *buf, int len,
                       DMADirection dir)
{
    MemTxResult res;

    trace_sun_fas366_dma(s->addr, len, dir == DMA_DIRECTION_FROM_DEVICE);
    res = dma_memory_rw(&s->dma_as, s->addr, buf, len, dir,
                        MEMTXATTRS_UNSPECIFIED);
    if (res != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "sun-fas366: DMA error, %d bytes at "
                      "0x%08x\n", len, s->addr);
        s->csr |= CSR_ERRPEND;
        fas366_update_irq(s);
    }
    s->addr += len;
    s->count -= MIN(s->count, len);
}

static void fas366_dma_read(void *opaque, uint8_t *buf, int len)
{
    fas366_dma(opaque, buf, len, DMA_DIRECTION_TO_DEVICE);
}

static void fas366_dma_write(void *opaque, uint8_t *buf, int len)
{
    fas366_dma(opaque, buf, len, DMA_DIRECTION_FROM_DEVICE);
}

static uint64_t fas366_dma_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    SunFAS366State *s = opaque;
    uint32_t val;

    switch (addr) {
    case DMA_CSR:
        val = s->csr | CSR_ID | (s->fas_irq ? CSR_INTPEND : 0);
        break;
    case DMA_ADDR:
        val = s->addr;
        break;
    case DMA_COUNT:
        val = s->count;
        break;
    default:
        val = s->test;
        break;
    }
    trace_sun_fas366_dma_regs_read(addr, val);
    return val;
}

static void fas366_dma_regs_write(void *opaque, hwaddr addr, uint64_t val,
                                  unsigned size)
{
    SunFAS366State *s = opaque;

    trace_sun_fas366_dma_regs_write(addr, val);
    switch (addr) {
    case DMA_CSR:
        if (val & CSR_RESET_FAS) {
            esp_hard_reset(&s->esp);
            s->fas_irq = false;
        }
        if (val & CSR_RESET) {
            s->csr &= ~CSR_ERRPEND;
            s->esp.dma_cb = NULL;
            val &= ~CSR_ENDVMA;
        }
        s->csr = (s->csr & CSR_READ_ONLY) | (val & ~CSR_READ_ONLY);
        fas366_update_irq(s);
        /* the FAS may have got its command first: this goes on with it */
        esp_dma_enable(&s->esp, 0, !!(s->csr & CSR_ENDVMA));
        break;
    case DMA_ADDR:
        s->addr = val;
        break;
    case DMA_COUNT:
        s->count = val;
        break;
    default:
        s->test = val;
        break;
    }
}

static const MemoryRegionOps fas366_dma_regs_ops = {
    .read = fas366_dma_regs_read,
    .write = fas366_dma_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static uint64_t fas366_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    SunFAS366State *s = opaque;

    return addr & 3 ? 0 : esp_reg_read(&s->esp, addr >> 2);
}

static void fas366_regs_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    SunFAS366State *s = opaque;

    if (!(addr & 3)) {
        esp_reg_write(&s->esp, addr >> 2, val);
    }
}

static const MemoryRegionOps fas366_regs_ops = {
    .read = fas366_regs_read,
    .write = fas366_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

static void *fas366_load_request(QEMUFile *f, SCSIRequest *req)
{
    ESPState *s = container_of(req->bus, ESPState, bus);

    scsi_req_ref(req);
    s->current_req = req;
    return s;
}

static const struct SCSIBusInfo fas366_scsi_info = {
    .tcq = false,
    .max_target = FAS366_TARGETS - 1,
    .max_lun = 7,

    .load_request = fas366_load_request,
    .transfer_data = esp_transfer_data,
    .complete = esp_command_complete,
    .cancel = esp_request_cancelled,
};

static void fas366_reset_hold(Object *obj, ResetType type)
{
    SunFAS366State *s = SUN_FAS366(obj);

    esp_hard_reset(&s->esp);
    s->esp.dma_enabled = 0;
    s->fas_irq = false;
    s->csr = 0;
    s->addr = 0;
    s->count = 0;
    s->test = 0;
}

static void fas366_realize(DeviceState *dev, Error **errp)
{
    SunFAS366State *s = SUN_FAS366(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    ESPState *esp = &s->esp;

    if (!s->dma_mr) {
        error_setg(errp, TYPE_SUN_FAS366 ": 'dma-mr' link must be set");
        return;
    }
    if (!qdev_realize(DEVICE(esp), NULL, errp)) {
        return;
    }
    address_space_init(&s->dma_as, s->dma_mr, "sun-fas366-dma");

    esp->chip_id = FAS366_CHIP_ID;
    esp->cfg2_mask = 0xff;
    esp->fas366 = true;
    esp->dma_memory_read = fas366_dma_read;
    esp->dma_memory_write = fas366_dma_write;
    esp->dma_opaque = s;
    esp->irq = qemu_allocate_irq(fas366_set_fas_irq, s, 0);

    memory_region_init_io(&s->dma_regs, OBJECT(dev), &fas366_dma_regs_ops, s,
                          "sun-fas366.dma", DMA_REGS_SIZE);
    sysbus_init_mmio(sbd, &s->dma_regs);
    memory_region_init_io(&s->fas_regs, OBJECT(dev), &fas366_regs_ops, s,
                          "sun-fas366.regs", FAS_REGS_SIZE);
    sysbus_init_mmio(sbd, &s->fas_regs);
    sysbus_init_irq(sbd, &s->irq);

    scsi_bus_init(&esp->bus, sizeof(esp->bus), dev, &fas366_scsi_info);
}

static void fas366_instance_init(Object *obj)
{
    SunFAS366State *s = SUN_FAS366(obj);

    object_initialize_child(obj, "esp", &s->esp, TYPE_ESP);
}

static const Property fas366_properties[] = {
    DEFINE_PROP_LINK("dma-mr", SunFAS366State, dma_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static const VMStateDescription vmstate_fas366 = {
    .name = TYPE_SUN_FAS366,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = esp_pre_save,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(fas_irq, SunFAS366State),
        VMSTATE_UINT32(csr, SunFAS366State),
        VMSTATE_UINT32(addr, SunFAS366State),
        VMSTATE_UINT32(count, SunFAS366State),
        VMSTATE_UINT32(test, SunFAS366State),
        VMSTATE_BOOL(esp.fifo_wr_half, SunFAS366State),
        VMSTATE_BOOL(esp.fifo_rd_half, SunFAS366State),
        VMSTATE_UINT8(esp.mig_version_id, SunFAS366State),
        VMSTATE_STRUCT(esp, SunFAS366State, 0, vmstate_esp, ESPState),
        VMSTATE_END_OF_LIST()
    }
};

static void fas366_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = fas366_realize;
    dc->vmsd = &vmstate_fas366;
    dc->desc = "FAS366 wide SCSI with SBus DMA";
    dc->user_creatable = false;
    device_class_set_props(dc, fas366_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    rc->phases.hold = fas366_reset_hold;
}

static const TypeInfo fas366_info = {
    .name          = TYPE_SUN_FAS366,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SunFAS366State),
    .instance_init = fas366_instance_init,
    .class_init    = fas366_class_init,
};

static void fas366_register_types(void)
{
    type_register_static(&fas366_info);
}

type_init(fas366_register_types)
