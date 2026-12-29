/*
 * A plug-in SBus card: its slot, its FCode PROM, its DMA and its interrupts
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/sbus/sbus_card.h"

#define PROM_SIZE           0x2000
#define FCODE_HEADER        8

/* SBus level -> processor interrupt level, as sun4m's boot PROM knows it */
static const uint8_t sbus_level_to_pil[SBUS_LEVELS + 1] = {
    0, 2, 3, 5, 7, 9, 11, 13
};

void sbus_card_set_irq(SBusCard *card, unsigned source, unsigned level,
                       bool on)
{
    assert(level >= 1 && level <= SBUS_LEVELS && source < 32);
    card->lines[level] = deposit32(card->lines[level], source, 1, on);
    qemu_set_irq(card->irq[level - 1], card->lines[level] != 0);
}

static void sbus_card_irq_handler(void *opaque, int n, int on)
{
    sbus_card_set_irq(opaque, n >> 3, n & 7, on);
}

qemu_irq sbus_card_irq_in(SBusCard *card, unsigned source, unsigned level)
{
    return qemu_allocate_irq(sbus_card_irq_handler, card, source << 3 | level);
}

static void fcode_token(SBusCard *card, unsigned token)
{
    uint8_t b[2] = { token >> 8, token };

    g_byte_array_append(card->fcode, token > 0xff ? b : b + 1,
                        token > 0xff ? 2 : 1);
}

static void fcode_literal(SBusCard *card, uint32_t val)
{
    uint8_t b[4];

    stl_be_p(b, val);
    fcode_token(card, 0x10);                    /* b(lit) */
    g_byte_array_append(card->fcode, b, 4);
}

static void fcode_text(SBusCard *card, const void *text, unsigned len)
{
    uint8_t n = len;

    assert(len <= 0xff);
    fcode_token(card, 0x12);                    /* b(") */
    g_byte_array_append(card->fcode, &n, 1);
    g_byte_array_append(card->fcode, text, len);
}

/* begin a method that others can call; TOKEN is from 0x800 on */
static void fcode_method(SBusCard *card, const char *name, unsigned token)
{
    uint8_t n = strlen(name);

    fcode_token(card, 0xca);                    /* external-token */
    g_byte_array_append(card->fcode, &n, 1);
    g_byte_array_append(card->fcode, (const uint8_t *)name, n);
    fcode_token(card, token);
    fcode_token(card, 0xb7);                    /* b(:) */
}

static void fcode_property(SBusCard *card, const char *prop)
{
    fcode_text(card, prop, strlen(prop));
    fcode_token(card, 0x110);                   /* property */
}

/* one more number for a property; the first makes it */
static void fcode_encode_int(SBusCard *card, uint32_t val, bool first)
{
    fcode_literal(card, val);
    fcode_token(card, 0x111);                   /* encode-int */
    if (!first) {
        fcode_token(card, 0x112);               /* encode+ */
    }
}

void sbus_fcode_sibling(SBusCard *card)
{
    fcode_token(card, 0x127);                   /* finish-device */
    fcode_token(card, 0x11f);                   /* new-device */
}

void sbus_fcode_child(SBusCard *card)
{
    fcode_token(card, 0x11f);
}

void sbus_fcode_end_child(SBusCard *card)
{
    fcode_token(card, 0x127);
}

void sbus_fcode_name(SBusCard *card, const char *name)
{
    fcode_text(card, name, strlen(name));
    fcode_token(card, 0x201);                   /* device-name */
}

void sbus_fcode_int(SBusCard *card, const char *prop, uint32_t val)
{
    fcode_encode_int(card, val, true);
    fcode_property(card, prop);
}

void sbus_fcode_str(SBusCard *card, const char *prop, const char *val)
{
    fcode_text(card, val, strlen(val));
    fcode_token(card, 0x114);                   /* encode-string */
    fcode_property(card, prop);
}

void sbus_fcode_bytes(SBusCard *card, const char *prop, const uint8_t *val,
                      unsigned len)
{
    fcode_text(card, val, len);
    fcode_token(card, 0x115);                   /* encode-bytes */
    fcode_property(card, prop);
}

void sbus_fcode_flag(SBusCard *card, const char *prop)
{
    fcode_token(card, 0xa5);                    /* 0 */
    fcode_token(card, 0xa5);
    fcode_property(card, prop);
}

void sbus_fcode_reg(SBusCard *card, const uint32_t (*regs)[2], unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        fcode_encode_int(card, card->slot, i == 0);
        fcode_encode_int(card, regs[i][0], false);
        fcode_encode_int(card, regs[i][1], false);
    }
    fcode_property(card, "reg");
}

void sbus_fcode_ranges(SBusCard *card)
{
    fcode_encode_int(card, card->slot, true);   /* child */
    fcode_encode_int(card, 0, false);
    fcode_encode_int(card, card->slot, false);  /* parent */
    fcode_encode_int(card, 0, false);
    fcode_encode_int(card, SBUS_SLOT_SIZE, false);
    fcode_property(card, "ranges");
    sbus_fcode_int(card, "#address-cells", 2);
    sbus_fcode_int(card, "#size-cells", 1);

    /*
     * OpenBoot finds the children by address only with these two methods of
     * their parent. Without them every child's path leads to the first one.
     */
    fcode_method(card, "decode-unit", 0x800);
    fcode_token(card, 0x11b);                   /* parse-2int */
    fcode_token(card, 0xc2);                    /* b(;) */

    fcode_method(card, "encode-unit", 0x801);   /* ( lo hi -- str len ) */
    fcode_token(card, 0xa0);                    /* base */
    fcode_token(card, 0x6d);                    /* @ */
    fcode_token(card, 0x30);                    /* >r */
    fcode_literal(card, 16);
    fcode_token(card, 0xa0);
    fcode_token(card, 0x72);                    /* ! */
    fcode_token(card, 0x49);                    /* swap */
    fcode_token(card, 0x96);                    /* <# */
    fcode_token(card, 0x9a);                    /* u#s */
    fcode_token(card, 0x46);                    /* drop */
    fcode_literal(card, ',');
    fcode_token(card, 0x95);                    /* hold */
    fcode_token(card, 0x9a);
    fcode_token(card, 0x97);                    /* u#> */
    fcode_token(card, 0x31);                    /* r> */
    fcode_token(card, 0xa0);
    fcode_token(card, 0x72);
    fcode_token(card, 0xc2);
}

void sbus_fcode_interrupts(SBusCard *card, unsigned level)
{
    /* see the DBRI: OPENSTEP wants 0x30 | PIL, everybody else the level */
    if (card->obp2_intr) {
        fcode_encode_int(card, 0x30 | sbus_level_to_pil[level], true);
        fcode_encode_int(card, 0, false);
        fcode_property(card, "intr");
    }
    sbus_fcode_int(card, "interrupts", level);
}

unsigned sbus_fcode_evaluate(SBusCard *card, const char *text)
{
    unsigned pos;

    fcode_text(card, text, strlen(text));
    pos = card->fcode->len - strlen(text);
    fcode_token(card, 0xcd);                    /* evaluate */
    return pos;
}

void sbus_fcode_bus_min_burst(SBusCard *card, unsigned bytes)
{
    static const uint8_t no_offset[2];
    unsigned pos;

    fcode_text(card, "burst-sizes", strlen("burst-sizes"));
    fcode_token(card, 0x21d);                   /* get-inherited-property */
    fcode_token(card, 0x34);                    /* 0= */
    fcode_token(card, 0x14);                    /* b?branch */
    pos = card->fcode->len;
    g_byte_array_append(card->fcode, no_offset, 2);
    fcode_token(card, 0x46);                    /* drop: the length */
    fcode_token(card, 0x47);                    /* dup */
    fcode_token(card, 0x6e);                    /* l@ */
    fcode_literal(card, (bytes | bytes << 1) << 16);
    fcode_token(card, 0x24);                    /* or */
    fcode_literal(card, ~((bytes - 1) << 16));
    fcode_token(card, 0x23);                    /* and */
    fcode_token(card, 0x49);                    /* swap */
    fcode_token(card, 0x73);                    /* l! */
    fcode_token(card, 0xb2);                    /* b(>resolve) */
    stw_be_p(card->fcode->data + pos, card->fcode->len - pos);
}

static void sbus_prom_checksum(uint8_t *p)
{
    uint16_t sum = 0;

    for (unsigned i = FCODE_HEADER; i < ldl_be_p(p + 4); i++) {
        sum += p[i];
    }
    stw_be_p(p + 2, sum);
}

void sbus_prom_patch(SBusCard *card, unsigned pos, const char *text)
{
    uint8_t *p = memory_region_get_ram_ptr(&card->prom);

    assert(pos + strlen(text) <= ldl_be_p(p + 4));
    memcpy(p + pos, text, strlen(text));
    sbus_prom_checksum(p);
}

static void sbus_card_realize(DeviceState *dev, Error **errp)
{
    ERRP_GUARD();
    SBusCard *card = SBUS_CARD(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    const char *type = object_get_typename(OBJECT(dev));
    static const uint8_t header[FCODE_HEADER] = { 0xf1, 0x08 };
    g_autofree char *name = NULL;
    uint8_t *p;

    if (!card->dma_mr || card->slot == SBUS_SLOT_AUTO) {
        error_setg(errp, "%s: this machine has no SBus slots", type);
        return;
    }
    address_space_init(&card->dma_as, card->dma_mr, "sbus-card-dma");
    memory_region_init(&card->slot_mr, OBJECT(dev), type, SBUS_SLOT_SIZE);

    card->fcode = g_byte_array_new();
    g_byte_array_append(card->fcode, header, sizeof(header));
    SBUS_CARD_GET_CLASS(card)->card_realize(card, errp);
    if (*errp) {
        return;
    }
    fcode_token(card, 0x00);                    /* end0 */

    /* RAM blocks need a name of their own, and there can be several cards */
    name = g_strdup_printf("%s.prom%u", type, card->slot);
    if (!memory_region_init_rom(&card->prom, OBJECT(dev), name, PROM_SIZE,
                                errp)) {
        return;
    }
    assert(card->fcode->len <= PROM_SIZE);
    p = memory_region_get_ram_ptr(&card->prom);
    memcpy(p, card->fcode->data, card->fcode->len);
    stl_be_p(p + 4, card->fcode->len);
    sbus_prom_checksum(p);
    g_byte_array_free(card->fcode, true);
    card->fcode = NULL;

    memory_region_add_subregion(&card->slot_mr, 0, &card->prom);
    sysbus_init_mmio(sbd, &card->slot_mr);
    for (int i = 0; i < SBUS_LEVELS; i++) {
        sysbus_init_irq(sbd, &card->irq[i]);
    }
}

static const Property sbus_card_properties[] = {
    DEFINE_PROP_UINT32("slot", SBusCard, slot, SBUS_SLOT_AUTO),
    DEFINE_PROP_BOOL("obp2-intr", SBusCard, obp2_intr, false),
    DEFINE_PROP_LINK("dma-mr", SBusCard, dma_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static void sbus_card_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = sbus_card_realize;
    dc->user_creatable = true;
    device_class_set_props(dc, sbus_card_properties);
}

static const TypeInfo sbus_card_info = {
    .name          = TYPE_SBUS_CARD,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .abstract      = true,
    .instance_size = sizeof(SBusCard),
    .class_size    = sizeof(SBusCardClass),
    .class_init    = sbus_card_class_init,
};

static void sbus_card_register_types(void)
{
    type_register_static(&sbus_card_info);
}

type_init(sbus_card_register_types)
