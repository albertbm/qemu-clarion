/*
 * Clarion QY7 (QY7221NL) interrupt controller at 0xFF804000.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_INTC_CLARION_QY7_INT2_H
#define HW_INTC_CLARION_QY7_INT2_H

#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "system/memory.h"

typedef struct ClarionQy7Int2 ClarionQy7Int2;

/*
 * Create the controller at @base and make it the interrupt source of @cpu
 * (CPUSH4State.intc_handle).  The timer group has three request lines
 * (TMU channels 0..2); fetch them with clarion_qy7_int2_timer_irq().
 */
ClarionQy7Int2 *clarion_qy7_int2_init(MemoryRegion *sysmem, hwaddr base,
                                      CPUState *cpu, void **intc_handle);

qemu_irq clarion_qy7_int2_timer_irq(ClarionQy7Int2 *s, int channel);

qemu_irq clarion_qy7_int2_hpb_irq(ClarionQy7Int2 *s);
qemu_irq clarion_qy7_int2_hpb_channel_irq(ClarionQy7Int2 *s, int channel);
qemu_irq clarion_qy7_int2_scif_irq(ClarionQy7Int2 *s, int channel);

qemu_irq clarion_qy7_int2_g2d_irq(ClarionQy7Int2 *s);
qemu_irq clarion_qy7_int2_du_irq(ClarionQy7Int2 *s);

qemu_irq clarion_qy7_int2_sdhi_irq(ClarionQy7Int2 *s, int unit);

/* Sub-CPU link UART (group bit 18, SYSINTR 26). */
qemu_irq clarion_qy7_int2_uart_irq(ClarionQy7Int2 *s);

/* RCAN input: INTEVT 0x880, priority-table slot 52, INT2 group bit 17. */
qemu_irq clarion_qy7_int2_rcan_irq(ClarionQy7Int2 *s);

/* OHCI raw interrupt input: INTEVT 0x580, INT2 group bit 8. */
qemu_irq clarion_qy7_int2_ohci_irq(ClarionQy7Int2 *s);
qemu_irq clarion_qy7_int2_extirq(ClarionQy7Int2 *s);
qemu_irq clarion_qy7_int2_bit22_irq(ClarionQy7Int2 *s);

#endif
