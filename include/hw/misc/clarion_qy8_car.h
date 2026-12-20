/*
 * Clarion QY8 vehicle model: the Leaf's V-CAN frames behind the sub CPU.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_CLARION_QY8_CAR_H
#define HW_MISC_CLARION_QY8_CAR_H

#include "hw/core/qdev.h"
#include "qom/object.h"

#define TYPE_CLARION_QY8_CAR "clarion-qy8-car"
OBJECT_DECLARE_SIMPLE_TYPE(ClarionQy8CarState, CLARION_QY8_CAR)

/* Board inputs that follow the car: IGN, reverse and the wheel speed. */
typedef void (*ClarionQy8CarInputsFn)(void *opaque, bool ignition,
                                      bool reverse, unsigned speed_kmh);

/*
 * Start the car on @scpu (clarion-scpu with wait-ack). The current inputs
 * are passed to @fn at once and again whenever they change.
 */
void clarion_qy8_car_attach(DeviceState *car, DeviceState *scpu,
                            ClarionQy8CarInputsFn fn, void *opaque);

/*
 * Forward an externally injected standard-ID frame to the attached sub CPU.
 * Drops the frame when the link is not up or its queue is full. While frames
 * for a model ID keep arriving, the model suppresses its own copy until three
 * of that ID's own periods elapse without external traffic. If the ID was
 * registered with monitoring, sends status 0x64 <id> '3' once first.
 */
bool clarion_qy8_car_external_rx(DeviceState *car, uint16_t id,
                                 const uint8_t *data, unsigned len);

#endif
