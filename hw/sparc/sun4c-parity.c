/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "cpu.h"
#include "system/reset.h"
#include "hw/core/boards.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "sun4-common.h"
#include "sun4c.h"
#include "qemu/bitmap.h"

/* Intercept RAM only during parity injection or while bad bytes remain. */
typedef struct Sun4cParity {
    MemoryRegion overlay, registers;
    MemoryRegion *ram;
    uint8_t *bytes;
    unsigned long *bad;
    uint32_t control, memory;
    unsigned count;
    Sun4cMMU *mmu;
} Sun4cParity;

static MemTxResult sun4c_ram_read(void *opaque, hwaddr addr, uint64_t *data,
                                unsigned size, MemTxAttrs attrs)
{
    Sun4cParity *p = opaque;
    unsigned lanes = 0;

    *data = 0;
    for (unsigned i = 0; i < size; i++) {
        *data = (*data << 8) | p->bytes[addr + i];
        if (test_bit(addr + i, p->bad)) {
            lanes |= 1 << ((addr + i) & 3);
        }
    }
    if (lanes && (p->control & 0x10)) {
        p->control |= 0x80 | lanes;
        p->mmu->parity_fault = true;
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static void sun4c_ram_write(void *opaque, hwaddr addr, uint64_t data, unsigned size)
{
    Sun4cParity *p = opaque;

    for (unsigned i = 0; i < size; i++) {
        hwaddr byte = addr + size - 1 - i;
        p->bytes[byte] = data >> (8 * i);
        if (p->control & 0x20) {
            if (!test_and_set_bit(byte, p->bad)) {
                p->count++;
            }
        } else if (test_and_clear_bit(byte, p->bad)) {
            p->count--;
        }
    }
    memory_region_set_dirty(p->ram, addr, size);
    if (!p->count && !(p->control & 0x20)) {
        memory_region_set_enabled(&p->overlay, false);
    }
}

static const MemoryRegionOps sun4c_ram_ops = {
    .read_with_attrs = sun4c_ram_read,
    .write = sun4c_ram_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

static uint64_t sun4c_reg_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun4cParity *p = opaque;
    uint32_t value = p->control;

    if (addr >= 4) {
        return p->memory;
    }
    p->control &= ~0xcf;
    return value;
}

static void sun4c_reg_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sun4cParity *p = opaque;

    if (addr >= 4) {
        p->memory = val;
    } else {
        p->control = val;
        /* Repairs while parity checking is off must still clear bad bits. */
        memory_region_set_enabled(&p->overlay, (val & 0x20) || p->count);
    }
}

static const MemoryRegionOps sun4c_reg_ops = {
    .read = sun4c_reg_read,
    .write = sun4c_reg_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

static void sun4c_parity_reset(void *opaque)
{
    Sun4cParity *p = opaque;

    p->control = p->memory = 0;
    p->count = 0;
    bitmap_zero(p->bad, memory_region_size(p->ram));
    memory_region_set_enabled(&p->overlay, false);
}

void sun4c_parity_init(MachineState *ms, Sun4cMMU *mmu, hwaddr base)
{
    Sun4cParity *p = g_new0(Sun4cParity, 1);

    p->ram = ms->ram;
    p->mmu = mmu;
    p->bytes = memory_region_get_ram_ptr(ms->ram);
    p->bad = bitmap_new(ms->ram_size);
    memory_region_init_io(&p->overlay, NULL, &sun4c_ram_ops, p,
                          "sun4c.parity-ram", ms->ram_size);
    memory_region_set_enabled(&p->overlay, false);
    memory_region_add_subregion_overlap(get_system_memory(), 0, &p->overlay, 1);
    memory_region_init_io(&p->registers, NULL, &sun4c_reg_ops, p, "sun4c.parity", 8);
    memory_region_add_subregion(get_system_memory(), base, &p->registers);
    qemu_register_reset(sun4c_parity_reset, p);
}
