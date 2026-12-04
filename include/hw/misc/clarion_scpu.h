/*
 * Clarion QY7221NL sub-CPU ("SCPU") transport on the CAN.dll UART link.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_CLARION_SCPU_H
#define HW_MISC_CLARION_SCPU_H

#include "hw/core/qdev.h"
#include "qom/object.h"

#define TYPE_CLARION_SCPU "clarion-scpu"
OBJECT_DECLARE_SIMPLE_TYPE(ClarionScpuState, CLARION_SCPU)

/*
 * Serial port the sub-CPU talks through. The sink takes bytes for the
 * guest's receiver and returns how many fitted; the rest is offered again.
 */
typedef int (*ClarionScpuTxFn)(void *opaque, const uint8_t *buf, int len);

void clarion_scpu_set_tx(DeviceState *scpu, ClarionScpuTxFn fn, void *opaque);

/*
 * With the "wait-ack" property a frame is held back until the guest has
 * answered the one before (DLE ACK or NAK), or 200 ms have passed. Off by
 * default: frames then follow each other after a fixed gap.
 */

/* True once the guest has acknowledged the version block of its last hello. */
bool clarion_scpu_linked(DeviceState *scpu);

/* Frames queued or on their way out. */
unsigned clarion_scpu_pending(DeviceState *scpu);

/*
 * Who answers a de-framed, checksum-verified body from the guest. Called
 * with the body bytes (command code first) and its length; may call
 * clarion_scpu_send() to queue a reply frame. NULL: unsupported bodies get
 * only the transport-level DLE ACK.
 */
typedef void (*ClarionScpuBodyFn)(void *opaque, const uint8_t *body,
                                  unsigned len);

void clarion_scpu_set_body_sink(DeviceState *scpu, ClarionScpuBodyFn fn,
                                void *opaque);

/*
 * CAN traffic the sub-CPU carries on behalf of CAN.dll.  A frame the guest
 * asks to transmit (message 0x51) is passed to the bus sink after the
 * controller has acknowledged it; a frame a bus node wants the guest to
 * receive is injected with clarion_scpu_can_rx() (message 0x65).
 */
typedef void (*ClarionScpuCanTxFn)(void *opaque, uint16_t id,
                                   const uint8_t *data, unsigned len);

void clarion_scpu_set_can_sink(DeviceState *scpu, ClarionScpuCanTxFn fn,
                               void *opaque);

/*
 * Deliver one received CAN frame to the guest.  Data bytes 1..5 are masked
 * in the trace log (they may carry vehicle-specific values).
 */
void clarion_scpu_can_rx(DeviceState *scpu, uint16_t id, const uint8_t *data,
                         unsigned len);

/* Queue a framed reply (DLE STX .. DLE ETX BCC) built from a raw body. */
void clarion_scpu_send(DeviceState *scpu, const uint8_t *data, unsigned len);

/* One byte the guest wrote to the UART transmit register. */
void clarion_scpu_rx_byte(DeviceState *scpu, uint8_t byte);

#endif
