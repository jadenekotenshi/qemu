/*
 * USB controllers on SBus cards: OHCI (USB 1.1), and EHCI (USB 2.0) with an
 * OHCI for the slower devices
 *
 * There never were such cards. These are made to fit the drivers that exist:
 * Solaris' ohci and usba10_ehci are PCI drivers, but all that they do with the
 * PCI configuration space goes to the first register set of their node. So
 * the first set is a PCI configuration header, the second one the controller,
 * as in the "reg" of a PCI device, and "compatible" is the PCI class.
 *
 *   -device sun-ohci-sbus,id=usb       or  -device sun-ehci-sbus,id=usb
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
#include "hcd-ehci.h"
#include "hcd-ohci.h"

#define TYPE_USB_SBUS  "sun-usb-sbus"
#define TYPE_OHCI_SBUS "sun-ohci-sbus"
#define TYPE_EHCI_SBUS "sun-ehci-sbus"
OBJECT_DECLARE_SIMPLE_TYPE(USBSBusState, USB_SBUS)

/* offsets in the slot */
#define OHCI_CONFIG_OFF     0x10000
#define OHCI_OFF            0x20000
#define EHCI_CONFIG_OFF     0x30000
#define EHCI_OFF            0x40000
#define CONFIG_SIZE         0x100
#define REGS_SIZE           0x1000
#define USB_LEVEL           4

/* what stands in for the configuration space of a PCI card */
typedef struct USBSBusConfig {
    MemoryRegion mr;
    uint8_t data[CONFIG_SIZE];
} USBSBusConfig;

struct USBSBusState {
    SBusCard parent_obj;

    bool has_ehci;
    OHCIState ohci;
    EHCIState ehci;
    USBSBusConfig ohci_config;
    USBSBusConfig ehci_config;
    uint32_t num_ports;
    uint32_t mouse_port;
    unsigned alias_pos;
    Notifier machine_done;
};

static uint64_t usb_sbus_config_read(void *opaque, hwaddr addr, unsigned size)
{
    USBSBusConfig *c = opaque;

    return ldn_le_p(c->data + addr, size);
}

static void usb_sbus_config_write(void *opaque, hwaddr addr, uint64_t val,
                                  unsigned size)
{
    USBSBusConfig *c = opaque;

    /* the card does DMA whatever the command register says */
    for (unsigned i = 0; i < size; i++, addr++, val >>= 8) {
        switch (addr) {
        case PCI_COMMAND:
        case PCI_COMMAND + 1:
        case PCI_CACHE_LINE_SIZE:
        case PCI_LATENCY_TIMER:
        case PCI_INTERRUPT_LINE:
            c->data[addr] = val;
            break;
        }
    }
}

static const MemoryRegionOps usb_sbus_config_ops = {
    .read = usb_sbus_config_read,
    .write = usb_sbus_config_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void usb_sbus_config_reset(USBSBusConfig *c, unsigned device,
                                  uint32_t class_rev)
{
    memset(c->data, 0, sizeof(c->data));
    stw_le_p(c->data + PCI_VENDOR_ID, 0x1234);      /* QEMU's */
    stw_le_p(c->data + PCI_DEVICE_ID, device);
    stl_le_p(c->data + PCI_CLASS_REVISION, class_rev);
    /* a PCI bus would have set these; usba10_ehci looks */
    stw_le_p(c->data + PCI_COMMAND, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    c->data[PCI_INTERRUPT_PIN] = 1;
}

static void usb_sbus_ohci_die(OHCIState *ohci)
{
    ohci_bus_stop(ohci);
}

/* the text for the FCode; without a mouse (port 0) blanks, as many */
static char *usb_sbus_alias(USBSBusState *s, unsigned config_off, unsigned port)
{
    SBusCard *card = SBUS_CARD(s);
    char *text = g_strdup_printf("devalias mouse %s/usb@%x,%x/mouse@%x",
                                 card->bus_path, card->slot, config_off, port);

    if (!port) {
        memset(text, ' ', strlen(text));
    }
    return text;
}

static void usb_sbus_machine_done(Notifier *n, void *data)
{
    USBSBusState *s = container_of(n, USBSBusState, machine_done);
    unsigned port = s->mouse_port, config_off;
    g_autofree char *text = NULL;
    USBDevice *dev = NULL;

    for (unsigned i = 0; i < s->num_ports; i++) {
        USBDevice *d = s->has_ehci ? s->ehci.ports[i].dev :
                                     s->ohci.rhport[i].port.dev;

        if (d && (s->mouse_port ? i + 1 == s->mouse_port :
                  !!object_dynamic_cast(OBJECT(d), "usb-mouse"))) {
            port = i + 1;
            dev = d;
            break;
        }
    }
    /* the drivers give what is not fast to the OHCI */
    config_off = s->has_ehci && (!dev || dev->speedmask & USB_SPEED_MASK_HIGH) ?
                 EHCI_CONFIG_OFF : OHCI_CONFIG_OFF;
    text = usb_sbus_alias(s, config_off, port);
    sbus_prom_patch(SBUS_CARD(s), s->alias_pos, text);
}

/* the registers in the slot, and the node */
static void usb_sbus_add_function(USBSBusState *s, USBSBusConfig *c,
                                  unsigned config_off, unsigned regs_off,
                                  MemoryRegion *regs_mr, const char *compatible,
                                  const char *model)
{
    SBusCard *card = SBUS_CARD(s);
    const uint32_t regs[2][2] = {
        { config_off, CONFIG_SIZE }, { regs_off, REGS_SIZE },
    };

    memory_region_init_io(&c->mr, OBJECT(s), &usb_sbus_config_ops, c,
                          "usb-sbus-config", CONFIG_SIZE);
    memory_region_add_subregion(&card->slot_mr, config_off, &c->mr);
    memory_region_add_subregion(&card->slot_mr, regs_off, regs_mr);

    sbus_fcode_name(card, "usb");
    sbus_fcode_str(card, "compatible", compatible);
    sbus_fcode_str(card, "model", model);
    sbus_fcode_reg(card, regs, ARRAY_SIZE(regs));
    sbus_fcode_interrupts(card, USB_LEVEL);
}

static void usb_sbus_realize(SBusCard *card, Error **errp)
{
    ERRP_GUARD();
    USBSBusState *s = USB_SBUS(card);
    unsigned max_ports = s->has_ehci ? EHCI_PORTS : OHCI_MAX_PORTS;

    if (s->num_ports < 1 || s->num_ports > max_ports) {
        error_setg(errp, "num-ports must be 1 to %u", max_ports);
        return;
    }
    if (s->mouse_port > s->num_ports) {
        error_setg(errp, "mouse-port must be 1 to %u, or 0 to look for a "
                   "usb-mouse", s->num_ports);
        return;
    }

    if (s->has_ehci) {
        s->ehci.capsbase = 0;
        s->ehci.opregbase = 0x20;
        s->ehci.portscbase = 0x44;
        s->ehci.portnr = s->num_ports;
        s->ehci.maxframes = 128;
        s->ehci.migrate_fetch_addr_64bit = true;
        s->ehci.companion_enable = true;
        s->ehci.companion_routing = true;
        s->ehci.as = &card->dma_as;
        s->ehci.irq = sbus_card_irq_in(card, 1, USB_LEVEL);
        usb_ehci_init(&s->ehci, DEVICE(card));
        usb_ehci_realize(&s->ehci, DEVICE(card), errp);
        if (*errp) {
            return;
        }
    }
    usb_ohci_init(&s->ohci, DEVICE(card), s->num_ports, 0,
                  s->has_ehci ? s->ehci.bus.qbus.name : NULL, 0, 1,
                  &card->dma_as, usb_sbus_ohci_die, errp);
    if (*errp) {
        return;
    }
    s->ohci.irq = sbus_card_irq_in(card, 0, USB_LEVEL);

    if (s->has_ehci) {
        usb_sbus_add_function(s, &s->ehci_config, EHCI_CONFIG_OFF, EHCI_OFF,
                              &s->ehci.mem, "pciclass,0c0320",
                              "LEMU,sbus-ehci");
    } else {
        usb_sbus_add_function(s, &s->ohci_config, OHCI_CONFIG_OFF, OHCI_OFF,
                              &s->ohci.mem, "pciclass,0c0310",
                              "LEMU,sbus-ohci");
    }
    if (card->obp2_intr) {
        /*
         * Solaris' drivers leave the alignment of their descriptors to the
         * bus. On sun4m that is the SBus' smallest burst; OHCI needs 16, EHCI
         * 32.
         */
        sbus_fcode_bus_min_burst(card, s->has_ehci ? 32 : 16);
    }
    sbus_fcode_int(card, "burst-sizes", 0x3f);
    if (card->bus_path) {
        g_autofree char *text = usb_sbus_alias(s, OHCI_CONFIG_OFF, 0);

        s->alias_pos = sbus_fcode_evaluate(card, text);
        s->machine_done.notify = usb_sbus_machine_done;
        qemu_add_machine_init_done_notifier(&s->machine_done);
    }
    if (s->has_ehci) {
        sbus_fcode_sibling(card);
        usb_sbus_add_function(s, &s->ohci_config, OHCI_CONFIG_OFF, OHCI_OFF,
                              &s->ohci.mem, "pciclass,0c0310",
                              "LEMU,sbus-ohci");
        sbus_fcode_int(card, "burst-sizes", 0x3f);
    }
}

static void usb_sbus_reset(DeviceState *dev)
{
    USBSBusState *s = USB_SBUS(dev);

    usb_sbus_config_reset(&s->ohci_config, 0x10ff, 0x0c031001);
    if (s->has_ehci) {
        usb_sbus_config_reset(&s->ehci_config, 0x10fe, 0x0c032001);
        s->ehci_config.data[0x60] = 0x20;       /* USB 2.0 */
        s->ehci_config.data[0x61] = 0x20;       /* frames of 1 ms */
        ehci_reset(&s->ehci);
    }
    ohci_hard_reset(&s->ohci);
}

static const Property usb_sbus_properties[] = {
    DEFINE_PROP_UINT32("num-ports", USBSBusState, num_ports, 4),
    DEFINE_PROP_UINT32("mouse-port", USBSBusState, mouse_port, 0),
};

static bool usb_sbus_ehci_needed(void *opaque)
{
    return USB_SBUS(opaque)->has_ehci;
}

static const VMStateDescription vmstate_usb_sbus_ehci = {
    .name = TYPE_USB_SBUS "/ehci",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = usb_sbus_ehci_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(ehci_config.data, USBSBusState, CONFIG_SIZE),
        VMSTATE_STRUCT(ehci, USBSBusState, 1, vmstate_ehci, EHCIState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_usb_sbus = {
    .name = TYPE_USB_SBUS,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(parent_obj.lines, USBSBusState, SBUS_LEVELS + 1),
        VMSTATE_UINT8_ARRAY(ohci_config.data, USBSBusState, CONFIG_SIZE),
        VMSTATE_STRUCT(ohci, USBSBusState, 1, vmstate_ohci_state, OHCIState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_usb_sbus_ehci,
        NULL
    }
};

static void usb_sbus_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    SBUS_CARD_CLASS(klass)->card_realize = usb_sbus_realize;
    dc->vmsd = &vmstate_usb_sbus;
    dc->hotpluggable = false;
    device_class_set_legacy_reset(dc, usb_sbus_reset);
    device_class_set_props(dc, usb_sbus_properties);
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
}

static void ohci_sbus_class_init(ObjectClass *klass, const void *data)
{
    DEVICE_CLASS(klass)->desc = "SBus USB 1.1 card (OHCI), as no Sun ever had";
}

static void ehci_sbus_class_init(ObjectClass *klass, const void *data)
{
    DEVICE_CLASS(klass)->desc =
        "SBus USB 2.0 card (EHCI and OHCI), as no Sun ever had";
}

static void ehci_sbus_instance_init(Object *obj)
{
    USB_SBUS(obj)->has_ehci = true;
}

static const TypeInfo usb_sbus_types[] = {
    {
        .name          = TYPE_USB_SBUS,
        .parent        = TYPE_SBUS_CARD,
        .instance_size = sizeof(USBSBusState),
        .class_init    = usb_sbus_class_init,
        .abstract      = true,
    }, {
        .name          = TYPE_OHCI_SBUS,
        .parent        = TYPE_USB_SBUS,
        .class_init    = ohci_sbus_class_init,
    }, {
        .name          = TYPE_EHCI_SBUS,
        .parent        = TYPE_USB_SBUS,
        .instance_init = ehci_sbus_instance_init,
        .class_init    = ehci_sbus_class_init,
    },
};

DEFINE_TYPES(usb_sbus_types)
