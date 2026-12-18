/**
 * @file    oa_tc6.c
 * @brief   Portable driver for the OPEN Alliance TC6 "10BASE-T1x MAC-PHY
 *          Serial Interface" (OA-SPI). See oa_tc6.h for the API and
 *          docs/oa_tc6_driver_design.md for the design this file follows.
 *
 * Section references ("TC6 7.7") are to the OPEN Alliance TC6 v1.1
 * specification; "design 8.3" refers to docs/oa_tc6_driver_design.md.
 *
 * Locking: functions named *_locked expect tc6->ops_->lock to be held (when
 * the platform provides one). The lock is not recursive, so public functions
 * take it once and call only *_locked helpers. ops->event and
 * ops->vendor_setup are never called with the lock held.
 */
#include "oa_tc6.h"

#include <string.h>

/* ======================================================================== */
/* Compile-time checks                                                      */
/* ======================================================================== */

#define TC6_SASSERT(name, cond) typedef char tc6_sassert_##name[(cond) ? 1 : -1]

TC6_SASSERT(spi_buf_chunks, OA_TC6_SPI_BUF_CHUNKS >= 1U && OA_TC6_SPI_BUF_CHUNKS <= 255U);
TC6_SASSERT(ctrl_max_regs, OA_TC6_CTRL_MAX_REGS >= 3U && OA_TC6_CTRL_MAX_REGS <= 128U); /* IDVER..STDCAP */
TC6_SASSERT(tx_queue_len, OA_TC6_TX_QUEUE_LEN >= 1U && OA_TC6_TX_QUEUE_LEN <= 127U);
TC6_SASSERT(tx_frame_max, OA_TC6_TX_FRAME_MAX >= 60U && OA_TC6_TX_FRAME_MAX <= 65535U);
TC6_SASSERT(rx_queue_len, OA_TC6_RX_QUEUE_LEN >= 1U && OA_TC6_RX_QUEUE_LEN <= 255U);
TC6_SASSERT(rx_frame_max, OA_TC6_RX_FRAME_MAX >= 64U && OA_TC6_RX_FRAME_MAX <= 65535U);
/* Per dispatch each TX slot may produce TX_DONE/TX_DROPPED plus TX_TIMESTAMP; 8 more for RX_READY,
 * STATUS0, STATUS1, DEVICE_RESET, RECOVERED, FAILED. */
TC6_SASSERT(event_queue_len, OA_TC6_EVENT_QUEUE_LEN >= 2U * OA_TC6_TX_QUEUE_LEN + 8U &&
                             OA_TC6_EVENT_QUEUE_LEN <= 255U);
TC6_SASSERT(buf_align, OA_TC6_BUF_ALIGN >= 1U && (OA_TC6_BUF_ALIGN & (OA_TC6_BUF_ALIGN - 1U)) == 0U);

/* ======================================================================== */
/* Internal definitions                                                     */
/* ======================================================================== */

/* TX slot states */
#define TC6_TX_FREE         0U
#define TC6_TX_OWNED        1U   /* handed out by oa_tc6_tx_alloc() */
#define TC6_TX_QUEUED       2U   /* in the FIFO (sent > 0: in flight) */

/* RX slot states (struct oa_tc6_rx_frame.state_) */
#define TC6_RX_FREE         0U
#define TC6_RX_ASM          1U   /* being assembled */
#define TC6_RX_QUEUED       2U   /* complete, in the RX FIFO */
#define TC6_RX_HELD         3U   /* taken by oa_tc6_rx_get() */

/* Per-chunk TX record (tc6->xc_[]) */
#define TC6_XC_NONE         0xFFU
#define TC6_XC_EV           0x80U
#define TC6_XC_SLOT         0x7FU

#define TC6_POLL_1MS_US     1000U       /* reset / PHYID poll step */
#define TC6_MDIO_POLL_US    10U         /* MDIOACC TRDONE poll step */
#define TC6_MDIO_POLL_MAX   1000U       /* about 10 ms plus SPI time */
#define TC6_ETH_ZLEN        60U         /* minimum frame without FCS */
#define TC6_CREDITS_MAX     31U         /* footer TXC/RCA saturate at 31 */
#define TC6_TS_NS_MASK      0x3FFFFFFFUL

#define TC6_DEVICE_RESET    1           /* internal: status handling found RESETC */

/*
 * 32-bit TX timestamps (CONFIG0.FTSS = 0): TC6 v1.1 does not say whether
 * TTSCxL or TTSCxH holds the value. This driver uses TTSCxL (seconds in bits
 * 31..30, nanoseconds in 29..0). Set to 0 to use TTSCxH instead. This is the
 * only place that decides it (see tc6_tx_ts_decode()).
 */
#define TC6_TS32_IN_TTSCXL  1

/* STATUS0 bits after which the device dropped a TX frame (TC6 7.3.8, 7.5):
 * the frames still waiting for confirmation are resent. TXPE is not here: it
 * means a header the driver built was rejected (a driver bug, or the
 * repeated SV that closes a frame the driver gave up), and resending would
 * only repeat it. HDRE is ignored when a footer already reported the HDRB. */
#define TC6_ST0_TX_LOST     (OA_TC6_STATUS0_TXBOE | OA_TC6_STATUS0_TXBUE | OA_TC6_STATUS0_LOFE | \
                             OA_TC6_STATUS0_HDRE)

/* STATUS0 bits that are level sensitive and read-only: one-shot masked. */
#define TC6_ST0_ONESHOT     OA_TC6_STATUS0_PHYINT

#define TC6_STABLE_XFERS    64U         /* error-free data transactions that end a recovery series */

/** Outcome of one data transaction. */
struct tc6_xr {
    bool spi_err;       /* ops->spi_xfer() failed */
    bool parity_err;    /* at least one footer with bad parity */
    bool hdrb;          /* a footer reported a bad header */
    bool sync0;         /* a footer showed SYNC = 0 */
    bool moved;         /* frame data went in either direction */
    bool cause;         /* a good footer showed RCA > 0 or EXST, or TXC came back from 0 */
};

/* ======================================================================== */
/* Small helpers                                                            */
/* ======================================================================== */

static uint32_t tc6_get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void tc6_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/** 1 when v has an odd number of bits set. */
static uint32_t tc6_xor_fold(uint32_t v)
{
    v ^= v >> 16;
    v ^= v >> 8;
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return v & 1U;
}

/** Set bit 0 of a header so the word has odd parity (TC6 8.5.2, CRC1:
 *  P = 1 when bits 31..1 hold an even number of ones). */
static uint32_t tc6_parity(uint32_t w)
{
    w &= ~(uint32_t)1U;
    return w | (tc6_xor_fold(w) ^ 1U);
}

/** A footer is good when the whole word, P included, has odd parity. */
static bool tc6_parity_ok(uint32_t w)
{
    return tc6_xor_fold(w) == 1U;
}

static bool tc6_valid(const struct oa_tc6 *tc6)
{
    return tc6 != NULL && tc6->ops_ != NULL;
}

static void tc6_lock(struct oa_tc6 *tc6)
{
    if (tc6->ops_->lock != NULL) {
        tc6->ops_->lock(tc6->user_);
    }
}

static void tc6_unlock(struct oa_tc6 *tc6)
{
    if (tc6->ops_->unlock != NULL) {
        tc6->ops_->unlock(tc6->user_);
    }
}

static void tc6_notify(struct oa_tc6 *tc6)
{
    if (tc6->ops_->notify != NULL) {
        tc6->ops_->notify(tc6->user_);
    }
}

static void tc6_irq_enable(struct oa_tc6 *tc6, bool en)
{
    if (tc6->ops_->irq_enable != NULL) {
        tc6->ops_->irq_enable(tc6->user_, en);
    }
}

/** True while IRQn is low; false when unknown (no ops->irq_asserted). */
static bool tc6_pin_asserted(struct oa_tc6 *tc6)
{
    return tc6->ops_->irq_asserted != NULL && tc6->ops_->irq_asserted(tc6->user_) != 0;
}

static unsigned tc6_min(unsigned a, unsigned b)
{
    return a < b ? a : b;
}

static void tc6_delay_unlocked(struct oa_tc6 *tc6, uint32_t us)
{
    tc6_unlock(tc6);
    tc6->ops_->delay_us(tc6->user_, us);
    tc6_lock(tc6);
}

/** A start sequence (user start or recovery) was overtaken by
 *  oa_tc6_stop() or another oa_tc6_start(). Lock held. */
static bool tc6_start_aborted(const struct oa_tc6 *tc6)
{
    return tc6->gen_ != tc6->start_gen_;
}

/* ======================================================================== */
/* Event queue                                                              */
/* ======================================================================== */

static struct oa_tc6_event *tc6_ev_at(struct oa_tc6 *tc6, unsigned i)
{
    return &tc6->ev_[(tc6->ev_head_ + i) % OA_TC6_EVENT_QUEUE_LEN];
}

static bool tc6_ev_is_status(enum oa_tc6_event_type t)
{
    return t == OA_TC6_EV_STATUS0 || t == OA_TC6_EV_STATUS1;
}

static void tc6_ev_remove_at(struct oa_tc6 *tc6, unsigned i)
{
    for (; i + 1U < tc6->ev_count_; i++) {
        *tc6_ev_at(tc6, i) = *tc6_ev_at(tc6, i + 1U);
    }
    tc6->ev_count_--;
}

/** The queue is full. Merge status events to make room. Returns true when a
 *  slot was freed, false when the new event was merged or has to be lost. */
static bool tc6_ev_make_room(struct oa_tc6 *tc6, enum oa_tc6_event_type type, uint32_t value)
{
    unsigned i;
    unsigned j;

    tc6->stats_.events_lost++;
    if (tc6_ev_is_status(type)) {
        for (i = 0U; i < tc6->ev_count_; i++) {
            if (tc6_ev_at(tc6, i)->type == type) {
                tc6_ev_at(tc6, i)->value |= value;
                return false;
            }
        }
    }
    /* Merge the oldest pair of status events of one type. */
    for (i = 0U; i < tc6->ev_count_; i++) {
        struct oa_tc6_event *a = tc6_ev_at(tc6, i);
        if (!tc6_ev_is_status(a->type)) {
            continue;
        }
        for (j = i + 1U; j < tc6->ev_count_; j++) {
            if (tc6_ev_at(tc6, j)->type == a->type) {
                a->value |= tc6_ev_at(tc6, j)->value;
                tc6_ev_remove_at(tc6, j);
                return true;
            }
        }
    }
    return false;
}

static bool tc6_ev_push(struct oa_tc6 *tc6, enum oa_tc6_event_type type, int32_t code, uint32_t value,
                        void *cookie, const struct oa_tc6_timestamp *ts)
{
    struct oa_tc6_event *e;

    if (tc6->ev_count_ >= OA_TC6_EVENT_QUEUE_LEN && !tc6_ev_make_room(tc6, type, value)) {
        return false;
    }
    e = tc6_ev_at(tc6, tc6->ev_count_);
    memset(e, 0, sizeof(*e));
    e->type = type;
    e->code = code;
    e->value = value;
    e->cookie = cookie;
    if (ts != NULL) {
        e->ts = *ts;
    }
    tc6->ev_count_++;
    return true;
}

/** Deliver queued events to ops->event without the lock. Takes the lock. */
static void tc6_dispatch(struct oa_tc6 *tc6)
{
    struct oa_tc6_event ev;

    tc6_lock(tc6);
    if (tc6->dispatching_) {
        /* Called from inside an event callback: the outer loop delivers. */
        tc6_unlock(tc6);
        return;
    }
    tc6->dispatching_ = true;
    while (tc6->ev_count_ > 0U) {
        ev = tc6->ev_[tc6->ev_head_];
        tc6->ev_head_ = (uint8_t)((tc6->ev_head_ + 1U) % OA_TC6_EVENT_QUEUE_LEN);
        tc6->ev_count_--;
        if (ev.type == OA_TC6_EV_RX_READY) {
            tc6->rx_ready_queued_ = false;
        }
        tc6_unlock(tc6);
        if (tc6->ops_->event != NULL) {
            tc6->ops_->event(tc6->user_, &ev);
        }
        tc6_lock(tc6);
    }
    tc6->dispatching_ = false;
    tc6_unlock(tc6);
}

/* ======================================================================== */
/* Control path (TC6 7.4)                                                   */
/* ======================================================================== */

static uint32_t tc6_ctrl_header(bool wr, uint32_t reg, unsigned n)
{
    uint32_t hdr = (uint32_t)((wr ? OA_TC6_CTRL_WNR : 0UL)            /* DNC = 0, HDRB = 0, AID = 0 */
                 | (OA_TC6_REG_MMS(reg) << OA_TC6_CTRL_MMS_SHIFT)
                 | (OA_TC6_REG_ADDR(reg) << OA_TC6_CTRL_ADDR_SHIFT)
                 | ((uint32_t)(n - 1U) << OA_TC6_CTRL_LEN_SHIFT));
    return tc6_parity(hdr);
}

/**
 * One control command in one CSn assertion, no retry.
 * Length = 4 + 4*N*(2 if protected) + 4 bytes (TC6 7.4.2/7.4.3, Fig. 13/14):
 * MISO lags MOSI by one word. The host sends zeros after the header on reads
 * and in the trailing word. AID is never set (address auto-increment), so
 * multi-register commands also work on devices without AID support.
 */
static int tc6_ctrl_once_locked(struct oa_tc6 *tc6, bool wr, uint32_t reg, const uint32_t *wv,
                                uint32_t *rv, unsigned n, bool prot)
{
    uint8_t *tx = tc6->ctrl_tx_;
    uint8_t *rx = tc6->ctrl_rx_;
    const unsigned step = prot ? 2U : 1U;
    const unsigned words = 2U + n * step;
    const size_t len = (size_t)words * 4U;
    const uint32_t hdr = tc6_ctrl_header(wr, reg, n);
    unsigned k;

    memset(tx, 0, len);
    tc6_put_be32(tx, hdr);
    if (wr) {
        for (k = 0U; k < n; k++) {
            tc6_put_be32(&tx[4U + 4U * k * step], wv[k]);
            if (prot) {
                /* TC6 7.4.4: each data word is followed by its ones' complement. */
                tc6_put_be32(&tx[8U + 4U * k * step], ~wv[k]);
            }
        }
    }
    tc6->stats_.ctrl_xfers++;
    if (tc6->ops_->spi_xfer(tc6->user_, tx, rx, len) < 0) {
        tc6->stats_.spi_errors++;
        return OA_TC6_E_IO;
    }
    /* TC6 7.4.1: MISO word 0 is stale and is discarded; word 1 echoes the
     * header. A header-bad reply (HDRB set: 0xC0000001 on v1.1, 0x40000000 on
     * v1.0 devices, TC6 7.5.1) and an idle bus never match it. */
    if (tc6_get_be32(&rx[4]) != hdr) {
        return OA_TC6_E_PROTO;
    }
    if (wr) {
        /* TC6 7.4.2: the written data is echoed; a protected-mode data error
         * (CDPE) is not corrected in the echo, so a mismatch shows it. */
        for (k = 1U; k + 1U < words; k++) {
            if (tc6_get_be32(&rx[4U * (k + 1U)]) != tc6_get_be32(&tx[4U * k])) {
                return OA_TC6_E_PROTO;
            }
        }
    } else {
        for (k = 0U; k < n; k++) {
            uint32_t v = tc6_get_be32(&rx[8U + 4U * k * step]);
            if (prot && v != ~tc6_get_be32(&rx[12U + 4U * k * step])) {
                return OA_TC6_E_PROTO;
            }
            rv[k] = v;
        }
    }
    return OA_TC6_OK;
}

/** One control command in the active protection mode, with cfg.ctrl_retries
 *  extra attempts. */
static int tc6_ctrl_locked(struct oa_tc6 *tc6, bool wr, uint32_t reg, const uint32_t *wv,
                           uint32_t *rv, unsigned n)
{
    unsigned attempt;
    int r = OA_TC6_E_IO;

    for (attempt = 0U; attempt <= tc6->cfg_.ctrl_retries; attempt++) {
        if (attempt > 0U) {
            tc6->stats_.ctrl_retries++;
        }
        r = tc6_ctrl_once_locked(tc6, wr, reg, wv, rv, n, tc6->info_.prote_active);
        if (r == OA_TC6_OK) {
            return OA_TC6_OK;
        }
        tc6->stats_.ctrl_errors++;
    }
    return r;
}

static int tc6_rd_locked(struct oa_tc6 *tc6, uint32_t reg, uint32_t *val)
{
    return tc6_ctrl_locked(tc6, false, reg, NULL, val, 1U);
}

static int tc6_wr_locked(struct oa_tc6 *tc6, uint32_t reg, uint32_t val)
{
    return tc6_ctrl_locked(tc6, true, reg, &val, NULL, 1U);
}

/**
 * Find the device's control protection mode (design 9): read CONFIG0 with
 * the protected length (16 bytes). A protected device returns the value and
 * its complement. An unprotected one returns the value and then something
 * else: it takes the third MOSI word (zero, bad parity) as the next header
 * and answers with the header-bad word; the HDRE/LOFE it sets are cleared by
 * the soft reset / STATUS0 clear that follow. The echo tells whether anything
 * answered at all.
 */
static int tc6_detect_once_locked(struct oa_tc6 *tc6, bool *prot)
{
    uint8_t *tx = tc6->ctrl_tx_;
    uint8_t *rx = tc6->ctrl_rx_;
    const uint32_t hdr = tc6_ctrl_header(false, OA_TC6_REG_CONFIG0, 1U);
    uint32_t v;

    memset(tx, 0, 16U);
    tc6_put_be32(tx, hdr);
    tc6->stats_.ctrl_xfers++;
    if (tc6->ops_->spi_xfer(tc6->user_, tx, rx, 16U) < 0) {
        tc6->stats_.spi_errors++;
        return OA_TC6_E_IO;
    }
    if (tc6_get_be32(&rx[4]) != hdr) {
        return OA_TC6_E_PROTO;
    }
    v = tc6_get_be32(&rx[8]);
    *prot = tc6_get_be32(&rx[12]) == ~v;
    return OA_TC6_OK;
}

static int tc6_detect_locked(struct oa_tc6 *tc6, unsigned attempts, bool *prot)
{
    unsigned a;
    int r = OA_TC6_E_IO;

    for (a = 0U; a < attempts; a++) {
        r = tc6_detect_once_locked(tc6, prot);
        if (r == OA_TC6_OK) {
            tc6->info_.prote_active = *prot;
            return OA_TC6_OK;
        }
        tc6->stats_.ctrl_errors++;
    }
    return r;
}

/* ======================================================================== */
/* TX queue                                                                 */
/* ======================================================================== */

static struct oa_tc6_tx_slot_ *tc6_tx_at(struct oa_tc6 *tc6, unsigned p)
{
    return &tc6->tx_[tc6->tx_fifo_[(tc6->tx_head_ + p) % OA_TC6_TX_QUEUE_LEN]];
}

/*
 * TX FIFO layout (commit order):
 *   [0, tx_ok_)        fully sent, confirmed by a later good footer, waiting
 *                      only for the STATUS0 read of an EXST (provisional);
 *   [tx_ok_, tx_prov_) fully sent, no good footer at or after the EV chunk yet;
 *   [tx_prov_, count)  not fully sent; at most the first one has sent > 0.
 * A frame is reported TX_DONE when it is confirmed and no EXST is pending
 * (design 8.3).
 */

/** Remove FIFO entry p and report it as dropped. */
static void tc6_tx_drop_at(struct oa_tc6 *tc6, unsigned p, int32_t code)
{
    struct oa_tc6_tx_slot_ *t = tc6_tx_at(tc6, p);
    unsigned i;

    (void)tc6_ev_push(tc6, OA_TC6_EV_TX_DROPPED, code, 0U, t->cookie, NULL);
    tc6->stats_.tx_dropped++;
    if (t->tsc != 0U) {
        tc6->ts_busy_ = (uint8_t)(tc6->ts_busy_ & ~(1U << (t->tsc - 1U)));
    }
    t->state = (uint8_t)TC6_TX_FREE;
    for (i = p; i + 1U < tc6->tx_count_; i++) {
        tc6->tx_fifo_[(tc6->tx_head_ + i) % OA_TC6_TX_QUEUE_LEN] =
            tc6->tx_fifo_[(tc6->tx_head_ + i + 1U) % OA_TC6_TX_QUEUE_LEN];
    }
    tc6->tx_count_--;
    if (p < tc6->tx_ok_) {
        tc6->tx_ok_--;
    }
    if (p < tc6->tx_prov_) {
        tc6->tx_prov_--;
    }
}

/**
 * Drop every queued frame. The device may still hold the start of a frame
 * the driver gave up; the SV of the next frame closes it there (the device
 * drops the partial frame and reports TXPE, TC6 7.3.8.1). stop/start/FAILED
 * are followed by a soft reset before data flows again anyway.
 */
static void tc6_tx_drop_all(struct oa_tc6 *tc6, int32_t code)
{
    while (tc6->tx_count_ > 0U) {
        tc6_tx_drop_at(tc6, 0U, code);
    }
    tc6->tx_prov_ = 0U;
    tc6->tx_ok_ = 0U;
    tc6->ts_busy_ = 0U;
}

/** Report the confirmed frames (tx_ok_) as TX_DONE. Call only when no
 *  EXST is pending. */
static void tc6_tx_confirm(struct oa_tc6 *tc6)
{
    while (tc6->tx_ok_ > 0U) {
        struct oa_tc6_tx_slot_ *t = tc6_tx_at(tc6, 0U);
        tc6->stats_.tx_frames++;
        tc6->stats_.tx_bytes += t->len;
        (void)tc6_ev_push(tc6, OA_TC6_EV_TX_DONE, 0, 0U, t->cookie, NULL);
        t->state = (uint8_t)TC6_TX_FREE;
        tc6->tx_head_ = (uint8_t)((tc6->tx_head_ + 1U) % OA_TC6_TX_QUEUE_LEN);
        tc6->tx_count_--;
        tc6->tx_ok_--;
        tc6->tx_prov_--;
    }
}

/** Restart FIFO entry p from its first byte. With count, it is a resend:
 *  past cfg.tx_retries the frame is dropped instead (returns false). */
static bool tc6_tx_resend_at(struct oa_tc6 *tc6, unsigned p, bool count)
{
    struct oa_tc6_tx_slot_ *t = tc6_tx_at(tc6, p);

    t->sent = 0U;
    if (!count) {
        return true;
    }
    tc6->stats_.tx_resends++;
    if (t->resends >= tc6->cfg_.tx_retries) {
        tc6_tx_drop_at(tc6, p, OA_TC6_E_PROTO);
        return false;
    }
    t->resends++;
    return true;
}

/**
 * HDRB or SPI failure: the device dropped (or may have dropped) the frame in
 * progress and ignored the later chunks (TC6 7.5.1). Restart every frame that
 * is not fully sent and confirmable from its first byte. Frames already fully
 * sent before the first bad chunk are left alone.
 */
static void tc6_tx_rewind_locked(struct oa_tc6 *tc6)
{
    unsigned p = tc6->tx_prov_;

    while (p < tc6->tx_count_) {
        if (tc6_tx_at(tc6, p)->sent == 0U || tc6_tx_resend_at(tc6, p, true)) {
            p++;
        }
    }
}

/**
 * STATUS0 says a TX frame was lost (TXBOE, TXBUE, LOFE, HDRE): resend the
 * frames that wait for confirmation. The frame in progress after them is
 * restarted too, without counting it as a resend: the repeated SV of the
 * resend cuts it off in the device anyway. A frame still in progress is not
 * rewound otherwise (design 8.5).
 */
static void tc6_tx_resend_provisional(struct oa_tc6 *tc6)
{
    unsigned n = tc6->tx_prov_;
    unsigned p = 0U;

    if (n == 0U) {
        return;
    }
    tc6->tx_prov_ = 0U;
    tc6->tx_ok_ = 0U;
    while (n > 0U) {
        n--;
        if (tc6_tx_resend_at(tc6, p, true)) {
            p++;
        }
    }
    if (p < tc6->tx_count_ && tc6_tx_at(tc6, p)->sent > 0U) {
        (void)tc6_tx_resend_at(tc6, p, false);
    }
}

/** Chunks with DV = 1 the frames not yet fully sent need, at most limit.
 *  Every frame starts in a new chunk (no TX concatenation). */
static unsigned tc6_tx_plan(struct oa_tc6 *tc6, unsigned limit)
{
    const unsigned cps = tc6->cfg_.chunk_size;
    unsigned p;
    unsigned n = 0U;

    for (p = tc6->tx_prov_; p < tc6->tx_count_ && n < limit; p++) {
        const struct oa_tc6_tx_slot_ *t = tc6_tx_at(tc6, p);
        unsigned rem = (unsigned)t->len - (unsigned)t->sent;
        n += (rem + cps - 1U) / cps;
    }
    return tc6_min(n, limit);
}

static int tc6_tx_slot_of(const struct oa_tc6 *tc6, const uint8_t *buf)
{
    unsigned i;

    for (i = 0U; i < OA_TC6_TX_QUEUE_LEN; i++) {
        if (buf == tc6->tx_[i].data) {
            return (int)i;
        }
    }
    return -1;
}

/* ======================================================================== */
/* RX assembler (design 8.4)                                                */
/* ======================================================================== */

static unsigned tc6_rx_free_slots(const struct oa_tc6 *tc6)
{
    unsigned i;
    unsigned n = 0U;

    for (i = 0U; i < OA_TC6_RX_QUEUE_LEN; i++) {
        if (tc6->rx_[i].state_ == TC6_RX_FREE) {
            n++;
        }
    }
    return n;
}

/**
 * RX chunks the next transaction may read with NORX = 0. Each chunk can
 * start at most one new frame, so reading no more chunks than free slots
 * guarantees a slot for every frame that starts (design 7.2, 8.4). While a
 * frame is being assembled, one chunk is always allowed: otherwise a caller
 * that holds every other slot until that frame completes would deadlock. If
 * that chunk ends the frame and starts the next one (4*SWO > EBO), the start
 * goes to rx_stash_ and moves to a slot when one is free (tc6_rx_unstash);
 * while it waits, rx_cur_ is -1 and no slot is free, so nothing more is read.
 */
static unsigned tc6_rx_room(const struct oa_tc6 *tc6)
{
    unsigned n = tc6_rx_free_slots(tc6);

    if (n == 0U && tc6->rx_cur_ >= 0) {
        n = 1U;
    }
    return n;
}

/** Drop the frame being assembled (if any). rx_cur_ = -1 is both "idle" and
 *  "discard" (design 8.4): chunks without SV are ignored until the next SV. */
static void tc6_rx_drop(struct oa_tc6 *tc6, uint32_t *counter)
{
    if (tc6->rx_cur_ >= 0) {
        tc6->rx_[tc6->rx_cur_].state_ = (uint8_t)TC6_RX_FREE;
        if (counter != NULL) {
            (*counter)++;
        }
    }
    if (tc6->rx_stashed_) {
        /* The stashed start is an open frame too (it never holds an EV). */
        tc6->rx_stashed_ = false;
        if (counter != NULL) {
            (*counter)++;
        }
    }
    tc6->rx_cur_ = -1;
    tc6->rx_ts_need_ = 0U;
}

/** Error on the RX path (parity, HDRB, SYNC, SPI): rx_drop_proto. */
static void tc6_rx_abort(struct oa_tc6 *tc6)
{
    tc6_rx_drop(tc6, &tc6->stats_.rx_drop_proto);
}

static void tc6_rx_start(struct oa_tc6 *tc6, uint32_t ftr)
{
    struct oa_tc6_rx_frame *f;
    unsigned i;

    if (tc6->rx_cur_ >= 0) {
        /* SV again before EV: the open frame is broken. */
        tc6_rx_abort(tc6);
    }
    tc6->rx_ts_need_ = 0U;
    for (i = 0U; i < OA_TC6_RX_QUEUE_LEN; i++) {
        if (tc6->rx_[i].state_ == TC6_RX_FREE) {
            break;
        }
    }
    if (i == OA_TC6_RX_QUEUE_LEN) {
        /* Discard this frame's chunks until EV; parsing continues. */
        tc6->stats_.rx_drop_nobuf++;
        tc6->rx_cur_ = -1;
        return;
    }
    f = &tc6->rx_[i];
    f->state_ = (uint8_t)TC6_RX_ASM;
    f->len = 0U;
    f->vs = (uint8_t)OA_TC6_FTR_VS(ftr);
    f->flags = 0U;
    f->ts.sec = 0U;
    f->ts.nsec = 0U;
    tc6->rx_cur_ = (int16_t)i;
    if ((ftr & OA_TC6_FTR_RTSA) != 0U) {
        /* TC6 7.8.1: SV/SWO point to the timestamp, the frame follows it.
         * It may continue into the next chunk. */
        tc6->rx_ts_len_ = (uint8_t)(tc6->cfg_.timestamps == OA_TC6_TS_64 ? 8U : 4U);
        tc6->rx_ts_need_ = tc6->rx_ts_len_;
        tc6->rx_ts_rtsp_ = (uint8_t)((ftr & OA_TC6_FTR_RTSP) != 0U ? 1U : 0U);
    }
}

static void tc6_rx_ts_done(struct oa_tc6 *tc6, struct oa_tc6_rx_frame *f)
{
    const uint32_t w0 = tc6_get_be32(&tc6->rx_ts_raw_[0]);
    uint32_t ones;

    if (tc6->rx_ts_len_ == 8U) {
        const uint32_t w1 = tc6_get_be32(&tc6->rx_ts_raw_[4]);
        f->ts.sec = w0;                         /* 64-bit: bits 63..32 = seconds */
        f->ts.nsec = w1 & TC6_TS_NS_MASK;       /* bits 29..0 = nanoseconds */
        ones = tc6_xor_fold(w0 ^ w1);
    } else {
        f->ts.sec = w0 >> 30;                   /* 32-bit: bits 31..30 = seconds */
        f->ts.nsec = w0 & TC6_TS_NS_MASK;
        ones = tc6_xor_fold(w0);
    }
    f->flags = (uint8_t)(f->flags | OA_TC6_RXF_TS);
    /* RTSP: odd parity over the 32/64-bit timestamp (TC6 7.3.7, 8.5.2). */
    if ((ones ^ tc6->rx_ts_rtsp_) != 1U) {
        f->flags = (uint8_t)(f->flags | OA_TC6_RXF_TS_PERR);
    }
}

/** Append n payload bytes to the open frame (timestamp bytes first). */
static void tc6_rx_append(struct oa_tc6 *tc6, const uint8_t *p, unsigned n)
{
    struct oa_tc6_rx_frame *f;

    if (tc6->rx_cur_ < 0) {
        return; /* idle or discarding */
    }
    f = &tc6->rx_[tc6->rx_cur_];
    while (n > 0U && tc6->rx_ts_need_ > 0U) {
        tc6->rx_ts_raw_[tc6->rx_ts_len_ - tc6->rx_ts_need_] = *p;
        p++;
        n--;
        tc6->rx_ts_need_--;
        if (tc6->rx_ts_need_ == 0U) {
            tc6_rx_ts_done(tc6, f);
        }
    }
    if (n == 0U) {
        return;
    }
    if ((unsigned)f->len + n > OA_TC6_RX_FRAME_MAX) {
        tc6_rx_drop(tc6, &tc6->stats_.rx_drop_oversize);
        return;
    }
    memcpy(&f->data[f->len], p, n);
    f->len = (uint16_t)(f->len + n);
}

static void tc6_rx_finish(struct oa_tc6 *tc6, bool fd)
{
    struct oa_tc6_rx_frame *f;

    if (tc6->rx_cur_ < 0) {
        /* EV without an open frame: the end of a dropped frame, or the
         * DV=1/EV=1/FD=1 report of a frame cut off by an error (TC6 7.5.1). */
        return;
    }
    f = &tc6->rx_[tc6->rx_cur_];
    if (tc6->rx_ts_need_ > 0U) {
        tc6_rx_abort(tc6); /* ended inside its timestamp */
        return;
    }
    if (fd) {
        /* TC6 7.3.7: FD on the EV chunk: drop the frame ending here. */
        tc6->stats_.rx_drop_fd++;
        if (!tc6->cfg_.rx_keep_dropped) {
            tc6_rx_drop(tc6, NULL);
            return;
        }
        f->flags = (uint8_t)(f->flags | OA_TC6_RXF_FD);
    }
    if (tc6->cfg_.rx_strip_fcs) {
        if (f->len < 4U) {
            tc6_rx_abort(tc6);
            return;
        }
        f->len = (uint16_t)(f->len - 4U);
    }
    if (f->len == 0U) {
        tc6_rx_abort(tc6);
        return;
    }
    f->state_ = (uint8_t)TC6_RX_QUEUED;
    tc6->rx_fifo_[(tc6->rx_head_ + tc6->rx_count_) % OA_TC6_RX_QUEUE_LEN] = (uint8_t)tc6->rx_cur_;
    tc6->rx_count_++;
    tc6->stats_.rx_frames++;
    tc6->stats_.rx_bytes += f->len;
    tc6->rx_cur_ = -1;
    if (!tc6->rx_ready_queued_ && tc6_ev_push(tc6, OA_TC6_EV_RX_READY, 0, 0U, NULL, NULL)) {
        tc6->rx_ready_queued_ = true; /* one RX_READY per dispatch */
    }
}

/** One RX chunk with DV = 1 and a good footer (design 8.4 table). */
static void tc6_rx_chunk(struct oa_tc6 *tc6, const uint8_t *p, uint32_t ftr)
{
    const unsigned cps = tc6->cfg_.chunk_size;
    const bool sv = (ftr & OA_TC6_FTR_SV) != 0U;
    const bool ev = (ftr & OA_TC6_FTR_EV) != 0U;
    const bool fd = (ftr & OA_TC6_FTR_FD) != 0U;
    const unsigned s = 4U * (unsigned)OA_TC6_FTR_SWO(ftr);
    const unsigned ebo = (unsigned)OA_TC6_FTR_EBO(ftr);

    if ((sv && s >= cps) || (ev && ebo >= cps)) {
        tc6_rx_abort(tc6); /* offsets outside this chunk size */
        return;
    }
    if (sv && ev && s > ebo) {
        /* End of the open frame, then the start of the next one in the same
         * chunk (TC6 7.3.7: valid when 4*SWO > EBO). */
        tc6_rx_append(tc6, p, ebo + 1U);
        tc6_rx_finish(tc6, fd);
        if (tc6_rx_free_slots(tc6) == 0U && !tc6->rx_stashed_ && cps - s <= sizeof(tc6->rx_stash_)) {
            /* The extra chunk of tc6_rx_room: keep the start until a slot
             * is free. */
            memcpy(tc6->rx_stash_, &p[s], cps - s);
            tc6->rx_stash_n_ = (uint8_t)(cps - s);
            tc6->rx_stash_ftr_ = ftr;
            tc6->rx_stashed_ = true;
            return;
        }
        tc6_rx_start(tc6, ftr);
        tc6_rx_append(tc6, &p[s], cps - s);
    } else if (sv && ev) {
        /* A whole frame in one chunk (an open frame is dropped). */
        tc6_rx_start(tc6, ftr);
        tc6_rx_append(tc6, &p[s], ebo + 1U - s);
        tc6_rx_finish(tc6, fd);
    } else if (sv) {
        tc6_rx_start(tc6, ftr);
        tc6_rx_append(tc6, &p[s], cps - s);
    } else if (ev) {
        tc6_rx_append(tc6, p, ebo + 1U);
        tc6_rx_finish(tc6, fd);
    } else {
        tc6_rx_append(tc6, p, cps);
    }
}

/** Move a stashed frame start (tc6_rx_room) into a free slot, if any. */
static void tc6_rx_unstash(struct oa_tc6 *tc6)
{
    if (tc6->rx_stashed_ && tc6->rx_cur_ < 0 && tc6_rx_free_slots(tc6) > 0U) {
        tc6->rx_stashed_ = false;
        tc6_rx_start(tc6, tc6->rx_stash_ftr_);
        tc6_rx_append(tc6, tc6->rx_stash_, tc6->rx_stash_n_);
    }
}

/* ======================================================================== */
/* Data transaction (design 8.2, 8.3)                                       */
/* ======================================================================== */

/**
 * Build n chunks (the first n_dv carry frame data; chunks from index rx_ok on
 * have NORX = 1), do one SPI transaction and check every footer, in order:
 * parity, HDRB, SYNC, EXST, TXC/RCA, DV (design 8.3).
 */
static void tc6_data_xfer_locked(struct oa_tc6 *tc6, unsigned n, unsigned n_dv, unsigned rx_ok,
                                 struct tc6_xr *xr)
{
    const unsigned cps = tc6->cfg_.chunk_size;
    const unsigned csz = cps + 4U;
    const unsigned txc_before = tc6->txc_;
    unsigned credits = n_dv;
    unsigned p = tc6->tx_prov_; /* frames before it are fully sent */
    unsigned i;
    unsigned first_bad = n;
    int last_good = -1;
    int bad_run = -1;
    bool txc_exact = true;
    uint32_t good_ftr = 0U;

    memset(xr, 0, sizeof(*xr));
    tc6->need_footer_ = false;

    for (i = 0U; i < n; i++) {
        uint8_t *c = &tc6->spi_tx_[i * csz];
        uint32_t hdr = OA_TC6_HDR_DNC; /* SEQ = 0: not used (TC6 7.3.6) */

        tc6->xc_[i] = (uint8_t)TC6_XC_NONE;
        if (i >= rx_ok) {
            /* TC6 7.3.6 NORX: the device keeps its RX data for later. */
            hdr |= OA_TC6_HDR_NORX;
        }
        if (credits > 0U && p < tc6->tx_count_) {
            const uint8_t s = tc6->tx_fifo_[(tc6->tx_head_ + p) % OA_TC6_TX_QUEUE_LEN];
            struct oa_tc6_tx_slot_ *t = &tc6->tx_[s];
            unsigned take = tc6_min((unsigned)t->len - (unsigned)t->sent, cps);

            hdr |= OA_TC6_HDR_DV | ((uint32_t)(t->vs & 3U) << OA_TC6_HDR_VS_SHIFT);
            if (t->sent == 0U) {
                /* Every frame starts at SWO = 0 of a new chunk. TSC is valid
                 * only on the SV chunk (TC6 7.3.6, 7.8.2). */
                hdr |= OA_TC6_HDR_SV;
                if (t->tsc != 0U) {
                    hdr |= (uint32_t)t->tsc << OA_TC6_HDR_TSC_SHIFT;
                    tc6->ts_cookie_[t->tsc - 1U] = t->cookie;
                }
            }
            memcpy(&c[4], &t->data[t->sent], take);
            if (take < cps) {
                memset(&c[4U + take], 0, cps - take); /* bytes after EBO are zero */
            }
            t->sent = (uint16_t)(t->sent + take);
            if (t->sent >= t->len) {
                hdr |= OA_TC6_HDR_EV | ((uint32_t)(take - 1U) << OA_TC6_HDR_EBO_SHIFT);
                tc6->xc_[i] = (uint8_t)(s | TC6_XC_EV);
                p++; /* no concatenation: the next frame starts in the next chunk */
            } else {
                tc6->xc_[i] = s;
            }
            credits--;
        } else {
            memset(&c[4], 0, cps);
            tc6->stats_.empty_chunks++;
        }
        tc6_put_be32(c, tc6_parity(hdr));
    }

    tc6->stats_.data_xfers++;
    tc6->stats_.chunks += n;
    if (tc6->ops_->spi_xfer(tc6->user_, tc6->spi_tx_, tc6->spi_rx_, (size_t)n * csz) < 0) {
        /* We cannot know what the device got: resend every frame with chunks
         * on the wire (a duplicate is possible, a silent loss is not), drop
         * the RX frame in progress, and get a fresh footer before any data. */
        tc6->stats_.spi_errors++;
        xr->spi_err = true;
        tc6_tx_rewind_locked(tc6);
        tc6_rx_abort(tc6);
        tc6->txc_ = 0U;
        tc6->need_footer_ = true;
        return;
    }

    for (i = 0U; i < n; i++) {
        const uint8_t *c = &tc6->spi_rx_[i * csz];
        const uint32_t ftr = tc6_get_be32(&c[cps]);

        /* 1. Parity: ignore the footer's fields, drop the RX frame in
         *    progress, and force another transaction. */
        if (!tc6_parity_ok(ftr)) {
            tc6->stats_.footer_parity_errors++;
            xr->parity_err = true;
            tc6_rx_abort(tc6);
            tc6->need_footer_ = true;
            if (bad_run < 0) {
                bad_run = (int)i;
            }
            continue;
        }
        /* 2. HDRB: header i was bad. The device ignores chunks i..n-1, drops
         *    the TX frame in progress, terminates the RX frame in progress
         *    and sets STATUS0.HDRE (TC6 7.5.1). Footers with bad parity right
         *    before it may hide the first bad header: count them as bad too. */
        if ((ftr & OA_TC6_FTR_HDRB) != 0U) {
            tc6->stats_.footer_hdrb++;
            xr->hdrb = true;
            first_bad = bad_run >= 0 ? (unsigned)bad_run : i;
            txc_exact = bad_run < 0;
            tc6_rx_abort(tc6);
            tc6->exst_ = true;
            tc6->need_footer_ = true;
            break;
        }
        bad_run = -1;
        /* 3. SYNC = 0: the device was reset (TC6 7.6, 7.7). */
        if ((ftr & OA_TC6_FTR_SYNC) == 0U) {
            xr->sync0 = true;
            first_bad = i;
            tc6_rx_abort(tc6);
            break;
        }
        /* 4. EXST: read STATUS0/STATUS1 after this transaction. */
        if ((ftr & OA_TC6_FTR_EXST) != 0U) {
            tc6->exst_ = true;
        }
        if ((ftr & OA_TC6_FTR_EXST) != 0U || OA_TC6_FTR_RCA(ftr) != 0U) {
            xr->cause = true; /* explains an interrupt */
        }
        /* 5. TXC, RCA: the last good footer wins. */
        last_good = (int)i;
        good_ftr = ftr;
        /* 6. DV: frame data in this payload. */
        if ((ftr & OA_TC6_FTR_DV) != 0U) {
            xr->moved = true;
            tc6_rx_chunk(tc6, c, ftr);
        }
    }

    if (last_good >= 0) {
        tc6->rca_ = (uint8_t)OA_TC6_FTR_RCA(good_ftr);
        /* A footer's TXC already accounts for its own chunk. When footers
         * after the last good one were lost, the credits those chunks used
         * are unknown: send no data until a fresh footer (need_footer_). */
        if (((unsigned)last_good == n - 1U && !xr->hdrb) || (xr->hdrb && txc_exact)) {
            tc6->txc_ = (uint8_t)OA_TC6_FTR_TXC(good_ftr);
        } else {
            tc6->txc_ = 0U;
        }
    } else {
        tc6->txc_ = 0U;
    }
    if (txc_before == 0U && tc6->txc_ > 0U) {
        xr->cause = true; /* the TXC interrupt (armed by TXC = 0) */
    }

    /* TX confirmation (design 8.3). A frame is fully sent when its EV chunk
     * came before the first bad chunk; it is confirmed by a good, non-HDRB
     * footer at or after its EV chunk. Any good footer here comes after the
     * EV chunks of earlier transactions. */
    if (last_good >= 0) {
        tc6->tx_ok_ = tc6->tx_prov_;
    }
    for (i = 0U; i < first_bad; i++) {
        const uint8_t x = tc6->xc_[i];
        if (x == TC6_XC_NONE) {
            continue;
        }
        xr->moved = true;
        if ((x & TC6_XC_EV) != 0U) {
            tc6->tx_prov_++;
            if ((int)i <= last_good) {
                tc6->tx_ok_ = tc6->tx_prov_;
            }
        }
    }
    if (xr->hdrb) {
        tc6->hdrb_seen_ = true;
        tc6_tx_rewind_locked(tc6);
    }
    if (tc6->tx_ok_ < tc6->tx_prov_) {
        tc6->need_footer_ = true; /* a later footer confirms them */
    }
    /* With an EXST pending, STATUS0 decides first (it may report a lost
     * frame: design 8.5). */
    if (!tc6->exst_) {
        tc6_tx_confirm(tc6);
    }
}

/* ======================================================================== */
/* Status, reset, failure                                                   */
/* ======================================================================== */

static void tc6_tx_ts_decode(const struct oa_tc6 *tc6, uint32_t hi, uint32_t lo, struct oa_tc6_timestamp *ts)
{
    if (tc6->cfg_.timestamps == OA_TC6_TS_64) {
        ts->sec = hi;                           /* TTSCxH = bits 63..32 */
        ts->nsec = lo & TC6_TS_NS_MASK;         /* TTSCxL bits 29..0 */
    } else {
#if TC6_TS32_IN_TTSCXL
        const uint32_t w = lo;
#else
        const uint32_t w = hi;
#endif
        ts->sec = w >> 30;
        ts->nsec = w & TC6_TS_NS_MASK;
    }
}

/** The device reset itself (SYNC = 0 or RESETC while running, design 10.2). */
static void tc6_device_reset_locked(struct oa_tc6 *tc6)
{
    tc6->stats_.sync_lost++;
    tc6->state_ = (uint8_t)OA_TC6_STATE_RESET;
    tc6_irq_enable(tc6, false); /* RESETC keeps IRQn low until recovery */
    tc6_rx_abort(tc6);
    tc6->exst_ = false;
    tc6->need_footer_ = false;
    (void)tc6_ev_push(tc6, OA_TC6_EV_DEVICE_RESET, 0, 0U, NULL, NULL);
}

/** Data path stopped for good (design 10.4). */
static void tc6_enter_failed_locked(struct oa_tc6 *tc6, int code)
{
    const uint32_t masks[2] = { OA_TC6_STATUS0_ALL, 0xFFFFFFFFUL };

    tc6->state_ = (uint8_t)OA_TC6_STATE_FAILED;
    /* Mask the device's interrupt sources if it still answers. */
    (void)tc6_ctrl_once_locked(tc6, true, OA_TC6_REG_IMSK0, masks, NULL, 2U, tc6->info_.prote_active);
    tc6_irq_enable(tc6, false);
    tc6_tx_drop_all(tc6, OA_TC6_E_FATAL);
    tc6_rx_abort(tc6);
    tc6->exst_ = false;
    tc6->need_footer_ = false;
    tc6->hdrb_seen_ = false;
    (void)tc6_ev_push(tc6, OA_TC6_EV_FAILED, code, 0U, NULL, NULL);
}

/**
 * Extended status (design 8.5, TC6 7.7): read STATUS0 + STATUS1 in one
 * command, read any captured TX timestamps, mask one-shot level causes, W1C
 * the status in one command, then act on the bits. Returns OA_TC6_OK,
 * TC6_DEVICE_RESET, or a control error (exst_ then stays set: retried).
 */
static int tc6_status_locked(struct oa_tc6 *tc6)
{
    uint32_t st[2];
    uint32_t ts[3][2];
    int ts_r[3] = { OA_TC6_OK, OA_TC6_OK, OA_TC6_OK };
    uint32_t st0;
    uint32_t os0;
    uint32_t os1;
    uint32_t lost;
    unsigned b;
    int r;

    r = tc6_ctrl_locked(tc6, false, OA_TC6_REG_STATUS0, NULL, st, 2U);
    if (r != OA_TC6_OK) {
        return r;
    }
    st0 = st[0] & OA_TC6_STATUS0_ALL;

    /* Read TTSCxH/TTSCxL (x = A, B, C at 0x10, 0x12, 0x14, TC6 9.2.13-18)
     * before TTSCAx is cleared, so the value belongs to the flag we saw. */
    for (b = 0U; b < 3U; b++) {
        if ((st0 & (OA_TC6_STATUS0_TTSCAA << b)) != 0U) {
            ts_r[b] = tc6_ctrl_locked(tc6, false, OA_TC6_REG(0U, 0x0010U + 2U * b), NULL, ts[b], 2U);
        }
    }

    /* One-shot level causes (STATUS0.PHYINT, cfg.irq_oneshot1): mask them
     * before the W1C write. That write clears the device's pexst (TC6
     * section 8, CONTROL_WRITE), so a cause that stays set would assert IRQn
     * again at once, forever. oa_tc6_irq_rearm() unmasks them. */
    os0 = st0 & TC6_ST0_ONESHOT & tc6->cfg_.irq_unmask0 & ~tc6->oneshot0_;
    os1 = st[1] & tc6->cfg_.irq_oneshot1 & tc6->cfg_.irq_unmask1 & ~tc6->oneshot1_;
    if ((os0 | os1) != 0U) {
        uint32_t m[2];
        m[0] = tc6->imsk0_ | tc6->oneshot0_ | os0;
        m[1] = tc6->imsk1_ | tc6->oneshot1_ | os1;
        r = tc6_ctrl_locked(tc6, true, OA_TC6_REG_IMSK0, m, NULL, 2U);
        if (r != OA_TC6_OK) {
            return r;
        }
        tc6->oneshot0_ |= os0;
        tc6->oneshot1_ |= os1;
    }

    /* W1C (PHYINT is read-only: writing it has no effect). Written even when
     * both read 0: the control write clears pexst, so a status bit set later
     * raises IRQn again instead of waiting for a footer with EXST = 0. */
    r = tc6_ctrl_locked(tc6, true, OA_TC6_REG_STATUS0, st, NULL, 2U);
    if (r != OA_TC6_OK) {
        return r;
    }
    tc6->exst_ = false;
    for (b = 0U; b < 13U; b++) {
        if ((st0 & (1UL << b)) != 0U) {
            tc6->stats_.status0[b]++;
        }
    }
    if (st[1] != 0U) {
        tc6->stats_.status1_events++;
    }
    if ((st0 & OA_TC6_STATUS0_RESETC) != 0U) {
        /* RESETC while running: the device was reset (TC6 9.2.8.8). */
        tc6_device_reset_locked(tc6);
        return TC6_DEVICE_RESET;
    }

    /* RXBOE (TC6 7.3.8.4): the device cut off a frame it was receiving; that
     * frame ends with FD or never arrives. The frame being assembled here
     * came across intact, so it is kept: FD and the SV/EV checks drop the
     * broken one. Nothing to do. */

    /* A lost TX frame: resend the frames waiting for confirmation. HDRE
     * after a footer HDRB is already handled (the frames were rewound). */
    lost = st0 & TC6_ST0_TX_LOST;
    if (tc6->hdrb_seen_) {
        lost &= ~(uint32_t)OA_TC6_STATUS0_HDRE;
    }
    tc6->hdrb_seen_ = false;
    if (lost != 0U) {
        tc6_tx_resend_provisional(tc6);
    }
    tc6_tx_confirm(tc6);

    for (b = 0U; b < 3U; b++) {
        if ((st0 & (OA_TC6_STATUS0_TTSCAA << b)) != 0U) {
            struct oa_tc6_timestamp t = { 0U, 0U };
            void *cookie = tc6->ts_cookie_[b];
            tc6->ts_cookie_[b] = NULL;
            tc6->ts_busy_ = (uint8_t)(tc6->ts_busy_ & ~(1U << b));
            if (ts_r[b] == OA_TC6_OK) {
                tc6_tx_ts_decode(tc6, ts[b][0], ts[b][1], &t);
            }
            /* code != 0: the read failed, ts is not valid; the cookie is
             * still reported so the caller does not wait forever. */
            (void)tc6_ev_push(tc6, OA_TC6_EV_TX_TIMESTAMP, ts_r[b], b + 1U, cookie, &t);
        }
    }
    if ((st0 & ~(uint32_t)OA_TC6_STATUS0_RESETC) != 0U) {
        (void)tc6_ev_push(tc6, OA_TC6_EV_STATUS0, 0, st0 & ~(uint32_t)OA_TC6_STATUS0_RESETC, NULL, NULL);
    }
    if (st[1] != 0U) {
        (void)tc6_ev_push(tc6, OA_TC6_EV_STATUS1, 0, st[1], NULL, NULL);
    }
    return OA_TC6_OK;
}

/* ======================================================================== */
/* Start-up (design 10.1)                                                   */
/* ======================================================================== */

static uint32_t tc6_cps_code(unsigned chunk)
{
    return chunk == 8U ? 3U : chunk == 16U ? 4U : chunk == 32U ? 5U : 6U;
}

static uint32_t tc6_txcthresh_code(unsigned thr)
{
    return thr == 1U ? 0U : thr == 4U ? 1U : thr == 8U ? 2U : 3U;
}

#define TC6_CONFIG0_FIELDS (OA_TC6_CONFIG0_TXFCSVE | OA_TC6_CONFIG0_CSARFE | OA_TC6_CONFIG0_ZARFE | \
                            OA_TC6_CONFIG0_TXCTHRESH_MASK | OA_TC6_CONFIG0_TXCTE | OA_TC6_CONFIG0_RXCTE | \
                            OA_TC6_CONFIG0_FTSE | OA_TC6_CONFIG0_FTSS | OA_TC6_CONFIG0_SEQE | \
                            OA_TC6_CONFIG0_CPS_MASK)

static uint32_t tc6_config0_value(const struct oa_tc6_cfg *cfg)
{
    uint32_t v = tc6_cps_code(cfg->chunk_size)
               | (tc6_txcthresh_code(cfg->txc_threshold) << OA_TC6_CONFIG0_TXCTHRESH_SHIFT);

    if (cfg->rx_align == OA_TC6_RX_ALIGN_ZERO) {
        v |= OA_TC6_CONFIG0_ZARFE;
    } else if (cfg->rx_align == OA_TC6_RX_ALIGN_CSN) {
        v |= OA_TC6_CONFIG0_CSARFE;
    }
    if (cfg->tx_cut_through) {
        v |= OA_TC6_CONFIG0_TXCTE;
    }
    if (cfg->rx_cut_through) {
        v |= OA_TC6_CONFIG0_RXCTE;
    }
    if (cfg->timestamps != OA_TC6_TS_OFF) {
        v |= OA_TC6_CONFIG0_FTSE;
        if (cfg->timestamps == OA_TC6_TS_64) {
            v |= OA_TC6_CONFIG0_FTSS;
        }
    }
    if (cfg->tx_fcs_by_host) {
        v |= OA_TC6_CONFIG0_TXFCSVE;
    }
    return v; /* SEQE = 0 */
}

/** Switch the control protection to `want` (design 9). Written in the
 *  current mode, checked in the new one. OA_TC6_E_NOTSUP when the device
 *  does not follow (PROTE read-only, e.g. ADIN pin strap). */
static int tc6_switch_prote_locked(struct oa_tc6 *tc6, bool want)
{
    uint32_t cfg0;
    bool now;
    int r;

    r = tc6_rd_locked(tc6, OA_TC6_REG_CONFIG0, &cfg0);
    if (r != OA_TC6_OK) {
        return r;
    }
    cfg0 = want ? (cfg0 | (uint32_t)OA_TC6_CONFIG0_PROTE) : (cfg0 & ~(uint32_t)OA_TC6_CONFIG0_PROTE);
    r = tc6_wr_locked(tc6, OA_TC6_REG_CONFIG0, cfg0);
    if (r != OA_TC6_OK) {
        return r;
    }
    tc6->info_.prote_active = want;
    r = tc6_rd_locked(tc6, OA_TC6_REG_CONFIG0, &cfg0);
    if (r == OA_TC6_OK && ((cfg0 & OA_TC6_CONFIG0_PROTE) != 0U) == want) {
        return OA_TC6_OK;
    }
    /* Find out which mode the device really uses, so register access still works. */
    if (tc6_detect_locked(tc6, 1U + tc6->cfg_.ctrl_retries, &now) != OA_TC6_OK) {
        tc6->info_.prote_active = !want;
    }
    return OA_TC6_E_NOTSUP;
}

/** Steps D..L of design 10.1: protection detection, soft reset, RESETC,
 *  identity, capabilities, protection switch, CONFIG0, IMSK0/IMSK1. */
static int tc6_start_config_locked(struct oa_tc6 *tc6)
{
    const struct oa_tc6_cfg *cfg = &tc6->cfg_;
    uint32_t v;
    uint32_t id[3];
    uint32_t cfg0;
    uint32_t want0;
    uint32_t imsk[2];
    bool prot = false;
    bool answered = false;
    bool resetc = false;
    unsigned t;
    int r;

    /* D. Current protection mode. A device may need time after power-on or
     *    hw_reset before its SPI works (ADIN: up to 50 ms), so keep trying
     *    for cfg.reset_timeout_ms; nothing answering = no device. */
    for (t = 0U;; t++) {
        if (tc6_detect_locked(tc6, 1U + cfg->ctrl_retries, &prot) == OA_TC6_OK) {
            break;
        }
        if (t >= cfg->reset_timeout_ms) {
            return OA_TC6_E_NODEV;
        }
        tc6_delay_unlocked(tc6, TC6_POLL_1MS_US);
        if (tc6_start_aborted(tc6)) {
            return OA_TC6_E_STATE;
        }
    }

    /* E. Soft reset. It takes effect when CSn rises (TC6 9.2.4), so the echo
     *    may already be unreliable: only an SPI failure stops here, the
     *    RESETC poll decides. */
    v = OA_TC6_RESET_SWRESET;
    r = tc6_ctrl_once_locked(tc6, true, OA_TC6_REG_RESET, &v, NULL, 1U, prot);
    if (r == OA_TC6_E_IO) {
        return r;
    }

    /* F. Poll for RESETC. The device returns to its reset-default protection
     *    (pin strap on ADIN, off on LAN865x/NCN26010), so detect it again. */
    for (t = 0U; t <= cfg->reset_timeout_ms; t++) {
        uint32_t st0;
        tc6_delay_unlocked(tc6, TC6_POLL_1MS_US);
        if (tc6_start_aborted(tc6)) {
            return OA_TC6_E_STATE;
        }
        if (tc6_detect_locked(tc6, 1U, &prot) != OA_TC6_OK) {
            continue;
        }
        answered = true;
        if (tc6_ctrl_once_locked(tc6, false, OA_TC6_REG_STATUS0, NULL, &st0, 1U, prot) == OA_TC6_OK &&
            (st0 & OA_TC6_STATUS0_RESETC) != 0U) {
            resetc = true;
            break;
        }
    }
    if (!resetc) {
        return answered ? OA_TC6_E_TIMEOUT : OA_TC6_E_NODEV;
    }
    tc6->info_.prote_reset_default = prot;
    tc6->info_.prote_active = prot;

    /* G. IDVER, PHYID, STDCAP in one command. Some devices (ADIN) read 0 for
     *    a while after RESETC: retry while PHYID is 0. */
    for (t = 0U;; t++) {
        r = tc6_ctrl_locked(tc6, false, OA_TC6_REG_IDVER, NULL, id, 3U);
        if (r == OA_TC6_OK && id[1] != 0U) {
            break;
        }
        if (t >= cfg->reset_timeout_ms) {
            return r != OA_TC6_OK ? r : OA_TC6_E_NODEV;
        }
        tc6_delay_unlocked(tc6, TC6_POLL_1MS_US);
        if (tc6_start_aborted(tc6)) {
            return OA_TC6_E_STATE;
        }
    }
    tc6->info_.idver = id[0];
    tc6->info_.phyid = id[1];
    tc6->info_.stdcap = id[2];
    tc6->info_.chunk_size = cfg->chunk_size;
    tc6->have_caps_ = true;

    /* H. W1C STATUS0: RESETC and anything the detection reads raised. */
    r = tc6_wr_locked(tc6, OA_TC6_REG_STATUS0, OA_TC6_STATUS0_ALL);
    if (r != OA_TC6_OK) {
        return r;
    }

    /* I. Configuration against the capabilities (TC6 9.2.3). */
    v = tc6->info_.stdcap;
    if (cfg->chunk_size < (1U << OA_TC6_STDCAP_MINCPS(v)) ||
        ((cfg->tx_cut_through || cfg->rx_cut_through) && (v & OA_TC6_STDCAP_CTC) == 0U) ||
        (cfg->timestamps != OA_TC6_TS_OFF && (v & OA_TC6_STDCAP_FTSC) == 0U) ||
        (cfg->tx_fcs_by_host && (v & OA_TC6_STDCAP_TXFCSVC) == 0U)) {
        return OA_TC6_E_NOTSUP;
    }

    /* J. Protection as asked. */
    if ((cfg->prote == OA_TC6_PROTE_ON && !prot) || (cfg->prote == OA_TC6_PROTE_OFF && prot)) {
        r = tc6_switch_prote_locked(tc6, !prot);
        if (r != OA_TC6_OK) {
            return r;
        }
    }

    /* K. CONFIG0 read-modify-write, then read back: a field the device does
     *    not take (e.g. an unsupported chunk size) means "not supported".
     *    Everything here must be set before SYNC (TC6 7.3.4, 7.9). */
    r = tc6_rd_locked(tc6, OA_TC6_REG_CONFIG0, &cfg0);
    if (r != OA_TC6_OK) {
        return r;
    }
    want0 = tc6_config0_value(cfg);
    cfg0 = (cfg0 & ~(uint32_t)TC6_CONFIG0_FIELDS) | want0;
    r = tc6_wr_locked(tc6, OA_TC6_REG_CONFIG0, cfg0);
    if (r == OA_TC6_OK) {
        r = tc6_rd_locked(tc6, OA_TC6_REG_CONFIG0, &cfg0);
    }
    if (r != OA_TC6_OK) {
        return r;
    }
    if ((cfg0 & TC6_CONFIG0_FIELDS) != want0) {
        return OA_TC6_E_NOTSUP;
    }

    /* L. Interrupt masks (reset default: all masked, TC6 9.2.11). RESETC is
     *    kept unmasked: it is non-maskable per the spec, but NCN26010
     *    documents RESETCM as writable. */
    imsk[0] = OA_TC6_STATUS0_ALL & ~(cfg->irq_unmask0 | OA_TC6_STATUS0_RESETC |
                                     (cfg->timestamps != OA_TC6_TS_OFF ?
                                      (OA_TC6_STATUS0_TTSCAA | OA_TC6_STATUS0_TTSCAB | OA_TC6_STATUS0_TTSCAC) : 0UL));
    imsk[1] = ~cfg->irq_unmask1;
    tc6->imsk0_ = imsk[0];
    tc6->imsk1_ = imsk[1];
    tc6->oneshot0_ = 0U;
    tc6->oneshot1_ = 0U;
    return tc6_ctrl_locked(tc6, true, OA_TC6_REG_IMSK0, imsk, NULL, 2U);
}

/** Steps N..P of design 10.1: SYNC, BUFSTS, one empty data chunk. */
static int tc6_start_finish_locked(struct oa_tc6 *tc6)
{
    struct tc6_xr xr;
    uint32_t v;
    unsigned attempt;
    int r;

    /* N. SYNC = 1 after all configuration (TC6 7.6, 9.2.5.2). */
    r = tc6_rd_locked(tc6, OA_TC6_REG_CONFIG0, &v);
    if (r == OA_TC6_OK) {
        r = tc6_wr_locked(tc6, OA_TC6_REG_CONFIG0, v | OA_TC6_CONFIG0_SYNC);
    }
    if (r != OA_TC6_OK) {
        return r;
    }

    /* O. Credits and RX chunks from BUFSTS (8-bit fields; the footer fields
     *    saturate at 31, and so does the driver's copy). */
    r = tc6_rd_locked(tc6, OA_TC6_REG_BUFSTS, &v);
    if (r != OA_TC6_OK) {
        return r;
    }
    tc6->txc_ = (uint8_t)tc6_min((unsigned)OA_TC6_BUFSTS_TXC(v), TC6_CREDITS_MAX);
    tc6->rca_ = (uint8_t)tc6_min((unsigned)OA_TC6_BUFSTS_RCA(v), TC6_CREDITS_MAX);

    /* P. One empty data chunk. IRQn (asserted since RESETC) is released only
     *    by a data header with good parity (TC6 7.7 / section 8 state
     *    diagram); its footer must show SYNC = 1. */
    tc6->irq_pending_ = 0U;
    tc6->kick_pending_ = 0U;
    r = OA_TC6_E_PROTO;
    for (attempt = 0U; attempt <= tc6->cfg_.ctrl_retries; attempt++) {
        tc6_data_xfer_locked(tc6, 1U, 0U, tc6_rx_room(tc6), &xr);
        if (xr.spi_err) {
            r = OA_TC6_E_IO;
        } else if (xr.parity_err || xr.hdrb) {
            r = OA_TC6_E_PROTO;
        } else if (xr.sync0) {
            r = OA_TC6_E_RESET;
        } else {
            r = OA_TC6_OK;
            break;
        }
    }
    return r;
}

/**
 * The whole start sequence. Takes the lock. hw: use ops->hw_reset. gen: the
 * generation to start in; NULL for oa_tc6_start() (a new generation).
 * oa_tc6_stop() bumps the generation: the sequence then stops at its next
 * step with OA_TC6_E_STATE and leaves the state to the stop.
 */
static int tc6_start_seq(struct oa_tc6 *tc6, bool hw, const uint32_t *gen)
{
    bool work = false;
    int r;

    tc6_lock(tc6);
    if (gen == NULL) {
        tc6->gen_++;
    } else if (*gen != tc6->gen_ || tc6->state_ != OA_TC6_STATE_RESET) {
        tc6_unlock(tc6);
        return OA_TC6_E_STATE; /* stopped (or restarted) since */
    }
    tc6->start_gen_ = tc6->gen_;
    tc6->state_ = (uint8_t)OA_TC6_STATE_STARTING;
    tc6_irq_enable(tc6, false);
    tc6_tx_drop_all(tc6, OA_TC6_E_RESET);
    tc6_rx_drop(tc6, NULL);
    tc6->txc_ = 0U;
    tc6->rca_ = 0U;
    tc6->exst_ = false;
    tc6->need_footer_ = false;
    tc6->hdrb_seen_ = false;
    tc6->errors_ = 0U;
    tc6->irq_stuck_ = 0U;
    tc6->stable_ = 0U;
    memset(tc6->ts_cookie_, 0, sizeof(tc6->ts_cookie_));
    tc6_unlock(tc6);

    if (hw && tc6->ops_->hw_reset != NULL && tc6->ops_->hw_reset(tc6->user_) < 0) {
        r = OA_TC6_E_IO;
        goto fail;
    }

    tc6_lock(tc6);
    r = tc6_start_aborted(tc6) ? OA_TC6_E_STATE : tc6_start_config_locked(tc6);
    tc6_unlock(tc6);
    if (r != OA_TC6_OK) {
        goto fail;
    }

    /* M. Vendor set-up, without the lock: it uses the register API. */
    if (tc6->ops_->vendor_setup != NULL) {
        r = tc6->ops_->vendor_setup(tc6, tc6->user_);
        if (r < 0) {
            goto fail;
        }
    }

    tc6_lock(tc6);
    r = tc6_start_aborted(tc6) ? OA_TC6_E_STATE : tc6_start_finish_locked(tc6);
    if (r == OA_TC6_OK && tc6->state_ == OA_TC6_STATE_STARTING && !tc6_start_aborted(tc6)) {
        tc6->state_ = (uint8_t)OA_TC6_STATE_RUNNING;
        tc6->errors_ = 0U;
        tc6->irq_stuck_ = 0U;
        /* Q. Running: host interrupt on (under the lock, so a concurrent
         *    oa_tc6_stop() cannot be undone); ask for a service run if the
         *    footer already shows work or IRQn is low again. */
        tc6_irq_enable(tc6, true);
        work = tc6->rca_ > 0U || tc6->exst_ || tc6->need_footer_ || tc6->tx_count_ > 0U ||
               tc6_pin_asserted(tc6);
    } else if (r == OA_TC6_OK) {
        r = OA_TC6_E_STATE;
    }
    tc6_unlock(tc6);
    if (r != OA_TC6_OK) {
        goto fail;
    }
    if (work) {
        tc6_notify(tc6);
    }
    return OA_TC6_OK;

fail:
    tc6_lock(tc6);
    if (!tc6_start_aborted(tc6)) {
        tc6->state_ = (uint8_t)OA_TC6_STATE_OFF;
    }
    tc6_unlock(tc6);
    return r;
}

/**
 * Automatic recovery after a device reset (design 10.3). Takes the lock.
 * cfg.max_recoveries limits consecutive recoveries: the count restarts after
 * TC6_STABLE_XFERS error-free data transactions.
 */
static void tc6_recover(struct oa_tc6 *tc6)
{
    uint32_t gen;
    int r;

    tc6_lock(tc6);
    if (tc6->state_ != OA_TC6_STATE_RESET) {
        tc6_unlock(tc6);
        return;
    }
    if (tc6->cfg_.max_recoveries != 0U && tc6->recoveries_ >= tc6->cfg_.max_recoveries) {
        tc6_enter_failed_locked(tc6, OA_TC6_E_RESET);
        tc6_unlock(tc6);
        return;
    }
    if (tc6->recoveries_ < 255U) {
        tc6->recoveries_++;
    }
    tc6->stats_.recoveries++;
    gen = tc6->gen_;
    tc6_unlock(tc6);

    r = tc6_start_seq(tc6, false, &gen);

    tc6_lock(tc6);
    if (tc6->gen_ == gen) { /* else oa_tc6_stop()/oa_tc6_start() took over */
        if (r == OA_TC6_OK) {
            (void)tc6_ev_push(tc6, OA_TC6_EV_RECOVERED, 0, 0U, NULL, NULL);
        } else {
            tc6_enter_failed_locked(tc6, r);
        }
    }
    tc6_unlock(tc6);
}

/* ======================================================================== */
/* Service (design 7.2)                                                     */
/* ======================================================================== */

/** One burst: plan, transfer, check footers, handle extended status.
 *  Returns true when there is more work right away. */
static bool tc6_pass_locked(struct oa_tc6 *tc6)
{
    struct tc6_xr xr;
    bool irq = false;
    bool force = false;
    bool pin_low;
    bool cause;
    bool status_done = false;
    bool status_failed = false;
    unsigned rx_ok;
    unsigned n_tx;
    unsigned n_rx;
    unsigned n;
    int err = OA_TC6_OK;
    int r;

    /* Hand-off flags (design 6): clear a flag only after reading it set, and
     * before the transaction it triggers. An ISR write between the read and
     * the clear is merged into this pass, which is correct: that IRQ was
     * asserted before the transaction starts, so its first data header
     * releases it and its footers report the new state. An ISR write after
     * the clear sets the flag again and causes another pass. (A plain
     * "read, then clear" would lose a write that lands after reading 0.) */
    if (tc6->irq_pending_ != 0U) {
        tc6->irq_pending_ = 0U;
        irq = true;
    }
    if (tc6->kick_pending_ != 0U) {
        tc6->kick_pending_ = 0U;
        force = true;
    }
    if (tc6_pin_asserted(tc6)) {
        irq = true; /* edge race, or IRQn still low */
    }
    /* An interrupt or kick is answered with at least one data chunk: only a
     * data header with good parity releases IRQn (TC6 7.7 / section 8 state
     * diagram). A kick also polls the footer (polling mode, TX_WAIT
     * fallback). EXST or a lost footer need a fresh footer too. */
    force = force || irq || tc6->exst_ || tc6->need_footer_;

    tc6_rx_unstash(tc6);
    rx_ok = tc6_rx_room(tc6);
    n_tx = tc6_tx_plan(tc6, tc6_min(tc6->txc_, OA_TC6_SPI_BUF_CHUNKS)); /* never more DV chunks than txc_ */
    n_rx = tc6_min(tc6_min(tc6->rca_, rx_ok), OA_TC6_SPI_BUF_CHUNKS);
    n = n_tx > n_rx ? n_tx : n_rx;
    if (n == 0U && force) {
        n = 1U;
    }
    if (n == 0U) {
        return false;
    }

    tc6_data_xfer_locked(tc6, n, n_tx, rx_ok, &xr);
    if (xr.sync0) {
        tc6_device_reset_locked(tc6);
        return false;
    }

    /* EXST: CSn went high after the data transaction; now the control
     * commands (TC6 7.2: a data/control switch needs a CSn deassertion). */
    if (tc6->exst_) {
        r = tc6_status_locked(tc6);
        if (r == TC6_DEVICE_RESET) {
            return false;
        }
        if (r != OA_TC6_OK) {
            status_failed = true;
            err = r;
        } else {
            status_done = true;
        }
    }

    if (xr.spi_err || xr.parity_err || xr.hdrb || status_failed) {
        if (xr.spi_err) {
            err = OA_TC6_E_IO;
        } else if (!status_failed) {
            err = OA_TC6_E_PROTO;
        }
        tc6->errors_++;
        tc6->stable_ = 0U;
        if (tc6->errors_ >= tc6->cfg_.error_limit) {
            tc6_enter_failed_locked(tc6, err);
            return false;
        }
    } else {
        tc6->errors_ = 0U;
        if (tc6->stable_ < 255U) {
            tc6->stable_++;
        }
        if (tc6->stable_ >= TC6_STABLE_XFERS) {
            tc6->recoveries_ = 0U; /* stable again: a new series of recoveries may start */
        }
    }

    /* Stuck IRQn guard (design 7.2). An interrupt was answered (ISR flag, or
     * the pin read low) but nothing explains it: no frame data moved, no good
     * footer showed RCA > 0 or EXST, TXC did not come back from 0, no status
     * work was done, no RX back-pressure holds data in the device, and the
     * transaction had no error (those count in errors_). cfg.error_limit such
     * passes in a row -> FAILED. This works from the ISR flag alone (a level
     * interrupt fires again as soon as it is re-enabled); ops->irq_asserted
     * adds the edge-triggered case. Level causes that stay set (PHYINT) are
     * one-shot masked in tc6_status_locked(), so they cannot keep IRQn low. */
    pin_low = tc6_pin_asserted(tc6);
    cause = xr.moved || xr.cause || status_done || status_failed || xr.spi_err || xr.parity_err ||
            xr.hdrb || (tc6->rca_ > 0U && tc6_rx_room(tc6) == 0U);
    if (irq && !cause) {
        tc6->irq_stuck_++;
        if (tc6->irq_stuck_ >= tc6->cfg_.error_limit) {
            tc6_enter_failed_locked(tc6, OA_TC6_E_FATAL);
            return false;
        }
    } else if (cause) {
        tc6->irq_stuck_ = 0U;
    }

    /* Keep going while the device holds something it will not signal again
     * (TC6 section 8: no RX IRQ while the last footer had RCA > 0 or a TX
     * frame is open with credits; no EXST IRQ while the last footer had
     * EXST = 1). */
    return (tc6->rca_ > 0U && tc6_rx_room(tc6) > 0U) ||
           (tc6->tx_count_ > tc6->tx_prov_ && tc6->txc_ > 0U) ||
           tc6->irq_pending_ != 0U || tc6->kick_pending_ != 0U ||
           tc6->exst_ || tc6->need_footer_ || pin_low;
}

/* ======================================================================== */
/* Public API: life cycle                                                   */
/* ======================================================================== */

void oa_tc6_default_cfg(struct oa_tc6_cfg *cfg)
{
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->chunk_size = 64U;
    cfg->prote = OA_TC6_PROTE_KEEP;
    cfg->rx_align = OA_TC6_RX_ALIGN_ANY;
    cfg->txc_threshold = 1U;
    cfg->tx_cut_through = false;
    cfg->rx_cut_through = false;
    cfg->timestamps = OA_TC6_TS_OFF;
    cfg->tx_fcs_by_host = false;
    cfg->tx_pad = true;
    cfg->tx_concat = false;
    cfg->rx_strip_fcs = false;
    cfg->rx_keep_dropped = false;
    cfg->irq_unmask0 = OA_TC6_STATUS0_ERRORS;
    cfg->irq_unmask1 = 0U;
    cfg->mdio_phy_addr = 1U;
    cfg->c22_unsafe = false;
    cfg->reset_timeout_ms = 1000U;
    cfg->ctrl_retries = 2U;
    cfg->tx_retries = 2U;
    cfg->service_max_bursts = 8U;
    cfg->error_limit = 8U;
    cfg->auto_recover = true;
    cfg->max_recoveries = 4U;
}

static bool tc6_cfg_valid(const struct oa_tc6_cfg *cfg)
{
    const unsigned c = cfg->chunk_size;
    const unsigned t = cfg->txc_threshold;

    return (c == 8U || c == 16U || c == 32U || c == 64U) &&
           (t == 1U || t == 4U || t == 8U || t == 16U) &&
           (unsigned)cfg->prote <= (unsigned)OA_TC6_PROTE_ON &&
           (unsigned)cfg->rx_align <= (unsigned)OA_TC6_RX_ALIGN_CSN &&
           (unsigned)cfg->timestamps <= (unsigned)OA_TC6_TS_64 &&
           cfg->mdio_phy_addr <= 31U &&
           cfg->service_max_bursts >= 1U &&
           cfg->error_limit >= 1U;
}

int oa_tc6_init_sized(struct oa_tc6 *tc6, const struct oa_tc6_cfg *cfg,
                      const struct oa_tc6_ops *ops, void *user, size_t size)
{
    unsigned i;

    /* size = sizeof(struct oa_tc6) as the caller's translation unit sees it:
     * a mismatch means different OA_TC6_* options (layout) there. */
    if (size != sizeof(struct oa_tc6) ||
        tc6 == NULL || cfg == NULL || ops == NULL || ops->spi_xfer == NULL || ops->delay_us == NULL ||
        (ops->lock == NULL) != (ops->unlock == NULL) || !tc6_cfg_valid(cfg)) {
        return OA_TC6_E_INVAL;
    }
    memset(tc6, 0, sizeof(*tc6));
    tc6->cfg_ = *cfg;
    tc6->ops_ = ops;
    tc6->user_ = user;
    for (i = 0U; i < OA_TC6_RX_QUEUE_LEN; i++) {
        tc6->rx_[i].data = tc6->rx_buf_[i];
        tc6->rx_[i].index_ = (uint8_t)i;
        tc6->rx_[i].state_ = (uint8_t)TC6_RX_FREE;
    }
    tc6->rx_cur_ = -1;
    tc6->info_.chunk_size = cfg->chunk_size;
    tc6->state_ = (uint8_t)OA_TC6_STATE_OFF;
    return OA_TC6_OK;
}

int oa_tc6_start(struct oa_tc6 *tc6)
{
    int r;

    if (!tc6_valid(tc6)) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    tc6->recoveries_ = 0U;
    tc6_unlock(tc6);
    r = tc6_start_seq(tc6, true, NULL);
    tc6_dispatch(tc6);
    return r;
}

int oa_tc6_stop(struct oa_tc6 *tc6)
{
    const uint32_t masks[2] = { OA_TC6_STATUS0_ALL, 0xFFFFFFFFUL };

    if (!tc6_valid(tc6)) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    /* A new generation: a start sequence or recovery running in another
     * context stops at its next step and leaves the state alone. */
    tc6->gen_++;
    if (tc6->state_ != OA_TC6_STATE_OFF) {
        (void)tc6_ctrl_locked(tc6, true, OA_TC6_REG_IMSK0, masks, NULL, 2U);
    }
    tc6_irq_enable(tc6, false);
    tc6_tx_drop_all(tc6, OA_TC6_E_STATE);
    tc6_rx_drop(tc6, NULL);
    tc6->state_ = (uint8_t)OA_TC6_STATE_OFF;
    tc6->irq_pending_ = 0U;
    tc6->kick_pending_ = 0U;
    tc6->exst_ = false;
    tc6->need_footer_ = false;
    tc6->hdrb_seen_ = false;
    tc6_unlock(tc6);
    tc6_dispatch(tc6);
    return OA_TC6_OK;
}

void oa_tc6_irq_handler(struct oa_tc6 *tc6)
{
    /* ISR context: no lock, no SPI. Only sets a flag (design 6). irqs_isr_
     * has no other writer; oa_tc6_get_stats() reads it. */
    if (!tc6_valid(tc6)) {
        return;
    }
    tc6->irqs_isr_ = tc6->irqs_isr_ + 1U;
    tc6->irq_pending_ = 1U;
    if (tc6->ops_->irq_enable != NULL) {
        tc6->ops_->irq_enable(tc6->user_, false); /* level trigger: masked until serviced */
    }
    if (tc6->ops_->notify != NULL) {
        tc6->ops_->notify(tc6->user_);
    }
}

void oa_tc6_kick(struct oa_tc6 *tc6)
{
    if (!tc6_valid(tc6)) {
        return;
    }
    tc6->kicks_isr_ = tc6->kicks_isr_ + 1U; /* only writer (a count lost to two kicks at once is harmless) */
    tc6->kick_pending_ = 1U;
    if (tc6->ops_->notify != NULL) {
        tc6->ops_->notify(tc6->user_);
    }
}

int oa_tc6_service(struct oa_tc6 *tc6)
{
    unsigned burst;
    bool more = false;
    int flags = OA_TC6_SVC_IDLE;
    uint8_t st;

    if (!tc6_valid(tc6)) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    tc6->stats_.service_calls++;
    st = tc6->state_;
    tc6_unlock(tc6);

    if (st == OA_TC6_STATE_RESET && tc6->cfg_.auto_recover) {
        tc6_recover(tc6);
    }

    for (burst = 0U; burst < tc6->cfg_.service_max_bursts; burst++) {
        tc6_lock(tc6);
        if (tc6->state_ != OA_TC6_STATE_RUNNING) {
            tc6_unlock(tc6);
            more = false;
            break;
        }
        more = tc6_pass_locked(tc6);
        tc6_unlock(tc6);
        tc6_dispatch(tc6);
        if (!more) {
            break;
        }
    }

    tc6_lock(tc6);
    if (tc6->state_ != OA_TC6_STATE_RUNNING) {
        /* With auto recovery the next call recovers: ask for it. */
        flags = OA_TC6_SVC_STOPPED;
        if (tc6->state_ == OA_TC6_STATE_RESET && tc6->cfg_.auto_recover) {
            flags |= OA_TC6_SVC_AGAIN;
        }
        tc6_unlock(tc6);
        tc6_dispatch(tc6);
        return flags;
    }
    if (more || tc6->irq_pending_ != 0U || tc6->kick_pending_ != 0U) {
        tc6_unlock(tc6);
        return OA_TC6_SVC_AGAIN; /* budget used up; the host IRQ stays masked */
    }
    if (tc6->tx_count_ > tc6->tx_prov_ && tc6->txc_ == 0U) {
        flags |= OA_TC6_SVC_TX_WAIT; /* the TXC IRQ is armed: a footer showed TXC = 0 */
    }
    if (tc6->rca_ > 0U && tc6_rx_room(tc6) == 0U) {
        /* oa_tc6_rx_release() notifies. With TX_WAIT too, no TXC interrupt
         * comes either (it is blocked while the last footer had RCA > 0):
         * the release (or a kick) restarts both. */
        flags |= OA_TC6_SVC_RX_FULL;
    }
    /* Level trigger: fires again at once if IRQn is still low. Edge trigger:
     * we would never see another edge, so look at the pin. Under the lock,
     * so a concurrent oa_tc6_stop() cannot be undone. */
    tc6_irq_enable(tc6, true);
    if (tc6_pin_asserted(tc6)) {
        tc6->irq_pending_ = 1U;
        flags |= OA_TC6_SVC_AGAIN;
    }
    tc6_unlock(tc6);
    return flags;
}

/* ======================================================================== */
/* Public API: transmit                                                     */
/* ======================================================================== */

int oa_tc6_tx_alloc(struct oa_tc6 *tc6, uint8_t **buf)
{
    unsigned i;

    if (!tc6_valid(tc6) || buf == NULL) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    for (i = 0U; i < OA_TC6_TX_QUEUE_LEN; i++) {
        if (tc6->tx_[i].state == TC6_TX_FREE) {
            tc6->tx_[i].state = (uint8_t)TC6_TX_OWNED;
            *buf = tc6->tx_[i].data;
            tc6_unlock(tc6);
            return OA_TC6_OK;
        }
    }
    tc6_unlock(tc6);
    return OA_TC6_E_NOBUFS;
}

int oa_tc6_tx_commit(struct oa_tc6 *tc6, uint8_t *buf, size_t len,
                     const struct oa_tc6_tx_opts *opts)
{
    struct oa_tc6_tx_slot_ *t;
    int idx;

    if (!tc6_valid(tc6) || buf == NULL || len == 0U || len > OA_TC6_TX_FRAME_MAX) {
        return OA_TC6_E_INVAL;
    }
    if (opts != NULL && (opts->vs > 3U || opts->tsc > 3U ||
                         (opts->tsc != 0U && tc6->cfg_.timestamps == OA_TC6_TS_OFF))) {
        return OA_TC6_E_INVAL;
    }
    idx = tc6_tx_slot_of(tc6, buf);
    tc6_lock(tc6);
    if (idx < 0 || tc6->tx_[idx].state != TC6_TX_OWNED) {
        tc6_unlock(tc6);
        return OA_TC6_E_INVAL;
    }
    if (tc6->state_ != OA_TC6_STATE_RUNNING) {
        tc6_unlock(tc6);
        return OA_TC6_E_STATE; /* the slot stays with the caller */
    }
    if (opts != NULL && opts->tsc != 0U) {
        /* One frame per capture slot until its timestamp was read: a second
         * one would overwrite the cookie (and the capture). */
        const uint8_t bit = (uint8_t)(1U << (opts->tsc - 1U));
        if ((tc6->ts_busy_ & bit) != 0U) {
            tc6_unlock(tc6);
            return OA_TC6_E_NOBUFS; /* the slot stays with the caller */
        }
        tc6->ts_busy_ = (uint8_t)(tc6->ts_busy_ | bit);
    }
    t = &tc6->tx_[idx];
    if (tc6->cfg_.tx_pad && !tc6->cfg_.tx_fcs_by_host && len < TC6_ETH_ZLEN) {
        memset(&t->data[len], 0, TC6_ETH_ZLEN - len);
        len = TC6_ETH_ZLEN;
    }
    t->len = (uint16_t)len;
    t->sent = 0U;
    t->resends = 0U;
    t->vs = opts != NULL ? opts->vs : 0U;
    t->tsc = opts != NULL ? opts->tsc : 0U;
    t->cookie = opts != NULL ? opts->cookie : NULL;
    t->state = (uint8_t)TC6_TX_QUEUED;
    tc6->tx_fifo_[(tc6->tx_head_ + tc6->tx_count_) % OA_TC6_TX_QUEUE_LEN] = (uint8_t)idx;
    tc6->tx_count_++;
    tc6_unlock(tc6);
    tc6_notify(tc6);
    return OA_TC6_OK;
}

int oa_tc6_tx_cancel(struct oa_tc6 *tc6, uint8_t *buf)
{
    int idx;
    int r = OA_TC6_E_INVAL;

    if (!tc6_valid(tc6) || buf == NULL) {
        return OA_TC6_E_INVAL;
    }
    idx = tc6_tx_slot_of(tc6, buf);
    tc6_lock(tc6);
    if (idx >= 0 && tc6->tx_[idx].state == TC6_TX_OWNED) {
        tc6->tx_[idx].state = (uint8_t)TC6_TX_FREE;
        r = OA_TC6_OK;
    }
    tc6_unlock(tc6);
    return r;
}

int oa_tc6_send(struct oa_tc6 *tc6, const void *frame, size_t len,
                const struct oa_tc6_tx_opts *opts)
{
    uint8_t *buf;
    int r;

    if (!tc6_valid(tc6) || frame == NULL || len == 0U || len > OA_TC6_TX_FRAME_MAX) {
        return OA_TC6_E_INVAL;
    }
    r = oa_tc6_tx_alloc(tc6, &buf);
    if (r != OA_TC6_OK) {
        return r;
    }
    memcpy(buf, frame, len);
    r = oa_tc6_tx_commit(tc6, buf, len, opts);
    if (r != OA_TC6_OK) {
        (void)oa_tc6_tx_cancel(tc6, buf);
    }
    return r;
}

unsigned oa_tc6_tx_free(struct oa_tc6 *tc6)
{
    unsigned i;
    unsigned n = 0U;

    if (!tc6_valid(tc6)) {
        return 0U;
    }
    tc6_lock(tc6);
    for (i = 0U; i < OA_TC6_TX_QUEUE_LEN; i++) {
        if (tc6->tx_[i].state == TC6_TX_FREE) {
            n++;
        }
    }
    tc6_unlock(tc6);
    return n;
}

int oa_tc6_irq_rearm(struct oa_tc6 *tc6, uint32_t status0, uint32_t status1)
{
    uint32_t m[2];
    uint32_t c0;
    uint32_t c1;
    int r = OA_TC6_OK;

    if (!tc6_valid(tc6)) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    c0 = tc6->oneshot0_ & status0;
    c1 = tc6->oneshot1_ & status1;
    if ((c0 | c1) != 0U) {
        if (tc6->state_ != OA_TC6_STATE_RUNNING) {
            r = OA_TC6_E_STATE;
        } else {
            m[0] = tc6->imsk0_ | (tc6->oneshot0_ & ~c0);
            m[1] = tc6->imsk1_ | (tc6->oneshot1_ & ~c1);
            r = tc6_ctrl_locked(tc6, true, OA_TC6_REG_IMSK0, m, NULL, 2U);
            if (r == OA_TC6_OK) {
                /* The IMSK write is a control write: it clears pexst, so a
                 * cause that is still set raises IRQn again. */
                tc6->oneshot0_ &= ~c0;
                tc6->oneshot1_ &= ~c1;
            }
        }
    }
    tc6_unlock(tc6);
    return r;
}

/* ======================================================================== */
/* Public API: receive                                                      */
/* ======================================================================== */

int oa_tc6_rx_get(struct oa_tc6 *tc6, struct oa_tc6_rx_frame **frame)
{
    struct oa_tc6_rx_frame *f;

    if (!tc6_valid(tc6) || frame == NULL) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    if (tc6->rx_count_ == 0U) {
        tc6_unlock(tc6);
        return OA_TC6_E_NOBUFS;
    }
    f = &tc6->rx_[tc6->rx_fifo_[tc6->rx_head_]];
    tc6->rx_head_ = (uint8_t)((tc6->rx_head_ + 1U) % OA_TC6_RX_QUEUE_LEN);
    tc6->rx_count_--;
    f->state_ = (uint8_t)TC6_RX_HELD;
    *frame = f;
    tc6_unlock(tc6);
    return OA_TC6_OK;
}

int oa_tc6_rx_release(struct oa_tc6 *tc6, struct oa_tc6_rx_frame *frame)
{
    bool wake;
    unsigned i;

    if (!tc6_valid(tc6) || frame == NULL) {
        return OA_TC6_E_INVAL;
    }
    /* Compare addresses before touching *frame: it may be any pointer. */
    for (i = 0U; i < OA_TC6_RX_QUEUE_LEN; i++) {
        if (frame == &tc6->rx_[i]) {
            break;
        }
    }
    if (i == OA_TC6_RX_QUEUE_LEN) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    if (frame->state_ != TC6_RX_HELD) {
        tc6_unlock(tc6);
        return OA_TC6_E_INVAL;
    }
    frame->state_ = (uint8_t)TC6_RX_FREE;
    /* The device holds RX data it will not signal again (the last footer had
     * RCA > 0), or a frame start waits in rx_stash_: the service has to move
     * on now that a slot is free. */
    wake = (tc6->rca_ > 0U || tc6->rx_stashed_) && tc6->state_ == OA_TC6_STATE_RUNNING;
    tc6_unlock(tc6);
    if (wake) {
        tc6_notify(tc6);
    }
    return OA_TC6_OK;
}

/* ======================================================================== */
/* Public API: registers                                                    */
/* ======================================================================== */

static bool tc6_reg_valid(uint32_t reg)
{
    return (reg & ~0xFFFFFUL) == 0U;
}

int oa_tc6_reg_read(struct oa_tc6 *tc6, uint32_t reg, uint32_t *val)
{
    return oa_tc6_reg_read_multi(tc6, reg, val, 1U);
}

int oa_tc6_reg_write(struct oa_tc6 *tc6, uint32_t reg, uint32_t val)
{
    return oa_tc6_reg_write_multi(tc6, reg, &val, 1U);
}

int oa_tc6_reg_update(struct oa_tc6 *tc6, uint32_t reg, uint32_t mask, uint32_t val)
{
    uint32_t v;
    int r;

    if (!tc6_valid(tc6) || !tc6_reg_valid(reg)) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    r = tc6_rd_locked(tc6, reg, &v);
    if (r == OA_TC6_OK) {
        r = tc6_wr_locked(tc6, reg, (v & ~mask) | (val & mask));
    }
    tc6_unlock(tc6);
    return r;
}

int oa_tc6_reg_read_multi(struct oa_tc6 *tc6, uint32_t reg, uint32_t *vals, unsigned n)
{
    int r;

    if (!tc6_valid(tc6) || vals == NULL || n == 0U || n > OA_TC6_CTRL_MAX_REGS || !tc6_reg_valid(reg)) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    r = tc6_ctrl_locked(tc6, false, reg, NULL, vals, n);
    tc6_unlock(tc6);
    return r;
}

int oa_tc6_reg_write_multi(struct oa_tc6 *tc6, uint32_t reg, const uint32_t *vals, unsigned n)
{
    int r;

    if (!tc6_valid(tc6) || vals == NULL || n == 0U || n > OA_TC6_CTRL_MAX_REGS || !tc6_reg_valid(reg)) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    r = tc6_ctrl_locked(tc6, true, reg, vals, NULL, n);
    tc6_unlock(tc6);
    return r;
}

/* ======================================================================== */
/* Public API: PHY access (design 9)                                        */
/* ======================================================================== */

/** Indirect PHY access through MDIOACC0 (and MDIOACC1), TC6 9.2.19: write
 *  the operation words with TRDONE = 0, poll TRDONE, check TAERR. The last
 *  word's DATA is the read result. The lock stays held for the whole
 *  sequence, polling included (at most about 10 ms), so no other register
 *  access (another thread's, or the service's status handling) can come
 *  between the operation words and their result. */
static int tc6_mdioacc_locked(struct oa_tc6 *tc6, const uint32_t *ops, unsigned nops, uint16_t *val)
{
    uint32_t st[2];
    unsigned i;
    unsigned k;
    int r;

    r = tc6_ctrl_locked(tc6, true, OA_TC6_REG_MDIOACC(0U), ops, NULL, nops);
    if (r != OA_TC6_OK) {
        return r;
    }
    for (i = 0U; i < TC6_MDIO_POLL_MAX; i++) {
        bool done = true;
        tc6->ops_->delay_us(tc6->user_, TC6_MDIO_POLL_US); /* lock held on purpose */
        r = tc6_ctrl_locked(tc6, false, OA_TC6_REG_MDIOACC(0U), NULL, st, nops);
        if (r != OA_TC6_OK) {
            return r;
        }
        for (k = 0U; k < nops; k++) {
            if ((st[k] & OA_TC6_MDIOACC_TRDONE) == 0U) {
                done = false;
            }
        }
        if (!done) {
            continue;
        }
        for (k = 0U; k < nops; k++) {
            if ((st[k] & OA_TC6_MDIOACC_TAERR) != 0U) {
                return OA_TC6_E_IO; /* turnaround error: the PHY did not answer */
            }
        }
        if (val != NULL) {
            *val = (uint16_t)(st[nops - 1U] & 0xFFFFU);
        }
        return OA_TC6_OK;
    }
    return OA_TC6_E_TIMEOUT;
}

static int tc6_c22_locked(struct oa_tc6 *tc6, bool wr, uint8_t reg, uint16_t wv, uint16_t *rv)
{
    const uint32_t cap = tc6->info_.stdcap;
    uint32_t v;
    int r;

    if (!tc6->have_caps_) {
        return OA_TC6_E_STATE;
    }
    if ((cap & OA_TC6_STDCAP_DPRAC) != 0U) {
        if (wr) {
            return tc6_wr_locked(tc6, OA_TC6_REG_C22(reg), wv);
        }
        r = tc6_rd_locked(tc6, OA_TC6_REG_C22(reg), &v);
        if (r == OA_TC6_OK) {
            *rv = (uint16_t)(v & 0xFFFFU);
        }
        return r;
    }
    if ((cap & OA_TC6_STDCAP_IPRAC) != 0U) {
        const uint32_t op = (uint32_t)(OA_TC6_MDIOACC_ST_C22 | (wr ? OA_TC6_MDIOACC_OP_WRITE : OA_TC6_MDIOACC_OP_READ) |
                            OA_TC6_MDIOACC_PRTAD(tc6->cfg_.mdio_phy_addr) | OA_TC6_MDIOACC_DEVAD(reg) |
                            (wr ? OA_TC6_MDIOACC_DATA(wv) : 0UL));
        return tc6_mdioacc_locked(tc6, &op, 1U, wr ? NULL : rv);
    }
    return OA_TC6_E_NOTSUP;
}

/** MMD -> MMS for direct access (TC6 9.1 Table 6). 0 = no mapping. */
static uint32_t tc6_mmd_to_mms(uint8_t mmd)
{
    switch (mmd) {
    case 3U:  return OA_TC6_MMS_PCS;
    case 1U:  return OA_TC6_MMS_PMA_PMD;
    case 31U: return OA_TC6_MMS_VEND2;
    case 7U:  return OA_TC6_MMS_AN;
    case 13U: return OA_TC6_MMS_POWER;
    default:  return 0U;
    }
}

static int tc6_c45_locked(struct oa_tc6 *tc6, bool wr, uint8_t mmd, uint16_t reg, uint16_t wv, uint16_t *rv)
{
    const uint32_t cap = tc6->info_.stdcap;
    const uint32_t mms = tc6_mmd_to_mms(mmd);
    uint32_t v;
    int r;

    if (!tc6->have_caps_) {
        return OA_TC6_E_STATE;
    }
    if ((cap & OA_TC6_STDCAP_DPRAC) != 0U && mms != 0U) {
        if (wr) {
            return tc6_wr_locked(tc6, OA_TC6_REG(mms, reg), wv);
        }
        r = tc6_rd_locked(tc6, OA_TC6_REG(mms, reg), &v);
        if (r == OA_TC6_OK) {
            *rv = (uint16_t)(v & 0xFFFFU);
        }
        return r;
    }
    if ((cap & OA_TC6_STDCAP_IPRAC) != 0U) {
        const uint32_t base = (uint32_t)(OA_TC6_MDIOACC_ST_C45 | OA_TC6_MDIOACC_PRTAD(tc6->cfg_.mdio_phy_addr) |
                              OA_TC6_MDIOACC_DEVAD(mmd));
        uint32_t ops[2];
        ops[0] = (uint32_t)(base | OA_TC6_MDIOACC_OP_ADDR | OA_TC6_MDIOACC_DATA(reg));
        ops[1] = (uint32_t)(base | (wr ? (OA_TC6_MDIOACC_OP_WRITE | OA_TC6_MDIOACC_DATA(wv)) : OA_TC6_MDIOACC_OP_READ));
        return tc6_mdioacc_locked(tc6, ops, 2U, wr ? NULL : rv);
    }
    return OA_TC6_E_NOTSUP;
}

int oa_tc6_mdio_c22_read(struct oa_tc6 *tc6, uint8_t reg, uint16_t *val)
{
    int r;

    if (!tc6_valid(tc6) || val == NULL || reg > 31U) {
        return OA_TC6_E_INVAL;
    }
    if (tc6->cfg_.c22_unsafe) {
        return OA_TC6_E_NOTSUP;
    }
    tc6_lock(tc6);
    r = tc6_c22_locked(tc6, false, reg, 0U, val);
    tc6_unlock(tc6);
    return r;
}

int oa_tc6_mdio_c22_write(struct oa_tc6 *tc6, uint8_t reg, uint16_t val)
{
    int r;

    if (!tc6_valid(tc6) || reg > 31U) {
        return OA_TC6_E_INVAL;
    }
    if (tc6->cfg_.c22_unsafe) {
        return OA_TC6_E_NOTSUP;
    }
    tc6_lock(tc6);
    r = tc6_c22_locked(tc6, true, reg, val, NULL);
    tc6_unlock(tc6);
    return r;
}

int oa_tc6_mdio_c45_read(struct oa_tc6 *tc6, uint8_t mmd, uint16_t reg, uint16_t *val)
{
    int r;

    if (!tc6_valid(tc6) || val == NULL || mmd > 31U) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    r = tc6_c45_locked(tc6, false, mmd, reg, 0U, val);
    tc6_unlock(tc6);
    return r;
}

int oa_tc6_mdio_c45_write(struct oa_tc6 *tc6, uint8_t mmd, uint16_t reg, uint16_t val)
{
    int r;

    if (!tc6_valid(tc6) || mmd > 31U) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    r = tc6_c45_locked(tc6, true, mmd, reg, val, NULL);
    tc6_unlock(tc6);
    return r;
}

/* ---- PLCA (OPEN Alliance TC14 registers in MMD 31) ---- */

#define TC6_MMD_VEND2 31U
#define TC6_PLCA_ADDR(r) ((uint16_t)OA_TC6_REG_ADDR(r))

void oa_tc6_plca_default(struct oa_tc6_plca_cfg *plca)
{
    if (plca == NULL) {
        return;
    }
    plca->enable = false;
    plca->node_id = 255U;
    plca->node_count = 8U;
    plca->to_timer = 32U;      /* LAN865x erratum s8: at least 29 */
    plca->burst_count = 0U;
    plca->burst_timer = 128U;
}

int oa_tc6_plca_set(struct oa_tc6 *tc6, const struct oa_tc6_plca_cfg *plca)
{
    int r;

    /* TOTMR = 0 (a zeroed config) would break PLCA: refused. */
    if (!tc6_valid(tc6) || plca == NULL || plca->to_timer == 0U) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    /* Disable, write the parameters, then enable if asked. */
    r = tc6_c45_locked(tc6, true, TC6_MMD_VEND2, TC6_PLCA_ADDR(OA_TC6_REG_PLCA_CTRL0), 0U, NULL);
    if (r == OA_TC6_OK) {
        r = tc6_c45_locked(tc6, true, TC6_MMD_VEND2, TC6_PLCA_ADDR(OA_TC6_REG_PLCA_CTRL1),
                           (uint16_t)(((unsigned)plca->node_count << 8) | plca->node_id), NULL);
    }
    if (r == OA_TC6_OK) {
        r = tc6_c45_locked(tc6, true, TC6_MMD_VEND2, TC6_PLCA_ADDR(OA_TC6_REG_PLCA_TOTMR),
                           (uint16_t)plca->to_timer, NULL);
    }
    if (r == OA_TC6_OK) {
        r = tc6_c45_locked(tc6, true, TC6_MMD_VEND2, TC6_PLCA_ADDR(OA_TC6_REG_PLCA_BURST),
                           (uint16_t)(((unsigned)plca->burst_count << 8) | plca->burst_timer), NULL);
    }
    if (r == OA_TC6_OK && plca->enable) {
        r = tc6_c45_locked(tc6, true, TC6_MMD_VEND2, TC6_PLCA_ADDR(OA_TC6_REG_PLCA_CTRL0),
                           (uint16_t)OA_TC6_PLCA_CTRL0_EN, NULL);
    }
    tc6_unlock(tc6);
    return r;
}

int oa_tc6_plca_get(struct oa_tc6 *tc6, struct oa_tc6_plca_cfg *plca)
{
    uint16_t ctrl0 = 0U;
    uint16_t ctrl1 = 0U;
    uint16_t totmr = 0U;
    uint16_t burst = 0U;
    int r;

    if (!tc6_valid(tc6) || plca == NULL) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    r = tc6_c45_locked(tc6, false, TC6_MMD_VEND2, TC6_PLCA_ADDR(OA_TC6_REG_PLCA_CTRL0), 0U, &ctrl0);
    if (r == OA_TC6_OK) {
        r = tc6_c45_locked(tc6, false, TC6_MMD_VEND2, TC6_PLCA_ADDR(OA_TC6_REG_PLCA_CTRL1), 0U, &ctrl1);
    }
    if (r == OA_TC6_OK) {
        r = tc6_c45_locked(tc6, false, TC6_MMD_VEND2, TC6_PLCA_ADDR(OA_TC6_REG_PLCA_TOTMR), 0U, &totmr);
    }
    if (r == OA_TC6_OK) {
        r = tc6_c45_locked(tc6, false, TC6_MMD_VEND2, TC6_PLCA_ADDR(OA_TC6_REG_PLCA_BURST), 0U, &burst);
    }
    tc6_unlock(tc6);
    if (r == OA_TC6_OK) {
        plca->enable = (ctrl0 & OA_TC6_PLCA_CTRL0_EN) != 0U;
        plca->node_count = (uint8_t)(ctrl1 >> 8);
        plca->node_id = (uint8_t)ctrl1;
        plca->to_timer = (uint8_t)totmr;
        plca->burst_count = (uint8_t)(burst >> 8);
        plca->burst_timer = (uint8_t)burst;
    }
    return r;
}

int oa_tc6_plca_status(struct oa_tc6 *tc6, bool *active)
{
    uint16_t v = 0U;
    int r;

    if (!tc6_valid(tc6) || active == NULL) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    r = tc6_c45_locked(tc6, false, TC6_MMD_VEND2, TC6_PLCA_ADDR(OA_TC6_REG_PLCA_STATUS), 0U, &v);
    tc6_unlock(tc6);
    if (r == OA_TC6_OK) {
        *active = (v & OA_TC6_PLCA_STATUS_PST) != 0U;
    }
    return r;
}

/* ======================================================================== */
/* Public API: information                                                  */
/* ======================================================================== */

enum oa_tc6_state oa_tc6_get_state(const struct oa_tc6 *tc6)
{
    if (!tc6_valid(tc6)) {
        return OA_TC6_STATE_OFF;
    }
    return (enum oa_tc6_state)tc6->state_;
}

int oa_tc6_get_info(struct oa_tc6 *tc6, struct oa_tc6_info *info)
{
    if (!tc6_valid(tc6) || info == NULL) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    *info = tc6->info_;
    tc6_unlock(tc6);
    return OA_TC6_OK;
}

int oa_tc6_get_stats(struct oa_tc6 *tc6, struct oa_tc6_stats *stats)
{
    if (!tc6_valid(tc6) || stats == NULL) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    *stats = tc6->stats_;
    stats->irqs = tc6->irqs_isr_ - tc6->irqs_base_;
    stats->kicks = tc6->kicks_isr_ - tc6->kicks_base_;
    tc6_unlock(tc6);
    return OA_TC6_OK;
}

int oa_tc6_clear_stats(struct oa_tc6 *tc6)
{
    if (!tc6_valid(tc6)) {
        return OA_TC6_E_INVAL;
    }
    tc6_lock(tc6);
    memset(&tc6->stats_, 0, sizeof(tc6->stats_));
    tc6->irqs_base_ = tc6->irqs_isr_;   /* the ISR counters are never written here */
    tc6->kicks_base_ = tc6->kicks_isr_;
    tc6_unlock(tc6);
    return OA_TC6_OK;
}
