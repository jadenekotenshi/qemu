/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * NWS-4000 monitor: the tables from which programs know the machine. The
 * kernel of NEWS-OS finds its devices here, by their names.
 */

#include "monitor.h"

/* with a copy of the ID ROM of the card in it */
struct slot {
    uint32_t number, width, base, unused;
    uint8_t rom[44];
    char product[32];
    uint8_t rom2[132];
};

struct bus_param {
    uint32_t attributes, clock, slots;
    uint32_t io_size, io_base, segment_size;
    uint32_t int_high, int_low;
    uint32_t dma_burst, dma_mask, dma_entries;
    uint32_t unused[9];
};

struct bus {
    uint32_t number;
    struct bus_param *param;
    struct slot *slots;
    void *segments;
    struct bus *next;
    uint32_t unused[3];
};

struct unit {
    struct controller *controller;
    int unit;
    uint32_t unused[2];
};

struct controller {
    int number, max_unit;
    uint32_t unused1;
    uint32_t slot_base;
    uint32_t unused2;
    uint32_t base;
    void *softc;
    struct device *device;
    struct bus *bus;
    int slot;
    struct unit slave[3];
    struct unit parent;
    struct controller *next;
    uint32_t unused3[5];
};

struct device {
    const char *name, *vendor;
    int attributes, revision;
    void *core;
    void *functions[16];
    struct controller *controllers;
    struct device *next;
    uint32_t unused;
};

/* attributes of a device */
#define CHARACTERS      1
#define CONSOLE_IN      2
#define CONSOLE_OUT     4
#define SCREEN          8
#define CLOCK           0x10

struct sysinfo {
    uint16_t revision, unused1;
    uint32_t apcall;
    int error_number;
    uint32_t load_base, load_limit;
    struct device *devices;
    struct bus *buses;
    int exec_error;
    uint32_t memory_base_high, memory_base;
    uint32_t memory, message_buffer, free_memory;
    char **environment;
    void *io_blocks, *allocated, *commands;
    uint32_t unused2;
    struct {
        uint32_t mask;
        void (*handler)(void);
    } interrupts[8];
    void (*exceptions)(void);
    uint32_t rom_revision;
    uint32_t unused3[28];
};

_Static_assert(sizeof(struct slot) == 224, "slot");
_Static_assert(offsetof(struct slot, product) == 60, "slot");
_Static_assert(sizeof(struct bus_param) == 80, "bus_param");
_Static_assert(sizeof(struct bus) == 32, "bus");
_Static_assert(sizeof(struct controller) == 128, "controller");
_Static_assert(offsetof(struct controller, parent) == 88, "parent");
_Static_assert(sizeof(struct device) == 96, "device");
_Static_assert(offsetof(struct sysinfo, rom_revision) == 140, "sysinfo");
_Static_assert(sizeof(struct sysinfo) == 256, "sysinfo");

/* What is on the board, and on which other device it hangs */
static const struct {
    const char *name;
    uint8_t attributes, max_unit, slot;
    uint32_t base[2];
    const char *slave;
} devices[] = {
    { "clock", CHARACTERS | CLOCK, 0, 0, { 0xbfb17fe0 } },
    { "dmac3", CHARACTERS, 0, 0, { 0xbe200000, 0xbe300000 } },
    { "spifi", CHARACTERS, 0, 0, { 0xbe280000, 0xbe380000 }, "dmac3" },
    { "scsi", 0, 77, 0, { 0, 1 }, "spifi" },
    { "esccf", CHARACTERS | CONSOLE_IN | CONSOLE_OUT, 1, 0, { 0xbe900000 } },
    { "fd", 0, 0, 0, { 0xbed20000 } },
    { "lp", CHARACTERS | CONSOLE_OUT, 0, 0, { 0xbed50000 } },
    { "sb", CHARACTERS, 0, 0, { 0xbed30000 } },
    { "xg", CHARACTERS | SCREEN, 0, 0, { 0xb8000000 } },
    { "bitmap", CHARACTERS | CONSOLE_OUT, 0, 0, { 0 }, "xg" },
    { "kb", CHARACTERS | CONSOLE_IN, 0, 0, { 0xbfa00000 } },
    { "ms", CHARACTERS, 0, 0, { 0xbfa00014 } },
    { "sonic", CHARACTERS, 0, 1, { 0xbe600000 } },
    { "ethernet", CHARACTERS, 0, 0, { 0 }, "sonic" },
    { "mem", 0 },
    { "null", CHARACTERS },
};

#define DEVICES         (sizeof(devices) / sizeof(devices[0]))
#define SLOTS           4

static struct sysinfo sysinfo;
static struct bus bus;
static struct bus_param bus_param;
static struct slot slots[SLOTS + 1];         /* and the main board */
static struct device device[DEVICES + 1];
static struct controller controller[DEVICES * 2 + 1];
static uint32_t segments[32];
static uint32_t io_blocks[64];

uint8_t dma_map[MAP_PAGE] __attribute__((section(".bss.dma_map"),
                                         aligned(MAP_PAGE)));
uint8_t bounce[BOUNCE_SIZE] __attribute__((section(".bss.bounce"),
                                           aligned(MAP_PAGE)));

static void nothing(void)
{
}

static struct controller *find(const char *name, int number)
{
    struct device *d;
    struct controller *c;

    for (d = sysinfo.devices; d; d = d->next) {
        for (c = str_cmp(d->name, name) ? NULL : d->controllers; c;
             c = c->next) {
            if (c->number == number) {
                return c;
            }
        }
    }
    return NULL;
}

static struct controller *add(struct device *d, struct controller *c,
                              int number, int max_unit, int slot,
                              uint32_t base)
{
    struct controller **last = &d->controllers;

    while (*last) {
        last = &(*last)->next;
    }
    *last = c;
    c->number = number;
    c->max_unit = max_unit;
    c->base = base;
    c->device = d;
    c->bus = &bus;
    c->slot = slot;
    return c;
}

static void hang(struct controller *c, int n, const char *name, int number)
{
    struct controller *slave = find(name, number);

    if (slave) {
        c->slave[n].controller = slave;
        slave->parent.controller = c;
    }
}

void *tables_make(uint32_t apcall, char **environment, int screen)
{
    struct controller *free = controller, *c;
    struct device *d = device;
    unsigned i, n;

    memset(&sysinfo, 0, sizeof(sysinfo));
    memset(device, 0, sizeof(device));
    memset(controller, 0, sizeof(controller));

    bus_param.clock = 25000000;
    bus_param.slots = SLOTS;
    bus_param.io_size = 0x6000000;
    bus_param.io_base = 0xb8000000;
    bus_param.segment_size = 0x400000;
    bus_param.int_high = 3;
    bus_param.int_low = 2;
    bus_param.dma_burst = 64;
    bus_param.dma_mask = 0xffffffff;
    bus_param.dma_entries = MAP_PAGE / 4;
    bus.param = &bus_param;
    bus.slots = slots;
    bus.segments = segments;
    for (i = 0; i < SLOTS; i++) {
        slots[i].number = i + 1;
    }
    memcpy(slots[SLOTS].product, "MPU-34", 7);

    for (i = 0; i < DEVICES; i++, d++) {
        d->name = devices[i].name;
        d->vendor = "Sony";
        d->attributes = devices[i].attributes;
        d->next = i ? d - 1 : NULL;
        sysinfo.devices = d;
        for (n = 0; !n || (n < 2 && devices[i].base[n]); n++) {
            c = add(d, free++, n, devices[i].max_unit, devices[i].slot,
                    n && !devices[i].base[0] ? 0 : devices[i].base[n]);
            if (devices[i].slave) {
                hang(c, 0, devices[i].slave, n);
            }
        }
    }
    d->name = "console";
    d->vendor = "Sony";
    d->attributes = CHARACTERS;
    d->next = d - 1;
    sysinfo.devices = d;
    c = add(d, free, 0, 0, 0, 0);
    hang(c, 0, screen ? "kb" : "esccf", 0);
    hang(c, 1, screen ? "bitmap" : "esccf", 0);
    hang(c, 2, "lp", 0);

    sysinfo.revision = 2;
    sysinfo.apcall = apcall;
    sysinfo.load_base = 0xa0001000;
    sysinfo.load_limit = 0xa0300000;
    sysinfo.buses = &bus;
    sysinfo.memory = ram_size;
    sysinfo.message_buffer = 0x4000;
    sysinfo.free_memory = PHYS(dma_map);
    sysinfo.environment = environment;
    sysinfo.io_blocks = io_blocks;
    for (i = 0; i < 8; i++) {
        sysinfo.interrupts[i].mask = (0xfeff & ~(0xff << (i + 8))) << 16 |
                                     1 << (i + 8) | 1;
        sysinfo.interrupts[i].handler = nothing;
    }
    sysinfo.exceptions = nothing;
    sysinfo.rom_revision = 0x01000000;

    /* the kernel reads this while it changes the TLB: not through it */
    return (void *)(0x80000000 | PHYS(&sysinfo));
}
