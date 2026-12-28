/*
 * Sun SYSIO: the UPA to SBus bridge of the SBus sun4u machines (Ultra 1,
 * Ultra 2)
 *
 * It holds the SBus control registers, the IOMMU and streaming buffer that
 * DVMA goes through, the interrupt mapping and clear registers that turn
 * interrupt lines into UPA interrupt vectors, and two 1 MHz counters.
 *
 * The register layout is in NetBSD's sys/arch/sparc64/dev/sbusreg.h, the
 * bits in illumos' sun4u/sys/sysioerr.h and sysiosbus.h, and the use of
 * both in Linux' arch/sparc/kernel/sbus.c.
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
#include "hw/sparc/sparc64.h"
#include "hw/sparc/sun4u_sysio.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "trace.h"

#define UPA_PORTID          0x0000
#define UPA_CONFIG          0x0008
#define SYSIO_CSR           0x0010
#define ECC_CTRL            0x0020
#define UE_AFSR             0x0030
#define UE_AFAR             0x0038
#define CE_AFSR             0x0040
#define CE_AFAR             0x0048
#define SBUS_CR             0x2000
#define SBUS_AFSR           0x2010
#define SBUS_AFAR           0x2018
#define IOMMU_REGS          0x2400
#define STRBUF_CTRL         0x2800
#define STRBUF_PFLUSH       0x2808
#define STRBUF_FSYNC        0x2810
#define SLOT_IMAP           0x2c00  /* to 0x2c18 */
#define INTR_RETRY          0x2c20
#define OBIO_IMAP           0x3000  /* to 0x3098 */
#define GFX_IMAP            0x3090
#define SLOT_ICLR           0x3400  /* to 0x34f8 */
#define OBIO_ICLR           0x3800  /* to 0x3888 */
#define TIMER_REGS          0x3c00  /* to 0x3c18 */
#define SLOT_INT_DIAG       0x4800
#define OBIO_INT_DIAG       0x4808

#define SYSIO_PORT          0x1fULL     /* its UPA port, and its IGN */
#define SYSIO_VERSION       1ULL

#define IMAP_VALID          0x80000000U
#define IMAP_TID_SHIFT      26
#define IMAP_TID_MASK       0x7c000000U
#define IMAP_WMASK          (IMAP_VALID | IMAP_TID_MASK)
#define IMAP_VECTOR_MASK    0x7ff

#define TIMER_IEN           0x80000000U
#define TIMER_RELOAD        0x40000000U
#define TIMER_PERIODIC      0x20000000U
#define TIMER_COUNT_MASK    0x1fffffffU

/* the writable bits of the SBus control register: no error or version bits */
#define SBUS_CR_WMASK       0x73fULL

/*
 * The on-board mapping and clear registers, in the order they have in the
 * register file, with the ino each stands for: 0 where there is none.
 */
static const uint8_t obio_ino[20] = {
    SYSIO_INO_SCSI, SYSIO_INO_ETH, SYSIO_INO_BPP, SYSIO_INO_AUDIO,
    SYSIO_INO_PFAIL, SYSIO_INO_ZS, SYSIO_INO_FLOPPY, SYSIO_INO_THERMAL,
    SYSIO_INO_KBD, SYSIO_INO_MOUSE, SYSIO_INO_SERIAL, 0,
    SYSIO_INO_TIMER0, SYSIO_INO_TIMER1, SYSIO_INO_UE, SYSIO_INO_CE,
    SYSIO_INO_SBERR, SYSIO_INO_PM,
    /* UPA graphics and the UPA expansion: whole vectors of the guest's */
    0, 0,
};

static int sysio_obio_index(unsigned ino)
{
    for (int i = 0; i < ARRAY_SIZE(obio_ino); i++) {
        if (obio_ino[i] == ino) {
            return i;
        }
    }
    return -1;
}

static uint32_t sysio_imap(SysioState *s, unsigned ino)
{
    int i;

    if (ino < 0x20) {
        return s->regs[(SLOT_IMAP >> 3) + (ino >> 3)];
    }
    if (ino == SYSIO_INO_GFX) {
        return s->regs[GFX_IMAP >> 3];
    }
    i = sysio_obio_index(ino);
    return i < 0 ? 0 : s->regs[(OBIO_IMAP >> 3) + i];
}

/*
 * Each ino is idle, received or pending. One that is up, idle and enabled
 * sends its vector to the CPU its mapping register names. A CPU that still
 * has a vector in its receive register refuses it, and the SYSIO tries
 * again once the CPU has taken that one. The ino then stays pending until
 * the guest writes its clear register. The UPA graphics card has no clear
 * register: each of its pulses is one vector.
 */
static void sysio_update_irqs(SysioState *s)
{
    uint64_t ready = (s->irq_in | s->latched) & ~s->pending;

    for (unsigned n = 1; ready && n <= SYSIO_NUM_INO; n++) {
        unsigned ino = (s->last + n) % SYSIO_NUM_INO;
        uint32_t imap;
        unsigned tid, vector;

        if (!(ready & (1ULL << ino))) {
            continue;
        }
        ready &= ~(1ULL << ino);
        imap = sysio_imap(s, ino);
        tid = (imap & IMAP_TID_MASK) >> IMAP_TID_SHIFT;
        if (!(imap & IMAP_VALID) || tid >= SYSIO_MAX_CPUS || !s->cpu[tid]) {
            continue;
        }
        vector = ino == SYSIO_INO_GFX ? imap & IMAP_VECTOR_MASK :
                                        (SYSIO_PORT << 6) | ino;
        if (sparc64_cpu_send_ivec(s->cpu[tid], vector, 0, 0)) {
            trace_sun4u_sysio_ivec(ino, tid);
            if (ino != SYSIO_INO_GFX) {
                s->pending |= 1ULL << ino;
            }
            s->latched &= ~(1ULL << ino);
            s->last = ino;
        }
    }
}

static void sysio_set_irq(void *opaque, int ino, int level)
{
    SysioState *s = opaque;

    if (ino != SYSIO_INO_GFX) {
        s->irq_in = deposit64(s->irq_in, ino, 1, !!level);
    } else if (level) {
        s->latched |= 1ULL << ino;
    }
    if (level) {
        sysio_update_irqs(s);
    }
}

static void sysio_ivec_taken(void *opaque, int n, int level)
{
    if (level) {
        sysio_update_irqs(opaque);
    }
}

static void sysio_clear_ino(SysioState *s, unsigned ino, uint64_t state)
{
    /* 0 idle, 1 received, 3 pending: OpenBoot and the kernels write 0 */
    if ((state & 3) == 3) {
        s->pending |= 1ULL << ino;
    } else {
        s->pending &= ~(1ULL << ino);
        s->latched = deposit64(s->latched, ino, 1, (state & 3) == 1);
    }
    sysio_update_irqs(s);
}

static uint64_t sysio_ino_state(SysioState *s, unsigned ino)
{
    uint64_t bit = 1ULL << ino;

    return s->pending & bit ? 3 : (s->irq_in | s->latched) & bit ? 1 : 0;
}

/* The counters: 29 bits at 1 MHz, against a limit */
static uint32_t sysio_timer_period(SysioTimer *t)
{
    uint32_t limit = t->limit & TIMER_COUNT_MASK;

    /* without PERIODIC the count goes past the limit, to its full width */
    if (!(t->limit & TIMER_PERIODIC) || !limit) {
        return TIMER_COUNT_MASK + 1;
    }
    return limit;
}

static uint32_t sysio_timer_count(SysioTimer *t)
{
    int64_t us = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->epoch) / 1000;

    return us % sysio_timer_period(t);
}

/*
 * OpenBoot has the CPU's clock from %tick over a wait of 64 ms, and Solaris
 * takes it from there. The main loop wakes up one or two ms late, some
 * percent of that. So wake up early from a long wait, and pass through the
 * main loop without sleeping for the last few ms.
 */
#define TIMER_LONG_WAIT_NS  (15 * SCALE_MS)
#define TIMER_EARLY_NS      (4 * SCALE_MS)

static void sysio_timer_arm(SysioTimer *t)
{
    uint32_t limit = t->limit & TIMER_COUNT_MASK;
    uint32_t period = sysio_timer_period(t);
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

static void sysio_timer_cb(void *opaque)
{
    SysioTimer *t = opaque;
    SysioState *s = t->sysio;

    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (now < t->due) {
        timer_mod(t->timer, now);
        return;
    }
    s->latched |= 1ULL << (SYSIO_INO_TIMER0 + (t - s->timer));
    sysio_timer_arm(t);
    sysio_update_irqs(s);
}

static uint64_t sysio_read_reg(SysioState *s, hwaddr addr)
{
    uint64_t val = s->regs[addr >> 3];
    unsigned ino;

    switch (addr) {
    case SLOT_INT_DIAG:
        val = 0;
        for (ino = 0; ino < 0x20; ino++) {
            val |= sysio_ino_state(s, ino) << (ino * 2);
        }
        break;
    case OBIO_INT_DIAG:
        val = 0;
        for (int i = 0; i < 18; i++) {
            if (obio_ino[i]) {
                /* the register that is missing at 11 has no bits here */
                val |= sysio_ino_state(s, obio_ino[i]) <<
                       ((i < 11 ? i : i - 1) * 2);
            }
        }
        break;
    case TIMER_REGS:
    case TIMER_REGS + 0x10:
        val = sysio_timer_count(&s->timer[(addr - TIMER_REGS) >> 4]);
        break;
    case TIMER_REGS + 0x08:
    case TIMER_REGS + 0x18:
        val = s->timer[(addr - TIMER_REGS) >> 4].limit;
        break;
    default:
        break;
    }
    return val;
}

/*
 * The registers have 64 bits. OpenBoot and Solaris 2.6 use some of them a
 * half at a time: the low half, which has all that matters, is at 4.
 */
static uint64_t sysio_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t val = sysio_read_reg(opaque, addr & ~7ULL);

    if (size == 4) {
        val = addr & 4 ? (uint32_t)val : val >> 32;
    }
    trace_sun4u_sysio_read(addr, val, size);
    return val;
}

static void sysio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    SysioState *s = opaque;
    uint64_t *reg = &s->regs[addr >> 3];

    trace_sun4u_sysio_write(addr, val, size);
    if (size == 4) {
        val = addr & 4 ? val : val << 32;
        addr &= ~7ULL;
    }

    switch (addr) {
    case UPA_PORTID:
    case UE_AFAR:
    case CE_AFAR:
    case SBUS_AFAR:
    case SLOT_INT_DIAG:
    case OBIO_INT_DIAG:
        break;
    case SYSIO_CSR:
        *reg = (*reg & ~0xfULL) | (val & 0xf);
        break;
    case UE_AFSR:
    case CE_AFSR:
    case SBUS_AFSR:
        /* the six error bits are write-one-to-clear */
        *reg &= ~(val & 0xfc00000000000000ULL);
        break;
    case SBUS_CR:
        *reg = (*reg & ~SBUS_CR_WMASK) | (val & SBUS_CR_WMASK);
        break;
    case STRBUF_PFLUSH:
        /* DVMA writes reach memory at once: there is nothing to flush */
        break;
    case STRBUF_FSYNC:
        /*
         * The flush is done: say so where the guest waits for it. Solaris
         * has 32-bit flags at any such address; Linux and NetBSD look for
         * a nonzero 64-bit one.
         */
        address_space_stl_be(&address_space_memory, val & ~3ULL, 1,
                             MEMTXATTRS_UNSPECIFIED, NULL);
        break;
    case SLOT_IMAP ... SLOT_IMAP + 0x18:
    case OBIO_IMAP ... OBIO_IMAP + 0x88:
        *reg = (*reg & ~(uint64_t)IMAP_WMASK) | (val & IMAP_WMASK);
        sysio_update_irqs(s);
        break;
    case OBIO_IMAP + 0x90:
    case OBIO_IMAP + 0x98:
        /* the UPA slaves' own vectors: the guest sets all of them */
        *reg = val & (IMAP_WMASK | IMAP_VECTOR_MASK);
        sysio_update_irqs(s);
        break;
    case SLOT_ICLR ... SLOT_ICLR + 0xf8:
        sysio_clear_ino(s, (addr - SLOT_ICLR) >> 3, val);
        break;
    case OBIO_ICLR ... OBIO_ICLR + 0x88:
        if (obio_ino[(addr - OBIO_ICLR) >> 3]) {
            sysio_clear_ino(s, obio_ino[(addr - OBIO_ICLR) >> 3], val);
        }
        break;
    case TIMER_REGS:
    case TIMER_REGS + 0x10:
        {
            SysioTimer *t = &s->timer[(addr - TIMER_REGS) >> 4];

            t->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                       (int64_t)(val & TIMER_COUNT_MASK) * 1000;
            sysio_timer_arm(t);
        }
        break;
    case TIMER_REGS + 0x08:
    case TIMER_REGS + 0x18:
        {
            SysioTimer *t = &s->timer[(addr - TIMER_REGS) >> 4];
            uint32_t count = sysio_timer_count(t);

            if (val & TIMER_RELOAD) {
                count = 0;
            }
            t->limit = val;
            t->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                       (int64_t)count * 1000;
            sysio_timer_arm(t);
        }
        break;
    default:
        /* the slot configuration, the ECC control and the diagnostics */
        *reg = val;
        break;
    }
}

static const MemoryRegionOps sysio_ops = {
    .read = sysio_read,
    .write = sysio_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
};

static void sysio_reset_hold(Object *obj, ResetType type)
{
    SysioState *s = SUN4U_SYSIO(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[UPA_PORTID >> 3] = 0xfc00000000000000ULL;
    s->regs[SYSIO_CSR >> 3] = (SYSIO_VERSION << 56) | (SYSIO_PORT << 51) |
                              (SYSIO_PORT << 46);
    s->regs[SBUS_CR >> 3] = SYSIO_VERSION << 56;
    for (int i = 0; i < 4; i++) {
        s->regs[(SLOT_IMAP >> 3) + i] = (SYSIO_PORT << 6) | (i << 3);
    }
    for (int i = 0; i < ARRAY_SIZE(obio_ino); i++) {
        if (obio_ino[i]) {
            s->regs[(OBIO_IMAP >> 3) + i] = (SYSIO_PORT << 6) | obio_ino[i];
        }
    }
    for (int i = 0; i < 2; i++) {
        s->timer[i].limit = 0;
        s->timer[i].epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        timer_del(s->timer[i].timer);
    }
    /* the lines (irq_in) are the devices' own */
    s->latched = 0;
    s->pending = 0;
    s->last = SYSIO_NUM_INO - 1;
}

static void sysio_realize(DeviceState *dev, Error **errp)
{
    SysioState *s = SUN4U_SYSIO(dev);

    if (!s->iommu) {
        error_setg(errp, "sun4u-sysio: the 'iommu' link is not set");
        return;
    }
    memory_region_add_subregion_overlap(&s->mmio, IOMMU_REGS,
                    sysbus_mmio_get_region(SYS_BUS_DEVICE(s->iommu), 0), 1);
}

static void sysio_init(Object *obj)
{
    SysioState *s = SUN4U_SYSIO(obj);

    memory_region_init_io(&s->mmio, obj, &sysio_ops, s, "sun4u-sysio",
                          SYSIO_REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    qdev_init_gpio_in(DEVICE(obj), sysio_set_irq, SYSIO_NUM_INO);
    qdev_init_gpio_in_named(DEVICE(obj), sysio_ivec_taken, "ivec-taken",
                            SYSIO_MAX_CPUS);
    for (int i = 0; i < 2; i++) {
        s->timer[i].sysio = s;
        s->timer[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sysio_timer_cb,
                                         &s->timer[i]);
    }
}

static int sysio_post_load(void *opaque, int version_id)
{
    SysioState *s = opaque;

    sysio_timer_arm(&s->timer[0]);
    sysio_timer_arm(&s->timer[1]);
    return 0;
}

static const VMStateDescription vmstate_sysio_timer = {
    .name = "sun4u-sysio/timer",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(limit, SysioTimer),
        VMSTATE_INT64(epoch, SysioTimer),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_sysio = {
    .name = "sun4u-sysio",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = sysio_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(regs, SysioState, SYSIO_REGS_SIZE / 8),
        VMSTATE_STRUCT_ARRAY(timer, SysioState, 2, 1, vmstate_sysio_timer,
                             SysioTimer),
        VMSTATE_UINT64(irq_in, SysioState),
        VMSTATE_UINT64(latched, SysioState),
        VMSTATE_UINT64(pending, SysioState),
        VMSTATE_UINT32(last, SysioState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property sysio_properties[] = {
    DEFINE_PROP_LINK("iommu", SysioState, iommu, TYPE_SUN4U_IOMMU,
                     IOMMUState *),
    DEFINE_PROP_LINK("cpu0", SysioState, cpu[0], TYPE_SPARC_CPU, SPARCCPU *),
    DEFINE_PROP_LINK("cpu1", SysioState, cpu[1], TYPE_SPARC_CPU, SPARCCPU *),
};

static void sysio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Sun SYSIO UPA to SBus bridge";
    dc->realize = sysio_realize;
    dc->vmsd = &vmstate_sysio;
    dc->user_creatable = false;
    rc->phases.hold = sysio_reset_hold;
    device_class_set_props(dc, sysio_properties);
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
}

static const TypeInfo sysio_info = {
    .name          = TYPE_SUN4U_SYSIO,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SysioState),
    .instance_init = sysio_init,
    .class_init    = sysio_class_init,
};

static void sysio_register_types(void)
{
    type_register_static(&sysio_info);
}

type_init(sysio_register_types)
