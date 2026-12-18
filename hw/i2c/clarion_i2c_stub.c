/*
 * Generic I2C register-file slave for chips on the Clarion QY8 board that
 * the guest only needs to see answer: it ACKs everything and returns what
 * was written, or a default byte.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "hw/i2c/i2c.h"
#include "hw/i2c/clarion_i2c_stub.h"
#include "qemu/module.h"
#include "trace.h"

struct ClarionI2CStub {
    I2CSlave parent_obj;
    uint8_t regs[256];
    bool written[256];
    uint8_t ptr;
    bool have_ptr;
    uint8_t default_byte;
};

static int clarion_i2c_stub_event(I2CSlave *slave, enum i2c_event event)
{
    ClarionI2CStub *s = CLARION_I2C_STUB(slave);

    /* A read after a write keeps the pointer; a new write resets it. */
    if (event == I2C_START_SEND) {
        s->have_ptr = false;
    }
    trace_clarion_i2c_stub_event(slave->address, event);
    return 0;
}

static int clarion_i2c_stub_send(I2CSlave *slave, uint8_t data)
{
    ClarionI2CStub *s = CLARION_I2C_STUB(slave);

    trace_clarion_i2c_stub_send(slave->address, data);
    if (!s->have_ptr) {
        s->ptr = data;
        s->have_ptr = true;
    } else {
        s->regs[s->ptr] = data;
        s->written[s->ptr] = true;
        s->ptr++;
    }
    return 0;
}

static uint8_t clarion_i2c_stub_recv(I2CSlave *slave)
{
    ClarionI2CStub *s = CLARION_I2C_STUB(slave);
    uint8_t v = s->written[s->ptr] ? s->regs[s->ptr] : s->default_byte;

    s->ptr++;
    trace_clarion_i2c_stub_recv(slave->address, v);
    return v;
}

static const Property clarion_i2c_stub_props[] = {
    DEFINE_PROP_UINT8("default", ClarionI2CStub, default_byte, 0x00),
};

static void clarion_i2c_stub_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    sc->event = clarion_i2c_stub_event;
    sc->send = clarion_i2c_stub_send;
    sc->recv = clarion_i2c_stub_recv;
    device_class_set_props(dc, clarion_i2c_stub_props);
}

static const TypeInfo clarion_i2c_stub_info = {
    .name = TYPE_CLARION_I2C_STUB,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(ClarionI2CStub),
    .class_init = clarion_i2c_stub_class_init,
};

static void clarion_i2c_stub_register_types(void)
{
    type_register_static(&clarion_i2c_stub_info);
}

type_init(clarion_i2c_stub_register_types)
