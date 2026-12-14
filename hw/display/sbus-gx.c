/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * SBus GX (CG6), fixed 1152x900, 8-bit indexed pixels.
 * Register layout: Linux drivers/video/fbdev/cg6.c and the SBus CG6
 * register descriptions in MAME. The separate FCode is original.
 * The TEC, programmable timing and full rasterop pipeline are not modelled.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "ui/console.h"
#include "sbus-gx.h"

#define TYPE_SBUS_GX "sbus-gx"
OBJECT_DECLARE_SIMPLE_TYPE(SBusGX, SBUS_GX)

enum {
    WIDTH = 1152, HEIGHT = 900,
    DAC = 0x200000, FHC = 0x300000, THC = 0x301000,
    FBC = 0x700000, TEC = 0x701000, FB = 0x800000,
    MISC = 0x818, CURSOR = 0x8fc, CURSOR_A = 0x900, CURSOR_B = 0x980,
    VIDEO = 0x400, INT_EN = 0x20, INT_PENDING = 0x10,
    X0 = 0x80, Y0 = 0x84, X1 = 0x90, Y1 = 0x94,
    X2 = 0xa0, Y2 = 0xa4, X3 = 0xb0, Y3 = 0xb4,
    INCX = 0xd0, INCY = 0xd4, FG = 0x100, BG = 0x104,
    PLANEMASK = 0x10c, RECT_X = 0x900, RECT_Y = 0x904,
};

struct SBusGX {
    SysBusDevice parent_obj;
    MemoryRegion slot, rom, regs, vram;
    QemuConsole *con;
    qemu_irq irq;
    uint8_t *pixels;
    uint32_t fbc[1024], thc[1024], tec[1024], fhc;
    uint32_t palette[256], overlay[4];
    uint8_t index, component, control[256];
    bool refresh, first_corner;
    int16_t left, top;
};

#define REG(s, off) ((s)->fbc[(off) / 4])
#define THC_REG(s, off) ((s)->thc[(off) / 4])

static void gx_invalidate(void *opaque)
{
    SBusGX *s = opaque;
    s->refresh = true;
}

static void gx_update(void *opaque)
{
    SBusGX *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    int cx = (int16_t)(THC_REG(s, CURSOR) >> 16);
    int cy = (int16_t)THC_REG(s, CURSOR);
    uint32_t misc = THC_REG(s, MISC);
    DirtyBitmapSnapshot *snap;
    int first = HEIGHT, last = -1;

    if (misc & INT_EN) {
        THC_REG(s, MISC) |= INT_PENDING;
        qemu_irq_raise(s->irq);
    }
    if (surface_bits_per_pixel(surface) != 32) {
        return;
    }
    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0, MiB,
                                                  DIRTY_MEMORY_VGA);
    for (int y = 0; y < HEIGHT; y++) {
        uint32_t *row = (uint32_t *)(surface_data(surface) +
                                      y * surface_stride(surface));
        int off = y * WIDTH;
        if (!s->refresh &&
            !memory_region_snapshot_get_dirty(&s->vram, snap, off, WIDTH)) {
            continue;
        }
        first = MIN(first, y);
        last = y;
        if (!(misc & VIDEO)) {
            memset(row, 0, WIDTH * sizeof(*row));
            continue;
        }
        for (int x = 0; x < WIDTH; x++) {
            row[x] = s->palette[s->pixels[off + x] & s->control[4]];
        }
        if (y >= cy && y < cy + 32) {
            uint32_t a = s->thc[CURSOR_A / 4 + y - cy];
            uint32_t b = s->thc[CURSOR_B / 4 + y - cy];
            for (int x = MAX(0, cx); x < MIN(WIDTH, cx + 32); x++) {
                int shift = 31 - (x - cx);
                int idx = ((a >> shift) & 1) | (((b >> shift) & 1) << 1);
                if (idx) {
                    row[x] = s->overlay[idx];
                }
            }
        }
    }
    if (last >= first) {
        dpy_gfx_update(s->con, 0, first, WIDTH, last - first + 1);
    }
    s->refresh = false;
    g_free(snap);
}

static const GraphicHwOps gx_ops = {
    .invalidate = gx_invalidate,
    .gfx_update = gx_update,
};

static uint8_t gx_dac(SBusGX *s, unsigned port, uint8_t val, bool store)
{
    uint32_t *color;
    unsigned shift;
    uint8_t result;

    switch (port) {
    case 0:
        if (store) {
            s->index = val;
            s->component = 0;
        }
        return s->index;
    case 8:
        if (store) {
            s->control[s->index] = val;
        }
        return s->control[s->index];
    case 4:
        color = &s->palette[s->index];
        break;
    default:
        color = &s->overlay[s->index & 3];
        break;
    }
    shift = 16 - 8 * s->component;
    result = *color >> shift;
    if (store) {
        *color = (*color & ~(0xffu << shift)) | ((uint32_t)val << shift);
    }
    if (++s->component == 3) {
        s->component = 0;
        s->index++;
    }
    return result;
}

static void gx_pixel(SBusGX *s, int x, int y, uint8_t value)
{
    uint8_t mask = REG(s, PLANEMASK);
    uint8_t *p;

    if ((unsigned)x >= WIDTH || (unsigned)y >= HEIGHT ||
        x < (int16_t)REG(s, 0xe0) || y < (int16_t)REG(s, 0xe4) ||
        x > (int16_t)REG(s, 0xf0) || y > (int16_t)REG(s, 0xf4)) {
        return;
    }
    p = &s->pixels[y * WIDTH + x];
    *p = (*p & ~mask) | (value & mask);
}

/* Copy in overlap-safe order. Source and destination ends are inclusive. */
static void gx_blit(SBusGX *s)
{
    int sx = (int16_t)REG(s, X0), sy = (int16_t)REG(s, Y0);
    int dx = (int16_t)REG(s, X2), dy = (int16_t)REG(s, Y2);
    int w = MIN((int16_t)REG(s, X1) - sx, (int16_t)REG(s, X3) - dx) + 1;
    int h = MIN((int16_t)REG(s, Y1) - sy, (int16_t)REG(s, Y3) - dy) + 1;

    w = MIN(w, WIDTH - MAX(sx, dx));
    h = MIN(h, HEIGHT - MAX(sy, dy));
    if (MIN(sx, dx) < 0 || MIN(sy, dy) < 0 || w <= 0 || h <= 0) {
        return;
    }
    for (int j = 0; j < h; j++) {
        int y = dy > sy ? h - j - 1 : j;
        for (int i = 0; i < w; i++) {
            int x = dx > sx ? w - i - 1 : i;
            gx_pixel(s, dx + x, dy + y, s->pixels[(sy + y) * WIDTH + sx + x]);
        }
    }
    memory_region_set_dirty(&s->vram, dy * WIDTH, h * WIDTH);
}

static void gx_fbc_write(SBusGX *s, unsigned off, uint32_t val)
{
    REG(s, off) = val;
    if (off == RECT_X) {
        int x = (int16_t)val, y = (int16_t)REG(s, RECT_Y);
        if (!s->first_corner) {
            s->left = x;
            s->top = y;
            s->first_corner = true;
            return;
        }
        s->first_corner = false;
        for (int j = MAX(0, s->top); j < MIN(HEIGHT, y); j++) {
            for (int i = MAX(0, s->left); i < MIN(WIDTH, x); i++) {
                gx_pixel(s, i, j, REG(s, FG));
            }
        }
        memory_region_set_dirty(&s->vram, 0, MiB);
    } else if (off == 0x1c) {
        int x = (int16_t)REG(s, X0), y = (int16_t)REG(s, Y0);
        int width = (int16_t)REG(s, X1) - x + 1;

        for (int i = 0; i < MIN(width, 32); i++) {
            gx_pixel(s, x + i, y, REG(s, val & (1u << (31 - i)) ? FG : BG));
        }
        if ((unsigned)y < HEIGHT) {
            memory_region_set_dirty(&s->vram, y * WIDTH, WIDTH);
        }
        REG(s, X0) += REG(s, INCX);
        REG(s, X1) += REG(s, INCX);
        REG(s, Y0) += REG(s, INCY);
    }
}

static uint64_t gx_read(void *opaque, hwaddr addr, unsigned size)
{
    SBusGX *s = opaque;
    unsigned off = addr & 0xfff;

    switch (addr & ~0xfffULL) {
    case DAC:
        return off < 16 ? (uint32_t)gx_dac(s, off, 0, false) << 24 : 0;
    case FHC:
        return s->fhc;
    case THC:
        return THC_REG(s, off);
    case FBC:
        if (off == 0x18) {
            gx_blit(s);
            return 0;
        }
        if (off == 0x14 || off == 0x10) {
            return 0;
        }
        return REG(s, off);
    case TEC:
        return s->tec[off / 4];
    default:
        return 0;
    }
}

static void gx_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    SBusGX *s = opaque;
    unsigned off = addr & 0xfff;

    switch (addr & ~0xfffULL) {
    case DAC:
        if (off < 16) {
            gx_dac(s, off, val >> 24, true);
            s->refresh = true;
        }
        break;
    case FHC:
        s->fhc = 0x60800000 | (val & 0xfffff);
        break;
    case THC:
        if (off == MISC) {
            uint32_t pending = THC_REG(s, MISC) & INT_PENDING & ~val;
            val = (val & ~INT_PENDING) | pending;
            if (!pending || !(val & INT_EN)) {
                qemu_irq_lower(s->irq);
            }
        }
        THC_REG(s, off) = val;
        s->refresh = true;
        break;
    case FBC:
        gx_fbc_write(s, off, val);
        break;
    case TEC:
        s->tec[off / 4] = val;
        break;
    }
}

static const MemoryRegionOps gx_reg_ops = {
    .read = gx_read,
    .write = gx_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void gx_reset(DeviceState *dev)
{
    SBusGX *s = SBUS_GX(dev);

    memset(s->fbc, 0, sizeof(s->fbc));
    memset(s->thc, 0, sizeof(s->thc));
    memset(s->tec, 0, sizeof(s->tec));
    memset(s->palette, 0, sizeof(s->palette));
    memset(s->overlay, 0, sizeof(s->overlay));
    memset(s->control, 0, sizeof(s->control));
    s->fhc = 0x60800800;
    s->index = s->component = 0;
    s->control[4] = 255;
    s->palette[0] = 0xffffff;
    s->palette[1] = 0x6441b4;
    s->overlay[1] = 0xffffff;
    s->first_corner = false;
    THC_REG(s, MISC) = VIDEO | 0x80;
    THC_REG(s, CURSOR) = 0xffe0ffe0;
    REG(s, PLANEMASK) = 255;
    REG(s, 0xf0) = WIDTH - 1;
    REG(s, 0xf4) = HEIGHT - 1;
    s->refresh = true;
    qemu_irq_lower(s->irq);
}

static void gx_realize(DeviceState *dev, Error **errp)
{
    SBusGX *s = SBUS_GX(dev);
    SysBusDevice *bus = SYS_BUS_DEVICE(dev);
    const char *path = getenv("QEMU_SS2_GX_FCODE");

    memory_region_init(&s->slot, OBJECT(dev), "sbus-gx.slot", 16 * MiB);
    memory_region_init_rom(&s->rom, OBJECT(dev), "sbus-gx.prom", 32 * KiB, errp);
    if (!path || load_image_mr(path, &s->rom) <= 0) {
        error_setg(errp, "cannot load SS-2 GX FCode");
        return;
    }
    memory_region_init_io(&s->regs, OBJECT(dev), &gx_reg_ops, s,
                          "sbus-gx.regs", FB);
    memory_region_init_ram(&s->vram, OBJECT(dev), "sbus-gx.vram", MiB, errp);
    s->pixels = memory_region_get_ram_ptr(&s->vram);
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    memory_region_add_subregion_overlap(&s->slot, 0, &s->regs, 0);
    memory_region_add_subregion_overlap(&s->slot, 0, &s->rom, 1);
    memory_region_add_subregion(&s->slot, FB, &s->vram);
    sysbus_init_mmio(bus, &s->slot);
    sysbus_init_irq(bus, &s->irq);
    s->con = graphic_console_init(dev, 0, &gx_ops, s);
    qemu_console_resize(s->con, WIDTH, HEIGHT);
}

static void gx_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = gx_realize;
    device_class_set_legacy_reset(dc, gx_reset);
}

static const TypeInfo gx_info = {
    .name = TYPE_SBUS_GX,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SBusGX),
    .class_init = gx_class_init,
};

static void gx_register(void)
{
    type_register_static(&gx_info);
}

type_init(gx_register)

void sbus_gx_init(hwaddr slot_base, qemu_irq irq)
{
    if (getenv("QEMU_SS2_GX_FCODE")) {
        DeviceState *dev = qdev_new(TYPE_SBUS_GX);
        SysBusDevice *bus = SYS_BUS_DEVICE(dev);

        sysbus_realize_and_unref(bus, &error_fatal);
        sysbus_connect_irq(bus, 0, irq);
        sysbus_mmio_map(bus, 0, slot_base);
    }
}
