/*
 * Renesas CAN controller (R-Car Gen1 / R8A7778) model for the Clarion QY8 board.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_NET_RENESAS_CAN_H
#define HW_NET_RENESAS_CAN_H

#include "hw/core/qdev.h"

#define TYPE_RENESAS_CAN "renesas-can"

/*
 * Block window. The highest address accessed by `CAN.dll` is +0x858; in the
 * Linux map (`struct rcar_can_regs`), the last register is MBSMR at +0x863.
 * Use one aligned page.
 */
#define RENESAS_CAN_SIZE 0x1000

/*
 * Called when an injected standard-ID frame (can-rx, can-replay, rx-seq) does
 * not match any receive mailbox. TCU auto-reply frames are never passed here.
 */
typedef void (*RenesasCanRxFallbackFn)(void *opaque, uint16_t id,
                                       const uint8_t *data, unsigned len);

void renesas_can_set_rx_fallback(DeviceState *dev, RenesasCanRxFallbackFn fn,
                                 void *opaque);

/* Called for every frame the guest transmits. */
typedef void (*RenesasCanTxFn)(void *opaque, uint32_t id, const uint8_t *data,
                               unsigned dlc);

void renesas_can_set_tx_listener(DeviceState *dev, RenesasCanTxFn fn,
                                 void *opaque);
/* Deliver a standard-ID frame to the guest's matching receive mailbox. */
void renesas_can_inject_frame(DeviceState *dev, uint32_t id,
                              const uint8_t *data, unsigned dlc);

#endif
