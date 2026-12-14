/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef AM79C30_PROBE_H
#define AM79C30_PROBE_H

/* Probe-only model. No sample clock, audio backend or interrupt source. */
typedef struct Am79c30Probe {
    MemoryRegion iomem;
    uint8_t direct[8];
    uint8_t indirect[256];
} Am79c30Probe;

static uint64_t amd7930_read(void *opaque, hwaddr addr, unsigned size)
{
    Am79c30Probe *s = opaque;

    if (!addr) {
        return 0; /* Interrupt status is idle. */
    }
    return addr == 1 ? s->indirect[s->direct[0]] : s->direct[addr];
}

static void amd7930_write(void *opaque, hwaddr addr, uint64_t data, unsigned size)
{
    Am79c30Probe *s = opaque;

    if (addr == 1) {
        s->indirect[s->direct[0]] = data;
    } else {
        s->direct[addr] = data;
    }
}

static const MemoryRegionOps amd7930_ops = {
    .read = amd7930_read,
    .write = amd7930_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

static void amd7930_probe_init(hwaddr base)
{
    Am79c30Probe *s = g_new0(Am79c30Probe, 1);

    memory_region_init_io(&s->iomem, NULL, &amd7930_ops, s, "am79c30-probe", 8);
    memory_region_add_subregion(get_system_memory(), base, &s->iomem);
}
#endif
