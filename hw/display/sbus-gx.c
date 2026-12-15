/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * SBus GX (CG6), fixed 1152x900, 8-bit indexed pixels.
 * Register layout: Linux drivers/video/fbdev/cg6.c and the SBus CG6
 * register descriptions in MAME. The separate FCode is original.
 * The TEC, programmable timing and full rasterop pipeline are not modelled.
 */
#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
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
    MODE = 0x04, DATA_MASK = 0x60000, COLOR8 = 0x20000,
    X0 = 0x80, Y0 = 0x84, X1 = 0x90, Y1 = 0x94,
    X2 = 0xa0, Y2 = 0xa4, X3 = 0xb0, Y3 = 0xb4,
    OFFX = 0xc0, OFFY = 0xc4, INCX = 0xd0, INCY = 0xd4,
    FG = 0x100, BG = 0x104,
    ALU = 0x108, PLANEMASK = 0x10c, PIXELMASK = 0x110,
    ALIGNMENT = 0x11c, PATTERN = 0x120,
    POINT_X = 0x800, LINE_X = 0x840, TRI_X = 0x880, QUAD_X = 0x8c0,
    RECT_X = 0x900, RECT_Y = 0x904, REL_X = 0x910, REL_Y = 0x914,
};

struct SBusGX {
    SysBusDevice parent_obj;
    MemoryRegion slot, rom, regs, vram;
    QemuConsole *con;
    const char *fcode;
    char *romfile;
    qemu_irq irq;
    QEMUTimer vblank;
    uint8_t *pixels;
    uint32_t fbc[1024], thc[1024], tec[1024], fhc;
    uint32_t palette[256], overlay[4];
    uint8_t index, component, control[256];
    bool refresh, drawn, y_written;
    int vx[4], vy[4];
    unsigned vertices, primitive;
};

#define REG(s, off) ((s)->fbc[(off) / 4])
#define THC_REG(s, off) ((s)->thc[(off) / 4])

static void gx_invalidate(void *opaque)
{
    SBusGX *s = opaque;
    s->refresh = true;
}

/* Palette updates in the Solaris driver wait for vertical retrace even
 * when no host display listener is polling the framebuffer. */
static void gx_retrace(void *opaque)
{
    SBusGX *s = opaque;

    THC_REG(s, MISC) |= INT_PENDING;
    qemu_irq_raise(s->irq);
}

static bool gx_update(void *opaque)
{
    SBusGX *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    int cx = (int16_t)(THC_REG(s, CURSOR) >> 16);
    int cy = (int16_t)THC_REG(s, CURSOR);
    uint32_t misc = THC_REG(s, MISC);
    DirtyBitmapSnapshot *snap;
    int first = HEIGHT, last = -1;

    if (surface_bits_per_pixel(surface) != 32) {
        return false;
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
        qemu_console_update(s->con, 0, first, WIDTH, last - first + 1);
    }
    s->refresh = false;
    g_free(snap);
    return true;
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

/* Four inputs index the ALU truth table independently for each plane. */
static uint8_t gx_rop(SBusGX *s, uint8_t src, uint8_t dst)
{
    uint16_t op = REG(s, ALU);
    uint8_t fg = REG(s, FG), bg = REG(s, BG);
    uint8_t result = 0;

    switch (op) {
    case 0xcccc:
        return src;
    case 0xff00:
        return fg;
    case 0xee22:
        return (fg & src) | (dst & ~src);
    case 0xfc30:
        return (fg & src) | (bg & ~src);
    }
    for (int bit = 0; bit < 8; bit++) {
        unsigned index = (((fg >> bit) & 1) << 3) |
                         (((bg >> bit) & 1) << 2) |
                         (((src >> bit) & 1) << 1) | ((dst >> bit) & 1);
        result |= ((op >> index) & 1) << bit;
    }
    return result;
}

static void gx_pixel(SBusGX *s, int x, int y, uint8_t value)
{
    uint32_t alu = REG(s, ALU);
    uint8_t mask = REG(s, PLANEMASK);
    uint8_t *p;

    if ((unsigned)x >= WIDTH || (unsigned)y >= HEIGHT ||
        x < (int16_t)REG(s, 0xe0) || y < (int16_t)REG(s, 0xe4) ||
        x > (int16_t)REG(s, 0xf0) || y > (int16_t)REG(s, 0xf4)) {
        return;
    }
    p = &s->pixels[y * WIDTH + x];
    if (alu) {
        unsigned pm = (alu >> 28) & 3;
        if (pm == 1 || (pm == 3 && !(REG(s, PIXELMASK) &
                                     (1u << (31 - (x & 31)))))) {
            return;
        }
        if ((alu >> 30) == 1) {
            return;
        }
        if ((alu >> 30) == 2) {
            mask = 0xff;
        }
        value = gx_rop(s, value, *p);
    }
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

/* Stipple rows are packed in adjacent halfwords, high row first. */
static uint8_t gx_pattern(SBusGX *s, int x, int y)
{
    unsigned align = REG(s, ALIGNMENT);

    switch ((REG(s, ALU) >> 26) & 3) {
    case 1:
        return 0;
    case 2:
        return 0xff;
    case 3:
        x = (x - (int)(align >> 16)) & 15;
        y = (y - (int)(align & 0xffff)) & 15;
        return (REG(s, PATTERN + 4 * (y / 2)) >> (31 - 16 * (y & 1) - x)) & 1
               ? 0xff : 0;
    default:
        return REG(s, FG);
    }
}

/* Xsun draws widget borders as pairs of indexed line vertices. */
static void gx_line(SBusGX *s)
{
    int x = s->vx[1], y = s->vy[1];
    int x0 = s->vx[0], y0 = s->vy[0];
    int dx = abs(x - x0), dy = -abs(y - y0);
    int sx = x0 < x ? 1 : -1, sy = y0 < y ? 1 : -1;
    int err = dx + dy;
    int start = MAX(0, MIN(y0, y)), end = MIN(HEIGHT - 1, MAX(y0, y));

    for (;;) {
        int twice = err * 2;
        gx_pixel(s, x0, y0, gx_pattern(s, x0, y0));
        if (x0 == x && y0 == y) {
            break;
        }
        if (twice >= dy) {
            err += dy;
            x0 += sx;
        }
        if (twice <= dx) {
            err += dx;
            y0 += sy;
        }
    }
    if (end >= start) {
        memory_region_set_dirty(&s->vram, start * WIDTH, (end - start + 1) * WIDTH);
    }
}

/* Even-odd scan conversion, with the top and left edges included. */
static void gx_polygon(SBusGX *s, unsigned sides)
{
    int top = HEIGHT, bottom = 0;

    for (unsigned i = 0; i < sides; i++) {
        top = MIN(top, s->vy[i]);
        bottom = MAX(bottom, s->vy[i]);
    }
    top = MAX(0, top);
    bottom = MIN(HEIGHT, bottom);
    for (int row = top; row < bottom; row++) {
        int cross[4], n = 0;

        for (unsigned i = 0; i < sides; i++) {
            unsigned j = (i + 1) % sides;
            int y0 = s->vy[i], y1 = s->vy[j];

            if ((row < y0) != (row < y1)) {
                int64_t dx = s->vx[j] - s->vx[i];
                int col = s->vx[i] + dx * (row - y0) / (y1 - y0);
                int k = n++;

                while (k && cross[k - 1] > col) {
                    cross[k] = cross[k - 1];
                    k--;
                }
                cross[k] = col;
            }
        }
        for (int i = 0; i + 1 < n; i += 2) {
            int end = MIN(WIDTH, cross[i + 1]);
            for (int col = MAX(0, cross[i]); col < end; col++) {
                gx_pixel(s, col, row, gx_pattern(s, col, row));
            }
        }
    }
    if (bottom > top) {
        memory_region_set_dirty(&s->vram, top * WIDTH, (bottom - top) * WIDTH);
    }
}

/* Xsun queues vertices, then reads DRAW once for each clip rectangle.
 * A primitive outside the visible region can be abandoned without a read.
 * The X register selects the primitive; POINT can start any vertex list.
 */
static void gx_vertex(SBusGX *s, unsigned off, int16_t value)
{
    int x = value, y = (int16_t)REG(s, off + 4);
    unsigned op = off == REL_X ? RECT_X : off;
    unsigned needed = op == RECT_X ? 2 : 1 + (op - POINT_X) / 0x40;

    if (s->drawn || s->vertices >= needed ||
        (s->primitive != op && s->primitive != POINT_X)) {
        s->vertices = 0;
    }
    if (off == REL_X && s->vertices) {
        x += s->vx[0];
        y += s->vy[0];
    } else {
        x += (int16_t)REG(s, OFFX);
        y += (int16_t)REG(s, OFFY);
        if (!s->y_written && op == RECT_X && s->vertices) {
            /* A point followed by only RECT_X describes a scanline. */
            y = s->vy[0] + 1;
        }
    }
    s->vx[s->vertices] = x;
    s->vy[s->vertices++] = y;
    s->primitive = op;
    s->drawn = s->y_written = false;
}

static void gx_draw(SBusGX *s)
{
    int x = s->vx[0], y = s->vy[0];

    s->drawn = true;
    switch (s->primitive) {
    case POINT_X:
        if ((unsigned)x < WIDTH && (unsigned)y < HEIGHT) {
            gx_pixel(s, x, y, gx_pattern(s, x, y));
            memory_region_set_dirty(&s->vram, y * WIDTH + x, 1);
        }
        break;
    case LINE_X:
        if (s->vertices == 2) {
            gx_line(s);
        }
        break;
    case TRI_X:
    case QUAD_X:
        if (s->vertices == (s->primitive == TRI_X ? 3 : 4)) {
            gx_polygon(s, s->vertices);
        }
        break;
    case RECT_X:
        if (s->vertices == 2) {
            int top = MAX(0, y), bottom = MIN(HEIGHT, s->vy[1]);
            int left = MAX(0, x), right = MIN(WIDTH, s->vx[1]);

            for (int j = top; j < bottom; j++) {
                for (int i = left; i < right; i++) {
                    gx_pixel(s, i, j, gx_pattern(s, i, j));
                }
            }
            if (bottom > top) {
                memory_region_set_dirty(&s->vram, top * WIDTH,
                                        (bottom - top) * WIDTH);
            }
        }
        break;
    }
}

static void gx_fbc_write(SBusGX *s, unsigned off, uint32_t val)
{
    if (off == MODE && !(val & DATA_MASK)) {
        /* Data mode zero means leave the previous pixel format alone. */
        val |= REG(s, MODE) & DATA_MASK;
    }
    REG(s, off) = val;
    if (off == POINT_X || off == LINE_X || off == TRI_X || off == QUAD_X ||
        off == RECT_X || off == REL_X) {
        gx_vertex(s, off, val);
    } else if (off == RECT_Y || off == REL_Y) {
        s->y_written = true;
    } else if (off == 0x1c) {
        int x = (int16_t)REG(s, X0), y = (int16_t)REG(s, Y0);
        int width = (int16_t)REG(s, X1) - x + 1;
        bool packed = (REG(s, MODE) & DATA_MASK) == COLOR8;

        /* The font port also streams four big-endian pixels in COLOR8. */
        for (int i = 0; i < MIN(width, packed ? 4 : 32); i++) {
            uint8_t color;

            if (packed) {
                color = val >> (24 - i * 8);
            } else {
                bool set = val & (1u << (31 - i));
                color = REG(s, ALU) ? (set ? 0xff : 0) : REG(s, set ? FG : BG);
            }
            gx_pixel(s, x + i, y, color);
        }
        if ((unsigned)y < HEIGHT) {
            memory_region_set_dirty(&s->vram, y * WIDTH, WIDTH);
        }
        REG(s, X0) += REG(s, INCX);
        REG(s, X1) += REG(s, INCX);
        REG(s, Y0) += REG(s, INCY);
        REG(s, Y1) += REG(s, INCY);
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
        if (off == 0x14) {
            gx_draw(s);
            return 0;
        }
        if (off == 0x10) {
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
            if ((val & INT_EN) && !pending) {
                if (!timer_pending(&s->vblank)) {
                    timer_mod(&s->vblank, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                              NANOSECONDS_PER_SECOND / 66);
                }
            } else {
                timer_del(&s->vblank);
            }
            qemu_set_irq(s->irq, pending && (val & INT_EN));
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
    s->drawn = s->y_written = false;
    s->vertices = s->primitive = 0;
    THC_REG(s, MISC) = VIDEO | 0x80;
    THC_REG(s, CURSOR) = 0xffe0ffe0;
    REG(s, PLANEMASK) = 255;
    REG(s, PIXELMASK) = UINT32_MAX;
    REG(s, 0xf0) = WIDTH - 1;
    REG(s, 0xf4) = HEIGHT - 1;
    s->refresh = true;
    timer_del(&s->vblank);
    qemu_irq_lower(s->irq);
}

static void gx_realize(DeviceState *dev, Error **errp)
{
    SBusGX *s = SBUS_GX(dev);
    SysBusDevice *bus = SYS_BUS_DEVICE(dev);
    const char *rom = s->romfile ? s->romfile : s->fcode;
    g_autofree char *path = rom ? qemu_find_file(QEMU_FILE_TYPE_BIOS, rom) : NULL;

    memory_region_init(&s->slot, OBJECT(dev), "sbus-gx.slot", 16 * MiB);
    memory_region_init_rom(&s->rom, OBJECT(dev), "sbus-gx.prom", 32 * KiB, errp);
    if (!path || load_image_mr(path, &s->rom) <= 0) {
        error_setg(errp, "cannot load SBus GX FCode");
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
    timer_init_ns(&s->vblank, QEMU_CLOCK_VIRTUAL, gx_retrace, s);
    s->con = qemu_graphic_console_create(dev, 0, &gx_ops, s);
    qemu_console_resize(s->con, WIDTH, HEIGHT);
}

static void gx_unrealize(DeviceState *dev)
{
    SBusGX *s = SBUS_GX(dev);

    timer_del(&s->vblank);
    timer_deinit(&s->vblank);
}

static void gx_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    static const Property props[] = {
        DEFINE_PROP_STRING("romfile", SBusGX, romfile),
    };

    dc->user_creatable = false;
    device_class_set_props(dc, props);
    dc->realize = gx_realize;
    dc->unrealize = gx_unrealize;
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

void sbus_gx_init(hwaddr slot_base, qemu_irq irq, const char *fcode)
{
    DeviceState *dev = qdev_new(TYPE_SBUS_GX);
    SysBusDevice *bus = SYS_BUS_DEVICE(dev);

    SBUS_GX(dev)->fcode = fcode;
    sysbus_realize_and_unref(bus, &error_fatal);
    sysbus_connect_irq(bus, 0, irq);
    sysbus_mmio_map(bus, 0, slot_base);
}
