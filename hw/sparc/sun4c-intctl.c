/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "cpu.h"
#include "hw/core/boards.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "sun4-common.h"
#include "sun4c.h"
#include "qemu/timer.h"
#include "system/reset.h"

/* 1 MHz sun4c counters. Limit reads acknowledge the corresponding PIL. */
typedef struct Sun4cCounter {
    int64_t start;
    uint32_t limit;
    uint64_t acknowledged;
    QEMUTimer *alarm;
    SPARCCPU *cpu;
    uint8_t mask, pil;
    bool pending, serial_irq;
} Sun4cCounter;

static void sun4c_update_irq(Sun4cCounter *c)
{
    uint8_t enable = c->cpu->env.sun4c->interrupt_enable;
    sun4_cpu_set_irq(c->cpu, c->pil, c->pending && (enable & c->mask) == c->mask);
}

static void sun4c_expire(void *opaque)
{
    Sun4cCounter *c = opaque;

    c->pending = true;
    sun4c_update_irq(c);
}

static uint64_t sun4c_irq_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun4cCounter *c = opaque;
    return c->cpu->env.sun4c->interrupt_enable;
}

static void sun4c_serial_irq(void *opaque, int line, int level)
{
    Sun4cCounter *c = opaque;
    c->serial_irq = level;
    sun4_cpu_set_irq(c->cpu, 12, level && (c->cpu->env.sun4c->interrupt_enable & 1));
}

static void sun4c_irq_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sun4cCounter *c = opaque;
    c->cpu->env.sun4c->interrupt_enable = val;
    sun4_cpu_set_irq(c->cpu, 12, c->serial_irq && (val & 1));
    sun4_cpu_set_irq(c->cpu, 1, (val & 3) == 3);
    sun4_cpu_set_irq(c->cpu, 4, (val & 5) == 5);
    sun4_cpu_set_irq(c->cpu, 6, (val & 9) == 9);
    if (!(val & 1)) {
        sun4_cpu_set_irq(c->cpu, 15, 0);
    }
    sun4c_update_irq(c);
    sun4c_update_irq(c + 1);
}

static const MemoryRegionOps sun4c_irq_ops = {
    .read = sun4c_irq_read,
    .write = sun4c_irq_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

static uint64_t sun4c_counter_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun4cCounter *c = &((Sun4cCounter *)opaque)[addr >> 3];
    uint64_t ticks = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) - c->start;
    unsigned limit = c->limit >> 10;
    uint64_t period = limit > 1 ? limit - 1 : 1 << 21;
    uint64_t wraps = ticks / period;

    if (addr & 4) {
        bool reached = limit && wraps > c->acknowledged;
        c->acknowledged = wraps;
        c->pending = false;
        sun4c_update_irq(c);
        if (limit > 1) {
            timer_mod(c->alarm, c->start + (wraps + 1) * period);
        }
        return c->limit | (reached ? 0x80000000u : 0);
    }
    return (((ticks % period + 1) << 10) & 0x7fffffff) |
           (limit && wraps > c->acknowledged ? 0x80000000u : 0);
}

static void sun4c_counter_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    Sun4cCounter *c = &((Sun4cCounter *)opaque)[addr >> 3];

    c->start = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL);
    c->acknowledged = 0;
    if (addr & 4) {
        c->limit = val & 0x7ffffc00;
    } else if (val >> 10) {
        c->start -= (val >> 10) - 1;
    }
    timer_del(c->alarm);
    c->pending = false;
    sun4c_update_irq(c);
    if (c->limit > 1024) {
        timer_mod(c->alarm, c->start + (c->limit >> 10) - 1);
    }
}

static const MemoryRegionOps sun4c_counter_ops = {
    .read = sun4c_counter_read,
    .write = sun4c_counter_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void sun4c_counter_reset(void *opaque)
{
    Sun4cCounter *c = opaque;

    for (int i = 0; i < 2; i++) {
        timer_del(c[i].alarm);
        c[i].limit = 0;
        c[i].start = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL);
        c[i].acknowledged = 0;
        c[i].pending = false;
        c[i].serial_irq = false;
    }
    sun4c_irq_write(c, 0, 0, 1);
}

qemu_irq sun4c_intctl_init(SPARCCPU *cpu, hwaddr timer_base, hwaddr irq_base)
{
    MemoryRegion *timer = g_new0(MemoryRegion, 1);
    Sun4cCounter *c = g_new0(Sun4cCounter, 2);
    MemoryRegion *irq = g_new0(MemoryRegion, 1);
    for (int i = 0; i < 2; i++) {
        c[i].cpu = cpu;
        c[i].pil = i ? 14 : 10;
        c[i].mask = i ? 0x81 : 0x21;
        c[i].alarm = timer_new_us(QEMU_CLOCK_VIRTUAL, sun4c_expire, &c[i]);
    }
    qemu_register_reset(sun4c_counter_reset, c);
    memory_region_init_io(timer, NULL, &sun4c_counter_ops, c,
                          "sun4c.counter", 16);
    memory_region_add_subregion(get_system_memory(), timer_base, timer);
    memory_region_init_io(irq, NULL, &sun4c_irq_ops, c, "sun4c.irq", 1);
    memory_region_add_subregion(get_system_memory(), irq_base, irq);
    return qemu_allocate_irq(sun4c_serial_irq, c, 0);
}
