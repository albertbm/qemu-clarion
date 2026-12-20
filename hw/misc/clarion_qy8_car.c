/*
 * Clarion QY8 vehicle model.
 *
 * CAN.dll on the QY8 units takes the Leaf's vehicle CAN from a sub CPU on
 * HSCIF0 (SCI6:), not from the SoC's CAN controller. hw/misc/clarion_scpu.c
 * is that link. This device is the car behind it: it notes which IDs the
 * head unit registers and sends those frames at their periods from a small
 * state (charge, range, gear, speed, power, odometer).
 *
 * Bit positions are the ones Vehicle.exe reads on G214 and G218 builds. The
 * two families take the range from different frames (G214: 0x2de, G218:
 * 0x5a9). Both are built; a unit only gets the IDs it registered.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/misc/clarion_scpu.h"
#include "hw/misc/clarion_qy8_car.h"

#define CAR_TICK_NS         (10 * 1000 * 1000)
#define CAR_MAX_PENDING     8
#define CAR_EXT_MAX_PENDING 32

#define MSG_NOTICE_REG  0x41
#define MSG_ID_STATUS   0x64    /* sub-CPU: receive state of a monitored ID */
#define ID_RECEIVING    '3'

#define CAR_MAX_GIDS    281
#define CAR_SOH         90      /* % */
#define CAR_BATT_TEMP   10      /* deg C */
#define CAR_OTHER_KW    0.3     /* 12 V loads on the "Other" gauge */

typedef enum {
    CAR_STATIC, CAR_DRIVE, CAR_CHARGE,
} CarMode;

static const char *const car_mode_names[] = { "static", "drive", "charge" };

typedef struct CarFrame CarFrame;

struct ClarionQy8CarState {
    DeviceState parent_obj;

    DeviceState *scpu;
    ClarionQy8CarInputsFn in_fn;
    void *in_opaque;
    QEMUTimer *tick;
    int64_t last_ns;

    double soc;                 /* % */
    double range_km;
    double speed;               /* km/h as set; the target in drive mode */
    double power;               /* kW as set, used in static mode */
    double odo;                 /* km */
    bool ready, plugged, charging;
    char gear;
    CarMode mode;

    double speed_now;
    double kw;
    double km_per_soc;
    double cnt[4];              /* 0x510 energy counters */

    bool in_valid, in_ign, in_rev;
    unsigned in_speed;

    bool registered[48];
    bool id_report[0x800];      /* ID status still owed to the guest */
    int64_t ext_until[48];      /* virtual ns while an external source owns */
    int64_t due[48];
    unsigned count[48];
    unsigned next;
};

struct CarFrame {
    uint16_t id;
    uint16_t period_ms;
    unsigned len;
    void (*build)(ClarionQy8CarState *s, unsigned n, uint8_t *d);
};

static unsigned car_gids(ClarionQy8CarState *s)
{
    return lround(CAR_MAX_GIDS * s->soc / 100);
}

/* Remaining and full-capacity GIDs alternate, two frames each. */
static void car_5bc(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    bool full = n % 4 >= 2;
    unsigned g = full ? CAR_MAX_GIDS : car_gids(s);

    d[0] = g >> 2;
    d[1] = (g & 3) << 6;
    d[3] = CAR_BATT_TEMP + 40;
    d[4] = CAR_SOH << 1;
    d[5] = full ? 0x10 : 0;
}

static void car_5b3(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    unsigned g = car_gids(s) & 0x3ff;
    unsigned cap = MIN(255, lround(s->soc * 2.4));

    d[0] = CAR_BATT_TEMP + 40;
    d[1] = CAR_SOH << 1;
    d[2] = 0xff;
    d[3] = 0xe0 | cap >> 6;
    d[4] = (cap & 0x3f) << 2 | g >> 8;
    d[5] = g;
}

static void car_50d(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    d[0] = lround(s->soc);
}

/*
 * G218 range: 11-bit km at b1..b2 (0x7ff invalid, at most 500). The 10-bit
 * field at b5..b6 is the distance to empty both families read. b7 bit 7 and
 * b6 bit 0 must be 0 or the frame is dropped.
 */
static void car_5a9(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    unsigned r = MIN(0x3fe, lround(s->range_km));
    unsigned r9 = MIN(0x1fe, r);
    unsigned r11 = MIN(500, r);

    d[0] = r9 >> 1;
    d[1] = (r9 & 1) << 7 | 0x40 | r11 >> 5;
    d[2] = (r11 & 0x1f) << 3 | 7;
    d[3] = 0xff;
    d[4] = 0xff;
    d[5] = 0xf8 | r >> 7;
    d[6] = (r & 0x7f) << 1;
    d[7] = 0;
}

/* G214 range: b6,b7 big endian in 0.1 km. */
static void car_2de(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    unsigned r = MIN(5000, lround(s->range_km * 10));

    d[6] = r >> 8;
    d[7] = r;
}

/*
 * Wrapping energy counters (b0 mod 255, b1>>3 mod 31, b2 nibbles mod 15)
 * and the Climate (0.2 kW) and Other (0.1 kW) gauge fields. Climate is 0.
 */
static void car_510(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    unsigned other = MIN(0x1e, lround(CAR_OTHER_KW / 0.1));

    d[0] = (uint64_t)s->cnt[0] % 255;
    d[1] = ((uint64_t)s->cnt[1] % 31) << 3;
    d[2] = ((uint64_t)s->cnt[2] % 15) << 4 | (uint64_t)s->cnt[3] % 15;
    d[4] = other << 3;
}

/*
 * Motor power, 12 bit. Raw 2000 is 0 kW. The gauge scales each half to its
 * own end: 20 steps per kW up to 100 kW, 2000 steps for 30 kW of regen.
 */
static void car_260(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    double kw = CLAMP(s->kw, -30.0, 100.0);
    unsigned raw = lround(2000 + (kw >= 0 ? 20 * kw : 2000.0 / 30 * kw));

    d[2] = raw >> 4;
    d[3] = (raw & 0xf) << 4;
}

static unsigned car_speed_raw(ClarionQy8CarState *s)
{
    return s->ready ? lround(s->speed_now * 100) : 0;
}

static void car_280(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    unsigned v = car_speed_raw(s);

    d[4] = v >> 8;
    d[5] = v;
}

/* b6 0x40: distances in km */
static void car_355(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    unsigned v = car_speed_raw(s);

    d[0] = d[2] = v >> 8;
    d[1] = d[3] = v;
    d[6] = 0x40;
}

static void car_5c5(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    unsigned o = (unsigned)s->odo & 0xffffff;

    d[0] = 0x40;
    d[1] = o >> 16;
    d[2] = o >> 8;
    d[3] = o;
}

static void car_421(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    static const char gears[] = "PRNDB";
    static const uint8_t codes[] = { 0x08, 0x10, 0x18, 0x20, 0x38 };

    d[0] = codes[strchr(gears, s->gear) - gears];
}

static void car_60d(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    d[1] = s->ready ? 0x06 : 0;
}

static void car_50a(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    d[1] = s->ready || s->charging ? 0x10 : 0;
}

/*
 * Steering angle (b0,b1 little endian, 0.1 deg) and rate 0. b3 0x05 is a
 * valid sensor, 0x02 a calibrated one. b4 is a counter under a checksum.
 */
static void car_002(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    uint8_t x;

    d[3] = 0x07;
    x = d[0] ^ d[1] ^ d[2] ^ d[3];
    d[4] = n & 0xf;
    d[4] |= ((x >> 4) ^ (x & 0xf) ^ d[4]) << 4;
}

/* Periods are the car's, floored at 100 ms to keep the link light. */
static const CarFrame car_frames[] = {
    { 0x50a, 100, 8, car_50a }, { 0x60d, 100, 8, car_60d },
    { 0x421, 100, 3, car_421 }, { 0x280, 100, 8, car_280 },
    { 0x355, 100, 8, car_355 }, { 0x5c5, 100, 8, car_5c5 },
    { 0x50d, 100, 8, car_50d }, { 0x510, 100, 8, car_510 },
    { 0x5bc, 100, 8, car_5bc }, { 0x5b3, 500, 8, car_5b3 },
    { 0x5a9, 500, 8, car_5a9 }, { 0x54a, 100, 8, NULL },
    { 0x54b, 100, 8, NULL },    { 0x5e3, 500, 8, NULL },
    { 0x260, 100, 8, car_260 }, { 0x2de, 100, 8, car_2de },
    { 0x625, 100, 8, NULL },    { 0x481, 100, 8, NULL },
    { 0x5f9, 500, 8, NULL },
    /* Receive monitors fault a group that never gets a frame. */
    { 0x286, 100, 8, NULL },    { 0x5ea, 100, 8, NULL },
    { 0x5c2, 100, 8, NULL },    { 0x5ed, 100, 8, NULL },
    { 0x5f1, 100, 8, NULL },    { 0x57a, 100, 8, NULL },
    /* G214 groups: STRG, ECM, VDC and IDM */
    { 0x002, 100, 5, car_002 }, { 0x180, 100, 8, NULL },
    { 0x1f9, 100, 8, NULL },    { 0x551, 100, 8, NULL },
    { 0x580, 100, 8, NULL },    { 0x284, 100, 8, NULL },
    { 0x285, 100, 8, NULL },    { 0x354, 100, 8, NULL },
    { 0x5b0, 100, 8, NULL },
};

QEMU_BUILD_BUG_ON(ARRAY_SIZE(car_frames) > 48);

static void car_inputs(ClarionQy8CarState *s)
{
    bool ign = s->ready || s->charging;
    bool rev = s->gear == 'R';
    unsigned speed = s->ready && s->mode == CAR_DRIVE ?
                     lround(s->speed_now) : 0;

    if (!s->in_fn || (s->in_valid && ign == s->in_ign && rev == s->in_rev &&
                      speed == s->in_speed)) {
        return;
    }
    s->in_valid = true;
    s->in_ign = ign;
    s->in_rev = rev;
    s->in_speed = speed;
    s->in_fn(s->in_opaque, ign, rev, speed);
}

/* Road load of a 1600 kg car plus inertia; 90 % drive, 60 % regen. */
static double car_road_kw(double v_ms, double acc)
{
    double f = 0.012 * 1600 * 9.81 + 0.42 * v_ms * v_ms + 1600 * acc;
    double kw = f * v_ms / 1000;

    kw = kw > 0 ? kw / 0.9 : kw * 0.6;
    return CLAMP(kw, -30.0, 100.0);
}

static void car_step(ClarionQy8CarState *s, double dt)
{
    bool driving = s->mode == CAR_DRIVE && s->ready && strchr("DBR", s->gear);
    double km = 0;

    if (driving) {
        /* 1.5 m/s2 up, 1 m/s2 down */
        double dv = CLAMP((s->speed - s->speed_now) / 3.6, -1.0 * dt, 1.5 * dt);

        s->speed_now += dv * 3.6;
        s->kw = car_road_kw(s->speed_now / 3.6, dt > 0 ? dv / dt : 0);
        km = s->speed_now * dt / 3600;
        s->odo += km;
    } else {
        if (s->mode != CAR_DRIVE) {
            s->speed_now = s->speed;
        }
        s->kw = s->mode == CAR_STATIC && s->ready ? s->power : 0;
    }
    if (s->ready || s->charging) {
        /* motor counts 0.02 Wh, the others 0.2 Wh */
        if (s->kw > 0) {
            s->cnt[0] += s->kw * 1000 * dt / 3600 / 0.02;
        }
        s->cnt[2] += CAR_OTHER_KW * 1000 * dt / 3600 / 0.2;
        s->cnt[3] += CAR_OTHER_KW * 1000 * dt / 3600 / 0.2;
    }
    if (driving) {
        s->soc = MAX(0.0, s->soc - km / s->km_per_soc);
    } else if (s->mode == CAR_CHARGE) {
        s->soc = MIN(100.0, s->soc + dt * 0.02);
    }
    if (s->mode != CAR_STATIC) {
        s->range_km = s->soc * s->km_per_soc;
    }
}

static void car_report_id_status(ClarionQy8CarState *s, uint16_t id)
{
    uint8_t st[4];

    if (id > 0x7ff || !s->id_report[id]) {
        return;
    }
    /* CAN.dll holds a cyclic ID as lost until the sub CPU says so */
    st[0] = MSG_ID_STATUS;
    st[1] = id >> 8;
    st[2] = id;
    st[3] = ID_RECEIVING;
    clarion_scpu_send(s->scpu, st, sizeof(st));
    s->id_report[id] = false;
}

static bool car_id_is_external(ClarionQy8CarState *s, uint16_t id, int64_t now)
{
    for (unsigned i = 0; i < ARRAY_SIZE(car_frames); i++) {
        if (car_frames[i].id == id) {
            return now < s->ext_until[i];
        }
    }
    return false;
}

bool clarion_qy8_car_external_rx(DeviceState *dev, uint16_t id,
                                 const uint8_t *data, unsigned len)
{
    ClarionQy8CarState *s = CLARION_QY8_CAR(dev);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!s->scpu || id > 0x7ff || len > 8) {
        return false;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(car_frames); i++) {
        if (car_frames[i].id == id) {
            s->ext_until[i] = now + 3 * (int64_t)car_frames[i].period_ms *
                              SCALE_MS;
            break;
        }
    }
    if (!clarion_scpu_linked(s->scpu) ||
        clarion_scpu_pending(s->scpu) >= CAR_EXT_MAX_PENDING) {
        return false;
    }
    car_report_id_status(s, id);
    clarion_scpu_can_rx(s->scpu, id, data, len);
    return true;
}

static void car_send(ClarionQy8CarState *s, int64_t now)
{
    unsigned i, k;

    if (!clarion_scpu_linked(s->scpu)) {
        return;
    }
    /* start after the last ID served, so a slow link starves nobody */
    for (k = 0; k < ARRAY_SIZE(car_frames); k++) {
        const CarFrame *f;
        uint8_t data[8] = { 0 };

        if (clarion_scpu_pending(s->scpu) >= CAR_MAX_PENDING) {
            break;
        }
        i = (s->next + k) % ARRAY_SIZE(car_frames);
        f = &car_frames[i];
        if (!s->registered[i] || now < s->due[i] ||
            car_id_is_external(s, f->id, now)) {
            continue;
        }
        car_report_id_status(s, f->id);
        if (f->build) {
            f->build(s, s->count[i], data);
        }
        s->count[i]++;
        s->due[i] = now + f->period_ms * SCALE_MS;
        clarion_scpu_can_rx(s->scpu, f->id, data, f->len);
        s->next = (i + 1) % ARRAY_SIZE(car_frames);
    }
}

static void car_tick(void *opaque)
{
    ClarionQy8CarState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    car_step(s, (now - s->last_ns) / 1e9);
    s->last_ns = now;
    car_inputs(s);
    car_send(s, now);
    timer_mod(s->tick, now + CAR_TICK_NS);
}

/*
 * The transport answers 0x41 and 0x51 itself. The other registration and
 * transmit codes get the same shape of reply, or CAN.dll repeats them.
 */
static void car_body(void *opaque, const uint8_t *b, unsigned len)
{
    ClarionQy8CarState *s = opaque;
    uint8_t c = b[0];

    if (c == MSG_NOTICE_REG && len >= 7) {
        unsigned id = b[5] << 8 | b[6];

        if (id <= 0x7ff) {
            /* b2 '1' asks for receive monitoring */
            s->id_report[id] = b[2] == '1';
        }
        for (unsigned i = 0; i < ARRAY_SIZE(car_frames); i++) {
            if (car_frames[i].id == id) {
                s->registered[i] = true;
            }
        }
    } else if ((c & 0xf0) == 0x40 && len >= 7) {
        uint8_t r[8] = { c, b[1], b[2], b[3], b[4], 0, b[5], b[6] };

        clarion_scpu_send(s->scpu, r, sizeof(r));
    } else if ((c & 0xf0) == 0x50 && len >= 3 && !(c == 0x51 && len >= 5)) {
        uint8_t r[3] = { c, b[1], b[2] };

        clarion_scpu_send(s->scpu, r, sizeof(r));
    }
}

void clarion_qy8_car_attach(DeviceState *dev, DeviceState *scpu,
                            ClarionQy8CarInputsFn fn, void *opaque)
{
    ClarionQy8CarState *s = CLARION_QY8_CAR(dev);

    s->scpu = scpu;
    s->in_fn = fn;
    s->in_opaque = opaque;
    clarion_scpu_set_body_sink(scpu, car_body, s);
    car_inputs(s);
    s->last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_mod(s->tick, s->last_ns + CAR_TICK_NS);
}

static void car_set_ratio(ClarionQy8CarState *s)
{
    s->km_per_soc = s->soc > 0 ? s->range_km / s->soc : 1.5;
}

typedef struct CarNumber {
    const char *name;
    size_t offset;
    double min, max;
    const char *desc;
} CarNumber;

static const CarNumber car_numbers[] = {
    { "soc", offsetof(ClarionQy8CarState, soc), 0, 100,
      "state of charge in %" },
    { "range", offsetof(ClarionQy8CarState, range_km), 0, 1000,
      "estimated range in km" },
    { "speed", offsetof(ClarionQy8CarState, speed), 0, 250,
      "speed in km/h; what drive mode accelerates to" },
    { "power", offsetof(ClarionQy8CarState, power), -30, 100,
      "motor power in kW for static mode, negative is regeneration" },
    { "odo", offsetof(ClarionQy8CarState, odo), 0, 16777215,
      "odometer in km" },
};

static void car_number_get(Object *obj, Visitor *v, const char *name,
                           void *opaque, Error **errp)
{
    const CarNumber *n = opaque;
    double value = *(double *)((char *)obj + n->offset);

    visit_type_number(v, name, &value, errp);
}

static void car_number_set(Object *obj, Visitor *v, const char *name,
                           void *opaque, Error **errp)
{
    ClarionQy8CarState *s = CLARION_QY8_CAR(obj);
    const CarNumber *n = opaque;
    double value;

    if (!visit_type_number(v, name, &value, errp)) {
        return;
    }
    if (!(value >= n->min && value <= n->max)) {
        error_setg(errp, "%s must be in [%g, %g]", name, n->min, n->max);
        return;
    }
    *(double *)((char *)obj + n->offset) = value;
    car_set_ratio(s);
    car_inputs(s);
}

static bool car_ready_get(Object *obj, Error **errp)
{
    return CLARION_QY8_CAR(obj)->ready;
}

static void car_ready_set(Object *obj, bool value, Error **errp)
{
    ClarionQy8CarState *s = CLARION_QY8_CAR(obj);

    s->ready = value;
    car_inputs(s);
}

static bool car_plugged_get(Object *obj, Error **errp)
{
    return CLARION_QY8_CAR(obj)->plugged;
}

static void car_plugged_set(Object *obj, bool value, Error **errp)
{
    CLARION_QY8_CAR(obj)->plugged = value;
}

static bool car_charging_get(Object *obj, Error **errp)
{
    return CLARION_QY8_CAR(obj)->charging;
}

static void car_charging_set(Object *obj, bool value, Error **errp)
{
    ClarionQy8CarState *s = CLARION_QY8_CAR(obj);

    s->charging = value;
    car_inputs(s);
}

static char *car_gear_get(Object *obj, Error **errp)
{
    return g_strdup_printf("%c", CLARION_QY8_CAR(obj)->gear);
}

static void car_gear_set(Object *obj, const char *value, Error **errp)
{
    ClarionQy8CarState *s = CLARION_QY8_CAR(obj);
    char g = g_ascii_toupper(value[0]);

    if (!g || value[1] || !strchr("PRNDB", g)) {
        error_setg(errp, "gear must be P, R, N, D or B");
        return;
    }
    s->gear = g;
    car_inputs(s);
}

static char *car_mode_get(Object *obj, Error **errp)
{
    return g_strdup(car_mode_names[CLARION_QY8_CAR(obj)->mode]);
}

static void car_mode_set(Object *obj, const char *value, Error **errp)
{
    ClarionQy8CarState *s = CLARION_QY8_CAR(obj);

    for (unsigned i = 0; i < ARRAY_SIZE(car_mode_names); i++) {
        if (strcmp(value, car_mode_names[i])) {
            continue;
        }
        if (i == CAR_DRIVE && s->mode != CAR_DRIVE) {
            /* pull away from standstill */
            s->speed_now = 0;
            s->ready = true;
        }
        if (i == CAR_CHARGE) {
            s->plugged = s->charging = true;
        }
        s->mode = i;
        car_inputs(s);
        return;
    }
    error_setg(errp, "mode must be static, drive or charge");
}

static void car_realize(DeviceState *dev, Error **errp)
{
    ClarionQy8CarState *s = CLARION_QY8_CAR(dev);

    s->tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, car_tick, s);
}

static void car_instance_init(Object *obj)
{
    ClarionQy8CarState *s = CLARION_QY8_CAR(obj);

    s->soc = 65;
    s->range_km = 120;
    s->odo = 45000;
    s->ready = true;
    s->gear = 'P';
    car_set_ratio(s);
}

static void car_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = car_realize;
    dc->desc = "Clarion QY8 vehicle model (Nissan Leaf V-CAN)";
    /* plain object properties: they must stay writable after realize */
    for (unsigned i = 0; i < ARRAY_SIZE(car_numbers); i++) {
        object_class_property_add(klass, car_numbers[i].name, "number",
                                  car_number_get, car_number_set, NULL,
                                  (void *)&car_numbers[i]);
        object_class_property_set_description(klass, car_numbers[i].name,
                                              car_numbers[i].desc);
    }
    object_class_property_add_bool(klass, "ready", car_ready_get,
                                   car_ready_set);
    object_class_property_set_description(klass, "ready",
        "car switched on (READY); IGN follows it");
    object_class_property_add_bool(klass, "plugged", car_plugged_get,
                                   car_plugged_set);
    object_class_property_set_description(klass, "plugged",
        "charge cable connected; no frame carries it yet");
    object_class_property_add_bool(klass, "charging", car_charging_get,
                                   car_charging_set);
    object_class_property_set_description(klass, "charging",
        "charging; keeps IGN on with ready=off");
    object_class_property_add_str(klass, "gear", car_gear_get, car_gear_set);
    object_class_property_set_description(klass, "gear",
        "P, R, N, D or B; R also sets the reverse input");
    object_class_property_add_str(klass, "mode", car_mode_get, car_mode_set);
    object_class_property_set_description(klass, "mode",
        "static, drive (odometer up, charge and range down) or charge");
}

static const TypeInfo car_types[] = {
    {
        .name = TYPE_CLARION_QY8_CAR,
        .parent = TYPE_DEVICE,
        .instance_size = sizeof(ClarionQy8CarState),
        .instance_init = car_instance_init,
        .class_init = car_class_init,
    },
};

DEFINE_TYPES(car_types)
