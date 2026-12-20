/*
 * Renesas CAN controller (R-Car Gen1, R8A7778) — QY8XXX @ 0xFFFD1000.
 *
 * This is a CONTROLLER, not a vehicle. The model implements its modes
 * (reset / halt / operation / sleep) and mailbox memory only. There is no CAN
 * bus here: transmission and reception are not implemented, and the model
 * does not invent substitutes.
 *
 * --- Register map sources ------------------------------------------------
 *
 * 1. Live QEMU trace (2026-09-24): 64 groups of 16 bytes at +0x000, 64
 *    single-byte registers at +0x800, followed by separate registers.
 *    +0x840, +0x842, +0x844/846, +0x84C, +0x856, +0x858.
 * 2. Driver `CAN.dll` (section 0, VA 0xEF621000) provides the semantics;
 *    no public datasheet for this block is available.
 * 3. Register names come from Linux driver's `struct rcar_can_regs` in
 *    `drivers/net/can/rcar/rcar_can.c`; its map matches (1) byte for byte:
 *    byte for byte: mb[64]×16, mkr/fidcr/mier at +0x400, mctl[64] at +0x800,
 *    CTLR +0x840, STR +0x842, BCR +0x844..846.
 *
 * --- Established driver behavior -----------------------------------------
 *
 *   0xEF628E80  wake from sleep: if CTLR & 0x400, clear the bit and wait for
 *               STR & 0x400 to clear.
 *   0xEF629308  initialization:
 *                 CTLR = (CTLR & ~0x300) | 0x100      - request reset mode
 *                 poll STR & 0x100 up to 100 times   - else error 0x21
 *                 clear 64 mailboxes, MCTL[i] = 0x40
 *                 BCR: 0xF004 -> +0x844, 0x12 -> +0x846 (bit timing)
 *                 CTLR = (CTLR & ~0x300) | 0x200      - request halt mode
 *                 poll STR & 0x200 up to 100 times   - else error 0x21
 *                 +0x858 = (+0x858 & 0x20) | 0x07, +0x84C = 0x08
 *                 CTLR &= ~0x300                      - request operation mode
 *                 wait up to 100 times for both STR 0x100 and 0x200 to clear
 *   0xEF6294BC  mailbox memory test: write 0x5555 and 0xAAAA to all 64
 *               mailboxes at offsets 0x0, 0x2, 0x6, 0x8, 0xA, 0xC, then
 *               verify masked reads (table at 0xEF6216AC). First halfword
 *               mask is 0xDFFF; the rest use 0xFFFF.
 *
 * --- Model scope ---------------------------------------------------------
 *
 * * The CTLR reset value is not confirmed by a datasheet. Use 0x0100, reset
 *   mode after power-on as expected for a CAN controller. The driver forces
 *   CANM itself before waiting for confirmation.
 * * Real hardware enters operation mode after 11 recessive bus bits. No
 *   receiver is connected, so the bus is idle and those bits elapse
 *   immediately. This models an idle bus rather than stubbing the transition.
 * * Error counters (RECR/TECR/ECSR) read zero because there is no bus and no
 *   errors. MSSR returns SEST=1 (no mailbox found) because there is nothing to
 *   receive.
 * * Bit 13 of the first mailbox halfword reads zero; it is the only bit the
 *   driver excludes from its memory test (mask 0xDFFF). In the Linux map this
 *   corresponds to reserved bit 29 of the 32-bit ID field.
 * * Receive is the only interrupt: ISR (+0x861) bit 0x02 while a mailbox has
 *   RECREQ|NEWDATA and is enabled in MIER0/1; the line is ISR & IER (+0x860).
 *   The GIC number comes from the OAL table, see clarion_qy8.c (QY8_CAN_SPI).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <stdarg.h>
#include "qemu/log.h"
#include "qemu/cutils.h"
#include "qemu/timer.h"
#include "accel/tcg/cpu-loop.h"
#include "exec/target_page.h"
#include "hw/core/cpu.h"
#include "qemu/module.h"
#include "qapi/visitor.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/net/renesas_can.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(RenesasCANState, RENESAS_CAN)

/* --- block map ---------------------------------------------------------- */

#define CAN_MB_BASE     0x000   /* 64 mailboxes, 16 bytes each            */
#define CAN_MB_SIZE     0x400
#define CAN_MKR_BASE    0x400   /* MKR2..9, FIDCR0/1, MKIVLR*, MIER*      */
#define CAN_MKR_SIZE    0x040
#define CAN_CTL_BASE    0x800   /* MCTL[64] and control registers         */
#define CAN_CTL_SIZE    0x100
#define CAN_TCU_AUTO_REPLY_GAP_MS 5

/*
 * ID_INFO record: command 0x233 op c (46 6c), a status byte, then the TCU ID,
 * SIM ID and VIN fields at the offsets ComMid.exe reads.
 *
 * CAN.dll takes at most 36 ISO-TP bytes per message on this channel and
 * answers a longer first frame with flow status 2. A longer record goes out
 * in segments, told apart by the marker byte that leads each message: bits
 * 4..6 number the record, bit 3 says another segment follows and bits 0..2
 * count the segments from 0. The head unit acknowledges each segment with
 * e0 <marker> and joins them before ComMid.exe sees the record.
 */
#define CAN_TCU_ID_LEN      20
#define CAN_TCU_SIM_ID_LEN  20
#define CAN_TCU_VIN_LEN     17
#define CAN_TCU_RECORD_LEN  (3 + CAN_TCU_ID_LEN + CAN_TCU_SIM_ID_LEN + \
                             CAN_TCU_VIN_LEN)
#define CAN_TCU_SEGMENT_LEN 36      /* marker byte and 35 record bytes */
#define CAN_TCU_MARKER_MORE 0x08

/*
 * Records are named by an 11-bit function ID and a 4-bit operation packed
 * into two bytes: 0 sets, 1 reads, c answers either, d is a notice.
 */
#define CAN_TCU_OP_SET      0x0
#define CAN_TCU_OP_GET      0x1
#define CAN_TCU_OP_REPLY    0xc
#define CAN_TCU_OP_NOTICE   0xd
#define CAN_TCU_FID_HW_VERSION      0x010
#define CAN_TCU_FID_SW_VERSION      0x011
#define CAN_TCU_FID_STATUS          0x103   /* GSM service and RSSI */
#define CAN_TCU_FID_PROVISION       0x104   /* subscribed services */
#define CAN_TCU_FID_DRIVER_UPLOAD   0x240   /* driver info upload permit */
#define CAN_TCU_FID_PROBE_UPLOAD    0x244   /* probe upload permit */
#define CAN_TCU_FID_ID_INFO         0x233
#define CAN_TCU_FID_PROBE_DELETE    0x245
#define CAN_TCU_RSSI        20              /* of 31 */
#define CAN_TCU_STATUS_LEN  11
#define CAN_TCU_ACK_WAIT_MS 500

#define CAN_CTLR        0x840   /* Control Register, 16 bits              */
#define CAN_STR         0x842   /* Status Register, 16 bits, read-only    */

/* CTLR */
#define CTLR_CANM       0x0300  /* controller mode                        */
#define CTLR_CANM_OPER  0x0000
#define CTLR_CANM_RESET 0x0100
#define CTLR_CANM_HALT  0x0200
#define CTLR_CANM_FRST  0x0300  /* force reset                           */
#define CTLR_SLPM       0x0400  /* sleep request                           */

/* STR */
#define STR_RSTST       0x0100
#define STR_HLTST       0x0200
#define STR_SLPST       0x0400

/* Registers with behavior beyond storage (offsets from CAN_CTL_BASE). */
#define CTL_OFF(x)      ((x) - CAN_CTL_BASE)
#define CTL_MSSR        CTL_OFF(0x852)
#define CTL_IER         CTL_OFF(0x860)
#define CTL_ISR         CTL_OFF(0x861)
/* CAN.dll uses ISR bit 0 for TX completion and bit 1 for RX. */
#define ISR_TX          0x01
#define ISR_RX          0x02
#define MKR_MIER1       0x2c    /* interrupt enable, mailboxes 32..63     */
#define MKR_MIER0       0x3c    /* mailboxes 0..31                        */
#define MSSR_SEST       0x80    /* 1 = no search result                   */

/*
 * QY8652NB CAN.dll observations: initialization writes 0x40 to each MCTL
 * (0xEF629308); the receive scan tests bit 0 (0xEF62965C), and the mailbox
 * reader clears it after consuming the frame (0xEF6291C8). A helper at
 * 0xEF62960C also tests bit 0 for mailbox 63 completion, gated by bit 1.
 * Bit 2 is independently tested and cleared at 0xEF629194. The names below
 * follow the Renesas register convention where the guest writes the request
 * bits; request-bit semantics beyond these observations remain inferred.
 */
#define MCTL_TRMREQ     0x80    /* I: transmit request (set by guest)   */
#define MCTL_RECREQ     0x40    /* I: mailbox set up for receive        */
#define MCTL_DATA       0x01    /* I: "data ready": TX done and RX new  */

enum {
    CAN_MODE_RESET,
    CAN_MODE_HALT,
    CAN_MODE_OPERATION,
};

/* one replay entry: a frame repeated every period_ms */
typedef struct CanRxReplay {
    QEMUTimer *timer;
    struct RenesasCANState *s;
    uint32_t period_ms;
    uint32_t id;
    bool ext;
    uint8_t dlc;
    uint8_t data[8];
} CanRxReplay;

typedef struct CanRxSeqFrame {
    uint32_t delay_ms;
    uint32_t id;
    bool ext;
    uint8_t dlc;
    uint8_t data[8];
} CanRxSeqFrame;

typedef struct CanAutoReply {
    int64_t deadline_ms;
    uint64_t enqueue_order;
    uint8_t min_gap_ms;
    uint32_t id;
    bool ext;
    uint8_t dlc;
    uint8_t data[8];
    char *trigger;
} CanAutoReply;

struct RenesasCANState {
    SysBusDevice parent_obj;

    RenesasCanTxFn tx_listener;
    void *tx_listener_opaque;

    MemoryRegion iomem;
    qemu_irq irq;

    uint8_t mb[CAN_MB_SIZE];    /* mailbox memory                         */
    uint8_t mkr[CAN_MKR_SIZE];  /* masks/filters/interrupt enables        */
    uint8_t ctl[CAN_CTL_SIZE];  /* MCTL[64] + control registers            */

    uint8_t mode;               /* CAN_MODE_*                            */
    bool sleep;

    /* QY8_CAN_PC=1 adds caller pc/lr to each trace line. */
    bool trace_pc;

    /* optional file receiving frame and mode/filter records */
    FILE *canlog;

    /* periodic receive frames loaded from can-replay */
    CanRxReplay *replay;
    int n_replay;
    char *replay_path;

    /* one-shot receive sequence scheduled on the virtual clock */
    QEMUTimer *rx_seq_timer;
    CanRxSeqFrame *rx_seq;
    size_t n_rx_seq;
    size_t rx_seq_index;

    /* Optional QY8 TCU policy responses to HU frames. */
    bool tcu_auto_reply;
    int tcu_state_reply;
    uint8_t tcu_next_sequence;
    QEMUTimer *tcu_auto_reply_timer;
    GQueue tcu_auto_replies;
    uint64_t tcu_auto_reply_next_order;
    uint16_t hu_message_length;
    uint16_t hu_message_received;
    uint8_t hu_message_marker;
    uint8_t hu_next_sequence;
    uint8_t tcu_response_stage;
    uint8_t tcu_version_marker;
    uint8_t tcu_id_marker;
    bool tcu_id_info_pending;
    char *tcu_id;
    char *tcu_sim_id;
    char *tcu_vin;
    bool tcu_ready;
    bool tcu_driver_upload;
    bool tcu_probe_upload;
    uint8_t tcu_id_record[CAN_TCU_RECORD_LEN];
    uint8_t tcu_id_record_len;
    uint8_t tcu_id_record_sent;
    uint8_t tcu_id_segment[CAN_TCU_SEGMENT_LEN];
    uint8_t tcu_id_segment_len;
    uint8_t tcu_id_segment_marker;
    uint8_t tcu_id_info_offset;
    uint8_t tcu_id_info_sequence;
    /* tcu-ready records go out one at a time, each after the last ack */
    GQueue tcu_records;
    QEMUTimer *tcu_record_timer;
    bool tcu_record_busy;
    uint8_t tcu_record_marker;
    bool tcu_id_wanted;
    uint16_t hu_record_head;
    char *tcu_sw_version;
    char *tcu_hw_version;
    uint8_t tcu_sw_ver[3];
    uint8_t tcu_hw_ver[3];

    RenesasCanRxFallbackFn rx_fallback;
    void *rx_fallback_opaque;
};

typedef struct CanTcuRecord {
    const char *trigger;
    int64_t delay_ms;
    uint8_t len;
    uint8_t data[CAN_TCU_SEGMENT_LEN - 1];
} CanTcuRecord;

static void can_log(RenesasCANState *s, const char *fmt, ...)
    G_GNUC_PRINTF(2, 3);
static void can_tcu_auto_reply_tx(RenesasCANState *s, uint32_t id, bool ext,
                                  uint8_t dlc, const uint8_t *data);
static void can_tcu_auto_reply_free(CanAutoReply *reply);

static const char *can_mode_name(uint8_t mode)
{
    switch (mode) {
    case CAN_MODE_RESET:     return "reset";
    case CAN_MODE_HALT:      return "halt";
    case CAN_MODE_OPERATION: return "operation";
    default:                 return "?";
    }
}

/*
 * Derive STR from controller state instead of storing it, avoiding a fake
 * "read back the expected value" implementation.
 */
static uint16_t can_str(RenesasCANState *s)
{
    uint16_t str = 0;

    switch (s->mode) {
    case CAN_MODE_RESET:
        str |= STR_RSTST;
        break;
    case CAN_MODE_HALT:
        str |= STR_HLTST;
        break;
    default:
        break;
    }
    if (s->sleep) {
        str |= STR_SLPST;
    }
    return str;
}

static void can_ctlr_write(RenesasCANState *s, uint16_t ctlr)
{
    uint8_t old = s->mode;
    bool oldsleep = s->sleep;

    switch (ctlr & CTLR_CANM) {
    case CTLR_CANM_RESET:
    case CTLR_CANM_FRST:
        s->mode = CAN_MODE_RESET;
        break;
    case CTLR_CANM_HALT:
        s->mode = CAN_MODE_HALT;
        break;
    default:
        /*
         * Request operation mode. Hardware joins the bus after observing 11
         * recessive bits; the bus is idle here, so this happens immediately.
         */
        s->mode = CAN_MODE_OPERATION;
        break;
    }
    s->sleep = (ctlr & CTLR_SLPM) != 0;

    if (s->mode != old || s->sleep != oldsleep) {
        trace_renesas_can_mode(can_mode_name(old), can_mode_name(s->mode),
                               s->sleep, can_str(s));
    can_log(s, "event=mode old=%s new=%s sleep=%d", can_mode_name(old),
               can_mode_name(s->mode), s->sleep);
    }
}

/* --- access byte arrays at any width ----------------------------------- */

static uint64_t can_ld(const uint8_t *p, unsigned size)
{
    uint64_t v = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        v |= (uint64_t)p[i] << (8 * i);
    }
    return v;
}

static void can_st(uint8_t *p, unsigned size, uint64_t v)
{
    unsigned i;

    for (i = 0; i < size; i++) {
        p[i] = v >> (8 * i);
    }
}

/*
 * Identify the caller. As in qy8.periph, cpu_unwind_state_data provides the
 * exact PC (not cpu_restore_state, which writes unwound state back to env and
 * changes the guest's execution path). Only used with QY8_CAN_PC=1 because
 * unwinding state is expensive.
 */
static void can_ctx(RenesasCANState *s, char *buf, size_t len)
{
    CPUState *cs = current_cpu;
    uint64_t data[4];
    uint64_t pc;

    buf[0] = '\0';
    if (!s->trace_pc || !cs) {
        return;
    }
    if (cpu_unwind_state_data(cs, cs->mem_io_pc, data)) {
        /*
         * With CF_PCREL, data[0] is an offset within the page; use high bits
         * from the current PC because a translation block does not cross a
         * page boundary.
         */
        pc = data[0];
        if (pc < qemu_target_page_size()) {
            pc |= CPU_GET_CLASS(cs)->get_pc(cs) & qemu_target_page_mask();
        }
    } else {
        pc = CPU_GET_CLASS(cs)->get_pc(cs);   /* fallback: start of block */
    }
    snprintf(buf, len, " pc=0x%08" PRIx64 " t=%" PRId64, pc,
             qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
}

static void can_log(RenesasCANState *s, const char *fmt, ...)
{
    va_list ap;

    if (!s->canlog) {
        return;
    }
    fprintf(s->canlog, "guest_ms=%" PRId64 " ",
            qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    va_start(ap, fmt);
    vfprintf(s->canlog, fmt, ap);
    va_end(ap);
    fputc('\n', s->canlog);
    fflush(s->canlog);
}

/*
 * Mailbox layout (16 bytes), from the guest's self-test mask (0xEF6294BC
 * above) and from what the driver writes itself: halfword +0x0 =
 * IDE(15) RTR(14) 0(13) SID(12..2) EID17..16(1..0), +0x2 = EID15..0,
 * +0x4 DLC, +0x6..+0xD data. Measured on QY8202NA (G214ELNI.062):
 * mailboxes 0..2 hold 0x1a04/0x1d1c/0x1ab0, i.e. 0x681/0x747/0x6AC, and the
 * driver compares IDs as (h0 & 0x1ffc) == id << 2 (CAN.dll 0xEF6585FC).
 */
static void can_frame_decode(const uint8_t *mb, uint32_t *id, bool *ext,
                             uint8_t *dlc, uint8_t data[8])
{
    uint16_t w0 = can_ld(mb, 2), w1 = can_ld(mb + 2, 2);

    *ext = (w0 & 0x8000) != 0;
    *id = (w0 >> 2) & 0x7ff;
    if (*ext) {
        *id = (*id << 18) | ((w0 & 3) << 16) | w1;
    }
    *dlc = mb[4] & 0xf;
    memcpy(data, mb + 6, 8);
}

static void can_frame_encode(uint8_t *mb, uint32_t id, bool ext, uint8_t dlc,
                             const uint8_t *data)
{
    if (ext) {
        can_st(mb, 2, 0x8000 | ((id >> 18) & 0x7ff) << 2 | ((id >> 16) & 3));
        can_st(mb + 2, 2, id & 0xffff);
    } else {
        can_st(mb, 2, (id & 0x7ff) << 2);
    }
    mb[4] = dlc & 0xf;
    memcpy(mb + 6, data, 8);
}

static void can_log_frame(RenesasCANState *s, const char *tag, int mbidx,
                          uint32_t id, bool ext, uint8_t dlc,
                          const uint8_t *data, const char *source)
{
    char hex[2 * 8 + 1];
    int i;

    for (i = 0; i < 8 && i < dlc; i++) {
        snprintf(hex + 2 * i, 3, "%02x", data[i]);
    }
    hex[2 * MIN(dlc, 8)] = '\0';
    can_log(s, "direction=%s mailbox=%d id=0x%08x format=%s dlc=%u data=%s%s%s",
            tag, mbidx, id, ext ? "extended" : "standard", dlc, hex,
            source ? " source=" : "", source ? source : "");
}

static void can_deliver_rx(RenesasCANState *s, int mbidx, uint32_t id, bool ext,
                           uint8_t dlc, const uint8_t *data,
                           const char *source);
static void can_inject(RenesasCANState *s, uint32_t id, bool ext, uint8_t dlc,
                       const uint8_t *data, const char *source,
                       bool fallback);

/*
 * Put a frame in receive mailbox mbidx and set "data ready" (MCTL_DATA).
 * Used by both can-rx and periodic replay.
 */
static uint8_t can_isr(RenesasCANState *s)
{
    uint32_t mier0 = can_ld(&s->mkr[MKR_MIER0], 4);
    uint32_t mier1 = can_ld(&s->mkr[MKR_MIER1], 4);
    uint8_t isr = 0;
    int i;

    for (i = 0; i < 64; i++) {
        bool en = i < 32 ? mier0 & BIT(i) : mier1 & BIT(i - 32);
        uint8_t ctl = s->ctl[i];

        if (!en || !(ctl & MCTL_DATA)) {
            continue;
        }
        if (ctl & MCTL_RECREQ) {
            isr |= ISR_RX;
        } else {
            isr |= ISR_TX;
        }
    }
    return isr;
}

static void can_update_irq(RenesasCANState *s)
{
    qemu_set_irq(s->irq, can_isr(s) & s->ctl[CTL_IER]);
}

static void can_deliver_rx(RenesasCANState *s, int mbidx, uint32_t id, bool ext,
                           uint8_t dlc, const uint8_t *data, const char *source)
{
    can_frame_encode(&s->mb[mbidx * 16], id, ext, dlc, data);
    s->ctl[mbidx] |= MCTL_DATA;
    can_log_frame(s, "RX", mbidx, id, ext, dlc, data, source);
    can_update_irq(s);
}

/* Receive mailbox with the same ID; filters are not modelled. */
static int can_find_rx_mailbox(RenesasCANState *s, uint32_t id, bool ext)
{
    int i;

    for (i = 0; i < 64; i++) {
        if (!(s->ctl[i] & MCTL_RECREQ)) {
            continue;
        }
        {
            uint32_t cid;
            bool cext;
            uint8_t cdlc, cdata[8];

            can_frame_decode(&s->mb[i * 16], &cid, &cext, &cdlc, cdata);
            if (cid == id && cext == ext) {
                return i;
            }
        }
    }
    return -1;
}

static uint64_t can_read(void *opaque, hwaddr addr, unsigned size)
{
    RenesasCANState *s = opaque;
    char ctx[80];
    uint64_t val;

    if (addr < CAN_MB_BASE + CAN_MB_SIZE) {
        val = can_ld(&s->mb[addr - CAN_MB_BASE], size);
    } else if (addr >= CAN_MKR_BASE && addr < CAN_MKR_BASE + CAN_MKR_SIZE) {
        val = can_ld(&s->mkr[addr - CAN_MKR_BASE], size);
    } else if (addr == CAN_STR && size == 2) {
        val = can_str(s);
    } else if (addr == CAN_CTL_BASE + CTL_ISR && size == 1) {
        val = can_isr(s);
    } else if (addr >= CAN_CTL_BASE && addr < CAN_CTL_BASE + CAN_CTL_SIZE) {
        val = can_ld(&s->ctl[addr - CAN_CTL_BASE], size);
    } else {
        qemu_log_mask(LOG_UNIMP, "renesas-can: read outside map +0x%"
                      HWADDR_PRIx " (%u)\n", addr, size);
        val = 0;
    }

    can_ctx(s, ctx, sizeof(ctx));
    trace_renesas_can_read(addr, size, val, ctx);
    return val;
}

static void can_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    RenesasCANState *s = opaque;
    char ctx[80];

    can_ctx(s, ctx, sizeof(ctx));
    trace_renesas_can_write(addr, size, val, ctx);

    if (addr < CAN_MB_BASE + CAN_MB_SIZE) {
        unsigned i;

        for (i = 0; i < size; i++) {
            hwaddr a = addr - CAN_MB_BASE + i;
            uint8_t b = val >> (8 * i);

            /*
             * The second mailbox byte is the high half of the 16-bit word at
             * +0x00; bit 5 (word bit 13) is not written because the driver
             * excludes it from its memory test.
             */
            if ((a & 0xf) == 1) {
                b &= 0xdf;
            }
            s->mb[a] = b;
        }
        return;
    }
    if (addr >= CAN_MKR_BASE && addr < CAN_MKR_BASE + CAN_MKR_SIZE) {
        can_st(&s->mkr[addr - CAN_MKR_BASE], size, val);
        can_log(s, "event=filter offset=0x%03" HWADDR_PRIx " value=0x%"
                PRIx64, addr, val);
        can_update_irq(s);
        return;
    }
    if (addr == CAN_STR && size == 2) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "renesas-can: write to read-only STR 0x%" PRIx64 "\n",
                      val);
        return;
    }
    if (addr >= CAN_CTL_BASE && addr < CAN_CTL_BASE + CAN_CTL_SIZE) {
        /*
         * MCTL[0..63] sit in the first 64 bytes of this block. Keep the old
         * value: a 0->1 edge on TRMREQ/RECREQ is the "guest did something"
         * event, which we complete at once since there is no bus.
         */
        hwaddr base = addr - CAN_CTL_BASE;

        if (base < 64) {
            unsigned i;

            for (i = 0; i < size && base + i < 64; i++) {
                unsigned mbidx = base + i;
                uint8_t old = s->ctl[mbidx];
                uint8_t nv = val >> (8 * i);

                s->ctl[mbidx] = nv;
                if ((nv & MCTL_TRMREQ) && !(old & MCTL_TRMREQ)) {
                    uint32_t id;
                    bool ext;
                    uint8_t dlc, data[8];

                    can_frame_decode(&s->mb[mbidx * 16], &id, &ext, &dlc,
                                     data);
                    can_log_frame(s, "TX", mbidx, id, ext, dlc, data, NULL);
                    can_tcu_auto_reply_tx(s, id, ext, dlc, data);
                    if (s->tx_listener && !ext) {
                        s->tx_listener(s->tx_listener_opaque, id, data,
                                       MIN(dlc, 8));
                    }
                    /* "sent" at once: TRMREQ cleared, data ready */
                    s->ctl[mbidx] = (s->ctl[mbidx] & ~MCTL_TRMREQ) |
                                    MCTL_DATA;
                }
                if ((nv & MCTL_RECREQ) && !(old & MCTL_RECREQ)) {
                    can_log(s, "RXCFG mb=%u", mbidx);
                }
            }
            can_update_irq(s);
        } else {
            can_st(&s->ctl[base], size, val);
            if (addr <= CAN_CTLR && addr + size > CAN_CTLR) {
                can_ctlr_write(s, can_ld(&s->ctl[CTL_OFF(CAN_CTLR)], 2));
            }
            can_update_irq(s);
            if (addr <= 0x846 && addr + size > 0x844) {
                can_log(s, "event=bitrate value=0x%04x",
                        (unsigned)can_ld(&s->ctl[CTL_OFF(0x844)], 2));
            }
        }
        return;
    }

    qemu_log_mask(LOG_UNIMP, "renesas-can: write outside map +0x%" HWADDR_PRIx
                  " (%u) = 0x%" PRIx64 "\n", addr, size, val);
}

static const MemoryRegionOps can_ops = {
    .read = can_read,
    .write = can_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void can_reset_hold(Object *obj, ResetType type)
{
    RenesasCANState *s = RENESAS_CAN(obj);

    memset(s->mb, 0, sizeof(s->mb));
    memset(s->mkr, 0, sizeof(s->mkr));
    memset(s->ctl, 0, sizeof(s->ctl));

    /* Controller starts in reset mode after power-on. */
    s->mode = CAN_MODE_RESET;
    s->sleep = false;
    can_st(&s->ctl[CTL_OFF(CAN_CTLR)], 2, CTLR_CANM_RESET);
    /* No mailbox search has run, so there is no result. */
    s->ctl[CTL_MSSR] = MSSR_SEST;

    timer_del(s->tcu_auto_reply_timer);
    while (!g_queue_is_empty(&s->tcu_auto_replies)) {
        can_tcu_auto_reply_free(g_queue_pop_head(&s->tcu_auto_replies));
    }
    s->tcu_auto_reply_next_order = 0;
    s->tcu_next_sequence = 0;
    s->hu_message_length = 0;
    s->hu_message_received = 0;
    s->hu_message_marker = 0;
    s->hu_next_sequence = 0;
    s->tcu_response_stage = 0;
    s->tcu_version_marker = 0;
    s->tcu_id_marker = 0;
    s->tcu_id_info_pending = false;
    s->tcu_driver_upload = true;
    s->tcu_probe_upload = true;
    timer_del(s->tcu_record_timer);
    g_queue_clear_full(&s->tcu_records, g_free);
    s->tcu_record_busy = false;
    s->tcu_id_wanted = false;
    s->hu_record_head = 0;
}

/*
 * "ID#DATA" in hex, e.g. "5c5#0102030405060708". An ID > 0x7FF is taken as
 * extended (29 bits), the same split can_frame_decode uses.
 */
static bool can_parse_frame(const char *str, uint32_t *id, bool *ext,
                            uint8_t *dlc, uint8_t data[8])
{
    const char *hashp = strchr(str, '#');
    char idbuf[16];
    const char *end;
    unsigned long parsed_id;
    const char *p;

    if (!hashp || hashp == str || hashp - str >= sizeof(idbuf)) {
        return false;
    }
    memcpy(idbuf, str, hashp - str);
    idbuf[hashp - str] = '\0';
    if (qemu_strtoul(idbuf, &end, 16, &parsed_id) || end == idbuf || *end ||
        parsed_id > 0x1fffffff) {
        return false;
    }
    *id = parsed_id;
    *ext = *id > 0x7ff;
    *dlc = 0;
    memset(data, 0, 8);
    p = hashp + 1;
    while (*p) {
        int high, low;

        while (g_ascii_isspace(*p) || *p == ',') {
            p++;
        }
        if (!*p) {
            break;
        }
        if (!p[1] || *dlc == 8) {
            return false;
        }
        high = g_ascii_xdigit_value(p[0]);
        low = g_ascii_xdigit_value(p[1]);
        p += 2;
        if (high < 0 || low < 0 ||
            (*p && !g_ascii_isspace(*p) && *p != ',' &&
             !g_ascii_isxdigit(*p))) {
            return false;
        }
        data[(*dlc)++] = high * 16 + low;
    }
    return *dlc != 0;
}

static void can_inject(RenesasCANState *s, uint32_t id, bool ext, uint8_t dlc,
                       const uint8_t *data, const char *source, bool fallback)
{
    int mbidx = can_find_rx_mailbox(s, id, ext);

    if (mbidx < 0) {
        can_log_frame(s, "RX", -1, id, ext, dlc, data, source);
        if (fallback && !ext && id <= 0x7ff && s->rx_fallback) {
            s->rx_fallback(s->rx_fallback_opaque, id, data, MIN(dlc, 8));
        }
        return;
    }
    can_deliver_rx(s, mbidx, id, ext, dlc, data, source);
}

void renesas_can_set_rx_fallback(DeviceState *dev, RenesasCanRxFallbackFn fn,
                                 void *opaque)
{
    RenesasCANState *s = RENESAS_CAN(dev);

    s->rx_fallback = fn;
    s->rx_fallback_opaque = opaque;
}

static void can_tcu_auto_reply_free(CanAutoReply *reply)
{
    g_free(reply->trigger);
    g_free(reply);
}

static gint can_tcu_auto_reply_compare(gconstpointer a, gconstpointer b,
                                       gpointer opaque)
{
    const CanAutoReply *reply_a = a;
    const CanAutoReply *reply_b = b;

    (void)opaque;
    if (reply_a->deadline_ms < reply_b->deadline_ms) {
        return -1;
    }
    if (reply_a->deadline_ms > reply_b->deadline_ms) {
        return 1;
    }
    if (reply_a->enqueue_order < reply_b->enqueue_order) {
        return -1;
    }
    if (reply_a->enqueue_order > reply_b->enqueue_order) {
        return 1;
    }
    return 0;
}

static void can_tcu_auto_reply_tick(void *opaque)
{
    RenesasCANState *s = opaque;
    CanAutoReply *reply = g_queue_pop_head(&s->tcu_auto_replies);
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    uint8_t min_gap_ms;

    if (!reply) {
        return;
    }
    if (reply->deadline_ms > now) {
        g_queue_push_head(&s->tcu_auto_replies, reply);
        timer_mod(s->tcu_auto_reply_timer, reply->deadline_ms);
        return;
    }
    can_log(s, "event=tcu-auto-reply source=tcu-auto-reply trigger=%s",
            reply->trigger);
    min_gap_ms = reply->min_gap_ms;
    can_inject(s, reply->id, reply->ext, reply->dlc, reply->data,
               "tcu-auto-reply", false);
    can_tcu_auto_reply_free(reply);
    reply = g_queue_peek_head(&s->tcu_auto_replies);
    if (reply) {
        now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
        timer_mod(s->tcu_auto_reply_timer,
                  MAX(reply->deadline_ms,
                      now + MAX(min_gap_ms,
                                CAN_TCU_AUTO_REPLY_GAP_MS)));
    }
}

static void can_tcu_auto_reply_queue_delay_gap(RenesasCANState *s,
                                               const char *trigger,
                                               uint8_t dlc,
                                               const uint8_t *data,
                                               int64_t delay_ms,
                                               uint8_t min_gap_ms)
{
    CanAutoReply *reply = g_new0(CanAutoReply, 1);
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    CanAutoReply *old_head = g_queue_peek_head(&s->tcu_auto_replies);
    char hex[2 * 8 + 1];
    int i;

    reply->deadline_ms = now + delay_ms;
    reply->enqueue_order = s->tcu_auto_reply_next_order++;
    reply->min_gap_ms = min_gap_ms;
    reply->id = 0x6ac;
    reply->dlc = dlc;
    memcpy(reply->data, data, dlc);
    reply->trigger = g_strdup(trigger);
    g_queue_insert_sorted(&s->tcu_auto_replies, reply,
                          can_tcu_auto_reply_compare, NULL);

    for (i = 0; i < dlc; i++) {
        snprintf(hex + 2 * i, 3, "%02x", data[i]);
    }
    hex[2 * dlc] = '\0';
    can_log(s,
            "event=tcu-auto-scheduled source=tcu-auto-reply trigger=%s"
            " delay_ms=%" PRId64 " response_id=0x000006ac response=%s",
            trigger, delay_ms, hex);
    if (g_queue_peek_head(&s->tcu_auto_replies) != old_head) {
        CanAutoReply *head = g_queue_peek_head(&s->tcu_auto_replies);

        timer_mod(s->tcu_auto_reply_timer, head->deadline_ms);
    }
}

static void can_tcu_auto_reply_queue_delay(RenesasCANState *s,
                                           const char *trigger,
                                           uint8_t dlc, const uint8_t *data,
                                           int64_t delay_ms)
{
    can_tcu_auto_reply_queue_delay_gap(s, trigger, dlc, data, delay_ms,
                                       CAN_TCU_AUTO_REPLY_GAP_MS);
}

static void can_tcu_auto_reply_queue(RenesasCANState *s, const char *trigger,
                                     uint8_t dlc, const uint8_t *data)
{
    can_tcu_auto_reply_queue_delay(s, trigger, dlc, data, 2);
}

static void can_tcu_auto_reply_ack(RenesasCANState *s, uint8_t marker,
                                   const char *trigger)
{
    uint8_t ack[8] = { 0xe0, marker, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

    can_tcu_auto_reply_queue(s, trigger, sizeof(ack), ack);
}

static uint8_t can_tcu_stmin_ms(uint8_t stmin)
{
    if (stmin <= 0x7f) {
        return stmin;
    }
    if (stmin >= 0xf1 && stmin <= 0xf9) {
        return 1;
    }
    return 0;
}

static void can_tcu_id_record_build(RenesasCANState *s);
static void can_tcu_id_segment_start(RenesasCANState *s, const char *trigger);

/* Send the next waiting record, or the ID record the head unit asked for. */
static void can_tcu_record_pump(RenesasCANState *s)
{
    CanTcuRecord *rec;
    uint8_t marker;

    if (s->tcu_record_busy || s->tcu_id_info_pending ||
        s->tcu_response_stage == 7) {
        return;
    }
    if (s->tcu_id_wanted && s->tcu_response_stage == 8) {
        s->tcu_id_wanted = false;
        can_tcu_id_record_build(s);
        s->tcu_id_segment_marker = (s->tcu_next_sequence & 7) << 4;
        s->tcu_next_sequence = (s->tcu_next_sequence + 1) & 7;
        can_tcu_id_segment_start(s, "HU-ID_INFO-read");
        s->tcu_response_stage = 7;
        return;
    }
    rec = g_queue_pop_head(&s->tcu_records);
    if (!rec) {
        return;
    }
    marker = (s->tcu_next_sequence & 7) << 4;
    s->tcu_next_sequence = (s->tcu_next_sequence + 1) & 7;
    if (rec->len <= 6) {
        uint8_t frame[8] = { rec->len + 1, marker };

        memcpy(frame + 2, rec->data, rec->len);
        can_tcu_auto_reply_queue_delay(s, rec->trigger, sizeof(frame), frame,
                                       rec->delay_ms);
    } else {
        uint8_t first[8] = { 0x10, rec->len + 1, marker };

        /* a longer record borrows the ID record's multi-frame sender */
        s->tcu_id_segment[0] = marker;
        memcpy(s->tcu_id_segment + 1, rec->data, rec->len);
        s->tcu_id_segment_len = rec->len + 1;
        memcpy(first + 3, rec->data, 5);
        s->tcu_id_info_offset = 6;
        s->tcu_id_info_sequence = 1;
        s->tcu_id_info_pending = true;
        can_tcu_auto_reply_queue_delay(s, rec->trigger, sizeof(first), first,
                                       rec->delay_ms);
    }
    s->tcu_record_busy = true;
    s->tcu_record_marker = marker;
    timer_mod(s->tcu_record_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
              rec->delay_ms + CAN_TCU_ACK_WAIT_MS);
    g_free(rec);
}

/* The head unit never acknowledged a record; move on to the next one. */
static void can_tcu_record_timeout(void *opaque)
{
    RenesasCANState *s = opaque;

    can_log(s, "event=tcu-record-timeout source=tcu-auto-reply marker=0x%02x",
            s->tcu_record_marker);
    s->tcu_record_busy = false;
    s->tcu_id_info_pending = false;
    can_tcu_record_pump(s);
}

static void can_tcu_record_queue(RenesasCANState *s, const char *trigger,
                                 uint16_t fid, uint8_t op,
                                 const uint8_t *payload, uint8_t len,
                                 int64_t delay_ms)
{
    CanTcuRecord *rec = g_new0(CanTcuRecord, 1);

    assert(len + 2 <= sizeof(rec->data));
    rec->trigger = trigger;
    rec->delay_ms = delay_ms;
    rec->len = len + 2;
    rec->data[0] = fid >> 3;
    rec->data[1] = (fid & 7) << 5 | op;
    memcpy(rec->data + 2, payload, len);
    g_queue_push_tail(&s->tcu_records, rec);
    can_tcu_record_pump(s);
}

/*
 * The 0x103 status payload is 11 bytes on a real TCU. The head unit reads the
 * state, the GSM service flag (1 is in service) and the RSSI; the second
 * byte is the action list, which the TCU firmware leaves at 2.
 */
static void can_tcu_status_queue(RenesasCANState *s, const char *trigger,
                                 uint8_t op, int64_t delay_ms)
{
    uint8_t status[CAN_TCU_STATUS_LEN] = {
        s->tcu_state_reply >= 0 ? s->tcu_state_reply : 1, 2, 1, CAN_TCU_RSSI,
    };

    can_tcu_record_queue(s, trigger, CAN_TCU_FID_STATUS, op, status,
                         sizeof(status), delay_ms);
}

/* What a registered TCU with coverage reports without being asked. */
static void can_tcu_ready_notices(RenesasCANState *s, int64_t delay_ms)
{
    /* the head unit reads the top three bits of the first byte */
    const uint8_t provision[4] = { 0xe0, 0x08, 0x08, 0x00 };

    can_tcu_status_queue(s, "TCU-status-notice", CAN_TCU_OP_NOTICE, delay_ms);
    can_tcu_record_queue(s, "TCU-provision-notice", CAN_TCU_FID_PROVISION,
                         CAN_TCU_OP_NOTICE, provision, sizeof(provision), 20);
}

/* Answer the head unit's reads and settings; replies lead with a status. */
static void can_tcu_ready_request(RenesasCANState *s, const uint8_t *record,
                                  uint8_t len)
{
    uint16_t fid = record[0] << 3 | record[1] >> 5;
    uint8_t op = record[1] & 0x0f;
    uint8_t reply[2] = { 0, 0 };
    bool *permit;

    if (op != CAN_TCU_OP_SET && op != CAN_TCU_OP_GET) {
        return;
    }
    switch (fid) {
    case CAN_TCU_FID_HW_VERSION:
        if (op == CAN_TCU_OP_GET) {
            can_tcu_record_queue(s, "HU-hardware-version", fid,
                                 CAN_TCU_OP_REPLY, s->tcu_hw_ver,
                                 sizeof(s->tcu_hw_ver), 12);
        }
        return;
    case CAN_TCU_FID_ID_INFO:
        if (op == CAN_TCU_OP_GET) {
            s->tcu_id_wanted = true;
            can_tcu_record_pump(s);
        }
        return;
    case CAN_TCU_FID_DRIVER_UPLOAD:
        permit = &s->tcu_driver_upload;
        break;
    case CAN_TCU_FID_PROBE_UPLOAD:
        permit = &s->tcu_probe_upload;
        break;
    case CAN_TCU_FID_PROBE_DELETE:
        can_tcu_record_queue(s, "HU-probe-delete", fid, CAN_TCU_OP_REPLY,
                             reply, 1, 20);
        return;
    default:
        return;
    }
    if (op == CAN_TCU_OP_SET && len >= 3) {
        *permit = record[2] != 0;
    }
    reply[1] = *permit;
    can_tcu_record_queue(s, "HU-upload-permit", fid, CAN_TCU_OP_REPLY,
                         reply, sizeof(reply), 20);
}

static void can_tcu_id_record_build(RenesasCANState *s)
{
    uint8_t *field = s->tcu_id_record + 3;
    size_t len;

    memset(s->tcu_id_record, 0, sizeof(s->tcu_id_record));
    s->tcu_id_record[0] = 0x46;
    s->tcu_id_record[1] = 0x6c;
    s->tcu_id_record_sent = 0;
    /* one segment unless a value reaches past its 35 record bytes */
    s->tcu_id_record_len = CAN_TCU_SEGMENT_LEN - 1;
    if (!s->tcu_id && !s->tcu_sim_id && !s->tcu_vin) {
        memset(field, 'A', CAN_TCU_SEGMENT_LEN - 1 - 3);
        return;
    }
    if (s->tcu_id) {
        /* The HU skips leading NULs here, so the ID sits at the field end. */
        len = strlen(s->tcu_id);
        memcpy(field + CAN_TCU_ID_LEN - len, s->tcu_id, len);
    }
    field += CAN_TCU_ID_LEN;
    if (s->tcu_sim_id) {
        len = strlen(s->tcu_sim_id);
        memcpy(field, s->tcu_sim_id, len);
        if (field + len > s->tcu_id_record + s->tcu_id_record_len) {
            s->tcu_id_record_len = CAN_TCU_RECORD_LEN;
        }
    }
    field += CAN_TCU_SIM_ID_LEN;
    if (s->tcu_vin) {
        memcpy(field, s->tcu_vin, strlen(s->tcu_vin));
        s->tcu_id_record_len = CAN_TCU_RECORD_LEN;
    }
}

/* Start the next segment of the ID_INFO record as an ISO-TP first frame. */
static void can_tcu_id_segment_start(RenesasCANState *s, const char *trigger)
{
    unsigned index = s->tcu_id_record_sent / (CAN_TCU_SEGMENT_LEN - 1);
    unsigned n = MIN(CAN_TCU_SEGMENT_LEN - 1,
                     s->tcu_id_record_len - s->tcu_id_record_sent);
    uint8_t first[8] = { 0x10 };

    s->tcu_id_segment_marker = (s->tcu_id_segment_marker & 0x70) | index;
    if (s->tcu_id_record_sent + n < s->tcu_id_record_len) {
        s->tcu_id_segment_marker |= CAN_TCU_MARKER_MORE;
    }
    s->tcu_id_segment[0] = s->tcu_id_segment_marker;
    memcpy(s->tcu_id_segment + 1, s->tcu_id_record + s->tcu_id_record_sent,
           n);
    s->tcu_id_segment_len = n + 1;
    s->tcu_id_record_sent += n;
    first[1] = s->tcu_id_segment_len;
    memcpy(first + 2, s->tcu_id_segment, 6);
    s->tcu_id_info_offset = 6;
    s->tcu_id_info_sequence = 1;
    can_tcu_auto_reply_queue_delay(s, trigger, sizeof(first), first, 8);
    s->tcu_id_info_pending = true;
}

static void can_tcu_auto_reply_tx(RenesasCANState *s, uint32_t id, bool ext,
                                  uint8_t dlc, const uint8_t *data)
{
    uint8_t heartbeat[8] = { 0xf0, 0x23, 0x0a, 0x02, 0x00, 0x00, 0x00, 0x00 };
    uint8_t fc[8] = { 0x30, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff };
    uint8_t pci;

    if (!s->tcu_auto_reply || ext || id != 0x62c || dlc == 0) {
        return;
    }
    if (dlc == 8 && data[0] == 0xf0 && data[1] == 0x23 && data[2] == 0x0a &&
        data[3] == 0x01) {
        can_tcu_auto_reply_queue(s, "HU-heartbeat", sizeof(heartbeat),
                                 heartbeat);
        return;
    }

    pci = data[0] >> 4;
    if (pci == 0 && dlc >= 2) {
        uint8_t length = data[0] & 0x0f;

        if (length > 0 && length <= dlc - 1) {
            can_tcu_auto_reply_ack(s, data[1], "HU-single-frame");
            if (length >= 3 && data[2] == 0x00 && data[3] == 0x21 &&
                data[1] == 0x00 && s->tcu_response_stage == 0) {
                uint8_t selector[8] = { 0x03, 0x00, 0x00, 0x20,
                                        0x00, 0x00, 0x00, 0x00 };

                can_tcu_auto_reply_queue_delay(s, "HU-selector-request",
                                               sizeof(selector), selector, 10);
                s->tcu_response_stage = 1;
            } else if (length >= 3 && data[2] == 0x00 && data[3] == 0x2c) {
                uint8_t commid[8] = { 0x03, data[1], 0x00, 0x2c,
                                      0x00, 0x00, 0x00, 0x00 };
                uint8_t empty[8] = { 0x03, (uint8_t)(data[1] + 0x10),
                                     0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
                uint8_t function_11[8] = { 0x06, 0x30, 0x02, 0x2c,
                                           0x00, 0x00, 0x00, 0x00 };
                uint8_t function_10[8] = { 0x06, 0x40, 0x02, 0x0c,
                                           0x00, 0x00, 0x00, 0x00 };

                if (s->tcu_sw_version) {
                    memcpy(function_11 + 4, s->tcu_sw_ver, 3);
                }
                memcpy(function_10 + 4, s->tcu_hw_ver, 3);

                can_tcu_auto_reply_queue_delay(s, "HU-ComMid-request",
                                               sizeof(commid), commid, 8);
                can_tcu_auto_reply_queue_delay(s, "HU-ComMid-empty-record",
                                               sizeof(empty), empty, 24);
                can_tcu_auto_reply_queue_delay(s, "HU-ComMid-0x11-op-c",
                                               sizeof(function_11),
                                               function_11, 40);
                can_tcu_auto_reply_queue_delay(s, "HU-ComMid-0x10-op-c",
                                               sizeof(function_10),
                                               function_10, 56);
                s->tcu_response_stage = 4;
            } else if (length >= 3 && data[2] == 0x02 && data[3] == 0x21 &&
                       s->tcu_ready && s->tcu_response_stage >= 5) {
                /* a later read, from the diagnostic screen: only answer it */
                can_tcu_record_queue(s, "HU-software-version",
                                     CAN_TCU_FID_SW_VERSION, CAN_TCU_OP_REPLY,
                                     s->tcu_sw_ver, sizeof(s->tcu_sw_ver), 12);
            } else if (length >= 3 && data[2] == 0x02 && data[3] == 0x21) {
                uint8_t version[8] = { 0x06, data[1], 0x02, 0x2c,
                                       0x01, 0x00, 0x00, 0x00 };

                if (s->tcu_sw_version) {
                    memcpy(version + 4, s->tcu_sw_ver, 3);
                }
                can_tcu_auto_reply_queue_delay(s, "HU-software-version",
                                               sizeof(version), version, 12);
                s->tcu_version_marker = data[1];
                s->tcu_response_stage = 5;
            }
            if (s->tcu_ready && s->tcu_state_reply >= 0 && length >= 3 &&
                data[2] == 0x20 && data[3] == 0x61) {
                can_tcu_status_queue(s, "HU-ReadTcuState", CAN_TCU_OP_REPLY,
                                     200);
                can_tcu_ready_notices(s, 20);
            } else if (s->tcu_state_reply >= 0 && length >= 3 &&
                       data[2] == 0x20 && data[3] == 0x61) {
                uint8_t state_reply[8] = {
                    0x06, (uint8_t)(s->tcu_next_sequence << 4),
                    0x20, 0x6c, s->tcu_state_reply, 0x00, 0x00, 0x00,
                };

                can_tcu_auto_reply_queue_delay(s, "HU-ReadTcuState",
                                               sizeof(state_reply),
                                               state_reply, 200);
                s->tcu_next_sequence = (s->tcu_next_sequence + 1) & 0x0f;
            }
            if (s->tcu_ready && length >= 3) {
                can_tcu_ready_request(s, data + 2, length - 1);
            }
        }
    } else if (pci == 0xe && dlc >= 2) {
        uint8_t marker = data[1];

        s->tcu_next_sequence = (((marker >> 4) + 1) & 0x0f);
        if (s->tcu_response_stage == 5 &&
            marker == s->tcu_version_marker) {
            s->tcu_id_marker = (marker + 0x10) & 0x70;
            uint8_t id[8] = { 0x06, s->tcu_id_marker, 0x44, 0x8d,
                              0x01, 0x01, 0x00, 0x00 };

            can_tcu_auto_reply_queue_delay(s, "HU-ID-0x224-op-d-ACK",
                                           sizeof(id), id, 8);
            s->tcu_response_stage = 6;
        } else if (s->tcu_response_stage == 6 &&
                   marker == s->tcu_id_marker) {
            can_tcu_id_record_build(s);
            s->tcu_id_segment_marker = (marker + 0x10) & 0x70;
            can_tcu_id_segment_start(s, "HU-ID_INFO-request");
            s->tcu_response_stage = 7;
        } else if (s->tcu_response_stage == 7 && !s->tcu_id_info_pending &&
                   marker == s->tcu_id_segment_marker &&
                   s->tcu_id_record_sent < s->tcu_id_record_len) {
            can_tcu_id_segment_start(s, "HU-ID_INFO-segment-ACK");
        } else if (s->tcu_response_stage == 7 && !s->tcu_id_info_pending &&
                   marker == s->tcu_id_segment_marker) {
            /* the whole ID record is in; report service next */
            s->tcu_response_stage = 8;
            s->tcu_id_wanted = false;
            if (s->tcu_ready) {
                can_tcu_ready_notices(s, 20);
            }
        }
        if (s->tcu_record_busy && !s->tcu_id_info_pending &&
            marker == s->tcu_record_marker) {
            s->tcu_record_busy = false;
            timer_del(s->tcu_record_timer);
        }
        can_tcu_record_pump(s);
    } else if (pci == 3 && s->tcu_id_info_pending) {
        uint8_t status = data[0] & 0x0f;
        uint8_t block = dlc >= 2 ? data[1] : 0;
        uint8_t stmin_ms = dlc >= 3 ? can_tcu_stmin_ms(data[2]) : 0;
        unsigned sent = 0;

        if (status == 1) {
            can_log(s, "event=tcu-auto-flow-wait source=HU");
            return;
        }
        if (status != 0) {
            can_log(s, "event=tcu-auto-flow-abort source=HU status=%u"
                    " length=%u", status, s->tcu_id_segment_len);
            s->tcu_id_info_pending = false;
            return;
        }
        can_log(s, "event=tcu-auto-stmin source=HU stmin=0x%02x"
                " interval_ms=%u block=%u", data[2], stmin_ms, block);
        while (s->tcu_id_info_offset < s->tcu_id_segment_len &&
               (!block || sent < block)) {
            unsigned n = MIN(7, s->tcu_id_segment_len - s->tcu_id_info_offset);
            bool last = s->tcu_id_info_offset + n == s->tcu_id_segment_len;
            uint8_t cf[8] = { 0x20 | (s->tcu_id_info_sequence & 0x0f) };

            memcpy(cf + 1, s->tcu_id_segment + s->tcu_id_info_offset, n);
            sent++;
            can_tcu_auto_reply_queue_delay_gap(s,
                s->tcu_record_busy ? "HU-record-flow-control" :
                sent == 1 ? "HU-ID_INFO-flow-control" :
                last ? "HU-ID_INFO-final-frame" :
                "HU-ID_INFO-consecutive-frame",
                n + 1, cf, sent * stmin_ms, stmin_ms);
            s->tcu_id_info_offset += n;
            s->tcu_id_info_sequence++;
        }
        /* a block limit leaves the rest for the next flow-control frame */
        s->tcu_id_info_pending =
            s->tcu_id_info_offset < s->tcu_id_segment_len;
    } else if (pci == 1 && dlc == 8) {
        uint16_t length = ((data[0] & 0x0f) << 8) | data[1];

        if (length == 0) {
            return;
        }
        s->hu_message_length = length;
        s->hu_message_received = MIN(length, 6);
        s->hu_message_marker = data[2];
        if (!(data[2] & 7)) {
            s->hu_record_head = data[3] << 8 | data[4];
        }
        s->hu_next_sequence = 1;
        can_tcu_auto_reply_queue(s, "HU-first-frame", sizeof(fc), fc);
    } else if (pci == 2 && s->hu_message_length > 0 && dlc == 8) {
        uint8_t sequence = data[0] & 0x0f;

        if (sequence != s->hu_next_sequence) {
            can_log(s,
                    "event=tcu-auto-sequence-error source=tcu-auto-reply"
                    " expected=%u actual=%u",
                    s->hu_next_sequence, sequence);
            s->hu_message_length = 0;
            s->hu_message_received = 0;
            return;
        }
        s->hu_next_sequence = (s->hu_next_sequence + 1) & 0x0f;
        s->hu_message_received =
            MIN(s->hu_message_length, s->hu_message_received + 7);
        if (s->hu_message_received >= s->hu_message_length) {
            can_tcu_auto_reply_ack(s, s->hu_message_marker,
                                   "HU-message-complete");
            s->hu_message_length = 0;
            s->hu_message_received = 0;
            /* the ID_INFO read carries the nav ID and runs over segments */
            if (s->tcu_ready && !(s->hu_message_marker & CAN_TCU_MARKER_MORE) &&
                s->hu_record_head == (CAN_TCU_FID_ID_INFO << 5 |
                                      CAN_TCU_OP_GET)) {
                s->hu_record_head = 0;
                s->tcu_id_wanted = true;
                can_tcu_record_pump(s);
            }
        }
    }
}

void renesas_can_set_tx_listener(DeviceState *dev, RenesasCanTxFn fn,
                                 void *opaque)
{
    RenesasCANState *s = RENESAS_CAN(dev);

    s->tx_listener = fn;
    s->tx_listener_opaque = opaque;
}

void renesas_can_inject_frame(DeviceState *dev, uint32_t id,
                              const uint8_t *data, unsigned dlc)
{
    can_inject(RENESAS_CAN(dev), id, false, MIN(dlc, 8), data, "mcan-panel",
               false);
}

static void can_rx_set(Object *obj, const char *value, Error **errp)
{
    RenesasCANState *s = RENESAS_CAN(obj);
    uint32_t id;
    bool ext;
    uint8_t dlc, data[8];

    if (!can_parse_frame(value, &id, &ext, &dlc, data)) {
        error_setg(errp, "renesas-can: can-rx expects ID#DATA in hex");
        return;
    }
    can_inject(s, id, ext, dlc, data, NULL, true);
}

static void can_rx_seq_tick(void *opaque)
{
    RenesasCANState *s = opaque;
    CanRxSeqFrame *frame = &s->rx_seq[s->rx_seq_index++];

    can_inject(s, frame->id, frame->ext, frame->dlc, frame->data, NULL, true);
    if (s->rx_seq_index == s->n_rx_seq) {
        g_clear_pointer(&s->rx_seq, g_free);
        s->n_rx_seq = 0;
        s->rx_seq_index = 0;
        return;
    }

    frame = &s->rx_seq[s->rx_seq_index];
    timer_mod(s->rx_seq_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + frame->delay_ms);
}

static void can_rx_seq_set(Object *obj, const char *value, Error **errp)
{
    RenesasCANState *s = RENESAS_CAN(obj);
    gchar **items;
    size_t count = 0;
    size_t i;
    CanRxSeqFrame *frames;

    if (timer_pending(s->rx_seq_timer)) {
        error_setg(errp, "renesas-can: rx-seq is already active");
        return;
    }
    if (!value || !*value) {
        error_setg(errp, "renesas-can: rx-seq expects DELAY_MS ID#DATA items");
        return;
    }

    items = g_strsplit(value, ";", -1);
    while (items[count]) {
        count++;
    }
    if (count == 0) {
        g_strfreev(items);
        error_setg(errp, "renesas-can: rx-seq must not be empty");
        return;
    }
    frames = g_new0(CanRxSeqFrame, count);
    for (i = 0; i < count; i++) {
        gchar *item = g_strstrip(items[i]);
        gchar *sep = strchr(item, ' ');
        const char *end;
        unsigned long delay;

        if (!sep) {
            error_setg(errp,
                       "renesas-can: rx-seq expects DELAY_MS ID#DATA items");
            goto fail;
        }
        *sep++ = '\0';
        sep = g_strstrip(sep);
        if (qemu_strtoul(item, &end, 10, &delay) || end == item || *end ||
            delay == 0 || delay > UINT32_MAX ||
            !can_parse_frame(sep, &frames[i].id, &frames[i].ext,
                             &frames[i].dlc, frames[i].data)) {
            error_setg(errp, "renesas-can: invalid rx-seq item '%s %s'",
                       item, sep);
            goto fail;
        }
        frames[i].delay_ms = delay;
    }
    g_strfreev(items);
    s->rx_seq = frames;
    s->n_rx_seq = count;
    s->rx_seq_index = 0;
    timer_mod(s->rx_seq_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + frames[0].delay_ms);
    return;

fail:
    g_free(frames);
    g_strfreev(items);
}

static void can_finalize(Object *obj)
{
    RenesasCANState *s = RENESAS_CAN(obj);

    timer_del(s->rx_seq_timer);
    timer_free(s->rx_seq_timer);
    timer_del(s->tcu_auto_reply_timer);
    timer_free(s->tcu_auto_reply_timer);
    while (!g_queue_is_empty(&s->tcu_auto_replies)) {
        can_tcu_auto_reply_free(g_queue_pop_head(&s->tcu_auto_replies));
    }
    g_free(s->rx_seq);
    g_free(s->tcu_id);
    g_free(s->tcu_sim_id);
    g_free(s->tcu_vin);
    timer_del(s->tcu_record_timer);
    timer_free(s->tcu_record_timer);
    g_queue_clear_full(&s->tcu_records, g_free);
    g_free(s->tcu_sw_version);
    g_free(s->tcu_hw_version);
}

static char *can_rx_get(Object *obj, Error **errp)
{
    return g_strdup("");
}

static bool can_tcu_auto_reply_get(Object *obj, Error **errp)
{
    return RENESAS_CAN(obj)->tcu_auto_reply;
}

static void can_tcu_auto_reply_set(Object *obj, bool value, Error **errp)
{
    RENESAS_CAN(obj)->tcu_auto_reply = value;
}

static void can_tcu_state_reply_get(Object *obj, Visitor *v,
                                    const char *name, void *opaque,
                                    Error **errp)
{
    int64_t value = RENESAS_CAN(obj)->tcu_state_reply;

    visit_type_int(v, name, &value, errp);
}

static void can_tcu_state_reply_set(Object *obj, Visitor *v,
                                    const char *name, void *opaque,
                                    Error **errp)
{
    RenesasCANState *s = RENESAS_CAN(obj);
    int64_t value;

    if (!visit_type_int(v, name, &value, errp)) {
        return;
    }
    if (value < -1 || value > UINT8_MAX) {
        error_setg(errp, "renesas-can: tcu-state-reply must be -1..255");
        return;
    }
    s->tcu_state_reply = (int)value;
}

static bool can_tcu_ready_get(Object *obj, Error **errp)
{
    return RENESAS_CAN(obj)->tcu_ready;
}

static void can_tcu_ready_set(Object *obj, bool value, Error **errp)
{
    RENESAS_CAN(obj)->tcu_ready = value;
}

static void can_replay_tick(void *opaque)
{
    CanRxReplay *r = opaque;

    can_inject(r->s, r->id, r->ext, r->dlc, r->data, NULL, true);
    timer_mod(r->timer,
             qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + r->period_ms);
}

/*
 * can-replay: one frame per line, "period_ms ID#DATA". Blank lines and
 * lines starting with # are skipped.
 */
static void can_load_rx_file(RenesasCANState *s, const char *path)
{
    gchar *contents;
    gsize len;
    GError *gerr = NULL;
    gchar **lines;
    int i, n;

    for (i = 0; i < s->n_replay; i++) {
        timer_del(s->replay[i].timer);
        timer_free(s->replay[i].timer);
    }
    g_free(s->replay);
    s->replay = NULL;
    s->n_replay = 0;
    if (!path || !*path) {
        return;
    }
    if (!g_file_get_contents(path, &contents, &len, &gerr)) {
        warn_report("can-replay: %s", gerr->message);
        g_error_free(gerr);
        return;
    }
    lines = g_strsplit(contents, "\n", 0);
    g_free(contents);

    for (n = 0; lines[n]; n++) {
        /* just counting */
    }
    s->replay = g_new0(CanRxReplay, n);
    s->n_replay = 0;

    for (i = 0; lines[i]; i++) {
        gchar *line = g_strstrip(lines[i]);
        unsigned period;
        char iddata[64];
        CanRxReplay *r;

        if (!*line || *line == '#') {
            continue;
        }
        if (sscanf(line, "%u %63s", &period, iddata) != 2) {
            warn_report("can-replay: bad line %s", line);
            continue;
        }
        r = &s->replay[s->n_replay];
        if (!can_parse_frame(iddata, &r->id, &r->ext, &r->dlc, r->data)) {
            warn_report("can-replay: bad frame %s", iddata);
            continue;
        }
        r->s = s;
        if (!period) {
            warn_report("can-replay: period must be nonzero: %s", line);
            continue;
        }
        r->period_ms = period;
        r->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, can_replay_tick, r);
        timer_mod(r->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + period);
        s->n_replay++;
    }
    g_strfreev(lines);
}

static void can_tcu_field_set(char **field, const char *name, size_t max,
                              const char *value, Error **errp)
{
    size_t len = strlen(value);
    size_t i;

    if (len > max) {
        error_setg(errp, "renesas-can: %s is at most %zu characters", name,
                   max);
        return;
    }
    for (i = 0; i < len; i++) {
        if (!g_ascii_isgraph(value[i])) {
            error_setg(errp, "renesas-can: %s must be printable ASCII"
                       " without spaces", name);
            return;
        }
    }
    g_free(*field);
    *field = len ? g_strdup(value) : NULL;
}

/* "upper.middle.lower", each 0..255, as the head unit logs a TCU version */
static void can_tcu_version_set(char **text, uint8_t ver[3], const char *name,
                                const char *value, Error **errp)
{
    unsigned a, b, c;
    char tail;

    if (!*value) {
        g_clear_pointer(text, g_free);
        memset(ver, 0, 3);
        return;
    }
    if (sscanf(value, "%u.%u.%u%c", &a, &b, &c, &tail) != 3 ||
        a > 255 || b > 255 || c > 255) {
        error_setg(errp, "renesas-can: %s expects three numbers 0..255"
                   " joined by dots", name);
        return;
    }
    g_free(*text);
    *text = g_strdup(value);
    ver[0] = a;
    ver[1] = b;
    ver[2] = c;
}

static char *can_tcu_sw_version_get(Object *obj, Error **errp)
{
    return g_strdup(RENESAS_CAN(obj)->tcu_sw_version ?: "");
}

static void can_tcu_sw_version_set(Object *obj, const char *value,
                                   Error **errp)
{
    RenesasCANState *s = RENESAS_CAN(obj);

    can_tcu_version_set(&s->tcu_sw_version, s->tcu_sw_ver, "tcu-sw-version",
                        value, errp);
    if (!s->tcu_sw_version) {
        s->tcu_sw_ver[0] = 1;       /* the version upstream reports */
    }
}

static char *can_tcu_hw_version_get(Object *obj, Error **errp)
{
    return g_strdup(RENESAS_CAN(obj)->tcu_hw_version ?: "");
}

static void can_tcu_hw_version_set(Object *obj, const char *value,
                                   Error **errp)
{
    RenesasCANState *s = RENESAS_CAN(obj);

    can_tcu_version_set(&s->tcu_hw_version, s->tcu_hw_ver, "tcu-hw-version",
                        value, errp);
}

static char *can_tcu_id_get(Object *obj, Error **errp)
{
    return g_strdup(RENESAS_CAN(obj)->tcu_id ?: "");
}

static void can_tcu_id_set(Object *obj, const char *value, Error **errp)
{
    can_tcu_field_set(&RENESAS_CAN(obj)->tcu_id, "tcu-id", CAN_TCU_ID_LEN,
                      value, errp);
}

static char *can_tcu_sim_id_get(Object *obj, Error **errp)
{
    return g_strdup(RENESAS_CAN(obj)->tcu_sim_id ?: "");
}

static void can_tcu_sim_id_set(Object *obj, const char *value, Error **errp)
{
    can_tcu_field_set(&RENESAS_CAN(obj)->tcu_sim_id, "sim-id",
                      CAN_TCU_SIM_ID_LEN, value, errp);
}

static char *can_tcu_vin_get(Object *obj, Error **errp)
{
    return g_strdup(RENESAS_CAN(obj)->tcu_vin ?: "");
}

static void can_tcu_vin_set(Object *obj, const char *value, Error **errp)
{
    can_tcu_field_set(&RENESAS_CAN(obj)->tcu_vin, "vin", CAN_TCU_VIN_LEN,
                      value, errp);
}

static void can_log_set(Object *obj, const char *path, Error **errp)
{
    RenesasCANState *s = RENESAS_CAN(obj);
    FILE *file = NULL;

    if (path && *path) {
        file = fopen(path, "a");
        if (!file) {
            error_setg_errno(errp, errno, "cannot open can-log '%s'", path);
            return;
        }
    }
    if (s->canlog) {
        fclose(s->canlog);
    }
    s->canlog = file;
}

static void can_replay_set(Object *obj, const char *path, Error **errp)
{
    RenesasCANState *s = RENESAS_CAN(obj);

    g_free(s->replay_path);
    s->replay_path = g_strdup(path);
    can_load_rx_file(s, path);
}

static void can_init(Object *obj)
{
    RenesasCANState *s = RENESAS_CAN(obj);

    s->trace_pc = getenv("QY8_CAN_PC") != NULL;
    s->rx_seq_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, can_rx_seq_tick, s);
    s->tcu_auto_reply_timer =
        timer_new_ms(QEMU_CLOCK_VIRTUAL, can_tcu_auto_reply_tick, s);
    s->tcu_state_reply = -1;
    s->tcu_auto_reply_next_order = 0;
    g_queue_init(&s->tcu_auto_replies);
    s->tcu_record_timer =
        timer_new_ms(QEMU_CLOCK_VIRTUAL, can_tcu_record_timeout, s);
    g_queue_init(&s->tcu_records);
    s->tcu_sw_ver[0] = 1;
    object_property_add_str(obj, "rx", can_rx_get, can_rx_set);
    object_property_add_str(obj, "rx-seq", NULL, can_rx_seq_set);
    object_property_add_bool(obj, "tcu-auto-reply", can_tcu_auto_reply_get,
                             can_tcu_auto_reply_set);
    object_property_add(obj, "tcu-state-reply", "int",
                        can_tcu_state_reply_get, can_tcu_state_reply_set,
                        NULL, NULL);
    object_property_add_bool(obj, "tcu-ready", can_tcu_ready_get,
                             can_tcu_ready_set);
    object_property_add_str(obj, "tcu-id", can_tcu_id_get, can_tcu_id_set);
    object_property_add_str(obj, "sim-id", can_tcu_sim_id_get,
                            can_tcu_sim_id_set);
    object_property_add_str(obj, "vin", can_tcu_vin_get, can_tcu_vin_set);
    object_property_add_str(obj, "tcu-sw-version", can_tcu_sw_version_get,
                            can_tcu_sw_version_set);
    object_property_add_str(obj, "tcu-hw-version", can_tcu_hw_version_get,
                            can_tcu_hw_version_set);
    object_property_add_str(obj, "can-log", NULL, can_log_set);
    object_property_add_str(obj, "can-replay", NULL, can_replay_set);
    memory_region_init_io(&s->iomem, obj, &can_ops, s, "renesas-can",
                          RENESAS_CAN_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription vmstate_renesas_can = {
    .name = "renesas-can",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(mb, RenesasCANState, CAN_MB_SIZE),
        VMSTATE_UINT8_ARRAY(mkr, RenesasCANState, CAN_MKR_SIZE),
        VMSTATE_UINT8_ARRAY(ctl, RenesasCANState, CAN_CTL_SIZE),
        VMSTATE_UINT8(mode, RenesasCANState),
        VMSTATE_BOOL(sleep, RenesasCANState),
        VMSTATE_END_OF_LIST()
    },
};

static void can_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Renesas CAN controller (R-Car Gen1)";
    dc->vmsd = &vmstate_renesas_can;
    rc->phases.hold = can_reset_hold;
}

static const TypeInfo renesas_can_types[] = {
    {
        .name          = TYPE_RENESAS_CAN,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RenesasCANState),
        .instance_init = can_init,
        .instance_finalize = can_finalize,
        .class_init    = can_class_init,
    },
};

DEFINE_TYPES(renesas_can_types)
