/*
 * QTest for the Clarion QY8 HPBIF3 playback sink and its paced DMA.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "qemu/bswap.h"
#include "libqtest.h"

#define RAM_BUF         0x08100000
#define RAM_BUF2        0x08200000
#define HPB_CH31        (0xFFC08000 + 31 * 0x40)
#define HPB_DSAR0       (HPB_CH31 + 0x00)
#define HPB_DDAR0       (HPB_CH31 + 0x04)
#define HPB_DTCR0       (HPB_CH31 + 0x08)
#define HPB_DSAR1       (HPB_CH31 + 0x0C)
#define HPB_DDAR1       (HPB_CH31 + 0x10)
#define HPB_DTCR1       (HPB_CH31 + 0x14)
#define HPB_DTCSR       (HPB_CH31 + 0x20)
#define HPB_DCR         (HPB_CH31 + 0x28)
#define HPB_DCMDR       (HPB_CH31 + 0x2C)
#define HPB_DSTPR       (HPB_CH31 + 0x30)
#define HPB_DSTSR       (HPB_CH31 + 0x34)
#define HPB_DACTSR0     0xFFC09024
#define HPB_HSRSTR31    (0xFFC09040 + 31 * 4)
#define HPB_DINTSR0     0xFFC0900C
#define HPB_DINTCR0     0xFFC09014
#define HPBIF3          0xFFDA3000
#define SRC3_IFSVR      0xFFD902E0

#define DCR_32BIT_TO_MODULE     ((2 << 8) | (1 << 5) | 2)
#define DCR_CT                  (1 << 18)
#define DCR_DIP                 (1 << 16)
#define DCMDR_DMEN              1
#define DCMDR_DNXT              2
#define DCMDR_DQEND             4
#define DSTPR_DMSTP             1
#define DSTSR_DMSTS             1
#define CH31_DONE               (1u << 31)
#define BLOCK                   4096
#define LONG_BLOCK              (8 * BLOCK)
#define MS                      1000000LL

static char *flash_path;

static QTestState *start(const char *opts)
{
    return qtest_initf("-machine clarion-qy8,board=g214%s -bios %s",
                       opts, flash_path);
}

/* A rising ramp, the same in both channels, starting at first. */
static void fill(QTestState *qts, uint32_t addr, unsigned words, unsigned first)
{
    g_autofree uint32_t *buf = g_new(uint32_t, words);
    unsigned i;

    for (i = 0; i < words; i++) {
        buf[i] = cpu_to_le32(0x00010001 * ((first + i) & 0x7fff));
    }
    qtest_memwrite(qts, addr, buf, words * 4);
}

static void send_block(QTestState *qts, unsigned words)
{
    qtest_writel(qts, HPB_DINTCR0, CH31_DONE);
    qtest_writel(qts, HPB_DSAR0, RAM_BUF);
    qtest_writel(qts, HPB_DDAR0, HPBIF3);
    qtest_writel(qts, HPB_DTCR0, words);
    qtest_writel(qts, HPB_DCR, DCR_32BIT_TO_MODULE);
    qtest_writel(qts, HPB_DCMDR, DCMDR_DMEN);
}

/* Frames taken in 50 ms must match the rate, and the end must wait. */
static void check_paced(QTestState *qts, unsigned rate)
{
    unsigned want = rate / 20, moved;

    send_block(qts, BLOCK);
    g_assert_cmpuint(qtest_readl(qts, HPB_DTCSR), ==, BLOCK);
    qtest_clock_step(qts, 50 * MS);
    moved = BLOCK - qtest_readl(qts, HPB_DTCSR);
    g_assert_cmpuint(moved, >=, want - 2);
    g_assert_cmpuint(moved, <=, want + 2);
    g_assert(!(qtest_readl(qts, HPB_DINTSR0) & CH31_DONE));

    qtest_clock_step(qts, 1000 * MS);
    g_assert_cmpuint(qtest_readl(qts, HPB_DTCSR), ==, 0);
    g_assert(qtest_readl(qts, HPB_DINTSR0) & CH31_DONE);
    /* Let the timer go slow, so the next block starts on a fresh tick. */
    qtest_clock_step(qts, 3000 * MS);
}

static void test_paced(void)
{
    QTestState *qts = start(",audiodev=snd0 -audiodev none,id=snd0");

    qtest_writel(qts, SRC3_IFSVR, 0x200000);
    check_paced(qts, 22050);
    qtest_writel(qts, SRC3_IFSVR, 0x400000);
    check_paced(qts, 44100);
    qtest_quit(qts);
}

static void test_rate_override(void)
{
    QTestState *qts = start(",audiodev=snd0,audio-rate=16000 "
                            "-audiodev none,id=snd0");

    qtest_writel(qts, SRC3_IFSVR, 0x200000);
    check_paced(qts, 16000);
    qtest_quit(qts);
}

/* With no audiodev= and -audio none, as libqtest runs it, the pace holds. */
static void test_no_audiodev(void)
{
    QTestState *qts = start("");

    qtest_writel(qts, SRC3_IFSVR, 0x200000);
    check_paced(qts, 22050);
    qtest_quit(qts);
}

typedef struct Ring {
    QTestState *qts;
    char *wav;
    unsigned handed;        /* blocks given to the DMA */
    unsigned done;          /* blocks it reported finished */
    unsigned frames;        /* frames given, which is also the ramp position */
} Ring;

static void ring_open(Ring *r)
{
    g_autofree char *opts = NULL;
    int fd = g_file_open_tmp("qy8-voice-XXXXXX.wav", &r->wav, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    opts = g_strdup_printf(",audiodev=snd0 -audiodev wav,id=snd0,path=%s",
                           r->wav);
    r->qts = start(opts);
    r->handed = r->done = r->frames = 0;
    qtest_writel(r->qts, SRC3_IFSVR, 0x200000);
}

/* Put the next block in the plane whose turn it is. */
static void ring_load(Ring *r, unsigned words)
{
    bool second = r->handed % 2;

    fill(r->qts, second ? RAM_BUF2 : RAM_BUF, words, 1 + r->frames);
    qtest_writel(r->qts, second ? HPB_DSAR1 : HPB_DSAR0,
                 second ? RAM_BUF2 : RAM_BUF);
    qtest_writel(r->qts, second ? HPB_DDAR1 : HPB_DDAR0, HPBIF3);
    qtest_writel(r->qts, second ? HPB_DTCR1 : HPB_DTCR0, words);
    r->handed++;
    r->frames += words;
}

/* Start the way WinCE does: both buffers full, then DMEN | DNXT. */
static void ring_start(Ring *r, unsigned first, unsigned second)
{
    ring_load(r, first);
    ring_load(r, second);
    qtest_writel(r->qts, HPB_DCR,
                 DCR_CT | DCR_DIP | DCR_32BIT_TO_MODULE);
    qtest_writel(r->qts, HPB_DCMDR, DCMDR_DMEN | DCMDR_DNXT);
}

static void ring_next(Ring *r, unsigned words)
{
    ring_load(r, words);
    qtest_writel(r->qts, HPB_DCMDR, DCMDR_DNXT);
}

/* Step until one more block is reported finished, or ms run out. */
static bool ring_wait(Ring *r, unsigned ms)
{
    unsigned t;

    for (t = 0; t < ms; t += 5) {
        qtest_clock_step(r->qts, 5 * MS);
        if (qtest_readl(r->qts, HPB_DINTSR0) & CH31_DONE) {
            qtest_writel(r->qts, HPB_DINTCR0, CH31_DONE);
            r->done++;
            return true;
        }
    }
    return false;
}

/*
 * The WAV must hold every frame in order from the first. The mixer doubles
 * 22050 Hz to the file's 44100, so each ramp value shows up twice.
 */
static void ring_close(Ring *r)
{
    g_autofree char *data = NULL;
    unsigned i, frames, want = 1;
    const int16_t *pcm;
    gsize len;

    qtest_clock_step(r->qts, 1000 * MS);
    qtest_quit(r->qts);

    g_assert(g_file_get_contents(r->wav, &data, &len, NULL));
    g_assert_cmpuint(len, >, 44);
    pcm = (const int16_t *)(data + 44);
    frames = (len - 44) / 4;
    for (i = 0; i < frames; i++) {
        unsigned v = le16_to_cpu(pcm[i * 2]);

        if (!v) {
            continue;
        }
        g_assert_cmpuint(v, >=, want - 1);
        g_assert_cmpuint(v, <=, want);
        want = v + 1;
    }
    g_assert_cmpuint(want - 1, >=, r->frames - 2);
    g_unlink(r->wav);
    g_free(r->wav);
}

/* A fresh stream: the first block must be the first thing played. */
static void test_ring_start(void)
{
    Ring r;
    int i;

    ring_open(&r);
    ring_start(&r, BLOCK, BLOCK);
    /* 4096 frames last 186 ms; an early end makes the driver send less. */
    g_assert(!ring_wait(&r, 150));
    for (i = 0; i < 4; i++) {
        g_assert(ring_wait(&r, 250));
        ring_next(&r, BLOCK);
    }
    g_assert(ring_wait(&r, 250));
    g_assert(ring_wait(&r, 250));
    g_assert_cmpuint(r.done, ==, r.handed);
    ring_close(&r);
}

/*
 * What a guest run did before it hung: a short block in mid-stream, then
 * nothing ready when the last full block ended. The guest hands over the
 * rest later with DNXT alone and waits for that block to finish. It must
 * finish on time however long the channel sat idle.
 */
static void test_ring_late_end(void)
{
    Ring r;

    ring_open(&r);
    ring_start(&r, BLOCK, BLOCK);
    g_assert(ring_wait(&r, 250));
    ring_next(&r, 1024);
    g_assert(ring_wait(&r, 250));
    ring_next(&r, BLOCK);
    g_assert(ring_wait(&r, 100));           /* the short block */
    g_assert(ring_wait(&r, 250));
    g_assert_cmpuint(r.done, ==, r.handed);

    qtest_clock_step(r.qts, 500 * MS);
    ring_next(&r, 2688);
    g_assert(ring_wait(&r, 150));

    qtest_clock_step(r.qts, 5000 * MS);
    ring_next(&r, 1000);
    g_assert(ring_wait(&r, 200));

    /* A stop and a new start plays plane 0 again. */
    qtest_writel(r.qts, HPB_DSTPR, DSTPR_DMSTP);
    r.handed = 0;
    ring_start(&r, 2000, 500);
    g_assert(ring_wait(&r, 150));
    g_assert(ring_wait(&r, 50));
    ring_close(&r);
}

static void ring_halt(Ring *r)
{
    qtest_writel(r->qts, HPB_DCMDR, DCMDR_DQEND);
    qtest_writel(r->qts, HPB_DSTPR, DSTPR_DMSTP);
}

/*
 * The end of a prompt as WinCE writes it: at one interrupt the driver queues
 * its short last buffer, and at the next it writes DQEND and DMSTP. By then
 * that buffer is the current set, so DQEND must send it, raise its interrupt
 * and leave the channel stopped, even if a reset follows.
 */
static void test_ring_halt(void)
{
    Ring r;
    int i;

    ring_open(&r);
    for (i = 0; i < 2; i++) {
        r.handed = 0;
        ring_start(&r, BLOCK, BLOCK);
        g_assert(ring_wait(&r, 250));
        ring_next(&r, BLOCK);
        g_assert(ring_wait(&r, 250));
        ring_next(&r, 3712);
        g_assert(ring_wait(&r, 250));
        g_assert_cmpuint(qtest_readl(r.qts, HPB_DTCSR), >, 3000);

        ring_halt(&r);
        g_assert_cmpuint(qtest_readl(r.qts, HPB_DTCSR), ==, 0);
        g_assert(!(qtest_readl(r.qts, HPB_DSTSR) & DSTSR_DMSTS));
        g_assert(!(qtest_readl(r.qts, HPB_DACTSR0) & CH31_DONE));
        g_assert(qtest_readl(r.qts, HPB_DINTSR0) & CH31_DONE);
        if (i) {
            qtest_writel(r.qts, HPB_HSRSTR31, 1);
            g_assert(!(qtest_readl(r.qts, HPB_DINTSR0) & CH31_DONE));
        } else {
            g_assert(ring_wait(&r, 5));
        }
        g_assert(!ring_wait(&r, 500));
    }
    ring_close(&r);
}

/*
 * A halt with a second buffer still queued sends only the current one, with
 * one interrupt; then a new start. The ramp would step back if the queued
 * buffer played.
 */
static void test_ring_restart(void)
{
    Ring r;

    ring_open(&r);
    ring_start(&r, BLOCK, BLOCK);
    qtest_clock_step(r.qts, 50 * MS);
    ring_halt(&r);
    r.frames -= BLOCK;
    g_assert(!(qtest_readl(r.qts, HPB_DSTSR) & DSTSR_DMSTS));
    g_assert(ring_wait(&r, 5));
    g_assert(!ring_wait(&r, 300));

    r.handed = 0;
    ring_start(&r, 1024, 1024);
    g_assert_cmpuint(qtest_readl(r.qts, HPB_DTCSR), ==, 1024);
    g_assert(ring_wait(&r, 100));
    g_assert(ring_wait(&r, 100));
    g_assert(!ring_wait(&r, 300));
    ring_close(&r);
}

/* DMSTP alone drops the rest of the set and raises no interrupt. */
static void test_ring_stop(void)
{
    Ring r;
    uint32_t left;

    ring_open(&r);
    ring_start(&r, BLOCK, BLOCK);
    qtest_clock_step(r.qts, 50 * MS);
    qtest_writel(r.qts, HPB_DSTPR, DSTPR_DMSTP);
    left = qtest_readl(r.qts, HPB_DTCSR);
    g_assert_cmpuint(left, >, 0);
    g_assert_cmpuint(left, <, BLOCK);
    g_assert(!(qtest_readl(r.qts, HPB_DSTSR) & DSTSR_DMSTS));
    g_assert(!(qtest_readl(r.qts, HPB_DINTSR0) & CH31_DONE));
    g_assert(!ring_wait(&r, 500));
    g_assert_cmpuint(qtest_readl(r.qts, HPB_DTCSR), ==, left);
    r.frames = BLOCK - left;

    /* The next prompt carries on the ramp, so a stray frame would show. */
    r.handed = 0;
    ring_start(&r, 1024, 1024);
    g_assert(ring_wait(&r, 100));
    g_assert(ring_wait(&r, 100));
    ring_close(&r);
}

int main(int argc, char **argv)
{
    int fd, ret;

    g_test_init(&argc, &argv, NULL);

    fd = g_file_open_tmp("qy8-flash-XXXXXX", &flash_path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, 64 * 1024 * 1024), ==, 0);
    close(fd);

    qtest_add_func("/clarion-hpbif/paced", test_paced);
    qtest_add_func("/clarion-hpbif/rate-override", test_rate_override);
    qtest_add_func("/clarion-hpbif/no-audiodev", test_no_audiodev);
    qtest_add_func("/clarion-hpbif/ring-start", test_ring_start);
    qtest_add_func("/clarion-hpbif/ring-late-end", test_ring_late_end);
    qtest_add_func("/clarion-hpbif/ring-halt", test_ring_halt);
    qtest_add_func("/clarion-hpbif/ring-restart", test_ring_restart);
    qtest_add_func("/clarion-hpbif/ring-stop", test_ring_stop);
    ret = g_test_run();

    g_unlink(flash_path);
    g_free(flash_path);
    return ret;
}
