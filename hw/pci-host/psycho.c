/*
 * Sun Psycho (U2P): the UPA to PCI bridge of the UltraSPARC-II machines
 * (Ultra 60, Ultra 80, Enterprise 250, 420R and 450)
 *
 * It has two PCI buses, A (66 MHz) and B (33 MHz), one IOMMU and a streaming
 * buffer for each, the interrupt mapping and clear registers that turn
 * interrupt lines into UPA interrupt vectors, and two 1 MHz counters.
 *
 * The register layout is in NetBSD's sys/arch/sparc64/dev/psychoreg.h and
 * the use of it in Linux' arch/sparc/kernel/pci_psycho.c. It is close to that
 * of the SYSIO (hw/sparc64/sun4u_sysio.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "cpu.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pci_device.h"
#include "hw/pci-host/psycho.h"
#include "hw/sparc/sparc64.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "trace.h"

#define UPA_PORTID          0x0000
#define PSYCHO_CSR          0x0010
#define UE_AFSR             0x0030
#define UE_AFAR             0x0038
#define CE_AFSR             0x0040
#define CE_AFAR             0x0048
#define IOMMU_REGS          0x0200
#define SLOT_IMAP           0x0c00  /* to 0x0c38: A 0-3, B 0-3 */
#define OBIO_IMAP           0x1000  /* to 0x10a0, ino 0x20 on */
#define GFX_IMAP            0x1098
#define SLOT_ICLR           0x1400  /* to 0x14f8, ino 0 on */
#define OBIO_ICLR           0x1800  /* to 0x1890, ino 0x20 on */
#define TIMER_REGS          0x1c00  /* to 0x1c18 */
#define PCI_REGS(bus)       (0x2000 + (bus) * 0x2000)
#define PCI_CSR             0x000
#define PCI_AFSR            0x010
#define PCI_AFAR            0x018
#define STRBUF_PFLUSH       0x808
#define STRBUF_FSYNC        0x810
#define SLOT_INT_DIAG       0xa800
#define OBIO_INT_DIAG       0xa808

#define PSYCHO_PORT         0x1fULL     /* its UPA port, and its IGN */
#define PSYCHO_IMPL         0ULL
#define PSYCHO_VERSION      4ULL

#define IMAP_VALID          0x80000000U
#define IMAP_TID_SHIFT      26
#define IMAP_TID_MASK       0x7c000000U
#define IMAP_WMASK          (IMAP_VALID | IMAP_TID_MASK)
#define IMAP_VECTOR_MASK    0x7ff

#define TIMER_IEN           0x80000000U
#define TIMER_RELOAD        0x40000000U
#define TIMER_PERIODIC      0x20000000U
#define TIMER_COUNT_MASK    0x1fffffffU

/* The error bits of a PCI bus' control register are write-one-to-clear */
#define PCI_CSR_W1C         0x0000000c00000000ULL

/* Of the host bridge's configuration space: its bus, the last one below */
#define PBM_CFG_BUSNO       0x40
#define PBM_CFG_SUBBUSNO    0x41

#define TYPE_PSYCHO_PCI_BUS "sun4u-psycho-bus"
#define TYPE_PSYCHO_PCI     "sun4u-psycho-pci"

#define INO_BIT(ino)        (1ULL << (ino))
#define GFX_INOS            (INO_BIT(PSYCHO_INO_GFX0) | \
                             INO_BIT(PSYCHO_INO_GFX1))

static uint32_t psycho_imap(PsychoState *s, unsigned ino)
{
    if (ino < 0x20) {
        return s->regs[(SLOT_IMAP >> 3) + (ino >> 2)];
    }
    if (ino <= PSYCHO_INO_GFX1) {
        return s->regs[(OBIO_IMAP >> 3) + ino - 0x20];
    }
    return 0;
}

/*
 * Each ino is idle, received or pending. One that is up, idle and enabled
 * sends its vector to the CPU its mapping register names. A CPU that still
 * has a vector in its receive register refuses it, and the Psycho tries
 * again once the CPU has taken that one. The ino then stays pending until
 * the guest writes its clear register. The UPA graphics cards have none:
 * each of their pulses is one vector, and the guest sets all of it.
 */
static void psycho_update_irqs(PsychoState *s)
{
    uint64_t ready = (s->irq_in | s->latched) & ~s->pending;

    for (unsigned n = 1; ready && n <= PSYCHO_NUM_INO; n++) {
        unsigned ino = (s->last + n) % PSYCHO_NUM_INO;
        uint32_t imap;
        unsigned tid, vector;

        if (!(ready & INO_BIT(ino))) {
            continue;
        }
        ready &= ~INO_BIT(ino);
        imap = psycho_imap(s, ino);
        tid = (imap & IMAP_TID_MASK) >> IMAP_TID_SHIFT;
        if (!(imap & IMAP_VALID) || tid >= PSYCHO_MAX_CPUS || !s->cpu[tid]) {
            continue;
        }
        vector = GFX_INOS & INO_BIT(ino) ? imap & IMAP_VECTOR_MASK :
                                           (PSYCHO_PORT << 6) | ino;
        if (sparc64_cpu_send_ivec(s->cpu[tid], vector, 0, 0)) {
            trace_psycho_ivec(ino, tid);
            if (!(GFX_INOS & INO_BIT(ino))) {
                s->pending |= INO_BIT(ino);
            }
            s->latched &= ~INO_BIT(ino);
            s->last = ino;
        }
    }
}

static void psycho_set_irq(void *opaque, int ino, int level)
{
    PsychoState *s = opaque;

    trace_psycho_set_irq(ino, level);
    if (!((GFX_INOS | INO_BIT(PSYCHO_INO_PFAIL)) & INO_BIT(ino))) {
        s->irq_in = deposit64(s->irq_in, ino, 1, !!level);
    } else if (level) {
        /* the graphics cards, and the power button: a pulse */
        s->latched |= INO_BIT(ino);
    }
    if (level) {
        psycho_update_irqs(s);
    }
}

static void psycho_ivec_taken(void *opaque, int n, int level)
{
    if (level) {
        psycho_update_irqs(opaque);
    }
}

static void psycho_clear_ino(PsychoState *s, unsigned ino, uint64_t state)
{
    /* 0 idle, 1 received, 3 pending: OpenBoot and the kernels write 0 */
    if ((state & 3) == 3) {
        s->pending |= INO_BIT(ino);
    } else {
        s->pending &= ~INO_BIT(ino);
        s->latched = deposit64(s->latched, ino, 1, (state & 3) == 1);
    }
    psycho_update_irqs(s);
}

static uint64_t psycho_ino_states(PsychoState *s, unsigned first, unsigned n)
{
    uint64_t val = 0;

    for (unsigned i = 0; i < n; i++) {
        uint64_t bit = INO_BIT(first + i);

        val |= (s->pending & bit ? 3ULL :
                (s->irq_in | s->latched) & bit ? 1ULL : 0ULL) << (i * 2);
    }
    return val;
}

/* The counters: 29 bits at 1 MHz, against a limit */
static uint32_t psycho_timer_period(PsychoTimer *t)
{
    uint32_t limit = t->limit & TIMER_COUNT_MASK;

    /* without PERIODIC the count goes past the limit, to its full width */
    if (!(t->limit & TIMER_PERIODIC) || !limit) {
        return TIMER_COUNT_MASK + 1;
    }
    return limit;
}

static uint32_t psycho_timer_count(PsychoTimer *t)
{
    int64_t us = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->epoch) / 1000;

    return us % psycho_timer_period(t);
}

/*
 * OpenBoot has the CPU's clock from %tick over a wait of 64 ms, and Solaris
 * takes it from there. The main loop wakes up one or two ms late, some
 * percent of that. So wake up early from a long wait, and pass through the
 * main loop without sleeping for the last few ms.
 */
#define TIMER_LONG_WAIT_NS  (15 * SCALE_MS)
#define TIMER_EARLY_NS      (4 * SCALE_MS)

static void psycho_timer_arm(PsychoTimer *t)
{
    uint32_t limit = t->limit & TIMER_COUNT_MASK;
    uint32_t period = psycho_timer_period(t);
    int64_t us, next;

    if (!(t->limit & TIMER_IEN) || !limit) {
        timer_del(t->timer);
        return;
    }
    us = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->epoch) / 1000;
    next = us - us % period + limit;
    if (next <= us) {
        next += period;
    }
    t->due = t->epoch + next * 1000;
    if (t->due - qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) > TIMER_LONG_WAIT_NS) {
        timer_mod(t->timer, t->due - TIMER_EARLY_NS);
    } else {
        timer_mod(t->timer, t->due);
    }
}

static void psycho_timer_cb(void *opaque)
{
    PsychoTimer *t = opaque;
    PsychoState *s = t->psycho;

    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (now < t->due) {
        timer_mod(t->timer, now);
        return;
    }
    s->latched |= 1ULL << (PSYCHO_INO_TIMER0 + (t - s->timer));
    psycho_timer_arm(t);
    psycho_update_irqs(s);
}

static uint64_t psycho_read_reg(PsychoState *s, hwaddr addr)
{
    switch (addr) {
    case SLOT_INT_DIAG:
        return psycho_ino_states(s, 0, 0x20);
    case OBIO_INT_DIAG:
        return psycho_ino_states(s, 0x20, 0x13);
    case TIMER_REGS:
    case TIMER_REGS + 0x10:
        return psycho_timer_count(&s->timer[(addr - TIMER_REGS) >> 4]);
    case TIMER_REGS + 0x08:
    case TIMER_REGS + 0x18:
        return s->timer[(addr - TIMER_REGS) >> 4].limit;
    default:
        return s->regs[addr >> 3];
    }
}

/* The registers have 64 bits. Software may use a half at a time */
static uint64_t psycho_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t val = psycho_read_reg(opaque, addr & ~7ULL);

    if (size == 4) {
        val = addr & 4 ? (uint32_t)val : val >> 32;
    }
    trace_psycho_read(addr, val, size);
    return val;
}

static void psycho_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    PsychoState *s = opaque;
    uint64_t *reg = &s->regs[addr >> 3];
    PsychoTimer *t;

    trace_psycho_write(addr, val, size);
    if (size == 4) {
        /* the other half keeps its value, but not as bits to clear */
        val = addr & 4 ? val : val << 32;
        if (addr >= SLOT_IMAP && addr < PCI_REGS(0) && !(addr & 4)) {
            return;
        }
        addr &= ~7ULL;
    }

    switch (addr) {
    case UPA_PORTID:
    case UE_AFAR:
    case CE_AFAR:
    case SLOT_INT_DIAG:
    case OBIO_INT_DIAG:
    case PCI_REGS(PSYCHO_BUS_A) + PCI_AFAR:
    case PCI_REGS(PSYCHO_BUS_B) + PCI_AFAR:
        break;
    case PSYCHO_CSR:
        /* bits 1 and 2 are errors, which nothing here sets: write 1 to clear */
        *reg = (*reg & ~0xfULL) | (val & 0x9);
        break;
    case UE_AFSR:
    case CE_AFSR:
        *reg &= ~(val & 0xfc00000000000000ULL);
        break;
    case PCI_REGS(PSYCHO_BUS_A) + PCI_AFSR:
    case PCI_REGS(PSYCHO_BUS_B) + PCI_AFSR:
        *reg &= ~(val & 0xff00000000000000ULL);
        break;
    case PCI_REGS(PSYCHO_BUS_A) + PCI_CSR:
    case PCI_REGS(PSYCHO_BUS_B) + PCI_CSR:
        /* nothing here sets the error bits */
        *reg = val & ~PCI_CSR_W1C;
        break;
    case PCI_REGS(PSYCHO_BUS_A) + STRBUF_PFLUSH:
    case PCI_REGS(PSYCHO_BUS_B) + STRBUF_PFLUSH:
        /* DVMA writes reach memory at once: there is nothing to flush */
        break;
    case PCI_REGS(PSYCHO_BUS_A) + STRBUF_FSYNC:
    case PCI_REGS(PSYCHO_BUS_B) + STRBUF_FSYNC:
        /* The flush is done: say so where the guest waits for it */
        address_space_stl_be(&address_space_memory, val & ~3ULL, 1,
                             MEMTXATTRS_UNSPECIFIED, NULL);
        break;
    case SLOT_IMAP ... SLOT_IMAP + 0x38:
    case OBIO_IMAP ... OBIO_IMAP + 0x90:
        *reg = (*reg & ~(uint64_t)IMAP_WMASK) | (val & IMAP_WMASK);
        psycho_update_irqs(s);
        break;
    case GFX_IMAP:
    case GFX_IMAP + 8:
        *reg = val & (IMAP_WMASK | IMAP_VECTOR_MASK);
        psycho_update_irqs(s);
        break;
    case SLOT_ICLR ... SLOT_ICLR + 0xf8:
        psycho_clear_ino(s, (addr - SLOT_ICLR) >> 3, val);
        break;
    case OBIO_ICLR ... OBIO_ICLR + 0x90:
        psycho_clear_ino(s, 0x20 + ((addr - OBIO_ICLR) >> 3), val);
        break;
    case TIMER_REGS:
    case TIMER_REGS + 0x10:
        t = &s->timer[(addr - TIMER_REGS) >> 4];
        t->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                   (int64_t)(val & TIMER_COUNT_MASK) * 1000;
        psycho_timer_arm(t);
        break;
    case TIMER_REGS + 0x08:
    case TIMER_REGS + 0x18:
        {
            uint32_t count;

            t = &s->timer[(addr - TIMER_REGS) >> 4];
            count = val & TIMER_RELOAD ? 0 : psycho_timer_count(t);
            t->limit = val;
            t->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                       (int64_t)count * 1000;
            psycho_timer_arm(t);
        }
        break;
    default:
        /* the ECC control, the diagnostics */
        *reg = val;
        break;
    }
}

static const MemoryRegionOps psycho_ops = {
    .read = psycho_read,
    .write = psycho_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

/* The configuration space of both buses: the bus number says which */
static PCIBus *psycho_config_bus(PsychoState *s, hwaddr addr)
{
    for (int i = 0; i < 2; i++) {
        PCIBus *bus = PCI_HOST_BRIDGE(&s->pbm[i])->bus;

        if (pci_find_device(bus, extract32(addr, 16, 8),
                            extract32(addr, 8, 8))) {
            return bus;
        }
    }
    return NULL;
}

static uint64_t psycho_config_read(void *opaque, hwaddr addr, unsigned size)
{
    PCIBus *bus = psycho_config_bus(opaque, addr);
    uint32_t val = bus ? pci_data_read(bus, addr, size) :
                         MAKE_64BIT_MASK(0, size * 8);

    trace_psycho_config_read(addr, val, size);
    return val;
}

static void psycho_config_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    PCIBus *bus = psycho_config_bus(opaque, addr);

    trace_psycho_config_write(addr, val, size);
    if (bus) {
        pci_data_write(bus, addr, val, size);
    }
}

static const MemoryRegionOps psycho_config_ops = {
    .read = psycho_config_read,
    .write = psycho_config_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void psycho_reset_hold(Object *obj, ResetType type)
{
    PsychoState *s = PSYCHO(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[UPA_PORTID >> 3] = 0xfc00000000000000ULL;
    s->regs[PSYCHO_CSR >> 3] = (PSYCHO_IMPL << 60) | (PSYCHO_VERSION << 56) |
                               (PSYCHO_PORT << 51) | (PSYCHO_PORT << 46);
    for (int i = 0; i < 8; i++) {
        s->regs[(SLOT_IMAP >> 3) + i] = (PSYCHO_PORT << 6) | (i << 2);
    }
    for (int ino = 0x20; ino < PSYCHO_INO_GFX0; ino++) {
        s->regs[(OBIO_IMAP >> 3) + ino - 0x20] = (PSYCHO_PORT << 6) | ino;
    }
    for (int i = 0; i < 2; i++) {
        s->timer[i].limit = 0;
        s->timer[i].epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        timer_del(s->timer[i].timer);
    }
    /* the lines (irq_in) are the devices' own */
    s->latched = 0;
    s->pending = 0;
    s->last = PSYCHO_NUM_INO - 1;
}

PCIBus *psycho_pci_bus(PsychoState *s, unsigned bus)
{
    return PCI_HOST_BRIDGE(&s->pbm[bus])->bus;
}

void psycho_map_irq(PsychoState *s, unsigned bus, psycho_map_irq_fn fn)
{
    pci_bus_map_irqs(psycho_pci_bus(s, bus), fn);
}

static AddressSpace *psycho_pci_dma_iommu(PCIBus *bus, void *opaque, int devfn)
{
    PsychoPbm *pbm = opaque;

    return &pbm->dma_as;
}

/*
 * A device's 32-bit address goes through the IOMMU when bit 31 is set, and
 * to the memory of its own bus otherwise: a 53C875 fetches its script from
 * its own RAM like this. A 64-bit one with 0x3fff on top is a physical
 * address.
 */
static void psycho_init_dma(PsychoState *s, PsychoPbm *pbm)
{
    Object *obj = OBJECT(pbm);

    memory_region_init(&pbm->dma, obj, "psycho-dma", UINT64_MAX);
    memory_region_init_alias(&pbm->dma_peer, obj, "psycho-dma-peer",
                             &pbm->mem, 0, 0x80000000ULL);
    memory_region_add_subregion(&pbm->dma, 0, &pbm->dma_peer);
    memory_region_init_alias(&pbm->dma_iommu, obj, "psycho-dma-iommu",
                             MEMORY_REGION(&s->iommu->iommu), 0x80000000ULL,
                             0x80000000ULL);
    memory_region_add_subregion(&pbm->dma, 0x80000000ULL, &pbm->dma_iommu);
    memory_region_init_alias(&pbm->dma_bypass, obj, "psycho-dma-bypass",
                             get_system_memory(), 0, 1ULL << 41);
    memory_region_add_subregion(&pbm->dma, 0x3fffULL << 50,
                                &pbm->dma_bypass);
    address_space_init(&pbm->dma_as, &pbm->dma, "psycho-dma");
}

static const PCIIOMMUOps psycho_iommu_ops = {
    .get_address_space = psycho_pci_dma_iommu,
};

/* The slots as their pins are wired to the chip: A has device 1, B 2 to 5 */
static int psycho_map_irq_a(PCIDevice *dev, int pin)
{
    return ((PCI_SLOT(dev->devfn) - 1) & 3) << 2 | pin;
}

static int psycho_map_irq_b(PCIDevice *dev, int pin)
{
    return 0x10 | (((PCI_SLOT(dev->devfn) - 2) & 3) << 2) | pin;
}

static void psycho_pci_set_irq(void *opaque, int ino, int level)
{
    psycho_set_irq(opaque, ino, level);
}

static void psycho_realize(DeviceState *dev, Error **errp)
{
    PsychoState *s = PSYCHO(dev);

    if (!s->iommu) {
        error_setg(errp, "sun4u-psycho: the 'iommu' link is not set");
        return;
    }
    memory_region_add_subregion_overlap(&s->mmio, IOMMU_REGS,
                    sysbus_mmio_get_region(SYS_BUS_DEVICE(s->iommu), 0), 1);

    for (int i = 0; i < 2; i++) {
        PsychoPbm *pbm = &s->pbm[i];
        PCIHostState *phb = PCI_HOST_BRIDGE(pbm);

        phb->bus = pci_register_root_bus(DEVICE(pbm), i ? "pciB" : "pciA",
                                         psycho_pci_set_irq,
                                         i ? psycho_map_irq_b :
                                             psycho_map_irq_a,
                                         s, &pbm->mem, &pbm->io, 0,
                                         PSYCHO_NUM_INO,
                                         TYPE_PSYCHO_PCI_BUS);
        psycho_init_dma(s, pbm);
        pci_setup_iommu(phb->bus, &psycho_iommu_ops, pbm);
        if (!sysbus_realize(SYS_BUS_DEVICE(pbm), errp)) {
            return;
        }
        pci_create_simple(phb->bus, 0, TYPE_PSYCHO_PCI);
    }
}

static void psycho_init(Object *obj)
{
    PsychoState *s = PSYCHO(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mmio, obj, &psycho_ops, s, "sun4u-psycho",
                          PSYCHO_REGS_SIZE);
    sysbus_init_mmio(sbd, &s->mmio);
    memory_region_init_io(&s->config, obj, &psycho_config_ops, s,
                          "sun4u-psycho-config", 0x1000000);
    sysbus_init_mmio(sbd, &s->config);
    for (int i = 0; i < 2; i++) {
        PsychoPbm *pbm = &s->pbm[i];

        object_initialize_child(obj, i ? "pbm-b" : "pbm-a", pbm,
                                TYPE_PSYCHO_PBM);
        pbm->psycho = s;
        pbm->id = i;
        pbm->busno = i ? 0 : 1;
        memory_region_init(&pbm->mem, OBJECT(pbm), "psycho-pci-mem",
                           0x80000000ULL);
        memory_region_init(&pbm->io, OBJECT(pbm), "psycho-pci-io", 0x10000);
    }
    /* 2 and 3: the I/O space of A and B; 4 and 5: their memory */
    sysbus_init_mmio(sbd, &s->pbm[0].io);
    sysbus_init_mmio(sbd, &s->pbm[1].io);
    sysbus_init_mmio(sbd, &s->pbm[0].mem);
    sysbus_init_mmio(sbd, &s->pbm[1].mem);

    qdev_init_gpio_in(DEVICE(obj), psycho_set_irq, PSYCHO_NUM_INO);
    qdev_init_gpio_in_named(DEVICE(obj), psycho_ivec_taken, "ivec-taken",
                            PSYCHO_MAX_CPUS);
    for (int i = 0; i < 2; i++) {
        s->timer[i].psycho = s;
        s->timer[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, psycho_timer_cb,
                                         &s->timer[i]);
    }
}

static int psycho_post_load(void *opaque, int version_id)
{
    PsychoState *s = opaque;

    psycho_timer_arm(&s->timer[0]);
    psycho_timer_arm(&s->timer[1]);
    return 0;
}

static const VMStateDescription vmstate_psycho_timer = {
    .name = "sun4u-psycho/timer",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(limit, PsychoTimer),
        VMSTATE_INT64(epoch, PsychoTimer),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_psycho = {
    .name = "sun4u-psycho",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = psycho_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(regs, PsychoState, PSYCHO_REGS_SIZE / 8),
        VMSTATE_STRUCT_ARRAY(timer, PsychoState, 2, 1, vmstate_psycho_timer,
                             PsychoTimer),
        VMSTATE_UINT64(irq_in, PsychoState),
        VMSTATE_UINT64(latched, PsychoState),
        VMSTATE_UINT64(pending, PsychoState),
        VMSTATE_UINT32(last, PsychoState),
        VMSTATE_UINT8(pbm[0].busno, PsychoState),
        VMSTATE_UINT8(pbm[1].busno, PsychoState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property psycho_properties[] = {
    DEFINE_PROP_LINK("iommu", PsychoState, iommu, TYPE_SUN4U_IOMMU,
                     IOMMUState *),
    DEFINE_PROP_LINK("cpu0", PsychoState, cpu[0], TYPE_SPARC_CPU, SPARCCPU *),
    DEFINE_PROP_LINK("cpu1", PsychoState, cpu[1], TYPE_SPARC_CPU, SPARCCPU *),
    DEFINE_PROP_LINK("cpu2", PsychoState, cpu[2], TYPE_SPARC_CPU, SPARCCPU *),
    DEFINE_PROP_LINK("cpu3", PsychoState, cpu[3], TYPE_SPARC_CPU, SPARCCPU *),
};

static void psycho_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Sun Psycho UPA to PCI bridge";
    dc->realize = psycho_realize;
    dc->vmsd = &vmstate_psycho;
    dc->user_creatable = false;
    rc->phases.hold = psycho_reset_hold;
    device_class_set_props(dc, psycho_properties);
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
}

/* A PCI bus of the Psycho */
static const char *psycho_pbm_root_bus_path(PCIHostState *phb, PCIBus *bus)
{
    return PSYCHO_PBM(phb)->id ? "0000:00" : "0000:80";
}

static void psycho_pbm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIHostBridgeClass *hc = PCI_HOST_BRIDGE_CLASS(klass);

    hc->root_bus_path = psycho_pbm_root_bus_path;
    dc->fw_name = "pci";
    dc->user_creatable = false;
}

static int psycho_bus_num(PCIBus *bus)
{
    return PSYCHO_PBM(BUS(bus)->parent)->busno;
}

static void psycho_bus_class_init(ObjectClass *klass, const void *data)
{
    PCI_BUS_CLASS(klass)->bus_num = psycho_bus_num;
}

/* The Psycho as a device on each of its buses */
static void psycho_pci_config_write(PCIDevice *d, uint32_t addr, uint32_t val,
                                    int len)
{
    pci_default_write_config(d, addr, val, len);
    if (ranges_overlap(addr, len, PBM_CFG_BUSNO, 1)) {
        PSYCHO_PBM(BUS(pci_get_bus(d))->parent)->busno =
            d->config[PBM_CFG_BUSNO];
    }
}

static void psycho_pci_reset(DeviceState *dev)
{
    PCIDevice *d = PCI_DEVICE(dev);
    PsychoPbm *pbm = PSYCHO_PBM(BUS(pci_get_bus(d))->parent);

    pbm->busno = pbm->id ? 0 : 1;
    d->config[PBM_CFG_BUSNO] = pbm->busno;
    d->config[PBM_CFG_SUBBUSNO] = pbm->busno;
    pci_set_word(d->config + PCI_COMMAND,
                 PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
}

static void psycho_pci_realize(PCIDevice *d, Error **errp)
{
    pci_set_word(d->config + PCI_STATUS,
                 PCI_STATUS_FAST_BACK | PCI_STATUS_DEVSEL_MEDIUM);
    d->wmask[PBM_CFG_BUSNO] = 0xff;
    d->wmask[PBM_CFG_SUBBUSNO] = 0xff;
}

static void psycho_pci_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);

    k->realize = psycho_pci_realize;
    k->config_write = psycho_pci_config_write;
    k->vendor_id = PCI_VENDOR_ID_SUN;
    k->device_id = PCI_DEVICE_ID_SUN_PSYCHO;
    k->class_id = PCI_CLASS_BRIDGE_HOST;
    device_class_set_legacy_reset(dc, psycho_pci_reset);
    dc->user_creatable = false;
    dc->vmsd = &vmstate_pci_device;
}

static const TypeInfo psycho_types[] = {
    {
        .name          = TYPE_PSYCHO,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(PsychoState),
        .instance_init = psycho_init,
        .class_init    = psycho_class_init,
    }, {
        .name          = TYPE_PSYCHO_PBM,
        .parent        = TYPE_PCI_HOST_BRIDGE,
        .instance_size = sizeof(PsychoPbm),
        .class_init    = psycho_pbm_class_init,
    }, {
        .name          = TYPE_PSYCHO_PCI_BUS,
        .parent        = TYPE_PCI_BUS,
        .class_init    = psycho_bus_class_init,
    }, {
        .name          = TYPE_PSYCHO_PCI,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(PCIDevice),
        .class_init    = psycho_pci_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};

DEFINE_TYPES(psycho_types)
