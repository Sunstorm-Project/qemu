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
#include "hw/scsi/esp.h"
#include "hw/net/lance.h"
#include "net/net.h"

/* sun4c DVMA traverses the CPU segment map, without a sun4m IOMMU. */
typedef struct Sun4cDMA {
    MemoryRegion regs;
    SPARCCPU *cpu;
    ESPState *esp;
    uint32_t csr, address, count;
    int pil;
    bool esp_irq;
} Sun4cDMA;

static void sun4c_dma_update(Sun4cDMA *d)
{
    bool pending = d->esp_irq || (d->csr & 0x4002);

    sun4_cpu_set_irq(d->cpu, d->pil, pending && (d->csr & 0x10) &&
                (d->cpu->env.sun4c->interrupt_enable & 1));
}

static void sun4c_esp_irq(void *opaque, int n, int level)
{
    Sun4cDMA *d = opaque;

    d->esp_irq = level;
    sun4c_dma_update(d);
}

static bool sun4c_dvma(SPARCCPU *cpu, uint32_t addr, uint8_t *buf,
                       unsigned len, bool write)
{
    while (len) {
        uint32_t *pte = sun4c_pte(cpu->env.sun4c, addr);
        unsigned off = addr & 4095;
        unsigned n = MIN(len, 4096 - off);
        hwaddr pa = ((*pte & 0xffff) << 12) | off;

        if (!(*pte & 0x80000000) || (*pte & 0x0c000000) ||
            (write && !(*pte & 0x40000000)) ||
            address_space_rw(CPU(cpu)->as, pa, MEMTXATTRS_UNSPECIFIED,
                             buf, n, write) != MEMTX_OK) {
            if (!write) {
                memset(buf, 0, len);
            }
            return false;
        }
        *pte |= write ? 0x03000000 : 0x02000000;
        addr += n;
        buf += n;
        len -= n;
    }
    return true;
}

static void sun4c_lance_read(void *opaque, hwaddr addr, uint8_t *buf,
                             int len, int swapped)
{
    if (!swapped) {
        addr &= ~1;
        len &= ~1;
    }
    sun4c_dvma(opaque, addr | 0xff000000, buf, len, false);
    if (!swapped) {
        for (int i = 0; i + 1 < len; i += 2) {
            uint8_t t = buf[i];
            buf[i] = buf[i + 1];
            buf[i + 1] = t;
        }
    }
}

static void sun4c_lance_write(void *opaque, hwaddr addr, uint8_t *buf,
                              int len, int swapped)
{
    g_autofree uint8_t *tmp = NULL;

    if (!swapped) {
        addr &= ~1;
        len &= ~1;
        tmp = g_memdup2(buf, len);
        for (int i = 0; i + 1 < len; i += 2) {
            tmp[i] = buf[i + 1];
            tmp[i + 1] = buf[i];
        }
        buf = tmp;
    }
    sun4c_dvma(opaque, addr | 0xff000000, buf, len, true);
}

void sun4c_lance_init(SPARCCPU *cpu, hwaddr base, int pil)
{
    DeviceState *dev = qdev_new(TYPE_LANCE);
    SysBusDevice *bus = SYS_BUS_DEVICE(dev);
    PCNetState *nic = &SYSBUS_PCNET(dev)->state;
    qemu_configure_nic_device(dev, true, NULL);

    sysbus_realize_and_unref(bus, &error_fatal);
    nic->dma_opaque = DEVICE(cpu);
    nic->phys_mem_read = sun4c_lance_read;
    nic->phys_mem_write = sun4c_lance_write;
    sysbus_mmio_map(bus, 0, base);
    sysbus_connect_irq(bus, 0, qemu_allocate_irq(sun4_cpu_set_irq, cpu, pil));
}

static void sun4c_dma_transfer(Sun4cDMA *d, uint8_t *buf, int len, bool write)
{
    while (len > 0) {
        unsigned n = MIN((unsigned)len, 4096 - (d->address & 4095));

        if (d->csr & 0x2000) {
            n = MIN(n, d->count);
        }
        if (!n || !sun4c_dvma(d->cpu, d->address, buf, n, write)) {
            d->csr |= 2;
            if (!write) {
                memset(buf, 0, len);
            }
            break;
        }
        d->address += n;
        buf += n;
        len -= n;
        if (d->csr & 0x2000) {
            d->count -= n;
            if (!d->count) {
                d->csr |= 0x4000;
            }
        }
    }
    sun4c_dma_update(d);
}

static void sun4c_dma_read(void *opaque, uint8_t *buf, int len)
{
    sun4c_dma_transfer(opaque, buf, len, false);
}

static void sun4c_dma_write(void *opaque, uint8_t *buf, int len)
{
    sun4c_dma_transfer(opaque, buf, len, true);
}

static uint64_t sun4c_dma_reg_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun4cDMA *d = opaque;

    switch (addr) {
    case 0:
        return 0x80000000u | d->csr | (d->esp_irq || (d->csr & 0x4000));
    case 4:
        return d->address;
    default:
        return d->count;
    }
}

static void sun4c_dma_reg_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    Sun4cDMA *d = opaque;

    switch (addr) {
    case 0:
        d->csr = (d->csr & 0x4002) | (val & 0xa310);
        if (val & 0x20) {
            d->csr &= ~0x4002;
        }
        if (val & 0x80) {
            d->csr = 0;
        }
        esp_dma_enable(d->esp, 0, !!(d->csr & 0x200));
        break;
    case 4:
        d->address = val;
        break;
    case 8:
        d->count = val;
        d->csr &= ~0x4000;
        break;
    }
    sun4c_dma_update(d);
}

static const MemoryRegionOps sun4c_dma_ops = {
    .read = sun4c_dma_reg_read,
    .write = sun4c_dma_reg_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void sun4c_dma_reset(void *opaque)
{
    Sun4cDMA *d = opaque;

    d->csr = d->address = d->count = 0;
    d->esp_irq = false;
    esp_dma_enable(d->esp, 0, 0);
    sun4c_dma_update(d);
}

void sun4c_scsi_init(SPARCCPU *cpu, hwaddr dma_base, hwaddr esp_base, int pil)
{
    Sun4cDMA *d = g_new0(Sun4cDMA, 1);
    DeviceState *dev = qdev_new(TYPE_SYSBUS_ESP);
    SysBusESPState *esp = SYSBUS_ESP(dev);
    SysBusDevice *s = SYS_BUS_DEVICE(dev);

    d->cpu = cpu;
    d->pil = pil;
    d->esp = &esp->esp;
    esp->it_shift = 2;
    d->esp->dma_memory_read = sun4c_dma_read;
    d->esp->dma_memory_write = sun4c_dma_write;
    d->esp->dma_opaque = d;
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_connect_irq(s, 0, qemu_allocate_irq(sun4c_esp_irq, d, 0));
    sysbus_mmio_map(s, 0, esp_base);
    memory_region_init_io(&d->regs, NULL, &sun4c_dma_ops, d, "sun4c.dma", 12);
    memory_region_add_subregion(get_system_memory(), dma_base, &d->regs);
    scsi_bus_legacy_handle_cmdline(&d->esp->bus);
    qemu_register_reset(sun4c_dma_reset, d);
}
