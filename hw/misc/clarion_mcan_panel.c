/*
 * Clarion MCAN switch panel, shared by the QY7 and QY8 machines.
 *
 * The bezel keys without a display-micom code (MAP/VOICE, MENU, STATUS,
 * ZERO EMISSION, POWER on the 470-2754-05 panel) reach the head unit as
 * MCAN frames. The sequence is the one first modelled in clarion_qy7.c from
 * read-only QY7 captures: on the first key the panel starts its F frame,
 * then sends E0 and a type-2 setup frame; each key is a press/release pair
 * `04 <seq> 40 0d <code|80>`, `04 <seq> 40 0d <code>`, and POWER is the
 * AUDIO_ONOFF function `04 <seq> 20 0d 00`. The three-bit message number
 * advances so both frames of a pair pass the session duplicate filter.
 *
 * The QY8 units poll the panel: the head unit sends `f0 23 0a 01 ff ff ff
 * ff` every 500 ms (0x601 on G214, 0x603 on G218) and the panel answers
 * `f0 23 0a 02 00 00 00 00` on 0x681 / 0x683. Once the first key started
 * the panel, each poll is answered instead of a free-running F frame.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/misc/clarion_mcan_panel.h"

#define MCAN_CODE_AUDIO_ONOFF 0xf0
#define MCAN_FUNC_AUDIO_ONOFF 0x20

const ClarionMcanPanelProfile clarion_mcan_panel_qy7 = {
    .name = "clarion-qy7",
    .panel_id = 0x681,
    .heartbeat = { 0xf0, 0x00, 0x00, 0x01 },
    .refresh = true,
};

const ClarionMcanPanelProfile clarion_mcan_panel_qy8_g214 = {
    .name = "clarion-qy8",
    .hu_id = 0x601,
    .panel_id = 0x681,
    .heartbeat = { 0xf0, 0x23, 0x0a, 0x02, 0x00, 0x00, 0x00, 0x00 },
    .poll = { 0xf0, 0x23, 0x0a, 0x01 },
};

const ClarionMcanPanelProfile clarion_mcan_panel_qy8_g218 = {
    .name = "clarion-qy8",
    .hu_id = 0x603,
    .panel_id = 0x683,
    .heartbeat = { 0xf0, 0x23, 0x0a, 0x02, 0x00, 0x00, 0x00, 0x00 },
    .poll = { 0xf0, 0x23, 0x0a, 0x01 },
};

struct ClarionMcanPanel {
    const ClarionMcanPanelProfile *p;
    ClarionMcanInject inject;
    void *opaque;
    QEMUTimer *refresh;
    QEMUTimer *key_timer;
    QEMUTimer *poll_timer;
    bool started;
    uint8_t sequence;
    uint8_t key_code;
    unsigned key_stage;
};

static void mcan_send(ClarionMcanPanel *m, const uint8_t *data)
{
    m->inject(m->opaque, m->p->panel_id, data, 8);
}

static void mcan_arm(QEMUTimer *t, int64_t ms)
{
    timer_mod(t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ms * SCALE_MS);
}

static void mcan_refresh(void *opaque)
{
    ClarionMcanPanel *m = opaque;

    if (!m->started) {
        return;
    }
    mcan_send(m, m->p->heartbeat);
    mcan_arm(m->refresh, 140);
}

static uint8_t mcan_next_sequence(ClarionMcanPanel *m)
{
    m->sequence = (m->sequence + 0x10) & 0x70;
    if (!m->sequence) {
        m->sequence = 0x10;
    }
    return m->sequence;
}

static void mcan_key_timer(void *opaque)
{
    ClarionMcanPanel *m = opaque;
    static const uint8_t ack[8] = { 0xe0 };
    static const uint8_t state[8] = { 0x03, 0x40, 0x00, 0x2c };
    uint8_t frame[8] = { 0x04, 0, 0x40, 0x0d };

    if (m->key_stage == 3) {
        mcan_send(m, ack);
        m->key_stage = 4;
        mcan_arm(m->key_timer, 20);
        return;
    }
    if (m->key_stage == 4) {
        mcan_send(m, state);
        m->key_stage = 1;
        mcan_arm(m->key_timer, 1600);
        return;
    }
    if (m->key_stage == 1) {
        frame[1] = mcan_next_sequence(m);
        if (m->key_code == MCAN_CODE_AUDIO_ONOFF) {
            frame[2] = MCAN_FUNC_AUDIO_ONOFF;
            frame[4] = 0x00;
            mcan_send(m, frame);
            m->key_stage = 0;
            qemu_log_mask(LOG_GUEST_ERROR,
                          "%s: MCAN audio on/off key code=%02x\n",
                          m->p->name, m->key_code);
            return;
        }
        frame[4] = m->key_code | 0x80;
        mcan_send(m, frame);
        m->key_stage = 2;
        mcan_arm(m->key_timer, 150);
        return;
    }
    if (m->key_stage == 2) {
        frame[1] = mcan_next_sequence(m);
        frame[4] = m->key_code;
        mcan_send(m, frame);
        m->key_stage = 0;
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: MCAN panel key pair code=%02x\n",
                      m->p->name, m->key_code);
    }
}

void clarion_mcan_panel_key(void *panel, uint8_t code, bool down)
{
    ClarionMcanPanel *m = panel;
    int64_t delay_ms;

    if (!down) {
        return;
    }
    if (m->key_stage) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: MCAN panel key busy; ignored code=%02x\n",
                      m->p->name, code);
        return;
    }
    if (!m->started) {
        m->started = true;
        m->sequence = 0x40;
        mcan_send(m, m->p->heartbeat);
        if (m->p->refresh) {
            mcan_arm(m->refresh, 140);
        }
        delay_ms = 40;
        m->key_stage = 3;
    } else {
        delay_ms = 200;
        m->key_stage = 1;
    }
    m->key_code = code;
    mcan_arm(m->key_timer, delay_ms);
}

static void mcan_poll_reply(void *opaque)
{
    ClarionMcanPanel *m = opaque;

    if (!m->started) {
        return;
    }
    mcan_send(m, m->p->heartbeat);
}

void clarion_mcan_panel_hu_frame(ClarionMcanPanel *m, uint16_t id,
                                 const uint8_t *data, unsigned len)
{
    if (!m->p->hu_id || id != m->p->hu_id) {
        return;
    }
    if (len >= 4 && !memcmp(data, m->p->poll, 4)) {
        if (m->started) {
            mcan_arm(m->poll_timer, 2);
        }
        return;
    }
    /* anything else the head unit says to the panel, for working it out */
    qemu_log_mask(LOG_GUEST_ERROR, "%s: MCAN head unit -> panel %03x:"
                  " %02x %02x %02x %02x %02x %02x %02x %02x\n", m->p->name, id,
                  len > 0 ? data[0] : 0, len > 1 ? data[1] : 0,
                  len > 2 ? data[2] : 0, len > 3 ? data[3] : 0,
                  len > 4 ? data[4] : 0, len > 5 ? data[5] : 0,
                  len > 6 ? data[6] : 0, len > 7 ? data[7] : 0);
}

ClarionMcanPanel *clarion_mcan_panel_new(const ClarionMcanPanelProfile *p,
                                         ClarionMcanInject fn, void *opaque)
{
    ClarionMcanPanel *m = g_new0(ClarionMcanPanel, 1);

    m->p = p;
    m->inject = fn;
    m->opaque = opaque;
    m->refresh = timer_new_ns(QEMU_CLOCK_VIRTUAL, mcan_refresh, m);
    m->key_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mcan_key_timer, m);
    m->poll_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mcan_poll_reply, m);
    return m;
}
