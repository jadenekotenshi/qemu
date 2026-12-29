/*
 * A USB 1.1 (OHCI) controller on an SBus card
 *
 * There never was such a card. This one is made to fit the drivers that
 * exist: Solaris' ohci is a PCI driver, but all that it does with the PCI
 * configuration space is to map the first register set of its node. So the
 * first set is a PCI configuration header, the second one the controller,
 * as in the "reg" of a PCI device, and "compatible" is the PCI class.
 *
 *   -device sun-ohci-sbus,id=usb
 *   -device usb-mouse,bus=usb.0
 *
 * Solaris 8 and 9 take one mouse for the console: OpenBoot's alias "mouse", or
 * else the serial one. No Sun PROM with SBus knows USB, so the card's FCode
 * sets the alias if there is a USB mouse when the machine starts.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci_regs.h"
#include "hw/sbus/sbus_card.h"
#include "hw/usb/usb.h"
#include "migration/vmstate.h"
#include "system/system.h"
#include "hcd-ohci.h"

#define TYPE_OHCI_SBUS "sun-ohci-sbus"
OBJECT_DECLARE_SIMPLE_TYPE(OHCISBusState, OHCI_SBUS)

#define CONFIG_OFF          0x10000
#define CONFIG_SIZE         0x100
#define OHCI_OFF            0x20000
#define OHCI_SIZE           0x1000
#define OHCI_LEVEL          4

struct OHCISBusState {
    SBusCard parent_obj;

    OHCIState ohci;
    MemoryRegion config_mr;
    uint8_t config[CONFIG_SIZE];
    uint32_t num_ports;
    uint32_t mouse_port;
    unsigned alias_pos;
    Notifier machine_done;
};

static uint64_t ohci_sbus_config_read(void *opaque, hwaddr addr, unsigned size)
{
    OHCISBusState *s = opaque;

    return ldn_le_p(s->config + addr, size);
}

static void ohci_sbus_config_write(void *opaque, hwaddr addr, uint64_t val,
                                   unsigned size)
{
    OHCISBusState *s = opaque;

    /* the card does DMA whatever the command register says */
    for (unsigned i = 0; i < size; i++, addr++, val >>= 8) {
        switch (addr) {
        case PCI_COMMAND:
        case PCI_COMMAND + 1:
        case PCI_CACHE_LINE_SIZE:
        case PCI_LATENCY_TIMER:
        case PCI_INTERRUPT_LINE:
            s->config[addr] = val;
            break;
        }
    }
}

static const MemoryRegionOps ohci_sbus_config_ops = {
    .read = ohci_sbus_config_read,
    .write = ohci_sbus_config_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void ohci_sbus_die(OHCIState *ohci)
{
    ohci_bus_stop(ohci);
}

/* the text for the FCode; without a mouse (port 0) blanks, as many */
static char *ohci_sbus_alias(OHCISBusState *s, unsigned port)
{
    SBusCard *card = SBUS_CARD(s);
    char *text = g_strdup_printf("devalias mouse %s/usb@%x,%x/mouse@%x",
                                 card->bus_path, card->slot, CONFIG_OFF, port);

    if (!port) {
        memset(text, ' ', strlen(text));
    }
    return text;
}

static void ohci_sbus_machine_done(Notifier *n, void *data)
{
    OHCISBusState *s = container_of(n, OHCISBusState, machine_done);
    unsigned port = s->mouse_port;
    g_autofree char *text = NULL;

    for (unsigned i = 0; !port && i < s->num_ports; i++) {
        USBDevice *dev = s->ohci.rhport[i].port.dev;

        if (dev && object_dynamic_cast(OBJECT(dev), "usb-mouse")) {
            port = i + 1;
        }
    }
    text = ohci_sbus_alias(s, port);
    sbus_prom_patch(SBUS_CARD(s), s->alias_pos, text);
}

static void ohci_sbus_realize(SBusCard *card, Error **errp)
{
    ERRP_GUARD();
    OHCISBusState *s = OHCI_SBUS(card);
    static const uint32_t regs[2][2] = {
        { CONFIG_OFF, CONFIG_SIZE }, { OHCI_OFF, OHCI_SIZE },
    };

    if (s->mouse_port > s->num_ports) {
        error_setg(errp, "mouse-port must be 1 to %u, or 0 to look for a "
                   "usb-mouse", s->num_ports);
        return;
    }
    usb_ohci_init(&s->ohci, DEVICE(card), s->num_ports, 0, NULL, 0, 4,
                  &card->dma_as, ohci_sbus_die, errp);
    if (*errp) {
        return;
    }
    s->ohci.irq = sbus_card_irq_in(card, 0, OHCI_LEVEL);
    memory_region_init_io(&s->config_mr, OBJECT(card), &ohci_sbus_config_ops,
                          s, "ohci-sbus-config", CONFIG_SIZE);
    memory_region_add_subregion(&card->slot_mr, CONFIG_OFF, &s->config_mr);
    memory_region_add_subregion(&card->slot_mr, OHCI_OFF, &s->ohci.mem);

    sbus_fcode_name(card, "usb");
    sbus_fcode_str(card, "compatible", "pciclass,0c0310");
    sbus_fcode_str(card, "model", "LEMU,sbus-ohci");
    sbus_fcode_reg(card, regs, ARRAY_SIZE(regs));
    sbus_fcode_interrupts(card, OHCI_LEVEL);
    if (card->obp2_intr) {
        /*
         * Solaris' driver leaves the alignment of its descriptors to the bus.
         * On sun4m that is the SBus' smallest burst, and OHCI needs 16.
         */
        sbus_fcode_bus_min_burst(card, 16);
    }
    sbus_fcode_int(card, "burst-sizes", 0x3f);
    if (card->bus_path) {
        g_autofree char *text = ohci_sbus_alias(s, 0);

        s->alias_pos = sbus_fcode_evaluate(card, text);
        s->machine_done.notify = ohci_sbus_machine_done;
        qemu_add_machine_init_done_notifier(&s->machine_done);
    }
}

static void ohci_sbus_reset(DeviceState *dev)
{
    OHCISBusState *s = OHCI_SBUS(dev);

    memset(s->config, 0, sizeof(s->config));
    stw_le_p(s->config + PCI_VENDOR_ID, 0x1234);      /* QEMU's */
    stw_le_p(s->config + PCI_DEVICE_ID, 0x10ff);
    stl_le_p(s->config + PCI_CLASS_REVISION, 0x0c031001);
    s->config[PCI_INTERRUPT_PIN] = 1;
    ohci_hard_reset(&s->ohci);
}

static const Property ohci_sbus_properties[] = {
    DEFINE_PROP_UINT32("num-ports", OHCISBusState, num_ports, 4),
    DEFINE_PROP_UINT32("mouse-port", OHCISBusState, mouse_port, 0),
};

static const VMStateDescription vmstate_ohci_sbus = {
    .name = TYPE_OHCI_SBUS,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(parent_obj.lines, OHCISBusState, SBUS_LEVELS + 1),
        VMSTATE_UINT8_ARRAY(config, OHCISBusState, CONFIG_SIZE),
        VMSTATE_STRUCT(ohci, OHCISBusState, 1, vmstate_ohci_state, OHCIState),
        VMSTATE_END_OF_LIST()
    }
};

static void ohci_sbus_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    SBUS_CARD_CLASS(klass)->card_realize = ohci_sbus_realize;
    dc->vmsd = &vmstate_ohci_sbus;
    dc->hotpluggable = false;
    device_class_set_legacy_reset(dc, ohci_sbus_reset);
    device_class_set_props(dc, ohci_sbus_properties);
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
    dc->desc = "SBus USB 1.1 controller (OHCI), as no Sun ever had";
}

static const TypeInfo ohci_sbus_types[] = {
    {
        .name          = TYPE_OHCI_SBUS,
        .parent        = TYPE_SBUS_CARD,
        .instance_size = sizeof(OHCISBusState),
        .class_init    = ohci_sbus_class_init,
    },
};

DEFINE_TYPES(ohci_sbus_types)
