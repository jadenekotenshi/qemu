/*
 * MOS/Rockwell 6551 ACIA.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_CHAR_MOS6551_H
#define HW_CHAR_MOS6551_H

#include "hw/core/sysbus.h"
#include "chardev/char-fe.h"
#include "qom/object.h"

#define TYPE_MOS6551 "mos6551"
OBJECT_DECLARE_SIMPLE_TYPE(MOS6551State, MOS6551)

struct MOS6551State {
    SysBusDevice parent_obj;

    CharFrontend chr;
    qemu_irq irq;
    QEMUTimer *tx_timer, *rx_timer;

    uint8_t rdr, tdr;
    uint8_t status, command, control;
    uint8_t irq_state;
};

uint8_t mos6551_read(MOS6551State *s, unsigned reg);
void mos6551_write(MOS6551State *s, unsigned reg, uint8_t val);

#endif
