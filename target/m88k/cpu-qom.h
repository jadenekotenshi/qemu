/*
 * Motorola 88000 CPU QOM header (target agnostic)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#ifndef M88K_CPU_QOM_H
#define M88K_CPU_QOM_H

#include "hw/core/cpu.h"

#define TYPE_M88K_CPU "m88k-cpu"

OBJECT_DECLARE_CPU_TYPE(M88KCPU, M88KCPUClass, M88K_CPU)

#define M88K_CPU_TYPE_SUFFIX "-" TYPE_M88K_CPU
#define M88K_CPU_TYPE_NAME(model) model M88K_CPU_TYPE_SUFFIX

#endif
