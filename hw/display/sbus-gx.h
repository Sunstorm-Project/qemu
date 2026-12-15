/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_SPARC_SBUS_GX_H
#define HW_SPARC_SBUS_GX_H

#include "hw/core/sysbus.h"

void sbus_gx_init(hwaddr slot_base, qemu_irq irq, const char *fcode);

#endif
