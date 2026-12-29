/*
 * QEMU Ultrasparc Sabre PCI host (PBM)
 *
 * Copyright (c) 2006 Fabrice Bellard
 * Copyright (c) 2012,2013 Artyom Tarasenko
 * Copyright (c) 2018 Mark Cave-Ayland
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_host.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_bus.h"
#include "hw/core/irq.h"
#include "hw/pci-bridge/simba.h"
#include "hw/pci-host/sabre.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "trace.h"

/*
 * Chipset docs:
 * PBM: "UltraSPARC IIi User's Manual",
 * https://web.archive.org/web/20030403110020/http://www.sun.com/processors/manuals/805-0087.pdf
 */

#define PBM_PCI_IMR_MASK    0x7fffffff
#define PBM_PCI_IMR_ENABLED 0x80000000

#define POR          (1U << 31)
#define SOFT_POR     (1U << 30)
#define SOFT_XIR     (1U << 29)
#define BTN_POR      (1U << 28)
#define BTN_XIR      (1U << 27)
#define RESET_MASK   0xf8000000
#define RESET_WCMASK 0x98000000
#define RESET_WMASK  0x60000000

#define NO_IRQ_REQUEST (MAX_IVEC + 1)

/*
 * Each ino has its own state, as in the Psycho and the Sabre (idle,
 * received, pending): an idle ino with its line up and its interrupt
 * enabled sends an interrupt vector to the CPU, and stays pending, sending
 * no other, until the guest writes its clear register. An ino the guest
 * doesn't clear holds back only itself.
 *
 * The CPU takes one vector at a time and drops one sent while it is busy,
 * where the hardware would be told to send it again. So one vector is on
 * its way at a time (irq_request), until the CPU tells that the guest took
 * it (ivec-taken, the guest clearing BUSY in its interrupt receive
 * register); from then on that ino is pending (ino_pending) and the next
 * vector may go. A guest that clears the request without taking the
 * vector (the qtests) gets the next one after the clear, as before.
 *
 * The ivec-irq line of an ino is up while its vector is on its way or
 * pending.
 */
/*
 * The graphics inos of the UPA64S slot (0x32, 0x33: the Creator3D's
 * vertical retrace on the Ultra 5/10) are edges: Solaris's ffb driver clears
 * the card's interrupt, not the ino's clear register. So an ino of these
 * the CPU has taken is idle again at once, and the card's line going down
 * doesn't take back an edge the CPU hasn't taken yet.
 *
 * The power fail ino (0x25) is the Ultra 5/10's power button: a press is
 * the whole event, the power node has no status bit to read or clear. A
 * press is kept until the CPU takes it, even when another vector is on
 * its way or the guest hasn't enabled the ino yet, and the line going down
 * after it doesn't take it back.
 */
#define SABRE_EDGE_INOS ((1ULL << 0x32) | (1ULL << 0x33) | \
                         (1ULL << OBIO_POWER_IRQ))

/*
 * The vector an ino sends carries the interrupt number (INR) of its
 * mapping register: the interrupt group (IGN, bits 10:6) and the ino.
 * Both are read-only (the IGN is the Sabre's own, 0x1f), but for the two
 * graphics inos, which stand in for the UPA64S card: there the guest
 * writes the whole number, and registers its handler for it. Solaris 2.6
 * and 7 make it of the card's UPA port id and its "interrupts" property
 * (0x781 with 1), Solaris 8 of the port id and the ino (0x7b3), and
 * Solaris 9 and 10 use the Sabre's group (0x7f3).
 * A graphics ino with the number 0 sends nothing: the line's level is the
 * number.
 */
#define SABRE_GFX_INOS      ((1ULL << 0x32) | (1ULL << 0x33))
#define PBM_IMR_INR         0x7ff
#define SABRE_OBIO_INR(i)   (((0x1f << 6) | 0x20) + (i))

static inline bool sabre_ino_waiting(SabreState *s, unsigned int ino)
{
    return s->irq_request == ino || (s->ino_pending & (1ULL << ino));
}

static inline bool sabre_ino_enabled(SabreState *s, unsigned int ino)
{
    if (ino < 32) {
        return s->pci_irq_map[ino >> 2] & PBM_PCI_IMR_ENABLED;
    }
    return s->obio_irq_map[ino - 32] & PBM_PCI_IMR_ENABLED;
}

/* The INR of an ino's vector: a PCI slot's register has its first ino */
static inline unsigned int sabre_ino_inr(SabreState *s, unsigned int ino)
{
    if (ino < 32) {
        return (s->pci_irq_map[ino >> 2] & (PBM_IMR_INR & ~3)) | (ino & 3);
    }
    return s->obio_irq_map[ino - 32] & PBM_IMR_INR;
}

/* The line's level is the vector's INR (see sparc64_cpu_set_ivec_irq) */
static inline void sabre_set_request(SabreState *s, unsigned int irq_num)
{
    unsigned int inr = sabre_ino_inr(s, irq_num);

    trace_sabre_set_request(irq_num, inr);
    s->irq_request = irq_num;
    s->irq_last = irq_num;
    qemu_set_irq(s->ivec_irqs[irq_num], inr);
}

static inline void sabre_check_irqs(SabreState *s)
{
    uint64_t ready;
    unsigned int n;

    /* Previous request is not acknowledged, resubmit */
    if (s->irq_request != NO_IRQ_REQUEST) {
        sabre_set_request(s, s->irq_request);
        return;
    }
    /* Lines up whose ino is idle */
    ready = s->pci_irq_in & ~s->ino_pending;
    if (ready == 0ULL) {
        return;
    }
    /*
     * In turn, from the ino after the last one sent: the PCI inos used to
     * come first every time, so a PCI line that was up again whenever the
     * guest cleared it kept the serial console and the IDE controller out.
     */
    for (n = 1; n <= MAX_IVEC; n++) {
        unsigned int i = (s->irq_last + n) % MAX_IVEC;

        if ((ready & (1ULL << i)) && sabre_ino_enabled(s, i)) {
            sabre_set_request(s, i);
            return;
        }
    }
}

/* The ino is idle again: its vector is no longer on its way or pending */
static inline void sabre_clear_request(SabreState *s, unsigned int irq_num)
{
    trace_sabre_clear_request(irq_num);
    qemu_set_irq(s->ivec_irqs[irq_num], 0);
    if (s->irq_request == irq_num) {
        s->irq_request = NO_IRQ_REQUEST;
    }
    s->ino_pending &= ~(1ULL << irq_num);
}

/* The guest took the vector on its way. Send the next one. */
static void sabre_ivec_taken(void *opaque, int n, int level)
{
    SabreState *s = opaque;

    if (level && s->irq_request != NO_IRQ_REQUEST) {
        trace_sabre_ivec_taken(s->irq_request);
        if (SABRE_EDGE_INOS & (1ULL << s->irq_request)) {
            /* an edge: taking the vector is the whole interrupt */
            s->pci_irq_in &= ~(1ULL << s->irq_request);
            qemu_set_irq(s->ivec_irqs[s->irq_request], 0);
        } else {
            s->ino_pending |= 1ULL << s->irq_request;
        }
        s->irq_request = NO_IRQ_REQUEST;
        sabre_check_irqs(s);
    }
}

static AddressSpace *sabre_pci_dma_iommu(PCIBus *bus, void *opaque, int devfn)
{
    IOMMUState *is = opaque;

    return &is->iommu_as;
}

static const PCIIOMMUOps sabre_iommu_ops = {
    .get_address_space = sabre_pci_dma_iommu,
};

static void sabre_config_write(void *opaque, hwaddr addr,
                               uint64_t val, unsigned size)
{
    SabreState *s = opaque;

    trace_sabre_config_write(addr, val);

    switch (addr) {
    case 0x30 ... 0x4f: /* DMA error registers */
        /* XXX: not implemented yet */
        break;
    case 0xc00 ... 0xc3f: /* PCI interrupt control */
        if (addr & 4) {
            unsigned int slot = (addr & 0x3f) >> 3;
            s->pci_irq_map[slot] &= PBM_PCI_IMR_MASK;
            s->pci_irq_map[slot] |= val & ~PBM_PCI_IMR_MASK;
            /*
             * One register for the slot's four inos: a request of any of
             * them goes when the guest disables the slot, as the guest
             * won't clear the request of an interrupt it has disabled.
             */
            if (!(val & ~PBM_PCI_IMR_MASK)) {
                unsigned int ino;

                for (ino = slot << 2; ino < (slot << 2) + 4; ino++) {
                    if (sabre_ino_waiting(s, ino)) {
                        sabre_clear_request(s, ino);
                    }
                }
            }
            sabre_check_irqs(s);
        }
        break;
    case 0x1000 ... 0x107f: /* OBIO interrupt control */
    case 0x1090 ... 0x109f: /* the UPA64S graphics inos' (0x32, 0x33) */
        if (addr & 4) {
            unsigned int ino = ((addr & 0xff) >> 3);
            s->obio_irq_map[ino] &= PBM_PCI_IMR_MASK;
            s->obio_irq_map[ino] |= val & ~PBM_PCI_IMR_MASK;
            if (SABRE_GFX_INOS & (1ULL << (ino | 0x20))) {
                s->obio_irq_map[ino] &= ~PBM_IMR_INR;
                s->obio_irq_map[ino] |= val & PBM_IMR_INR;
            }
            if (sabre_ino_waiting(s, ino | 0x20)
                 && !(val & ~PBM_PCI_IMR_MASK)) {
                sabre_clear_request(s, ino | 0x20);
            }
            sabre_check_irqs(s);
        }
        break;
    case 0x1400 ... 0x14ff: /* PCI interrupt clear */
        if (addr & 4) {
            /* One register per ino (the slot's four inos are separate) */
            unsigned int ino = (addr & 0xff) >> 3;
            if (sabre_ino_waiting(s, ino)) {
                sabre_clear_request(s, ino);
                sabre_check_irqs(s);
            }
        }
        break;
    case 0x1800 ... 0x1860: /* OBIO interrupt clear */
    case 0x1890 ... 0x189f:
        if (addr & 4) {
            unsigned int ino = ((addr & 0xff) >> 3) | 0x20;

            if (SABRE_EDGE_INOS & (1ULL << ino)) {
                s->pci_irq_in &= ~(1ULL << ino);
            }
            if (sabre_ino_waiting(s, ino)) {
                sabre_clear_request(s, ino);
                sabre_check_irqs(s);
            }
        }
        break;
    case 0x2000 ... 0x202f: /* PCI control */
        /*
         * The error bits are write-one-to-clear, and nothing here sets
         * them: SERR and SBH_ERR (bits 34 and 35) of the PCI control and
         * status register, and the PCI AFSR. Sun's OpenBoot writes them
         * to clear them, and Solaris then warned "pcipsy0: SERR asserted
         * on pci bus".
         */
        if (addr == 0x2000) {
            val &= ~0xcU;
        } else if (addr >= 0x2010 && addr < 0x2018) {
            val = 0;
        }
        s->pci_control[(addr & 0x3f) >> 2] = val;
        break;
    case 0xf020 ... 0xf027: /* Reset control */
        if (addr & 4) {
            val &= RESET_MASK;
            s->reset_control &= ~(val & RESET_WCMASK);
            s->reset_control |= val & RESET_WMASK;
            if (val & SOFT_POR) {
                s->nr_resets = 0;
                qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
            } else if (val & SOFT_XIR) {
                qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
            }
        }
        break;
    case 0xf000 ... 0xf01f: /* FFB config, memory control */
        /* kept: Sun's OpenBoot changes bits of the memory control */
        s->mem_control[(addr & 0x1f) >> 2] = val;
        break;
    case 0x5000 ... 0x51cf: /* PIO/DMA diagnostics */
    case 0xa400 ... 0xa67f: /* IOMMU diagnostics */
    case 0xa800 ... 0xa80f: /* Interrupt diagnostics */
        /* we don't care */
    default:
        break;
    }
}

static uint64_t sabre_config_read(void *opaque,
                                  hwaddr addr, unsigned size)
{
    SabreState *s = opaque;
    uint32_t val = 0;

    switch (addr) {
    case 0x30 ... 0x4f: /* DMA error registers */
        /* XXX: not implemented yet */
        break;
    case 0xc00 ... 0xc3f: /* PCI interrupt control */
        if (addr & 4) {
            val = s->pci_irq_map[(addr & 0x3f) >> 3];
        }
        break;
    case 0x1000 ... 0x107f: /* OBIO interrupt control */
    case 0x1090 ... 0x109f:
        if (addr & 4) {
            val = s->obio_irq_map[(addr & 0xff) >> 3];
        }
        break;
    case 0x1080 ... 0x108f: /* PCI bus error */
        if (addr & 4) {
            val = s->pci_err_irq_map[(addr & 0xf) >> 3];
        }
        break;
    case 0x2000 ... 0x202f: /* PCI control */
        val = s->pci_control[(addr & 0x3f) >> 2];
        break;
    case 0xf020 ... 0xf027: /* Reset control */
        if (addr & 4) {
            val = s->reset_control;
        }
        break;
    case 0xf000 ... 0xf01f: /* FFB config, memory control */
        val = s->mem_control[(addr & 0x1f) >> 2];
        break;
    case 0x5000 ... 0x51cf: /* PIO/DMA diagnostics */
    case 0xa400 ... 0xa67f: /* IOMMU diagnostics */
    case 0xa800 ... 0xa80f: /* Interrupt diagnostics */
        /* we don't care */
    default:
        break;
    }
    trace_sabre_config_read(addr, val);

    return val;
}

static const MemoryRegionOps sabre_config_ops = {
    .read = sabre_config_read,
    .write = sabre_config_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

static void sabre_pci_config_write(void *opaque, hwaddr addr,
                                   uint64_t val, unsigned size)
{
    SabreState *s = opaque;
    PCIHostState *phb = PCI_HOST_BRIDGE(s);

    trace_sabre_pci_config_write(addr, val);
    pci_data_write(phb->bus, addr, val, size);
}

static uint64_t sabre_pci_config_read(void *opaque, hwaddr addr,
                                      unsigned size)
{
    uint32_t ret;
    SabreState *s = opaque;
    PCIHostState *phb = PCI_HOST_BRIDGE(s);

    ret = pci_data_read(phb->bus, addr, size);
    trace_sabre_pci_config_read(addr, ret);
    return ret;
}

/* The sabre host has an IRQ line for each IRQ line of each slot.  */
static int pci_sabre_map_irq(PCIDevice *pci_dev, int irq_num)
{
    /* Return the irq as swizzled by the PBM */
    return irq_num;
}

static int pci_simbaA_map_irq(PCIDevice *pci_dev, int irq_num)
{
    /* The on-board devices have fixed (legacy) OBIO intnos */
    switch (PCI_SLOT(pci_dev->devfn)) {
    case 1:
        /* Onboard NIC */
        return OBIO_NIC_IRQ;
    case 3:
        /* Onboard IDE */
        return OBIO_HDD_IRQ;
    default:
        /* Normal intno, fall through */
        break;
    }

    return ((PCI_SLOT(pci_dev->devfn) << 2) + irq_num) & 0x1f;
}

/*
 * The INOs as the Ultra 5/10 board wires them, and as Sun's OpenBoot
 * gives them to Solaris in the interrupt-map of each simba: the Rage Pro
 * (device 2 of bus A) has INO 0x0f, and device n of bus B INOs
 * 0x10 + (n - 1) * 4 + pin.
 */
static int pci_simbaA_map_irq_ultra5(PCIDevice *pci_dev, int irq_num)
{
    if (PCI_SLOT(pci_dev->devfn) == 2) {
        return 0x0f;
    }
    return pci_simbaA_map_irq(pci_dev, irq_num);
}

static int pci_simbaB_map_irq_ultra5(PCIDevice *pci_dev, int irq_num)
{
    return (0x10 + ((PCI_SLOT(pci_dev->devfn) - 1) << 2) + irq_num) & 0x1f;
}

static int pci_simbaB_map_irq(PCIDevice *pci_dev, int irq_num)
{
    return (0x10 + (PCI_SLOT(pci_dev->devfn) << 2) + irq_num) & 0x1f;
}

static void pci_sabre_set_irq(void *opaque, int irq_num, int level)
{
    SabreState *s = opaque;

    trace_sabre_pci_set_irq(irq_num, level);

    /* PCI IRQ map onto the first 32 INO, OBIO IRQ onto the next 32.  */
    if (level) {
        if (irq_num >= 32) {
            trace_sabre_pci_set_obio_irq(irq_num, level);
        }
        s->pci_irq_in |= 1ULL << irq_num;
        /*
         * One vector on its way at a time: replacing one the CPU hasn't
         * taken yet loses one of the two. This one goes when that one is
         * taken or cleared (sabre_check_irqs()), unless its ino is pending.
         */
        if ((s->irq_request == NO_IRQ_REQUEST)
            && !(s->ino_pending & (1ULL << irq_num))
            && sabre_ino_enabled(s, irq_num)) {
            sabre_set_request(s, irq_num);
        }
    } else if (!(SABRE_EDGE_INOS & (1ULL << irq_num))) {
        s->pci_irq_in &= ~(1ULL << irq_num);
    }
}

static void sabre_reset(DeviceState *d)
{
    SabreState *s = SABRE(d);
    PCIDevice *pci_dev;
    unsigned int i;
    uint16_t cmd;

    for (i = 0; i < 8; i++) {
        s->pci_irq_map[i] &= PBM_PCI_IMR_MASK;
    }
    for (i = 0; i < 32; i++) {
        /* disabled; the graphics inos' INR back to the Sabre's */
        s->obio_irq_map[i] = SABRE_OBIO_INR(i);
    }

    s->irq_request = NO_IRQ_REQUEST;
    s->ino_pending = 0ULL;
    s->irq_last = MAX_IVEC - 1;
    s->pci_irq_in = 0ULL;

    /*
     * The PCI control/status registers as a power-on leaves them. They
     * kept what the guest last wrote, and Solaris writes its error bits
     * back there: after a reset its next boot warned "pcipsy0: SERR
     * asserted on pci bus".
     */
    memset(s->pci_control, 0, sizeof(s->pci_control));
    memset(s->mem_control, 0, sizeof(s->mem_control));

    if (s->nr_resets++ == 0) {
        /* Power on reset */
        s->reset_control = POR;
    }

    /* As this is the busA PCI bridge which contains the on-board devices
     * attached to the ebus, ensure that we initially allow IO transactions
     * so that we get the early serial console until OpenBIOS can properly
     * configure the PCI bridge itself */
    pci_dev = PCI_DEVICE(s->bridgeA);
    cmd = pci_get_word(pci_dev->config + PCI_COMMAND);
    pci_set_word(pci_dev->config + PCI_COMMAND, cmd | PCI_COMMAND_IO);
    pci_bridge_update_mappings(PCI_BRIDGE(pci_dev));
}

static const MemoryRegionOps pci_config_ops = {
    .read = sabre_pci_config_read,
    .write = sabre_pci_config_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void sabre_realize(DeviceState *dev, Error **errp)
{
    SabreState *s = SABRE(dev);
    PCIHostState *phb = PCI_HOST_BRIDGE(dev);
    PCIDevice *pci_dev;

    memory_region_init(&s->pci_mmio, OBJECT(s), "pci-mmio", 0x100000000ULL);
    memory_region_add_subregion(get_system_memory(), s->mem_base,
                                &s->pci_mmio);

    phb->bus = pci_register_root_bus(dev, "pci",
                                     pci_sabre_set_irq, pci_sabre_map_irq, s,
                                     &s->pci_mmio,
                                     &s->pci_ioport,
                                     0, 0x40, TYPE_PCI_BUS);

    pci_create_simple(phb->bus, 0, TYPE_SABRE_PCI_DEVICE);

    /* IOMMU */
    memory_region_add_subregion_overlap(&s->sabre_config, 0x200,
                    sysbus_mmio_get_region(SYS_BUS_DEVICE(s->iommu), 0), 1);
    pci_setup_iommu(phb->bus, &sabre_iommu_ops, s->iommu);

    /* APB secondary busses */
    pci_dev = pci_new_multifunction(PCI_DEVFN(1, 0), TYPE_SIMBA_PCI_BRIDGE);
    s->bridgeB = PCI_BRIDGE(pci_dev);
    pci_bridge_map_irq(s->bridgeB, "pciB", s->ultra5_irqs ?
                       pci_simbaB_map_irq_ultra5 : pci_simbaB_map_irq);
    pci_realize_and_unref(pci_dev, phb->bus, &error_fatal);

    pci_dev = pci_new_multifunction(PCI_DEVFN(1, 1), TYPE_SIMBA_PCI_BRIDGE);
    s->bridgeA = PCI_BRIDGE(pci_dev);
    pci_bridge_map_irq(s->bridgeA, "pciA", s->ultra5_irqs ?
                       pci_simbaA_map_irq_ultra5 : pci_simbaA_map_irq);
    pci_realize_and_unref(pci_dev, phb->bus, &error_fatal);
}

static void sabre_init(Object *obj)
{
    SabreState *s = SABRE(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    unsigned int i;

    for (i = 0; i < 8; i++) {
        s->pci_irq_map[i] = (0x1f << 6) | (i << 2);
    }
    for (i = 0; i < 2; i++) {
        s->pci_err_irq_map[i] = (0x1f << 6) | 0x30;
    }
    for (i = 0; i < 32; i++) {
        s->obio_irq_map[i] = SABRE_OBIO_INR(i);
    }
    qdev_init_gpio_in_named(DEVICE(s), pci_sabre_set_irq, "pbm-irq", MAX_IVEC);
    qdev_init_gpio_out_named(DEVICE(s), s->ivec_irqs, "ivec-irq", MAX_IVEC);
    qdev_init_gpio_in_named(DEVICE(s), sabre_ivec_taken, "ivec-taken", 1);
    s->irq_request = NO_IRQ_REQUEST;
    s->ino_pending = 0ULL;
    s->irq_last = MAX_IVEC - 1;
    s->pci_irq_in = 0ULL;

    /* IOMMU */
    object_property_add_link(obj, "iommu", TYPE_SUN4U_IOMMU,
                             (Object **) &s->iommu,
                             qdev_prop_allow_set_link_before_realize,
                             0);

    /* sabre_config */
    memory_region_init_io(&s->sabre_config, OBJECT(s), &sabre_config_ops, s,
                          "sabre-config", 0x10000);
    /* at region 0 */
    sysbus_init_mmio(sbd, &s->sabre_config);

    memory_region_init_io(&s->pci_config, OBJECT(s), &pci_config_ops, s,
                          "sabre-pci-config", 0x1000000);
    /* at region 1 */
    sysbus_init_mmio(sbd, &s->pci_config);

    /* pci_ioport */
    memory_region_init(&s->pci_ioport, OBJECT(s), "sabre-pci-ioport",
                       0x1000000);

    /* at region 2 */
    sysbus_init_mmio(sbd, &s->pci_ioport);
}

static void sabre_pci_realize(PCIDevice *d, Error **errp)
{
    pci_set_word(d->config + PCI_COMMAND,
                 PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    pci_set_word(d->config + PCI_STATUS,
                 PCI_STATUS_FAST_BACK | PCI_STATUS_66MHZ |
                 PCI_STATUS_DEVSEL_MEDIUM);
}

static void sabre_pci_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);

    k->realize = sabre_pci_realize;
    k->vendor_id = PCI_VENDOR_ID_SUN;
    k->device_id = PCI_DEVICE_ID_SUN_SABRE;
    k->class_id = PCI_CLASS_BRIDGE_HOST;
    /*
     * PCI-facing part of the host bridge, not usable without the
     * host-facing part, which can't be device_add'ed, yet.
     */
    dc->user_creatable = false;
    /* Its PCI configuration space, as the simbas behind it migrate theirs */
    dc->vmsd = &vmstate_pci_device;
}

static const TypeInfo sabre_pci_info = {
    .name          = TYPE_SABRE_PCI_DEVICE,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(SabrePCIState),
    .class_init    = sabre_pci_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static char *sabre_ofw_unit_address(const SysBusDevice *dev)
{
    SabreState *s = SABRE(dev);

    return g_strdup_printf("%x,%x",
               (uint32_t)((s->special_base >> 32) & 0xffffffff),
               (uint32_t)(s->special_base & 0xffffffff));
}

/*
 * The interrupt mapping and clear state, the PCI control registers and the
 * reset status. Without them a migrated machine had every interrupt mapping
 * register disabled again (the guest's IMR writes were lost) and no
 * interrupt from the on-board devices, the serial console among them,
 * reached the CPU. Version 2 adds the pending inos; a version 1 stream
 * loads with none pending (its irq_request is the one vector it kept). The
 * ino last sent isn't migrated: it only says where the next search starts.
 */
static int sabre_post_load(void *opaque, int version_id)
{
    SabreState *s = opaque;

    /* irq_request is an index into ivec_irqs[] */
    if (s->irq_request >= MAX_IVEC && s->irq_request != NO_IRQ_REQUEST) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_sabre = {
    .name = "sabre",
    .version_id = 2,
    .minimum_version_id = 1,
    .post_load = sabre_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(pci_irq_in, SabreState),
        VMSTATE_UINT32_ARRAY(pci_control, SabreState, 16),
        VMSTATE_UINT32_ARRAY(pci_irq_map, SabreState, 8),
        VMSTATE_UINT32_ARRAY(pci_err_irq_map, SabreState, 4),
        VMSTATE_UINT32_ARRAY(obio_irq_map, SabreState, 32),
        VMSTATE_UINT32(irq_request, SabreState),
        VMSTATE_UINT32(reset_control, SabreState),
        VMSTATE_UINT32(nr_resets, SabreState),
        VMSTATE_UINT64_V(ino_pending, SabreState, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const Property sabre_properties[] = {
    DEFINE_PROP_UINT64("special-base", SabreState, special_base, 0),
    DEFINE_PROP_UINT64("mem-base", SabreState, mem_base, 0),
    /* see pci_simbaA_map_irq_ultra5 */
    DEFINE_PROP_BOOL("ultra5-irqs", SabreState, ultra5_irqs, false),
};

static void sabre_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SysBusDeviceClass *sbc = SYS_BUS_DEVICE_CLASS(klass);

    dc->realize = sabre_realize;
    device_class_set_legacy_reset(dc, sabre_reset);
    dc->vmsd = &vmstate_sabre;
    device_class_set_props(dc, sabre_properties);
    dc->fw_name = "pci";
    sbc->explicit_ofw_unit_address = sabre_ofw_unit_address;
}

static const TypeInfo sabre_info = {
    .name          = TYPE_SABRE,
    .parent        = TYPE_PCI_HOST_BRIDGE,
    .instance_size = sizeof(SabreState),
    .instance_init = sabre_init,
    .class_init    = sabre_class_init,
};

static void sabre_register_types(void)
{
    type_register_static(&sabre_info);
    type_register_static(&sabre_pci_info);
}

type_init(sabre_register_types)
