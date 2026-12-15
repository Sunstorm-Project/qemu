/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_SPARC_SUN4_COMMON_H
#define HW_SPARC_SUN4_COMMON_H
#include "exec/hwaddr.h"

void sun4_cpu_set_irq(void *opaque, int irq, int level);
void sun4_prom_init(hwaddr addr, const char *bios_name, bool openboot_nvram);
#endif
