/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The VME bus of a Sequent Symmetry
 *
 * The SSM has the bridge. The processors see VME through a window of 32 MB:
 * the first MB has the registers, and each of the other 16 KB pieces shows
 * the VME address that its map register says. VME cards see the memory
 * through a window of 1 MB, in pieces of 2 KB, with a map register each. A
 * table turns a VME interrupt (level and vector) into a SLIC message.
 *
 * The names are those of Sequent's ssm_vme.h and ssm_misc.h; the rest is
 * what the DYNIX/ptx kernel does with the bridge.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/misc/vme.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "system/address-spaces.h"
#include "trace.h"

#define WINDOW_SIZE     (32 * MiB)
#define WINDOW_BASE     0x82000000      /* of window number 0 */

/* In the window */
#define V2S_REGS        0x10000         /* 4 sets, 0x4000 bytes apart */
#define V2S_GAP         0x4000
#define V2S_MAPS        512
#define V2S_MAP_SIZE    2048
#define S2V_REGS        0x20000
#define S2V_1ST_MAP     64
#define S2V_MAPS        2048
#define S2V_MAP_SIZE    16384
#define PIC_REGS        (0x7f << 13)
#define PIC_BCR_NARROW  0x4c
#define PIC_BCR_WIDE    0x6c
#define PIC_BCR_EMPTY   0x10
#define PIC_BCR_ACK     0x01

#define MAP_HIT         0x01
#define MAP_ROTATE      0x06            /* 0: a byte keeps its address */

#define V2S_A24         1
#define V2S_A32_LO      2
#define V2S_A32_HI      3
#define V2S_SETS        4
#define IO_WINDOW       0x100000        /* where the cards see the memory */
#define IO_WINSIZE      0x100000

/* VME commands of the SSM */
#define SM_SET          0x01
#define SM_CLR_MAP      0x10
#define SM_GEN_VME      0x11
#define SM_MAP_RDY      0x12
#define SM_SET_WINDOW   0x13
#define SM_SET_OFF      0x14

#define LEVELS          8

typedef struct VMEIntr {
    uint8_t dest, vec, bin;
    bool used;
} VMEIntr;

struct SequentVMEState {
    SysBusDevice parent_obj;

    SequentSLICBus *slic;
    MemoryRegion window;
    VMEBus bus;
    uint32_t compare;
    uint32_t v2s[V2S_SETS][V2S_MAPS];
    uint32_t s2v[S2V_MAPS];
    VMEIntr intr[LEVELS][256];
};

/* From the processors to VME */

static MemTxResult vme_access(SequentVMEState *s, hwaddr addr, void *buf,
                              unsigned size, bool is_write)
{
    uint32_t map = s->s2v[addr / S2V_MAP_SIZE];
    uint32_t vaddr = (map & -S2V_MAP_SIZE) | (addr & (S2V_MAP_SIZE - 1));
    uint8_t am = map >> 8 & 0x3f;
    MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;
    MemTxResult r = MEMTX_DECODE_ERROR;

    if (map & MAP_HIT) {
        if (VME_AM_IS_A16(am)) {
            r = address_space_rw(&s->bus.as16, vaddr & 0xffff, attrs, buf,
                                 size, is_write);
        } else if (VME_AM_IS_A24(am)) {
            r = address_space_rw(&s->bus.as24, vaddr & 0xffffff, attrs, buf,
                                 size, is_write);
        }
        if (map & MAP_ROTATE && r == MEMTX_OK) {
            qemu_log_mask(LOG_UNIMP, "sequent-vme: map 0x%08x moves bytes\n",
                          map);
        }
    }
    trace_sequent_vme_access(is_write ? "write" : "read", vaddr, am, size,
                             r == MEMTX_OK);
    if (r != MEMTX_OK) {
        sequent_slicbus_bus_error(s->slic);
    }
    return r;
}

static uint32_t *vme_register(SequentVMEState *s, hwaddr addr)
{
    if (addr == 0) {
        return &s->compare;
    }
    if (addr >= V2S_REGS && addr < V2S_REGS + V2S_SETS * V2S_GAP) {
        unsigned set = (addr - V2S_REGS) / V2S_GAP;
        unsigned n = (addr - V2S_REGS) % V2S_GAP / 4;

        return n < V2S_MAPS ? &s->v2s[set][n] : NULL;
    }
    if (addr >= S2V_REGS && addr < S2V_REGS + S2V_MAPS * 4) {
        return &s->s2v[(addr - S2V_REGS) / 4];
    }
    return NULL;
}

static uint64_t vme_window_read(void *opaque, hwaddr addr, unsigned size)
{
    SequentVMEState *s = opaque;
    uint32_t *reg;
    uint8_t buf[8];                 /* room for all that ld/stn_le_p take */

    if (addr >= S2V_1ST_MAP * S2V_MAP_SIZE) {
        memset(buf, 0xff, sizeof(buf));
        if (vme_access(s, addr, buf, size, false) != MEMTX_OK) {
            return MAKE_64BIT_MASK(0, size * 8);
        }
        return ldn_le_p(buf, size);
    }
    if (addr == PIC_REGS + PIC_BCR_WIDE || addr == PIC_REGS + PIC_BCR_NARROW) {
        return PIC_BCR_EMPTY | PIC_BCR_ACK;     /* nothing waits in buffers */
    }
    reg = vme_register(s, addr);
    return reg ? *reg : 0;
}

static void vme_window_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    SequentVMEState *s = opaque;
    uint32_t *reg;
    uint8_t buf[8];                 /* room for all that ld/stn_le_p take */

    if (addr >= S2V_1ST_MAP * S2V_MAP_SIZE) {
        stn_le_p(buf, size, val);
        vme_access(s, addr, buf, size, true);
        return;
    }
    reg = vme_register(s, addr);
    if (reg) {
        *reg = val;
    }
}

static const MemoryRegionOps vme_window_ops = {
    .read = vme_window_read,
    .write = vme_window_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

void sequent_vme_set_window(SequentVMEState *s, uint32_t phys)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(s);

    phys &= -WINDOW_SIZE;
    trace_sequent_vme_window(phys);
    if (phys < WINDOW_BASE) {
        memory_region_set_enabled(&s->window, false);
    } else {
        sysbus_mmio_map(sbd, 0, phys);
        memory_region_set_enabled(&s->window, true);
    }
}

/* From a card to the memory */

static MemTxResult vme_dma(VMEBus *bus, uint8_t am, uint32_t addr, void *buf,
                           uint32_t len, bool to_memory)
{
    SequentVMEState *s = container_of(bus, SequentVMEState, bus);
    unsigned set = V2S_A24;

    if (VME_AM_IS_A32(am)) {
        set = addr & 0x80000000 ? V2S_A32_HI : V2S_A32_LO;
        addr &= 0x7fffffff;
    } else if (!VME_AM_IS_A24(am)) {
        return MEMTX_DECODE_ERROR;
    }
    while (len) {
        uint32_t off = addr % V2S_MAP_SIZE;
        uint32_t n = MIN(len, V2S_MAP_SIZE - off), map;
        MemTxResult r;

        if (addr < IO_WINDOW || addr >= IO_WINDOW + IO_WINSIZE) {
            return MEMTX_DECODE_ERROR;
        }
        map = s->v2s[set][(addr - IO_WINDOW) / V2S_MAP_SIZE];
        if (!(map & MAP_HIT)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "sequent-vme: no map for DMA at 0x%06x\n", addr);
            return MEMTX_DECODE_ERROR;
        }
        if (map & MAP_ROTATE) {
            qemu_log_mask(LOG_UNIMP, "sequent-vme: map 0x%08x moves bytes\n",
                          map);
        }
        r = address_space_rw(&address_space_memory,
                             (map & -V2S_MAP_SIZE) + off,
                             MEMTXATTRS_UNSPECIFIED, buf, n, to_memory);
        if (r != MEMTX_OK) {
            return r;
        }
        buf += n;
        addr += n;
        len -= n;
    }
    return MEMTX_OK;
}

static void vme_interrupt(VMEBus *bus, unsigned level, uint8_t vector)
{
    SequentVMEState *s = container_of(bus, SequentVMEState, bus);
    VMEIntr *v = &s->intr[level % LEVELS][vector];

    trace_sequent_vme_interrupt(level, vector, v->used);
    if (v->used) {
        sequent_slicbus_mintr(s->slic, v->dest, v->bin, v->vec);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sequent-vme: no map for interrupt %u, vector 0x%02x\n",
                      level, vector);
    }
}

bool sequent_vme_command(SequentVMEState *s, uint8_t cmd, uint32_t un)
{
    uint8_t b[8];
    VMEIntr *v;

    address_space_read(&address_space_memory, un, MEMTXATTRS_UNSPECIFIED, b,
                       sizeof(b));
    switch (cmd) {
    case SM_SET:                        /* struct vme_imap */
        v = &s->intr[b[1] % LEVELS][b[2]];
        v->dest = b[3];
        v->vec = b[4];
        v->bin = b[5] & 7;
        v->used = true;
        trace_sequent_vme_map(b[1], b[2], v->dest, v->bin, v->vec);
        return true;
    case SM_CLR_MAP:
        memset(s->intr, 0, sizeof(s->intr));
        return true;
    case SM_MAP_RDY:
        return true;
    case SM_SET_WINDOW:
        sequent_vme_set_window(s, WINDOW_BASE + b[6] * WINDOW_SIZE);
        return true;
    case SM_SET_OFF:
        sequent_vme_set_window(s, 0);
        return true;
    default:
        return false;
    }
}

static void vme_reset_hold(Object *obj, ResetType type)
{
    SequentVMEState *s = SEQUENT_VME(obj);

    s->compare = 0;
    memset(s->v2s, 0, sizeof(s->v2s));
    memset(s->s2v, 0, sizeof(s->s2v));
    memset(s->intr, 0, sizeof(s->intr));
    memory_region_set_enabled(&s->window, false);
}

static void vme_realize(DeviceState *dev, Error **errp)
{
    SequentVMEState *s = SEQUENT_VME(dev);
    VMEBus *bus = &s->bus;

    if (!s->slic) {
        error_setg(errp, "the VME bridge needs a SLIC bus");
        return;
    }
    memory_region_init_io(&s->window, OBJECT(dev), &vme_window_ops, s,
                          TYPE_SEQUENT_VME, WINDOW_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->window);

    qbus_init(bus, sizeof(*bus), TYPE_VME_BUS, dev, "vme.0");
    memory_region_init(&bus->a16, OBJECT(dev), "vme.a16", 64 * KiB);
    memory_region_init(&bus->a24, OBJECT(dev), "vme.a24", 16 * MiB);
    address_space_init(&bus->as16, &bus->a16, "vme.a16");
    address_space_init(&bus->as24, &bus->a24, "vme.a24");
    bus->dma = vme_dma;
    bus->interrupt = vme_interrupt;
}

static const Property vme_properties[] = {
    DEFINE_PROP_LINK("slic", SequentVMEState, slic, TYPE_SEQUENT_SLICBUS,
                     SequentSLICBus *),
};

static const VMStateDescription vmstate_vme = {
    .name = TYPE_SEQUENT_VME,
    .unmigratable = 1,
};

static void vme_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = vme_realize;
    dc->vmsd = &vmstate_vme;
    dc->desc = "Sequent VME bridge";
    dc->user_creatable = false;
    rc->phases.hold = vme_reset_hold;
    device_class_set_props(dc, vme_properties);
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
}

static void vme_device_class_init(ObjectClass *klass, const void *data)
{
    DEVICE_CLASS(klass)->bus_type = TYPE_VME_BUS;
}

static const TypeInfo vme_types[] = {
    {
        .name = TYPE_VME_BUS,
        .parent = TYPE_BUS,
        .instance_size = sizeof(VMEBus),
    },
    {
        .name = TYPE_VME_DEVICE,
        .parent = TYPE_DEVICE,
        .instance_size = sizeof(VMEDevice),
        .class_init = vme_device_class_init,
        .abstract = true,
    },
    {
        .name = TYPE_SEQUENT_VME,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(SequentVMEState),
        .class_init = vme_class_init,
    },
};

DEFINE_TYPES(vme_types)
