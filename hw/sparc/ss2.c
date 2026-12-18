/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "cpu.h"
#include "hw/core/boards.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "sun4-common.h"
#include "sun4c.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "hw/block/fdc.h"
#include "hw/char/escc.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/or-irq.h"
#include "hw/nvram/sun_nvram.h"
#include "hw/rtc/m48t59.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "../display/sbus-gx.h"

#define SS2_MAX_RAM (64 * MiB)
#define ESCC_CLOCK 4915200

/*
 * The four onboard banks decode the entire 64 MiB RAM window. An empty
 * bank reads as all ones and ignores writes. A bus timeout here would
 * fault during parity probes before OpenBoot finishes sizing memory.
 */
static uint64_t ss2_empty_read(void *opaque, hwaddr addr, unsigned size)
{
    return UINT64_MAX;
}

static void ss2_empty_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
}

static const MemoryRegionOps ss2_empty_ops = {
    .read = ss2_empty_read,
    .write = ss2_empty_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

typedef struct SS2Aux {
    MemoryRegion region;
    qemu_irq tc;
    uint8_t value;
} SS2Aux;

static uint64_t ss2_aux_read(void *opaque, hwaddr addr, unsigned size)
{
    SS2Aux *aux = opaque;
    return 0xc0 | aux->value;
}

static void ss2_aux_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    SS2Aux *aux = opaque;
    aux->value = val & 15;
    qemu_set_irq(aux->tc, !!(val & 4));
}

static const MemoryRegionOps ss2_aux_ops = {
    .read = ss2_aux_read,
    .write = ss2_aux_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

typedef struct SS2Nvram {
    Nvram *device;
    char *image;
    char *path;
} SS2Nvram;

static void ss2_save_nvram(void *opaque, bool running, RunState state)
{
    SS2Nvram *nv = opaque;
    NvramClass *k = NVRAM_GET_CLASS(nv->device);
    g_autoptr(GError) error = NULL;

    if (running) {
        return;
    }
    /* Keep the original eight RTC bytes outside the firmware settings. */
    for (unsigned i = 0; i < 0x7f8; i++) {
        nv->image[i] = (k->read)(nv->device, i);
    }
    if (!g_file_set_contents(nv->path, nv->image, 2048, &error)) {
        error_report("SS-2 NVRAM save failed: %s", error->message);
    }
}

static void ss2_reset(void *opaque)
{
    SPARCCPU *cpu = opaque;
    cpu_reset(CPU(cpu));
    Sun4cMMU *m = cpu->env.sun4c;

    memset(&m->context, 0, sizeof(*m) - offsetof(Sun4cMMU, context));
    cpu->env.mmuregs[0] |= MMU_E;
}

static void sun4c_aux_reset(void *opaque)
{
    SS2Aux *aux = opaque;

    ss2_aux_write(aux, 0, 0, 1);
}

static void ss2_init(MachineState *ms)
{
    SPARCCPU *cpu = SPARC_CPU(object_new(ms->cpu_type));
    const char *gx_rom = getenv("QEMU_SS2_GX_FCODE");
    bool gx = gx_rom || vga_interface_type == VGA_CG6;

    if (vga_interface_type != VGA_NONE && vga_interface_type != VGA_CG6) {
        error_report("SS-2 supports -vga cg6 or none");
        exit(1);
    }
    if (!ms->firmware || ms->ram_size > SS2_MAX_RAM) {
        error_report("SS-2 requires -bios <SS2 ROM> and at most 64 MiB");
        exit(1);
    }
    cpu->env.sun4c = g_new0(Sun4cMMU, 1);
    qdev_realize_and_unref(DEVICE(cpu), NULL, &error_fatal);
    cpu->env.sun4c->ram = memory_region_get_ram_ptr(ms->ram);
    cpu->env.sun4c->ram_size = ms->ram_size;
    qemu_register_reset(ss2_reset, cpu);
    memory_region_add_subregion(get_system_memory(), 0, ms->ram);
    if (ms->ram_size < SS2_MAX_RAM) {
        MemoryRegion *empty = g_new(MemoryRegion, 1);

        memory_region_init_io(empty, NULL, &ss2_empty_ops, NULL,
                              "ss2.empty-ram", SS2_MAX_RAM - ms->ram_size);
        memory_region_add_subregion(get_system_memory(), ms->ram_size, empty);
    }
    cpu->env.prom_addr = 0x16000000;
    sun4_prom_init(cpu->env.prom_addr, ms->firmware, false);
    qemu_irq serial_irq = sun4c_intctl_init(cpu, 0x13000000, 0x15000000);
    sun4c_parity_init(ms, cpu->env.sun4c, 0x14000000);
    SS2Aux *aux = g_new0(SS2Aux, 1);
    DeviceState *fdc = qdev_new("sun-fdtwo");
    SysBusDevice *floppy = SYS_BUS_DEVICE(fdc);
    MemoryRegion *slot = g_new0(MemoryRegion, 1);
    memory_region_init_rom(slot, NULL, "ss2.slot0", 4, &error_fatal);
    stl_be_p(memory_region_get_ram_ptr(slot), 0xfe810101);
    memory_region_add_subregion(get_system_memory(), 0x18000000, slot);
    sysbus_realize_and_unref(floppy, &error_fatal);
    sysbus_connect_irq(floppy, 0, qemu_allocate_irq(sun4_cpu_set_irq, cpu, 11));
    sysbus_mmio_map(floppy, 0, 0x17200000);
    aux->tc = qdev_get_gpio_in(fdc, 0);
    qemu_register_reset(sun4c_aux_reset, aux);
    /* The 82072 decodes just A0. Solaris probes offsets 0, 2 and 4. */
    for (int offset = 0; offset < 8; offset += 2) {
        MemoryRegion *legacy;

        if (offset == 4) {
            continue;
        }
        legacy = g_new0(MemoryRegion, 1);
        memory_region_init_alias(legacy, NULL, "ss2.82072",
                                 sysbus_mmio_get_region(floppy, 0), 4, 2);
        memory_region_add_subregion_overlap(get_system_memory(),
                                            0x17200000 + offset, legacy, 1);
    }
    memory_region_init_io(&aux->region, NULL, &ss2_aux_ops, aux, "ss2.aux", 1);
    memory_region_add_subregion(get_system_memory(), 0x17400003, &aux->region);
    sysbus_create_simple("am79c30", 0x17201000,
                         qemu_allocate_irq(sun4_cpu_set_irq, cpu, 13));
    sun4c_lance_init(cpu, 0x18c00000, 5);
    sun4c_scsi_init(cpu, 0x18400000, 0x18800000, 3);
    if (gx) {
        sbus_gx_init(0x1a000000, qemu_allocate_irq(sun4_cpu_set_irq, cpu, 9),
                     gx_rom ? gx_rom : "ss2-gx.fc");
        vga_interface_created = true;
    }

    DeviceState *dev = qdev_new("sysbus-m48t02");
    SysBusDevice *s = SYS_BUS_DEVICE(dev);
    qdev_prop_set_int32(dev, "base-year", 1968);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, 0x12000000);
    const char *path = getenv("QEMU_NVRAM_FILE");
    if (path) {
        g_autofree char *image = NULL;
        gsize length;
        Nvram *nv = NVRAM(dev);
        NvramClass *k = NVRAM_GET_CLASS(nv);

        if (!g_file_get_contents(path, &image, &length, NULL) || length != 2048) {
            error_report("SS-2 requires a 2048-byte M48T02 image");
            exit(1);
        }
        for (int i = 0; i < 0x7f8; i++) {
            (k->write)(nv, i, (uint8_t)image[i]);
        }
        if (g_strcmp0(getenv("QEMU_SS2_SAVE_NVRAM"), "1") == 0) {
            SS2Nvram *save = g_new0(SS2Nvram, 1);

            save->device = nv;
            save->image = g_steal_pointer(&image);
            save->path = g_strdup(path);
            qemu_add_vm_change_state_handler(ss2_save_nvram, save);
        }
    }
    dev = qdev_new(TYPE_ESCC);
    qdev_prop_set_uint32(dev, "disabled", !gx);
    qdev_prop_set_uint32(dev, "frequency", ESCC_CLOCK);
    qdev_prop_set_uint32(dev, "it_shift", 1);
    qdev_prop_set_chr(dev, "chrB", NULL);
    qdev_prop_set_chr(dev, "chrA", NULL);
    qdev_prop_set_uint32(dev, "chnBtype", escc_mouse);
    qdev_prop_set_uint32(dev, "chnAtype", escc_kbd);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, 0x10000000);
    DeviceState *serial_or = qdev_new(TYPE_OR_IRQ);
    object_property_set_int(OBJECT(serial_or), "num-lines", 4, &error_fatal);
    qdev_realize_and_unref(serial_or, NULL, &error_fatal);
    sysbus_connect_irq(s, 0, qdev_get_gpio_in(serial_or, 0));
    sysbus_connect_irq(s, 1, qdev_get_gpio_in(serial_or, 1));
    qdev_connect_gpio_out(serial_or, 0, serial_irq);

    dev = qdev_new(TYPE_ESCC);
    qdev_prop_set_uint32(dev, "disabled", 0);
    qdev_prop_set_uint32(dev, "frequency", ESCC_CLOCK);
    qdev_prop_set_uint32(dev, "it_shift", 1);
    qdev_prop_set_chr(dev, "chrB", serial_hd(1));
    qdev_prop_set_chr(dev, "chrA", serial_hd(0));
    qdev_prop_set_uint32(dev, "chnBtype", escc_serial);
    qdev_prop_set_uint32(dev, "chnAtype", escc_serial);

    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, 0x11000000);
    sysbus_connect_irq(s, 0, qdev_get_gpio_in(serial_or, 2));
    sysbus_connect_irq(s, 1, qdev_get_gpio_in(serial_or, 3));
}

static void ss2_class_init(MachineClass *mc)
{
    mc->desc = "SPARCstation 2 (experimental sun4c PROM bring-up)";
    mc->init = ss2_init;
    mc->block_default_type = IF_SCSI;
    mc->default_ram_id = "sun4c.ram";
    mc->default_ram_size = SS2_MAX_RAM;
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("Cypress-CY7C601");
}

DEFINE_MACHINE("SS-2", ss2_class_init)
