/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_SPARC_SUN4C_H
#define HW_SPARC_SUN4C_H
#include "cpu.h"
#include "hw/core/boards.h"
#include "system/address-spaces.h"

qemu_irq sun4c_intctl_init(SPARCCPU *cpu, hwaddr timer_base, hwaddr irq_base);
void sun4c_parity_init(MachineState *ms, Sun4cMMU *mmu, hwaddr base);
void sun4c_lance_init(SPARCCPU *cpu, hwaddr base, int pil);
void sun4c_scsi_init(SPARCCPU *cpu, hwaddr dma_base, hwaddr esp_base, int pil);
#endif
