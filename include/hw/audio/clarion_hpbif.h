/*
 * Renesas R8A7778 HPBIF3 playback sink for the Clarion QY8XXX board.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_AUDIO_CLARION_HPBIF_H
#define HW_AUDIO_CLARION_HPBIF_H

#define TYPE_CLARION_HPBIF "clarion-hpbif"

/* HPBIF3 data port: 0xffda0000 + 3 * 0x1000 (setup-r8a7778.c, HPBDMA_HPBIF) */
#define CLARION_HPBIF3_BASE         0xFFDA3000
/* SRC3 IFSVR: SCU 0xffd90000 + 0x220 + 3 * 0x40 (rcar/gen.c, gen1 table) */
#define CLARION_HPBIF3_SRC_IFSVR    0xFFD902E0

#endif
