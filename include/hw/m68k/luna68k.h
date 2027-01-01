/*
 * OMRON LUNA-68K: the three boards with a CPU of their own
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_M68K_LUNA68K_H
#define HW_M68K_LUNA68K_H

#include "hw/core/sysbus.h"
#include "hw/cpu/cluster.h"
#include "target/m68k/cpu.h"

/*
 * A 680x0 on a board: it runs in an address space of its own, and in its
 * own cluster, so that its translated code never serves another CPU.
 */
M68kCPU *luna68k_cpu_new(Object *owner, CPUClusterState *cluster, int id,
                         const char *type, MemoryRegion *memory);

/* Start at the stack pointer and the PC in the first words of the ROM */
void luna68k_cpu_start(M68kCPU *cpu, const uint8_t *rom);

/*
 * The level of an autovector interrupt for a CPU.  The CPUs take turns in one
 * thread.  The main CPU often waits in a loop for the answer of the board that
 * it interrupts: its turn ends here.  A board goes on when it interrupts the
 * main CPU: or else the next request would come inside of its handler for this
 * one, and so on, until its stack is full.
 */
void luna68k_cpu_irq(M68kCPU *cpu, int level);

/* The sleep of a board whose program has an idle loop and no STOP */
void luna68k_cpu_sleep(M68kCPU *cpu);
void luna68k_cpu_wake(M68kCPU *cpu);

/* Read a ROM file from the -L directories, every STEP bytes from OFFSET on */
bool luna68k_load_rom(const char *name, uint8_t *rom, size_t size,
                      size_t offset, size_t step, Error **errp);

/*
 * A longword register, for an access of any size.  The memory core would ask
 * for a longword at the address of the narrow access.
 */
static inline uint64_t luna68k_long_read(uint32_t val, hwaddr addr,
                                         unsigned size)
{
    return extract32(val, 32 - 8 * ((addr & 3) + size), 8 * size);
}

static inline uint32_t luna68k_long_write(uint32_t old, hwaddr addr,
                                          uint64_t val, unsigned size)
{
    return deposit32(old, 32 - 8 * ((addr & 3) + size), 8 * size, val);
}

/* What the real board answers where nothing is: no bus error, but zeros */
void luna68k_open_bus(MemoryRegion *mr, Object *owner, const char *name,
                      uint64_t size);

/*
 * IOC2, the I/O controller board: a 68000, mailbox RAM, two SCSI buses.
 *
 * MMIO 0 is the RAM that the two CPUs share, MMIO 1 the registers.  Sysbus
 * IRQs: 0 the mailbox, 1 and 2 the internal and the external SCSI, 3 and 4
 * the two DMA controllers.
 */
#define TYPE_LUNA68K_IOC "luna68k-ioc"
OBJECT_DECLARE_SIMPLE_TYPE(Luna68kIOCState, LUNA68K_IOC)

enum {
    LUNA_IOC_IRQ_MAILBOX, LUNA_IOC_IRQ_SCSI0, LUNA_IOC_IRQ_SCSI1,
    LUNA_IOC_IRQ_DMA0, LUNA_IOC_IRQ_DMA1, LUNA_IOC_IRQS
};

/* The host takes the mailbox interrupt: the vector, and the request ends */
uint8_t luna68k_ioc_iack(Luna68kIOCState *s);

/*
 * DPU, the graphics board: a 68020, 1280x1024 with 8 planes and overlays.
 *
 * MMIO 0 is the frame buffer with a byte for each pixel, 1 the registers and
 * 2 the RAM that the two CPUs share.  The GPIO output "host-irq" has the
 * vector of the interrupt for the host, 0 for none.
 */
#define TYPE_LUNA68K_GPU "luna68k-gpu"
OBJECT_DECLARE_SIMPLE_TYPE(Luna68kGPUState, LUNA68K_GPU)

/* The board's settings, which a battery keeps */
#define LUNA68K_GPU_NVRAM_SIZE 256
uint8_t *luna68k_gpu_nvram(Luna68kGPUState *s);

/*
 * CMC, the communications board: a 68020, and Ethernet.
 *
 * MMIO 0 is the RAM that the two CPUs share, MMIO 1 the registers, which
 * only the host writes.  Sysbus IRQ 0 is a pulse: the board's request.
 */
#define TYPE_LUNA68K_CMC "luna68k-cmc"
OBJECT_DECLARE_SIMPLE_TYPE(Luna68kCMCState, LUNA68K_CMC)

/* The Ethernet address, for the host's ROM */
const uint8_t *luna68k_cmc_mac(Luna68kCMCState *s);

#endif
