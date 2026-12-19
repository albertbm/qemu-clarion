/*
 * Renesas R8A7778 HPBIF3 playback sink for the Clarion QY8XXX board.
 *
 * WinCE sends the navigation voice through HPB-DMAC channel 31 to the HPBIF3
 * data port, which feeds SRC3. Each 32-bit word is one stereo frame of two
 * signed 16-bit samples. This model takes the frames at the input sample rate
 * and plays them; the SRC, mixer, volume and SSI stages behind it are not
 * modelled.
 *
 * The DMA has to be paced. If it runs ahead, the driver sees buffer-end
 * interrupts before it has refilled the buffers and old audio repeats. The
 * port takes frames at the sample rate on the virtual clock, so a block ends
 * when it would on the board, whatever the host plays. A ring between the
 * port and the audio backend absorbs the jitter of the two clocks.
 *
 * Input rate: the guest writes SRC3 IFSVR = 2^22 * fin / fout (rcar/src.c),
 * here 0x200000, so fin = fout / 2. No register gives fout, because the audio
 * clock comes from a board oscillator. SRC2 is set up for 8000 Hz in with
 * IFSVR 0x0b9c27, which is 2^22 * 8000 / 44100, so fout is taken as 44100.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/audio.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/audio/clarion_hpbif.h"
#include "hw/dma/clarion_hpbdma.h"
#include "qom/object.h"
#include "trace.h"

#define HPBIF_OUT_RATE      44100
#define HPBIF_IFSVR_UNITY   0x400000
#define HPBIF_TICK_MS       10
#define HPBIF_IDLE_TICKS    200             /* stop after 2 s with no data */
#define HPBIF_LATE_MS       100             /* most time one tick makes up */
#define HPBIF_FLUSH_MS      200             /* play out a short tail */
#define HPBIF_VOICE_IDLE_MS 10000           /* then release the host voice */
#define HPBIF_RING          65536           /* frames */

OBJECT_DECLARE_SIMPLE_TYPE(ClarionHpbifState, CLARION_HPBIF)

struct ClarionHpbifState {
    SysBusDevice parent_obj;

    MemoryRegion fifo_mr;
    MemoryRegion ifsvr_mr;
    DeviceState *dmac;
    AudioBackend *audio_be;
    SWVoiceOut *voice;
    QEMUTimer *tick;

    uint32_t rate_override;
    uint32_t buffer_ms;
    uint32_t ifsvr;
    uint32_t voice_rate;
    int64_t last_tick_ns;
    int64_t last_write_ms;
    uint64_t frac;                          /* sub-frame remainder, in ns*Hz */
    unsigned credit;                        /* frames the port takes now */
    unsigned idle;
    unsigned dropped;                       /* frames lost to a full ring */
    bool in_tick;
    bool active;
    bool playing;

    uint32_t ring[HPBIF_RING];
    unsigned rpos, fill;
};

static uint32_t hpbif_rate(ClarionHpbifState *s)
{
    uint64_t rate = HPBIF_OUT_RATE / 2;

    if (s->rate_override) {
        return s->rate_override;
    }
    if (s->ifsvr) {
        rate = (uint64_t)HPBIF_OUT_RATE * s->ifsvr / HPBIF_IFSVR_UNITY;
    }
    return MIN(MAX(rate, 4000), 192000);
}

/* Runs on the audio backend's schedule; it never touches the DMA. */
static void hpbif_out(void *opaque, int avail)
{
    ClarionHpbifState *s = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    uint64_t hold = (uint64_t)s->voice_rate * s->buffer_ms / 1000;

    if (!s->fill) {
        s->playing = false;
        if (now - s->last_write_ms > HPBIF_VOICE_IDLE_MS) {
            s->active = false;
            audio_be_set_active_out(s->audio_be, s->voice, false);
        }
        return;
    }
    if (!s->playing) {
        /* Start with audio in hand, so late frames are not heard as gaps. */
        if (s->fill < MIN(hold, HPBIF_RING / 2) &&
            now - s->last_write_ms < HPBIF_FLUSH_MS) {
            return;
        }
        s->playing = true;
    }
    while (s->fill && avail >= 4) {
        unsigned n = MIN(MIN(s->fill, HPBIF_RING - s->rpos), avail / 4);
        size_t done = audio_be_write(s->audio_be, s->voice,
                                     &s->ring[s->rpos], n * 4) / 4;

        if (!done) {
            break;
        }
        s->rpos = (s->rpos + done) % HPBIF_RING;
        s->fill -= done;
        avail -= done * 4;
    }
}

static void hpbif_open(ClarionHpbifState *s, uint32_t rate)
{
    struct audsettings as = {
        .freq = rate,
        .nchannels = 2,
        .fmt = AUDIO_FORMAT_S16,
        .big_endian = false,
    };

    s->voice_rate = rate;
    if (!s->audio_be) {
        return;
    }
    s->voice = audio_be_open_out(s->audio_be, s->voice, "clarion-hpbif3", s,
                                 hpbif_out, &as);
    s->active = false;
    trace_clarion_hpbif_rate(rate, s->ifsvr);
}

/* Data is waiting: tick fast, and count time from now. */
static void hpbif_arm(ClarionHpbifState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->in_tick || timer_pending(s->tick)) {
        return;
    }
    s->idle = 0;
    s->last_tick_ns = now;
    timer_mod(s->tick, now / SCALE_MS + HPBIF_TICK_MS);
}

static void hpbif_tick(void *opaque)
{
    ClarionHpbifState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t elapsed = MIN(now - s->last_tick_ns, HPBIF_LATE_MS * SCALE_MS);
    unsigned before, granted;

    s->last_tick_ns = now;
    if (!s->fill && hpbif_rate(s) != s->voice_rate) {
        hpbif_open(s, hpbif_rate(s));
    }

    /* A late tick makes up its time. */
    s->frac += (uint64_t)elapsed * s->voice_rate;
    granted = s->frac / NANOSECONDS_PER_SECOND;
    s->frac %= NANOSECONDS_PER_SECOND;
    s->credit = granted;

    /* The DMA stops at each buffer end; ask again while it makes progress. */
    s->in_tick = true;
    do {
        before = s->credit;
        clarion_hpbdma_module_poke(s->dmac, CLARION_HPBIF3_BASE);
    } while (s->credit && s->credit != before);
    s->in_tick = false;

    if (s->credit != granted) {
        s->idle = 0;
    } else if (s->idle < HPBIF_IDLE_TICKS) {
        s->idle++;
    }
    /* Frames the guest did not have ready are lost time, as on the board. */
    s->credit = 0;

    /* When idle, stop: the DMA asks hpbif_ready() again for a new buffer. */
    if (s->idle < HPBIF_IDLE_TICKS) {
        timer_mod(s->tick, now / SCALE_MS + HPBIF_TICK_MS);
    }
}

/* HPB-DMAC asks this before every word. */
static bool hpbif_ready(void *opaque)
{
    ClarionHpbifState *s = opaque;

    if (s->credit) {
        return true;
    }
    hpbif_arm(s);
    return false;
}

static uint64_t hpbif_fifo_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void hpbif_fifo_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    ClarionHpbifState *s = opaque;

    if (s->credit) {
        s->credit--;
    }
    if (s->voice && s->fill < HPBIF_RING) {
        if (s->dropped) {
            trace_clarion_hpbif_ring_room(s->dropped);
            s->dropped = 0;
        }
        s->ring[(s->rpos + s->fill) % HPBIF_RING] = cpu_to_le32(val);
        s->fill++;
    } else if (s->voice) {
        /* The virtual clock ran ahead of the host, as with -icount sleep=off */
        if (!s->dropped++) {
            trace_clarion_hpbif_ring_full(HPBIF_RING);
        }
    }
    s->last_write_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    if (!s->active && s->voice) {
        s->active = true;
        audio_be_set_active_out(s->audio_be, s->voice, true);
    }
}

static uint64_t hpbif_ifsvr_read(void *opaque, hwaddr addr, unsigned size)
{
    ClarionHpbifState *s = opaque;

    return s->ifsvr;
}

static void hpbif_ifsvr_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    ClarionHpbifState *s = opaque;

    s->ifsvr = val;
}

static const MemoryRegionOps hpbif_fifo_ops = {
    .read = hpbif_fifo_read,
    .write = hpbif_fifo_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps hpbif_ifsvr_ops = {
    .read = hpbif_ifsvr_read,
    .write = hpbif_ifsvr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void clarion_hpbif_reset_hold(Object *obj, ResetType type)
{
    ClarionHpbifState *s = CLARION_HPBIF(obj);

    timer_del(s->tick);
    s->ifsvr = 0;
    s->frac = 0;
    s->credit = 0;
    s->idle = 0;
    s->dropped = 0;
    s->playing = false;
    s->rpos = s->fill = 0;
}

static void clarion_hpbif_realize(DeviceState *dev, Error **errp)
{
    ClarionHpbifState *s = CLARION_HPBIF(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (!s->dmac) {
        error_setg(errp, "clarion-hpbif: dmac link is required");
        return;
    }
    if (!s->audio_be) {
        Error *err = NULL;

        /*
         * The default backend is missing with -nodefaults, or with an
         * -audiodev that the machine's audiodev= does not name. The port
         * still has to pace the DMA, so run silent instead of failing.
         */
        s->audio_be = audio_get_default_audio_be(&err);
        if (!s->audio_be) {
            warn_report("clarion-hpbif: %s; the navigation voice is silent "
                        "(set the machine's audiodev=ID)",
                        error_get_pretty(err));
            error_free(err);
        }
    }

    memory_region_init_io(&s->fifo_mr, OBJECT(dev), &hpbif_fifo_ops, s,
                          "clarion-hpbif3.fifo", 4);
    memory_region_init_io(&s->ifsvr_mr, OBJECT(dev), &hpbif_ifsvr_ops, s,
                          "clarion-hpbif3.src-ifsvr", 4);
    sysbus_init_mmio(sbd, &s->fifo_mr);
    sysbus_init_mmio(sbd, &s->ifsvr_mr);

    s->tick = timer_new_ms(QEMU_CLOCK_VIRTUAL, hpbif_tick, s);
    hpbif_open(s, hpbif_rate(s));
    clarion_hpbdma_module_attach(s->dmac, CLARION_HPBIF3_BASE, hpbif_ready, s);
}

static const Property clarion_hpbif_props[] = {
    DEFINE_AUDIO_PROPERTIES(ClarionHpbifState, audio_be),
    DEFINE_PROP_LINK("dmac", ClarionHpbifState, dmac, TYPE_CLARION_HPBDMA,
                     DeviceState *),
    /* 0 = from SRC3 IFSVR */
    DEFINE_PROP_UINT32("rate", ClarionHpbifState, rate_override, 0),
    /* audio queued before playback starts */
    DEFINE_PROP_UINT32("buffer-ms", ClarionHpbifState, buffer_ms, 150),
};

static void clarion_hpbif_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = clarion_hpbif_realize;
    dc->desc = "Renesas HPBIF3 playback sink (R8A7778)";
    device_class_set_props(dc, clarion_hpbif_props);
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
    rc->phases.hold = clarion_hpbif_reset_hold;
}

static const TypeInfo clarion_hpbif_types[] = {
    {
        .name          = TYPE_CLARION_HPBIF,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(ClarionHpbifState),
        .class_init    = clarion_hpbif_class_init,
    },
};

DEFINE_TYPES(clarion_hpbif_types)
