/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Am79C30A audio path on sun4c. Solaris audio_79C30_intr.s services
 * one Bb sample per interrupt. The codec clock is independent of the
 * host playback backend. Capture returns silence, ISDN is not modeled.
 */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "qemu/audio.h"
#include "qemu/module.h"
#include "qemu/timer.h"

#define TYPE_AM79C30 "am79c30"
OBJECT_DECLARE_SIMPLE_TYPE(Am79c30State, AM79C30)

enum {
    INIT_REG = 0x21,
    MCR1 = 0x41,
    MCR4 = 0x44,
    MAP_X = 0x61,
    MAP_GR = 0x64,
    MAP_MMR1 = 0x69,
    MAP_ALL = 0x6b,
    IR_BBUFF = 0x10,
    SAMPLE_RATE = 8000,
    PERIOD_NS = NANOSECONDS_PER_SECOND / SAMPLE_RATE,
};

/* Offsets within the 46-byte MAP_ALL transfer, including its end. */
static const uint8_t map_offset[] = {
    0, 16, 32, 34, 36, 38, 40, 42, 44, 45, 46
};

struct Am79c30State {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    QEMUTimer *clock;
    int64_t deadline, drained_at;
    AudioBackend *backend;
    SWVoiceOut *voice;
    uint8_t direct[8], indirect[256], map[46];
    uint8_t status, index;
    int16_t pcm[1024];
    unsigned head, count, due;
};

static uint8_t *indirect_byte(Am79c30State *s)
{
    uint8_t cmd = s->direct[0];
    unsigned start, end;

    if (cmd < MAP_X || cmd > MAP_ALL) {
        return &s->indirect[cmd];
    }
    start = cmd == MAP_ALL ? 0 : map_offset[cmd - MAP_X];
    end = cmd == MAP_ALL ? sizeof(s->map) : map_offset[cmd - MAP_X + 1];
    unsigned pos = start + s->index;
    s->index = (s->index + 1) % (end - start);
    return &s->map[pos];
}

static bool alaw(Am79c30State *s)
{
    return s->map[map_offset[MAP_MMR1 - MAP_X]] & 1;
}

/* ITU G.711 to signed 16-bit PCM. */
static int16_t decode_sample(uint8_t data, bool a_law)
{
    unsigned code = data ^ (a_law ? 0x55 : 0xff);
    unsigned exponent = (code >> 4) & 7;
    int magnitude = code & 15;

    if (a_law) {
        magnitude = (magnitude << 4) + 8;
        if (exponent) {
            magnitude = (magnitude + 256) << (exponent - 1);
        }
        return code & 0x80 ? magnitude : -magnitude;
    }
    magnitude = (((magnitude << 3) + 132) << exponent) - 132;
    return code & 0x80 ? -magnitude : magnitude;
}

static void amd_drain(void *opaque, int avail)
{
    Am79c30State *s = opaque;

    while (s->count && avail >= 2) {
        unsigned n = MIN(s->count, ARRAY_SIZE(s->pcm) - s->head);
        size_t bytes = audio_be_write(s->backend, s->voice, s->pcm + s->head,
                                      MIN(n * 2, (unsigned)avail & ~1u));
        if (!bytes) {
            break;
        }
        s->head = (s->head + bytes / 2) % ARRAY_SIZE(s->pcm);
        s->count -= bytes / 2;
        avail -= bytes;
    }
    /* SDL consumes queued buffers asynchronously after the guest stops. */
    if (!s->count && !timer_pending(s->clock)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        if (!s->drained_at) {
            s->drained_at = now;
        } else if (now - s->drained_at >= 100 * SCALE_MS) {
            audio_be_set_active_out(s->backend, s->voice, false);
        }
    }
}

static void amd_transmit(Am79c30State *s, uint8_t value)
{
    uint8_t *gr = &s->map[map_offset[MAP_GR - MAP_X]];
    bool muted = gr[0] == 0x08 && gr[1] == 0x90;

    if (s->count < ARRAY_SIZE(s->pcm)) {
        unsigned tail = (s->head + s->count) % ARRAY_SIZE(s->pcm);
        s->pcm[tail] = muted ? 0 : decode_sample(value, alaw(s));
        s->count++;
        s->drained_at = 0;
        /* Prime 32 ms of audio to absorb host scheduling jitter. */
        if (s->count >= 256 && !audio_be_is_active_out(s->backend, s->voice)) {
            audio_be_set_active_out(s->backend, s->voice, true);
        }
    }
}

static void amd_tick(void *opaque)
{
    Am79c30State *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    /* Host timers can wake at millisecond granularity. Keep at most 32 ms
     * of pending sample requests, then service them on guest acknowledgments.
     * A stalled guest must not accumulate an unlimited interrupt backlog. */
    int64_t elapsed = (now - s->deadline) / PERIOD_NS + 1;

    s->due = MIN(256, s->due + elapsed);
    s->deadline += elapsed * PERIOD_NS;
    timer_mod(s->clock, s->deadline);
    s->status = IR_BBUFF;
    qemu_irq_raise(s->irq);
}

static void amd_update_clock(Am79c30State *s)
{
    bool connected = false;

    for (int i = MCR1; i < MCR4; i++) {
        /* Bidirectional connection between BA (MAP) and BB (CPU). */
        connected |= s->indirect[i] == 0x43 || s->indirect[i] == 0x34;
    }
    if (connected && (s->indirect[INIT_REG] & 7) == 1 &&
        (s->indirect[MCR4] & 8)) {
        if (!timer_pending(s->clock)) {
            s->deadline = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + PERIOD_NS;
            timer_mod(s->clock, s->deadline);
        }
    } else {
        timer_del(s->clock);
        /* Play short clips even when the buffer never reached 32 ms. */
        if (s->voice && s->count && !audio_be_is_active_out(s->backend, s->voice)) {
            audio_be_set_active_out(s->backend, s->voice, true);
        }
        s->due = 0;
        s->status = 0;
        qemu_irq_lower(s->irq);
    }
}

static uint64_t amd_read(void *opaque, hwaddr addr, unsigned size)
{
    Am79c30State *s = opaque;
    uint8_t status = s->status;

    switch (addr) {
    case 0:
        s->status = 0;
        qemu_irq_lower(s->irq);
        if (s->due && --s->due) {
            s->status = IR_BBUFF;
            qemu_irq_raise(s->irq);
        }
        return status;
    case 1:
        return *indirect_byte(s);
    case 5:
        return alaw(s) ? 0xd5 : 0xff;
    default:
        return s->direct[addr];
    }
}

static void amd_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    Am79c30State *s = opaque;

    switch (addr) {
    case 0:
        s->index = 0;
        s->direct[0] = value;
        break;
    case 1:
        *indirect_byte(s) = value;
        amd_update_clock(s);
        break;
    case 5:
        if (s->voice && timer_pending(s->clock)) {
            amd_transmit(s, value);
        }
        break;
    default:
        s->direct[addr] = value;
    }
}

static const MemoryRegionOps amd_ops = {
    .read = amd_read,
    .write = amd_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

static void amd_reset(DeviceState *dev)
{
    Am79c30State *s = AM79C30(dev);

    memset(s->direct, 0, sizeof(s->direct));
    memset(s->indirect, 0, sizeof(s->indirect));
    memset(s->map, 0, sizeof(s->map));
    s->index = s->head = s->count = 0;
    amd_update_clock(s);
    if (s->voice) {
        audio_be_set_active_out(s->backend, s->voice, false);
    }
}

static void amd_realize(DeviceState *dev, Error **errp)
{
    Am79c30State *s = AM79C30(dev);
    struct audsettings settings = {
        .freq = SAMPLE_RATE,
        .nchannels = 1,
        .fmt = AUDIO_FORMAT_S16,
        .big_endian = HOST_BIG_ENDIAN,
    };

    /* With -nodefaults the guest still needs a clocked codec and IRQ. */
    if (audio_be_check(&s->backend, NULL)) {
        s->voice = audio_be_open_out(s->backend, NULL, TYPE_AM79C30, s,
                                     amd_drain, &settings);
        if (!s->voice) {
            error_setg(errp, "Am79C30: failed to open playback voice");
            return;
        }
    }
    s->clock = timer_new_ns(QEMU_CLOCK_VIRTUAL, amd_tick, s);
    memory_region_init_io(&s->mmio, OBJECT(dev), &amd_ops, s, TYPE_AM79C30, 8);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
}

static void amd_unrealize(DeviceState *dev)
{
    Am79c30State *s = AM79C30(dev);

    if (s->voice) {
        audio_be_close_out(s->backend, s->voice);
    }
    timer_free(s->clock);
}

static const Property amd_props[] = {
    DEFINE_AUDIO_PROPERTIES(Am79c30State, backend),
};

static void amd_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = amd_realize;
    dc->unrealize = amd_unrealize;
    device_class_set_legacy_reset(dc, amd_reset);
    device_class_set_props(dc, amd_props);
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
}

static const TypeInfo amd_info = {
    .name = TYPE_AM79C30,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Am79c30State),
    .class_init = amd_class_init,
};

static void amd_register_types(void)
{
    type_register_static(&amd_info);
}

type_init(amd_register_types)
