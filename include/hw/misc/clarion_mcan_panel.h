/*
 * Clarion MCAN switch panel: the bezel keys that reach the head unit as
 * MCAN frames (MAP/VOICE, MENU, STATUS, ZERO EMISSION, POWER), shared by
 * the QY7 and QY8 machines.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_CLARION_MCAN_PANEL_H
#define HW_MISC_CLARION_MCAN_PANEL_H

/* Put one frame from the panel on the head unit's MCAN receive side. */
typedef void (*ClarionMcanInject)(void *opaque, uint16_t id,
                                  const uint8_t *data, unsigned len);

typedef struct ClarionMcanPanelProfile {
    const char *name;           /* log prefix */
    uint16_t hu_id;             /* head unit -> panel; 0: not watched */
    uint16_t panel_id;          /* panel -> head unit */
    uint8_t heartbeat[8];       /* panel's F frame */
    uint8_t poll[4];            /* head unit's F frame the panel answers */
    bool refresh;               /* F frame every 140 ms on its own */
} ClarionMcanPanelProfile;

/* QY7221NL: 0x681, free-running F frame f0 00 00 01. */
extern const ClarionMcanPanelProfile clarion_mcan_panel_qy7;
/* QY8 G214 (QY8252NB): head unit polls 0x601 with f0 23 0a 01. */
extern const ClarionMcanPanelProfile clarion_mcan_panel_qy8_g214;
/* QY8 G218 (ZE1): the same on 0x603 / 0x683. */
extern const ClarionMcanPanelProfile clarion_mcan_panel_qy8_g218;

typedef struct ClarionMcanPanel ClarionMcanPanel;

ClarionMcanPanel *clarion_mcan_panel_new(const ClarionMcanPanelProfile *p,
                                         ClarionMcanInject fn, void *opaque);

/* A panel key; matches ClarionDispMicomCanKey, opaque is the panel. */
void clarion_mcan_panel_key(void *panel, uint8_t code, bool down);

/* A frame the head unit sent; answers its F-frame poll once started. */
void clarion_mcan_panel_hu_frame(ClarionMcanPanel *m, uint16_t id,
                                 const uint8_t *data, unsigned len);

#endif
