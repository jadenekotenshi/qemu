#ifndef SPARC32_DMA_H
#define SPARC32_DMA_H

#include "hw/core/sysbus.h"
#include "hw/scsi/esp.h"
#include "hw/net/lance.h"
#include "qom/object.h"

#define DMA_REGS 4

#define TYPE_SPARC32_DMA_DEVICE "sparc32-dma-device"
OBJECT_DECLARE_SIMPLE_TYPE(DMADeviceState, SPARC32_DMA_DEVICE)


struct DMADeviceState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t dmaregs[DMA_REGS];
    qemu_irq irq;
    void *iommu;
    qemu_irq gpio[2];
    /*
     * The SCSI DMA is the ESC gate array (the SPARCserver 600MP's), not
     * the DMA2: another device ID and register bits, and a slave size
     * error for an access other than a word.
     */
    bool esc;
};

#define TYPE_SPARC32_ESPDMA_DEVICE "sparc32-espdma"
OBJECT_DECLARE_SIMPLE_TYPE(ESPDMADeviceState, SPARC32_ESPDMA_DEVICE)

struct ESPDMADeviceState {
    DMADeviceState parent_obj;

    SysBusESPState esp;
    /*
     * With the ESC: the ESP's registers as the board maps them, behind
     * the ESC, which takes only byte accesses there (sysbus MMIO 1).
     */
    MemoryRegion esc_esp;
};

#define TYPE_SPARC32_LEDMA_DEVICE "sparc32-ledma"
OBJECT_DECLARE_SIMPLE_TYPE(LEDMADeviceState, SPARC32_LEDMA_DEVICE)

struct LEDMADeviceState {
    DMADeviceState parent_obj;

    SysBusPCNetState lance;
    /*
     * lebuffer_size > 0: the lance works in a buffer memory of its own (an
     * "lebuffer", as on the SPARCserver 600MP), not through the DMA engine
     * and the IOMMU.
     */
    uint32_t lebuffer_size;
    MemoryRegion lebuffer;
    MemoryRegion lebuffer_alias;    /* what the board maps */
    AddressSpace lebuffer_as;
};

#define TYPE_SPARC32_DMA "sparc32-dma"
OBJECT_DECLARE_SIMPLE_TYPE(SPARC32DMAState, SPARC32_DMA)

struct SPARC32DMAState {
    SysBusDevice parent_obj;

    MemoryRegion dmamem;
    MemoryRegion ledma_alias;
    ESPDMADeviceState espdma;
    LEDMADeviceState ledma;
    uint32_t lebuffer_size;
};

/* sparc32_dma.c */
bool ledma_memory_read(void *opaque, hwaddr addr,
                       uint8_t *buf, int len, int do_bswap);
bool ledma_memory_write(void *opaque, hwaddr addr,
                        uint8_t *buf, int len, int do_bswap);
void espdma_memory_read(void *opaque, uint8_t *buf, int len);
void espdma_memory_write(void *opaque, uint8_t *buf, int len);

#endif
