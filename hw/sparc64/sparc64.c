/*
 * QEMU Sun4u/Sun4v System Emulator common routines
 *
 * Copyright (c) 2005 Fabrice Bellard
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
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include "target/sparc/cpu.h"
#include "hw/core/boards.h"
#include "hw/sparc/sparc64.h"
#include "qemu/timer.h"
#include "qemu/atomic.h"
#include "system/reset.h"
#include "exec/tb-flush.h"
#include "trace.h"


#define TICK_MAX             0x7fffffffffffffffULL

static void cpu_kick_irq(SPARCCPU *cpu)
{
    CPUState *cs = CPU(cpu);
    CPUSPARCState *env = &cpu->env;

    cs->halted = 0;
    cpu_check_irqs(env);
    qemu_cpu_kick(cs);
}

/*
 * An interrupt vector for the CPU, irq its ino. level is the vector's
 * interrupt number (INR, the mondo's first data word), as the Sabre sends
 * it from the ino's mapping register; 1 means the Sabre's group (IGN
 * 0x1f) and the ino.
 */
void sparc64_cpu_set_ivec_irq(void *opaque, int irq, int level)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;
    CPUState *cs;

    if (level) {
        if (!(env->ivec_status & 0x20)) {
            trace_sparc64_cpu_ivec_raise_irq(irq);
            cs = CPU(cpu);
            cs->halted = 0;
            env->interrupt_index = TT_IVEC;
            env->ivec_status |= 0x20;
            env->ivec_data[0] = level > 1 ? level : (0x1f << 6) | irq;
            env->ivec_data[1] = 0;
            env->ivec_data[2] = 0;
            cpu_interrupt(cs, CPU_INTERRUPT_HARD);
        }
    } else {
        /*
         * The sabre withdraws the vector when the guest clears or disables
         * its interrupt. Drop it only if it is the one waiting in the
         * receive register: the sabre keeps an interrupt pending after the
         * guest took its vector, and the next vector may be waiting there
         * by the time the guest clears the earlier one.
         */
        if ((env->ivec_status & 0x20) && (env->ivec_data[0] & 0x3f) == irq) {
            trace_sparc64_cpu_ivec_lower_irq(irq);
            cs = CPU(cpu);
            env->ivec_status &= ~0x20;
            cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
        }
    }
}

/*
 * A UPA interrupt vector: three data words into the CPU's receive register.
 * False if it still holds one the guest hasn't taken, which a UPA sender
 * is told too (NACK), to send again later.
 */
bool sparc64_cpu_send_ivec(SPARCCPU *cpu, uint64_t data0, uint64_t data1,
                           uint64_t data2)
{
    CPUSPARCState *env = &cpu->env;
    CPUState *cs = CPU(cpu);

    if (env->ivec_status & 0x20) {
        return false;
    }
    trace_sparc64_cpu_ivec_raise_irq(data0);
    cs->halted = 0;
    env->interrupt_index = TT_IVEC;
    env->ivec_status |= 0x20;
    env->ivec_data[0] = data0;
    env->ivec_data[1] = data1;
    env->ivec_data[2] = data2;
    cpu_interrupt(cs, CPU_INTERRUPT_HARD);
    return true;
}

/*
 * The same from another CPU, but behind the vector the CPU still holds.
 *
 * A CPU takes a vector within nanoseconds, so a sender hardly ever sees a
 * NACK. Here the host may keep the CPU's thread waiting for milliseconds,
 * and a guest that isn't used to a NACK can miss it: OpenBSD enables
 * interrupts before it looks at the dispatch status, and an interrupt
 * handler that sends a vector itself overwrites that. The vector it lost
 * was a TLB flush, and the other CPU went on with a kernel stack that had
 * been freed. False if the queue is full.
 */
bool sparc64_cpu_queue_ivec(SPARCCPU *cpu, uint64_t data0, uint64_t data1,
                            uint64_t data2)
{
    CPUSPARCState *env = &cpu->env;
    uint64_t *data = &env->ivec_queue[env->ivec_queued * 3];

    if (sparc64_cpu_send_ivec(cpu, data0, data1, data2)) {
        return true;
    }
    if (env->ivec_queued == SPARC64_IVEC_QUEUE) {
        return false;
    }
    data[0] = data0;
    data[1] = data1;
    data[2] = data2;
    env->ivec_queued++;
    return true;
}

/* The guest has taken the vector in the receive register: give it the next */
void sparc64_cpu_next_ivec(SPARCCPU *cpu)
{
    CPUSPARCState *env = &cpu->env;
    uint64_t *data = env->ivec_queue;

    if (env->ivec_queued &&
        sparc64_cpu_send_ivec(cpu, data[0], data[1], data[2])) {
        env->ivec_queued--;
        memmove(data, data + 3, env->ivec_queued * 3 * sizeof(*data));
    }
}

typedef struct ResetData {
    SPARCCPU *cpu;
    uint64_t prom_addr;
} ResetData;

static CPUTimer *cpu_timer_create(const char *name, SPARCCPU *cpu,
                                  QEMUBHFunc *cb, uint32_t frequency,
                                  uint64_t disabled_mask, uint64_t npt_mask,
                                  uint32_t softint_bit)
{
    CPUTimer *timer = g_new0(CPUTimer, 1);

    timer->name = name;
    timer->cpu = cpu;
    timer->softint_bit = softint_bit;
    timer->frequency = frequency;
    timer->disabled_mask = disabled_mask;
    timer->npt_mask = npt_mask;

    timer->disabled = 1;
    timer->npt = 1;
    timer->clock_offset = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    timer->qtimer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cb, cpu);

    return timer;
}

static void cpu_timer_reset(CPUTimer *timer)
{
    timer->disabled = 1;
    /*
     * Power-on reset sets TICK.NPT (cpu_timer_create() does too).  Without
     * this a guest that cleared NPT (Solaris does) leaves it clear across a
     * reboot, so firmware sees a different %tick after a reboot than after
     * power-on (OpenBIOS' tick handler, for one, then keeps its 100 Hz tick
     * running after a reboot but not after power-on).
     */
    timer->npt = 1;
    timer->clock_offset = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer->latched = false;

    timer_del(timer->qtimer);
}

/*
 * A CPU that is stopped (cpu_stop): none of its timers may fire.  Unlike a
 * reset the clock offset stays: %stick is one system clock, and the CPU must
 * read the same value when it is started again.
 */
void sparc64_cpu_stop_timers(SPARCCPU *cpu)
{
    CPUSPARCState *env = &cpu->env;
    CPUTimer *timers[] = { env->tick, env->stick, env->hstick };
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(timers); i++) {
        timers[i]->disabled = 1;
        timer_del(timers[i]->qtimer);
    }
}

void sparc64_cpu_reset_timers(SPARCCPU *cpu)
{
    CPUSPARCState *env = &cpu->env;

    cpu_timer_reset(env->tick);
    cpu_timer_reset(env->stick);
    cpu_timer_reset(env->hstick);
}

/* Reset a CPU with its timers and pending interrupts, to start at pc */
void sparc64_cpu_reset_at(SPARCCPU *cpu, uint64_t pc)
{
    CPUSPARCState *env = &cpu->env;

    cpu_reset(CPU(cpu));

    sparc64_cpu_reset_timers(cpu);

    /*
     * Pending interrupt state lives after end_reset_fields, so cpu_reset()
     * keeps it.  A guest that resets while interrupts are pending (Solaris
     * reboot: softint levels and the tick interrupt are routinely pending)
     * would otherwise deliver them to the firmware as soon as it enables
     * PSTATE.IE, before it is ready for them.
     */
    env->softint = 0;
    env->ivec_status = 0;
    memset(env->ivec_data, 0, sizeof(env->ivec_data));
    env->ivec_queued = 0;

    env->pc = pc;
    env->npc = pc + 4;
}

static void main_cpu_reset(void *opaque)
{
    ResetData *s = (ResetData *)opaque;
    CPUSPARCState *env = &s->cpu->env;
    static unsigned int nr_resets;
    bool power_on = nr_resets++ == 0;

    sparc64_cpu_reset_at(s->cpu, s->prom_addr + (power_on ? 0x20 : 0x40));

    env->gregs[1] = 0; /* Memory start */
    env->gregs[2] = current_machine->ram_size; /* Memory size */
    env->gregs[3] = 0; /* Machine description XXX */
    if (!power_on) {
        /*
         * Drop the code translated for the system before. The firmware
         * clears the RAM after a reset, and a store to a page that still
         * has translated blocks invalidates them one by one, each at a
         * cost that grows with their number on the page: after a Linux
         * guest had run for a minute, the clear took over five minutes.
         */
        queue_tb_flush(CPU(s->cpu));
    }
}

static void tick_irq(void *opaque)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;

    CPUTimer *timer = env->tick;

    if (timer->disabled) {
        trace_sparc64_cpu_tick_irq_disabled();
        return;
    } else {
        trace_sparc64_cpu_tick_irq_fire();
    }
    timer->last_due = timer->expires;

    /*
     * The vCPU thread read-modify-writes the same word (set/clear_softint in
     * int64_helper.c) without the BQL, so this must be one atomic update: a
     * plain |= can store back a stale copy and resurrect a level bit the
     * guest has just cleared (an interrupt with an empty software queue,
     * "bad unknown trap at TL 1" in pil_interrupt).
     */
    qatomic_or(&env->softint, SOFTINT_TIMER);
    timer->latched = true;
    cpu_kick_irq(cpu);
}

static void stick_irq(void *opaque)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;

    CPUTimer *timer = env->stick;

    if (timer->disabled) {
        trace_sparc64_cpu_stick_irq_disabled();
        return;
    } else {
        trace_sparc64_cpu_stick_irq_fire();
    }

    qatomic_or(&env->softint, SOFTINT_STIMER);
    timer->latched = true;
    cpu_kick_irq(cpu);
}

static void hstick_irq(void *opaque)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;

    CPUTimer *timer = env->hstick;

    if (timer->disabled) {
        trace_sparc64_cpu_hstick_irq_disabled();
        return;
    } else {
        trace_sparc64_cpu_hstick_irq_fire();
    }

    qatomic_or(&env->softint, SOFTINT_STIMER);
    cpu_kick_irq(cpu);
}

static int64_t cpu_to_timer_ticks(int64_t cpu_ticks, uint32_t frequency)
{
    return muldiv64(cpu_ticks, NANOSECONDS_PER_SECOND, frequency);
}

static uint64_t timer_to_cpu_ticks(int64_t timer_ticks, uint32_t frequency)
{
    return muldiv64(timer_ticks, frequency, NANOSECONDS_PER_SECOND);
}

void cpu_tick_set_count(CPUTimer *timer, uint64_t count)
{
    uint64_t real_count = count & ~timer->npt_mask;
    uint64_t npt_bit = count & timer->npt_mask;

    int64_t vm_clock_offset = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                    cpu_to_timer_ticks(real_count, timer->frequency);

    trace_sparc64_cpu_tick_set_count(timer->name, real_count,
                                     timer->npt ? "disabled" : "enabled",
                                     timer);

    timer->npt = npt_bit ? 1 : 0;
    timer->clock_offset = vm_clock_offset;

    /*
     * The compare matches the new count: Sun's OpenBoot keeps its clock
     * going by zeroing %tick at each interrupt, with %tick_cmpr left as
     * it was. A count already past the compare matches only after it
     * wraps.
     */
    if (timer->limit & ~timer->disabled_mask && !timer->disabled) {
        uint64_t real_limit = timer->limit & ~timer->disabled_mask;

        if (real_limit > real_count) {
            timer->expires = vm_clock_offset +
                             cpu_to_timer_ticks(real_limit, timer->frequency);
            timer_mod(timer->qtimer, timer->expires);
        } else {
            timer_del(timer->qtimer);
        }
    }
}

uint64_t cpu_tick_get_count(CPUTimer *timer)
{
    uint64_t real_count = timer_to_cpu_ticks(
                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - timer->clock_offset,
                    timer->frequency);

    trace_sparc64_cpu_tick_get_count(timer->name, real_count,
                                     timer->npt ? "disabled" : "enabled",
                                     timer);

    if (timer->npt) {
        real_count |= timer->npt_mask;
    }

    return real_count;
}

/*
 * A compare the guest turns off drops the interrupt it latched in %softint
 * and the guest hasn't cleared. The hardware keeps the bit, but a kernel
 * that stops the firmware's clock does so microseconds after raising %pil,
 * and under TCG those first instructions on fresh pages take half a
 * millisecond or more. Sun's OpenBoot's clock interrupt comes every
 * 10 ms, so a match came in that window on 5-10% of FreeBSD 12.4 boots.
 * FreeBSD stops the compare but doesn't clear TICK_INT; OpenBoot's
 * SUNW,set-trap-table then lowers %pil to 13 with the kernel's trap table
 * live, the interrupt lands in the kernel in the middle of the PROM's
 * Forth, and the PROM ends up writing a bad %tba:
 * "Trap 0x0010 while trap level (5) >= MAXTL (5)".
 * A soft interrupt the guest posted itself (set_softint) stays.
 */
static void cpu_timer_drop_latched(CPUTimer *timer)
{
    CPUSPARCState *env;

    if (!timer->softint_bit || !timer->cpu) {
        return;
    }
    BQL_LOCK_GUARD();
    if (!timer->latched) {
        return;
    }
    env = &timer->cpu->env;
    timer->latched = false;
    if (env->softint & timer->softint_bit) {
        env->softint &= ~timer->softint_bit;
        trace_sparc64_cpu_tick_drop_latched(timer->name, env->softint);
        cpu_check_irqs(env);
    }
}

void cpu_tick_set_limit(CPUTimer *timer, uint64_t limit)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool was_enabled = !timer->disabled;

    uint64_t real_limit = limit & ~timer->disabled_mask;
    timer->disabled = (limit & timer->disabled_mask) ? 1 : 0;
    if (was_enabled && timer->disabled) {
        cpu_timer_drop_latched(timer);
    }
    timer->limit = limit;

    int64_t expires = cpu_to_timer_ticks(real_limit, timer->frequency) +
                    timer->clock_offset;

    if (expires < now) {
        expires = now + 1;
    }

    trace_sparc64_cpu_tick_set_limit(timer->name, real_limit,
                                     timer->disabled ? "disabled" : "enabled",
                                     timer, limit,
                                     timer_to_cpu_ticks(
                                         now - timer->clock_offset,
                                         timer->frequency
                                     ),
                                     timer_to_cpu_ticks(
                                         expires - now, timer->frequency
                                     ));

    if (!real_limit) {
        trace_sparc64_cpu_tick_set_limit_zero(timer->name);
        timer_del(timer->qtimer);
    } else if (timer->disabled) {
        timer_del(timer->qtimer);
    } else {
        timer->expires = expires;
        timer_mod(timer->qtimer, expires);
    }
}

int64_t sparc64_cpu_tick_irq_due(void *opaque)
{
    SPARCCPU *cpu = opaque;

    return cpu->env.tick->last_due;
}

SPARCCPU *sparc64_cpu_create(const char *cpu_type)
{
    SPARCCPU *cpu;
    CPUSPARCState *env;

    uint32_t   tick_frequency = 100 * 1000000;
    uint32_t  stick_frequency = 100 * 1000000;
    uint32_t hstick_frequency = 100 * 1000000;

    cpu = SPARC_CPU(object_new(cpu_type));
    qdev_init_gpio_in_named(DEVICE(cpu), sparc64_cpu_set_ivec_irq,
                            "ivec-irq", IVEC_MAX);
    qdev_init_gpio_out_named(DEVICE(cpu), &cpu->env.ivec_taken,
                             "ivec-taken", 1);
    qdev_realize(DEVICE(cpu), NULL, &error_fatal);
    env = &cpu->env;

    env->tick = cpu_timer_create("tick", cpu, tick_irq,
                                  tick_frequency, TICK_INT_DIS,
                                  TICK_NPT_MASK, SOFTINT_TIMER);

    env->stick = cpu_timer_create("stick", cpu, stick_irq,
                                   stick_frequency, TICK_INT_DIS,
                                   TICK_NPT_MASK, SOFTINT_STIMER);

    env->hstick = cpu_timer_create("hstick", cpu, hstick_irq,
                                    hstick_frequency, TICK_INT_DIS,
                                    TICK_NPT_MASK, 0);

    return cpu;
}

SPARCCPU *sparc64_cpu_devinit(const char *cpu_type, uint64_t prom_addr)
{
    SPARCCPU *cpu = sparc64_cpu_create(cpu_type);
    ResetData *reset_info;

    reset_info = g_new0(ResetData, 1);
    reset_info->cpu = cpu;
    reset_info->prom_addr = prom_addr;
    qemu_register_reset(main_cpu_reset, reset_info);

    return cpu;
}
