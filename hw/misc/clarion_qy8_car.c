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
 * The VCM's charge and climate timers are modelled after what Vehicle.exe
 * on the G214 (ELNI) builds expects: the head unit asks with 0x5fb (and
 * sends its clock in 0x5fc), both as cyclic frames the sub CPU repeats, and
 * the VCM answers each request with 0x5f9 for the timer asked about.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/log.h"
#include "qemu/timer.h"
#include "system/rtc.h"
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

#define VCM_TIMERS      4       /* 1, 2: charge; 3, 4: climate */
#define VCM_HOUR_UNSET  0x1f
#define VCM_MIN_UNSET   7       /* minutes are sent in 10 minute steps */

typedef struct VcmTimer {
    uint8_t start_h, start_m10, end_h, end_m10;
    uint8_t days[7];            /* 2 bits each, Vehicle.exe order */
    bool on;                    /* 0x5fb b2 bit 1, 0x5f9 b7 bit 3 */
    bool flag;                  /* 0x5fb b2 bit 0, 0x5f9 b3 bit 7 */
} VcmTimer;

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

    VcmTimer timer[VCM_TIMERS];     /* committed in the VCM */
    VcmTimer edit[VCM_TIMERS];      /* being written by the head unit */
    bool editing[VCM_TIMERS];
    uint8_t req_no;                 /* timer of the last 0x5fb, 0 when idle */
    uint8_t last_5f9[8];            /* last answer logged */
    uint8_t req_code;               /* request code of the last 0x5fb */
    uint8_t last_5fb[8];
    uint8_t last_5fc[8];
    bool clock_valid;               /* true after a valid 0x5fc */
    int64_t clock_base_sec;         /* seconds since Sunday 00:00:00 */
    int64_t clock_base_ns;          /* virtual clock at clock_base_sec */
    unsigned next_timer;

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

/*
 * VCM status in 0x5f9 b2 bits 4..2 for the request code in 0x5fb b2 bits
 * 4..2. Vehicle.exe takes a read (0) as answered at status 0, the two
 * write steps (1, 2) at status 2 and the commit (4) at status 4.
 */
static unsigned vcm_status(uint8_t code)
{
    switch (code) {
    case 1:
    case 2:
        return 2;
    case 4:
        return 4;
    default:
        return 0;
    }
}

static void vcm_clock(ClarionQy8CarState *s, unsigned *h, unsigned *m,
                      unsigned *wday)
{
    struct tm tm;

    if (s->clock_valid) {
        int64_t elapsed = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                           s->clock_base_ns) / NANOSECONDS_PER_SECOND;
        int64_t total = (s->clock_base_sec + elapsed) % (7 * 86400);

        if (total < 0) {
            total += 7 * 86400;
        }
        *wday = total / 86400 + 1;      /* 0 none, Sunday is 1 in 0x5f9 */
        total %= 86400;
        *h = total / 3600;
        *m = (total % 3600) / 60;
        return;
    }

    qemu_get_timedate(&tm, 0);
    *h = tm.tm_hour;
    *m = tm.tm_min;
    *wday = tm.tm_wday + 1;             /* 0 none, Sunday is 1 in 0x5f9 */
}

/*
 * 0x5f9, one timer per frame. Layout of Vehicle.exe's decoder:
 * b0 start hour <<3 | start min/10, b1 timer <<5 | end hour,
 * b2 end min/10 <<5 | status <<2 | day0, b3 flag <<7 | day1 <<5,
 * b4 day3 <<6 | clock minute, b5 clock hour <<3 | weekday,
 * b6 option <<5 | day4 <<2, b7 day5 <<6 | day6 <<4 | on <<3 | day2.
 */
static void car_5f9(ClarionQy8CarState *s, unsigned n, uint8_t *d)
{
    unsigned no, status = 0, h, m, wday;
    const VcmTimer *t;

    if (s->req_no) {
        no = s->req_no;
        status = vcm_status(s->req_code);
    } else {
        no = s->next_timer % VCM_TIMERS + 1;
        s->next_timer++;
    }
    t = s->editing[no - 1] ? &s->edit[no - 1] : &s->timer[no - 1];
    vcm_clock(s, &h, &m, &wday);

    d[0] = t->start_h << 3 | (t->start_m10 & 7);
    d[1] = no << 5 | (t->end_h & 0x1f);
    d[2] = t->end_m10 << 5 | status << 2 | (t->days[0] & 3);
    d[3] = t->flag << 7 | (t->days[1] & 3) << 5;
    d[4] = (t->days[3] & 3) << 6 | m;
    d[5] = h << 3 | wday;
    d[6] = (t->days[4] & 3) << 2;
    d[7] = (t->days[5] & 3) << 6 | (t->days[6] & 3) << 4 | t->on << 3 |
           (t->days[2] & 3);
    if (s->req_no && memcmp(s->last_5f9, d, 8)) {
        memcpy(s->last_5f9, d, 8);
        qemu_log_mask(LOG_GUEST_ERROR, "clarion-qy8-car: 0x5f9 answer "
                      "%02x %02x %02x %02x %02x %02x %02x %02x (timer %u, "
                      "status %u)\n", d[0], d[1], d[2], d[3], d[4], d[5],
                      d[6], d[7], no, status);
    }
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
    { 0x5f9, 500, 8, car_5f9 },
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
 * A real VCM answers a request within one 0x5f9 period. The cyclic frames
 * share the link round robin and can keep 0x5f9 waiting for over a second,
 * which the ZE1 build (requests through VSM, 2 s answer timeout) does not
 * survive, so the answer goes straight to the link queue.
 */
static void vcm_answer_now(ClarionQy8CarState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (unsigned i = 0; i < ARRAY_SIZE(car_frames); i++) {
        const CarFrame *f = &car_frames[i];
        uint8_t data[8] = { 0 };

        if (f->id != 0x5f9) {
            continue;
        }
        if (!clarion_scpu_linked(s->scpu) || !s->registered[i] ||
            car_id_is_external(s, f->id, now)) {
            continue;
        }
        if (s->id_report[f->id]) {
            s->due[i] = 0;          /* first send goes the normal way */
            continue;
        }
        car_report_id_status(s, f->id);
        f->build(s, s->count[i]++, data);
        s->due[i] = now + f->period_ms * SCALE_MS;
        clarion_scpu_can_rx(s->scpu, f->id, data, f->len);
    }
}

/*
 * 0x5fb, the head unit's timer request. Layout of Vehicle.exe's encoder:
 * b0 start hour <<3 | start min/10, b1 timer <<5 | end hour,
 * b2 end min/10 <<5 | request code <<2 | on <<1 | flag,
 * b3 day0..day3, b4 day4..day6 (2 bits each, high bits first).
 * The idle request ff 1f e0 .. names no timer. Hour 31 and minute 7 mean
 * unset and are copied as-is.
 */
static void vcm_5fb(ClarionQy8CarState *s, const uint8_t *d, unsigned len)
{
    unsigned no, code;
    VcmTimer *t;

    if (len < 6 || !memcmp(s->last_5fb, d, 6)) {
        return;
    }
    memcpy(s->last_5fb, d, 6);
    qemu_log_mask(LOG_GUEST_ERROR, "clarion-qy8-car: 0x5fb %02x %02x %02x "
                  "%02x %02x %02x\n", d[0], d[1], d[2], d[3], d[4], d[5]);

    no = d[1] >> 5;
    code = d[2] >> 2 & 7;
    if (no < 1 || no > VCM_TIMERS) {
        s->req_no = 0;
        s->req_code = 0;
        return;
    }
    t = &s->edit[no - 1];
    switch (code) {
    case 1:
    case 2:
        if (!s->editing[no - 1]) {
            *t = s->timer[no - 1];
            s->editing[no - 1] = true;
        }
        t->start_h = d[0] >> 3;
        t->start_m10 = d[0] & 7;
        t->end_h = d[1] & 0x1f;
        t->end_m10 = d[2] >> 5;
        t->on = d[2] >> 1 & 1;
        t->flag = d[2] & 1;
        for (unsigned i = 0; i < 7; i++) {
            t->days[i] = d[3 + i / 4] >> (6 - 2 * (i % 4)) & 3;
        }
        break;
    case 4:
        /* commit */
        if (s->editing[no - 1]) {
            s->timer[no - 1] = *t;
            s->editing[no - 1] = false;
        }
        break;
    case 3:
        /* cancel */
        s->editing[no - 1] = false;
        break;
    default:
        break;
    }
    s->req_no = no;
    s->req_code = code;
    vcm_answer_now(s);
}

/*
 * 0x5fc carries the head unit's clock: b0 hour <<3 | weekday (Sunday 1),
 * b1 second <<2, b1..b2 minute (6 bits from b1 bit 1). The VCM clock
 * follows it and advances on QEMU_CLOCK_VIRTUAL; hour 31, minute 63 or
 * weekday 0 are invalid and ignored. Only a new hour, minute or weekday
 * is logged.
 */
static void vcm_5fc(ClarionQy8CarState *s, const uint8_t *d, unsigned len)
{
    unsigned h, m, sec, d_day;
    bool changed;

    if (len < 7) {
        return;
    }
    h = d[0] >> 3;
    d_day = d[0] & 7;
    sec = d[1] >> 2;
    m = (d[1] & 3) << 4 | d[2] >> 4;
    changed = (s->last_5fc[0] >> 3) != h ||
              (s->last_5fc[0] & 7) != d_day ||
              ((s->last_5fc[1] & 3) << 4 | s->last_5fc[2] >> 4) != m;
    if (changed) {
        memcpy(s->last_5fc, d, 7);
        qemu_log_mask(LOG_GUEST_ERROR, "clarion-qy8-car: 0x5fc %02x %02x %02x "
                      "%02x %02x %02x %02x\n", d[0], d[1], d[2], d[3], d[4],
                      d[5], d[6]);
    }
    if (h > 23 || m > 59 || sec > 59 || d_day == 0) {
        return;
    }
    s->clock_base_sec = (int64_t)(d_day - 1) * 86400 +
                        (int64_t)h * 3600 + (int64_t)m * 60 + sec;
    s->clock_base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->clock_valid = true;
}

static void vcm_can_tx(ClarionQy8CarState *s, unsigned id, const uint8_t *d,
                       unsigned len)
{
    if (id == 0x5fb) {
        vcm_5fb(s, d, len);
    } else if (id == 0x5fc) {
        vcm_5fc(s, d, len);
    }
}

/*
 * Frames the head unit sends: 51 (once), 54 (start cyclic: four header
 * bytes, the record count, then 14-byte records id_hi id_lo len data[8]
 * and three cycle bytes) and 55 (new cyclic data: one byte, then 10-byte
 * records id_hi id_lo data[8]). Layouts of CAN.dll's builders.
 */
static void car_guest_tx(ClarionQy8CarState *s, const uint8_t *b,
                         unsigned len)
{
    unsigned i;

    switch (b[0]) {
    case 0x51:
        if (len >= 5) {
            vcm_can_tx(s, b[3] << 8 | b[4], b + 5, MIN(len - 5, 8u));
        }
        break;
    case 0x54:
        for (i = 5; len >= 5 && i + 14 <= len && i < 5 + b[4] * 14u;
             i += 14) {
            vcm_can_tx(s, b[i] << 8 | b[i + 1], b + i + 3,
                       MIN(b[i + 2], 8));
        }
        break;
    case 0x55:
        for (i = 2; i + 10 <= len; i += 10) {
            vcm_can_tx(s, b[i] << 8 | b[i + 1], b + i + 2, 8);
        }
        break;
    default:
        break;
    }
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
    car_guest_tx(s, b, len);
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

static void vcm_timer_index(const char *name, unsigned *i)
{
    *i = name[strlen(name) - 1] - '1';
}

static void vcm_format_side(char buf[6], uint8_t h, uint8_t m10)
{
    if (h == VCM_HOUR_UNSET || m10 == VCM_MIN_UNSET) {
        strcpy(buf, "--:--");
    } else {
        snprintf(buf, 6, "%02u:%02u", h, m10 * 10);
    }
}

static bool vcm_parse_side(const char **pp, uint8_t *h, uint8_t *m10,
                           bool *is_set, const char *name, Error **errp)
{
    const char *p = *pp;
    unsigned hh, mm;
    int pos = 0;

    if (g_str_has_prefix(p, "--:--")) {
        *h = VCM_HOUR_UNSET;
        *m10 = VCM_MIN_UNSET;
        *is_set = false;
        *pp = p + 5;
        return true;
    }
    if (sscanf(p, "%2u:%2u%n", &hh, &mm, &pos) != 2 || pos != 5 ||
        hh > 23 || mm > 59) {
        error_setg(errp,
                   "%s must be HH:MM-HH:MM [on|off] [days=DDDDDDD] "
                   "(--:-- for an unset side) or unset [days=DDDDDDD]", name);
        return false;
    }
    if (mm % 10 != 0) {
        error_setg(errp, "%s minutes must be multiples of 10", name);
        return false;
    }
    *h = hh;
    *m10 = mm / 10;
    *is_set = true;
    *pp = p + 5;
    return true;
}

static void car_timer_get_v(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    ClarionQy8CarState *s = CLARION_QY8_CAR(obj);
    const VcmTimer *t;
    g_autofree char *str = NULL;
    char start[6], end[6], days[8];
    const char *editing;
    unsigned i;

    vcm_timer_index(name, &i);
    t = &s->timer[i];
    editing = s->editing[i] ? " (being edited)" : "";
    for (unsigned k = 0; k < 7; k++) {
        days[k] = '0' + (t->days[k] & 3);
    }
    days[7] = 0;
    if (t->start_h == VCM_HOUR_UNSET && t->end_h == VCM_HOUR_UNSET) {
        str = g_strdup_printf("unset days=%s%s", days, editing);
    } else {
        vcm_format_side(start, t->start_h, t->start_m10);
        vcm_format_side(end, t->end_h, t->end_m10);
        str = g_strdup_printf("%s-%s %s days=%s%s", start, end,
                              t->on ? "on" : "off", days, editing);
    }
    visit_type_str(v, name, &str, errp);
}

static bool vcm_parse_days(const char **pp, uint8_t days[7])
{
    const char *p = *pp;

    if (!g_str_has_prefix(p, "days=")) {
        return false;
    }
    p += 5;
    for (unsigned k = 0; k < 7; k++) {
        if (p[k] < '0' || p[k] > '3') {
            return false;
        }
        days[k] = p[k] - '0';
    }
    *pp = p + 7;
    return true;
}

static void car_timer_set_v(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    ClarionQy8CarState *s = CLARION_QY8_CAR(obj);
    g_autofree char *str = NULL;
    uint8_t sh, sm10, eh, em10;
    bool start_set, end_set, on = true, has_days = false;
    uint8_t days[7] = { 0 };
    const char *p;
    unsigned i;
    VcmTimer *t;

    if (!visit_type_str(v, name, &str, errp)) {
        return;
    }
    vcm_timer_index(name, &i);
    t = &s->timer[i];
    if (g_str_has_prefix(str, "unset")) {
        p = str + 5;
        if (g_str_has_prefix(p, " days=")) {
            p++;
            if (!vcm_parse_days(&p, days)) {
                error_setg(errp, "%s: invalid days= value", name);
                return;
            }
            has_days = true;
        }
        if (g_str_has_prefix(p, " (being edited)")) {
            p += 15;
        }
        if (*p != '\0') {
            error_setg(errp, "%s: unexpected trailing text '%s'", name, p);
            return;
        }
        t->start_h = t->end_h = VCM_HOUR_UNSET;
        t->start_m10 = t->end_m10 = VCM_MIN_UNSET;
        t->on = false;
        if (has_days) {
            memcpy(t->days, days, sizeof(days));
        }
        s->editing[i] = false;
        return;
    }
    p = str;
    if (!vcm_parse_side(&p, &sh, &sm10, &start_set, name, errp)) {
        return;
    }
    if (*p != '-') {
        error_setg(errp,
                   "%s must be HH:MM-HH:MM [on|off] [days=DDDDDDD] "
                   "(--:-- for an unset side) or unset [days=DDDDDDD]", name);
        return;
    }
    p++;
    if (!vcm_parse_side(&p, &eh, &em10, &end_set, name, errp)) {
        return;
    }
    if (!start_set && !end_set) {
        error_setg(errp, "%s: use 'unset' when neither time is set", name);
        return;
    }
    if (g_str_has_prefix(p, " on") && (p[3] == '\0' || p[3] == ' ')) {
        on = true;
        p += 3;
    } else if (g_str_has_prefix(p, " off") && (p[4] == '\0' || p[4] == ' ')) {
        on = false;
        p += 4;
    }
    if (g_str_has_prefix(p, " days=")) {
        p++;
        if (!vcm_parse_days(&p, days)) {
            error_setg(errp, "%s: invalid days= value", name);
            return;
        }
        has_days = true;
    }
    if (g_str_has_prefix(p, " (being edited)")) {
        p += 15;
    }
    if (*p != '\0') {
        error_setg(errp, "%s: unexpected trailing text '%s'", name, p);
        return;
    }
    t->start_h = sh;
    t->start_m10 = sm10;
    t->end_h = eh;
    t->end_m10 = em10;
    t->on = on;
    if (has_days) {
        memcpy(t->days, days, sizeof(days));
    }
    s->editing[i] = false;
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
    for (unsigned i = 0; i < VCM_TIMERS; i++) {
        VcmTimer *t = &s->timer[i];

        t->start_h = t->end_h = VCM_HOUR_UNSET;
        t->start_m10 = t->end_m10 = VCM_MIN_UNSET;
    }
    /* idle requests, so the first real one is seen as a change */
    memcpy(s->last_5fb, (uint8_t[]){ 0xff, 0x1f, 0xe0, 0, 0, 0 }, 6);
    memset(s->last_5fc, 0xff, sizeof(s->last_5fc));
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
    for (unsigned i = 1; i <= VCM_TIMERS; i++) {
        g_autofree char *name = g_strdup_printf("timer%u", i);

        object_class_property_add(klass, name, "str", car_timer_get_v,
                                  car_timer_set_v, NULL, NULL);
        object_class_property_set_description(klass, name, i <= 2 ?
            "VCM charge timer: HH:MM-HH:MM [on|off] [days=DDDDDDD] "
            "(--:-- for unset side) or unset [days=DDDDDDD]" :
            "VCM climate timer: HH:MM-HH:MM [on|off] [days=DDDDDDD] "
            "(--:-- for unset side) or unset [days=DDDDDDD]");
    }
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
