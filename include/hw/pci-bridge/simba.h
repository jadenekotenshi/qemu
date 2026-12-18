/*
 * QEMU Simba PCI bridge
 *
 * Copyright (c) 2006 Fabrice Bellard
 * Copyright (c) 2012,2013 Artyom Tarasenko
 * Copyright (c) 2017 Mark Cave-Ayland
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

#ifndef HW_PCI_BRIDGE_SIMBA_H
#define HW_PCI_BRIDGE_SIMBA_H

#include "hw/pci/pci_bridge.h"
#include "qom/object.h"


struct SimbaPCIBridge {
    /*< private >*/
    PCIBridge parent_obj;

    /* the tick register (config 0xb0): the virtual clock when it was 0 */
    int64_t tick_base_ns;
    /* see simba_set_irq_due() */
    int64_t (*irq_due)(void *opaque);
    void *irq_due_opaque;
    int64_t last_due;
    int64_t last_read_ns;
};

#define TYPE_SIMBA_PCI_BRIDGE "pbm-bridge"
OBJECT_DECLARE_SIMPLE_TYPE(SimbaPCIBridge, SIMBA_PCI_BRIDGE)

/*
 * Sun's OpenBoot measures the CPU clock: it sets %tick_cmpr and reads the
 * tick register in the interrupt handler. irq_due tells when that
 * interrupt was due, and the tick register leaves out the time it came late.
 */
void simba_set_irq_due(SimbaPCIBridge *br, int64_t (*irq_due)(void *opaque),
                       void *opaque);

#endif
