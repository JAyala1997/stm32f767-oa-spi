/**
 * @file    oa_tc6.h
 * @brief   Portable driver for the OPEN Alliance TC6 "10BASE-T1x MAC-PHY
 *          Serial Interface" (OA-SPI), version 1.0 and 1.1 devices.
 *
 * Hardware and OS agnostic: the driver needs only C99 (stdint, stdbool,
 * stddef, string) and a small table of platform callbacks (struct
 * oa_tc6_ops): one full-duplex SPI transaction, a microsecond delay and,
 * optionally, a lock, a "wake the service context" hook and access to the
 * IRQn pin. It never allocates memory: the caller owns struct oa_tc6, which
 * holds every buffer, sized by the OA_TC6_* compile-time options below.
 *
 * Interrupt model (see docs/oa_tc6_driver_design.md, "Interrupts"):
 *   - Call oa_tc6_irq_handler() from the IRQn interrupt (falling edge or low
 *     level). It is ISR safe: it only sets a flag, optionally masks the host
 *     interrupt line and calls ops->notify().
 *   - Call oa_tc6_service() from ONE thread/loop context whenever notified.
 *     It does every data transaction: it answers each interrupt with at least
 *     one data chunk (the only thing that releases IRQn), keeps transferring
 *     while the MAC-PHY reports receive data (no new IRQ comes in that case),
 *     sends queued frames within the transmit credits, and handles extended
 *     status (STATUS0/STATUS1). It returns OA_TC6_SVC_IDLE once everything is
 *     done and IRQn is released, then re-enables the host interrupt.
 *
 * Thread safety: with ops->lock/unlock provided, every function except
 * oa_tc6_service() and oa_tc6_start() may be called from any thread;
 * oa_tc6_service() must only ever run in one context at a time, and
 * oa_tc6_start() must not run concurrently with it. oa_tc6_stop() may be
 * called at any time, also while oa_tc6_service() runs or recovers (a
 * generation counter makes the stop win). oa_tc6_irq_handler() and
 * oa_tc6_kick() are the only functions that may be called from an ISR.
 * Callbacks (ops->event, ops->vendor_setup) run without the driver lock held,
 * so they may call back into the driver (not oa_tc6_service()/oa_tc6_start()).
 *
 * Build: every translation unit that includes this header must see the same
 * OA_TC6_* options (they size struct oa_tc6). oa_tc6_init() is a macro that
 * passes sizeof(struct oa_tc6) as the caller sees it; the driver returns
 * OA_TC6_E_INVAL on a mismatch. To share options, define them in a file and
 * build with -DOA_TC6_CONFIG_HEADER='"my_oa_tc6_config.h"'.
 *
 * This driver replaces the ADI no-OS oa_tc6 driver; the two cannot be linked
 * into the same image (same symbol prefix).
 */
#ifndef OA_TC6_DRIVER_H
#define OA_TC6_DRIVER_H

#ifdef OA_TC6_CONFIG_HEADER
#include OA_TC6_CONFIG_HEADER
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OA_TC6_VERSION_MAJOR 1
#define OA_TC6_VERSION_MINOR 0
#define OA_TC6_VERSION_PATCH 0

/* ======================================================================== */
/* Compile-time options (override with -D or before including this file)    */
/* ======================================================================== */

/** Most data chunks in one data transaction (1..255). The data buffers hold
 *  this many chunks of OA_TC6_CHUNK_MAX payload bytes. 24 chunks = one
 *  maximum-size frame per transaction. Values above 31 only waste RAM: a
 *  transaction never needs more chunks than TXC or RCA allow, and both
 *  saturate at 31. */
#ifndef OA_TC6_SPI_BUF_CHUNKS
#define OA_TC6_SPI_BUF_CHUNKS 24U
#endif

/** Most registers in one control command (3..128; the driver itself reads
 *  IDVER, PHYID and STDCAP in one 3-register command). */
#ifndef OA_TC6_CTRL_MAX_REGS
#define OA_TC6_CTRL_MAX_REGS 16U
#endif

/** Transmit queue: number of frame slots and bytes per slot. A slot must hold
 *  the largest frame the application sends (plus the FCS when the host
 *  appends it, see cfg.tx_fcs_by_host). */
#ifndef OA_TC6_TX_QUEUE_LEN
#define OA_TC6_TX_QUEUE_LEN 4U
#endif
#ifndef OA_TC6_TX_FRAME_MAX
#define OA_TC6_TX_FRAME_MAX 1536U
#endif

/** Receive pool: number of frame slots and bytes per slot. A slot must hold
 *  the largest received frame, including the FCS when the MAC-PHY delivers it
 *  and VLAN tags. The receive timestamp is not stored in the slot. */
#ifndef OA_TC6_RX_QUEUE_LEN
#define OA_TC6_RX_QUEUE_LEN 8U
#endif
#ifndef OA_TC6_RX_FRAME_MAX
#define OA_TC6_RX_FRAME_MAX 1536U
#endif

/** Events buffered between two dispatches (see ops->event). Must be at
 *  least 2 * OA_TC6_TX_QUEUE_LEN + 8 (each TX slot can produce a TX_DONE or
 *  TX_DROPPED plus a TX_TIMESTAMP per dispatch). When full anyway, the oldest
 *  status events are merged; every merged or lost event is counted in
 *  stats.events_lost. */
#ifndef OA_TC6_EVENT_QUEUE_LEN
#define OA_TC6_EVENT_QUEUE_LEN 16U
#endif

/** Alignment, in bytes, of the four SPI buffers inside struct oa_tc6, and the
 *  multiple their lengths are rounded up to. Use the D-cache line size (e.g.
 *  32) to let a DMA engine work on them directly. Must be a power of two. */
#ifndef OA_TC6_BUF_ALIGN
#define OA_TC6_BUF_ALIGN 4U
#endif

/** How to ask the compiler for that alignment (placed after a declarator).
 *  GCC/Clang syntax by default; other compilers may define it, or leave it
 *  empty and place struct oa_tc6 on an OA_TC6_BUF_ALIGN boundary themselves
 *  (the buffers come first in the struct and their lengths are multiples of
 *  OA_TC6_BUF_ALIGN, so all four are then aligned). */
#ifndef OA_TC6_ALIGNED
#if defined(__GNUC__) || defined(__clang__)
#define OA_TC6_ALIGNED(n) __attribute__((aligned(n)))
#else
#define OA_TC6_ALIGNED(n)
#endif
#endif

/* ======================================================================== */
/* Return codes                                                             */
/* ======================================================================== */

#define OA_TC6_OK            0
#define OA_TC6_E_INVAL     (-1)   /**< bad argument or configuration */
#define OA_TC6_E_IO        (-2)   /**< ops->spi_xfer() failed */
#define OA_TC6_E_PROTO     (-3)   /**< bad echo, complement or HDRB in a control reply */
#define OA_TC6_E_TIMEOUT   (-4)   /**< RESETC did not come (the device answered) or MDIOACC did not finish */
#define OA_TC6_E_NOBUFS    (-5)   /**< no free TX slot / no RX frame queued / TSC capture slot in use */
#define OA_TC6_E_STATE     (-6)   /**< not allowed in the current state (e.g., TX while not RUNNING, also
                                       during recovery; PHY access before oa_tc6_start() read STDCAP) */
#define OA_TC6_E_NOTSUP    (-7)   /**< the device lacks the needed capability */
#define OA_TC6_E_NODEV     (-8)   /**< no device answers (idle bus: no control echo) */
#define OA_TC6_E_RESET     (-9)   /**< the device was reset (SYNC = 0) */
#define OA_TC6_E_FATAL     (-10)  /**< the data path stopped after repeated errors */

/* ======================================================================== */
/* Register map (MMS 0 standard registers, TC6 v1.1 section 9)               */
/* ======================================================================== */

/** Pack a memory map selector (0..15) and a 16-bit address into one value. */
#define OA_TC6_REG(mms, addr)   ((((uint32_t)(mms) & 0xFU) << 16) | ((uint32_t)(addr) & 0xFFFFU))
#define OA_TC6_REG_MMS(reg)     (((reg) >> 16) & 0xFU)
#define OA_TC6_REG_ADDR(reg)    ((reg) & 0xFFFFU)

/* Memory map selectors */
#define OA_TC6_MMS_STD        0U   /**< standard registers, PHY clause 22 at 0xFF00 */
#define OA_TC6_MMS_MAC        1U   /**< vendor MAC registers */
#define OA_TC6_MMS_PCS        2U   /**< PHY MMD 3 */
#define OA_TC6_MMS_PMA_PMD    3U   /**< PHY MMD 1 */
#define OA_TC6_MMS_VEND2      4U   /**< PHY MMD 31 (vendor specific 2, PLCA) */
#define OA_TC6_MMS_AN         5U   /**< PHY MMD 7 */
#define OA_TC6_MMS_POWER      6U   /**< PHY MMD 13 */

#define OA_TC6_REG_IDVER      OA_TC6_REG(0U, 0x0000U)
#define OA_TC6_REG_PHYID      OA_TC6_REG(0U, 0x0001U)
#define OA_TC6_REG_STDCAP     OA_TC6_REG(0U, 0x0002U)
#define OA_TC6_REG_RESET      OA_TC6_REG(0U, 0x0003U)
#define OA_TC6_REG_CONFIG0    OA_TC6_REG(0U, 0x0004U)
#define OA_TC6_REG_CONFIG1    OA_TC6_REG(0U, 0x0005U)
#define OA_TC6_REG_CONFIG2    OA_TC6_REG(0U, 0x0006U)
#define OA_TC6_REG_STATUS0    OA_TC6_REG(0U, 0x0008U)
#define OA_TC6_REG_STATUS1    OA_TC6_REG(0U, 0x0009U)
#define OA_TC6_REG_BUFSTS     OA_TC6_REG(0U, 0x000BU)
#define OA_TC6_REG_IMSK0      OA_TC6_REG(0U, 0x000CU)
#define OA_TC6_REG_IMSK1      OA_TC6_REG(0U, 0x000DU)
#define OA_TC6_REG_TTSCAH     OA_TC6_REG(0U, 0x0010U)
#define OA_TC6_REG_TTSCAL     OA_TC6_REG(0U, 0x0011U)
#define OA_TC6_REG_TTSCBH     OA_TC6_REG(0U, 0x0012U)
#define OA_TC6_REG_TTSCBL     OA_TC6_REG(0U, 0x0013U)
#define OA_TC6_REG_TTSCCH     OA_TC6_REG(0U, 0x0014U)
#define OA_TC6_REG_TTSCCL     OA_TC6_REG(0U, 0x0015U)
#define OA_TC6_REG_MDIOACC(n) OA_TC6_REG(0U, 0x0020U + ((n) & 7U))
#define OA_TC6_REG_C22(r)     OA_TC6_REG(0U, 0xFF00U + ((r) & 0x1FU))

/* IDVER */
#define OA_TC6_IDVER_MAJVER(v)    (((v) >> 4) & 0xFU)
#define OA_TC6_IDVER_MINVER(v)    ((v) & 0xFU)

/* STDCAP */
#define OA_TC6_STDCAP_TXFCSVC     (1UL << 10)
#define OA_TC6_STDCAP_IPRAC       (1UL << 9)
#define OA_TC6_STDCAP_DPRAC       (1UL << 8)
#define OA_TC6_STDCAP_CTC         (1UL << 7)
#define OA_TC6_STDCAP_FTSC        (1UL << 6)
#define OA_TC6_STDCAP_AIDC        (1UL << 5)
#define OA_TC6_STDCAP_SEQC        (1UL << 4)
#define OA_TC6_STDCAP_MINCPS(v)   ((v) & 0x7U)       /**< min chunk = 1 << MINCPS bytes */

/* RESET */
#define OA_TC6_RESET_SWRESET      (1UL << 0)

/* CONFIG0 */
#define OA_TC6_CONFIG0_SYNC       (1UL << 15)
#define OA_TC6_CONFIG0_TXFCSVE    (1UL << 14)
#define OA_TC6_CONFIG0_CSARFE     (1UL << 13)
#define OA_TC6_CONFIG0_ZARFE      (1UL << 12)
#define OA_TC6_CONFIG0_TXCTHRESH_SHIFT 10U
#define OA_TC6_CONFIG0_TXCTHRESH_MASK  (3UL << 10)   /**< 0 = 1, 1 = 4, 2 = 8, 3 = 16 credits */
#define OA_TC6_CONFIG0_TXCTE      (1UL << 9)
#define OA_TC6_CONFIG0_RXCTE      (1UL << 8)
#define OA_TC6_CONFIG0_FTSE       (1UL << 7)
#define OA_TC6_CONFIG0_FTSS       (1UL << 6)         /**< 0 = 32-bit, 1 = 64-bit timestamps */
#define OA_TC6_CONFIG0_PROTE      (1UL << 5)
#define OA_TC6_CONFIG0_SEQE       (1UL << 4)
#define OA_TC6_CONFIG0_CPS_MASK   (7UL << 0)         /**< chunk = 1 << CPS bytes (3..6) */

/* STATUS0 (W1C except PHYINT) and IMSK0 (same positions, 1 = masked) */
#define OA_TC6_STATUS0_TXPE       (1UL << 0)   /**< TX protocol error */
#define OA_TC6_STATUS0_TXBOE      (1UL << 1)   /**< TX buffer overflow */
#define OA_TC6_STATUS0_TXBUE      (1UL << 2)   /**< TX buffer underflow (cut-through) */
#define OA_TC6_STATUS0_RXBOE      (1UL << 3)   /**< RX buffer overflow */
#define OA_TC6_STATUS0_LOFE       (1UL << 4)   /**< loss of framing */
#define OA_TC6_STATUS0_HDRE       (1UL << 5)   /**< header parity error */
#define OA_TC6_STATUS0_RESETC     (1UL << 6)   /**< reset complete (non-maskable) */
#define OA_TC6_STATUS0_PHYINT     (1UL << 7)   /**< PHY interrupt (read-only, level) */
#define OA_TC6_STATUS0_TTSCAA     (1UL << 8)   /**< TX timestamp A captured */
#define OA_TC6_STATUS0_TTSCAB     (1UL << 9)
#define OA_TC6_STATUS0_TTSCAC     (1UL << 10)
#define OA_TC6_STATUS0_TXFCSE     (1UL << 11)  /**< host FCS invalid */
#define OA_TC6_STATUS0_CDPE       (1UL << 12)  /**< protected control data error */
#define OA_TC6_STATUS0_ALL        0x1FFFUL
/** Error bits unmasked by default (cfg.irq_unmask0). */
#define OA_TC6_STATUS0_ERRORS     (OA_TC6_STATUS0_TXPE | OA_TC6_STATUS0_TXBOE | OA_TC6_STATUS0_TXBUE | \
                                   OA_TC6_STATUS0_RXBOE | OA_TC6_STATUS0_LOFE | OA_TC6_STATUS0_HDRE | \
                                   OA_TC6_STATUS0_TXFCSE | OA_TC6_STATUS0_CDPE)

/* BUFSTS */
#define OA_TC6_BUFSTS_TXC(v)      (((v) >> 8) & 0xFFU)
#define OA_TC6_BUFSTS_RCA(v)      ((v) & 0xFFU)

/* MDIOACCn (indirect PHY access) */
#define OA_TC6_MDIOACC_TRDONE     (1UL << 31)
#define OA_TC6_MDIOACC_TAERR      (1UL << 30)
#define OA_TC6_MDIOACC_ST_C45     (0UL << 28)
#define OA_TC6_MDIOACC_ST_C22     (1UL << 28)
#define OA_TC6_MDIOACC_OP_ADDR    (0UL << 26)
#define OA_TC6_MDIOACC_OP_WRITE   (1UL << 26)
#define OA_TC6_MDIOACC_OP_INCR    (2UL << 26)
#define OA_TC6_MDIOACC_OP_READ    (3UL << 26)
#define OA_TC6_MDIOACC_PRTAD(a)   (((uint32_t)(a) & 0x1FU) << 21)
#define OA_TC6_MDIOACC_DEVAD(d)   (((uint32_t)(d) & 0x1FU) << 16)
#define OA_TC6_MDIOACC_DATA(x)    ((uint32_t)(x) & 0xFFFFU)

/* PLCA registers (OPEN Alliance TC14, PHY MMD 31 = MMS 4) */
#define OA_TC6_REG_PLCA_IDVER     OA_TC6_REG(4U, 0xCA00U)
#define OA_TC6_REG_PLCA_CTRL0     OA_TC6_REG(4U, 0xCA01U)
#define OA_TC6_REG_PLCA_CTRL1     OA_TC6_REG(4U, 0xCA02U)
#define OA_TC6_REG_PLCA_STATUS    OA_TC6_REG(4U, 0xCA03U)
#define OA_TC6_REG_PLCA_TOTMR     OA_TC6_REG(4U, 0xCA04U)
#define OA_TC6_REG_PLCA_BURST     OA_TC6_REG(4U, 0xCA05U)
#define OA_TC6_PLCA_CTRL0_EN      (1UL << 15)
#define OA_TC6_PLCA_CTRL0_RST     (1UL << 14)
#define OA_TC6_PLCA_STATUS_PST    (1UL << 15)

/* ======================================================================== */
/* Wire format (TC6 v1.1 sections 7.3 and 7.4). Odd parity in bit 0.         */
/* ======================================================================== */

/* Control command header */
#define OA_TC6_CTRL_DNC           (1UL << 31)   /* 0 for control */
#define OA_TC6_CTRL_HDRB          (1UL << 30)
#define OA_TC6_CTRL_WNR           (1UL << 29)
#define OA_TC6_CTRL_AID           (1UL << 28)
#define OA_TC6_CTRL_MMS_SHIFT     24U
#define OA_TC6_CTRL_ADDR_SHIFT    8U
#define OA_TC6_CTRL_LEN_SHIFT     1U            /* number of registers - 1 */

/* Data header (host to MAC-PHY) */
#define OA_TC6_HDR_DNC            (1UL << 31)
#define OA_TC6_HDR_SEQ            (1UL << 30)
#define OA_TC6_HDR_NORX           (1UL << 29)
#define OA_TC6_HDR_VS_SHIFT       22U
#define OA_TC6_HDR_DV             (1UL << 21)
#define OA_TC6_HDR_SV             (1UL << 20)
#define OA_TC6_HDR_SWO_SHIFT      16U           /* 32-bit words */
#define OA_TC6_HDR_EV             (1UL << 14)
#define OA_TC6_HDR_EBO_SHIFT      8U            /* bytes */
#define OA_TC6_HDR_TSC_SHIFT      6U

/* Data footer (MAC-PHY to host) */
#define OA_TC6_FTR_EXST           (1UL << 31)
#define OA_TC6_FTR_HDRB           (1UL << 30)
#define OA_TC6_FTR_SYNC           (1UL << 29)
#define OA_TC6_FTR_RCA(f)         (((f) >> 24) & 0x1FU)
#define OA_TC6_FTR_VS(f)          (((f) >> 22) & 0x3U)
#define OA_TC6_FTR_DV             (1UL << 21)
#define OA_TC6_FTR_SV             (1UL << 20)
#define OA_TC6_FTR_SWO(f)         (((f) >> 16) & 0xFU)
#define OA_TC6_FTR_FD             (1UL << 15)
#define OA_TC6_FTR_EV             (1UL << 14)
#define OA_TC6_FTR_EBO(f)         (((f) >> 8) & 0x3FU)
#define OA_TC6_FTR_RTSA           (1UL << 7)
#define OA_TC6_FTR_RTSP           (1UL << 6)
#define OA_TC6_FTR_TXC(f)         (((f) >> 1) & 0x1FU)

/** Largest chunk payload the protocol allows (CPS = 6). */
#define OA_TC6_CHUNK_MAX          64U

/* ======================================================================== */
/* Types                                                                    */
/* ======================================================================== */

struct oa_tc6;

/** Control (register access) protection mode. */
enum oa_tc6_prote {
    OA_TC6_PROTE_KEEP = 0,   /**< use whatever the device comes out of reset with */
    OA_TC6_PROTE_OFF,        /**< run unprotected (switched after reset if needed) */
    OA_TC6_PROTE_ON,         /**< run protected (switched after reset if needed) */
};

/** Receive frame alignment (CONFIG0.ZARFE / CSARFE). */
enum oa_tc6_rx_align {
    OA_TC6_RX_ALIGN_ANY = 0, /**< frames may start at any word, two frames may share a chunk */
    OA_TC6_RX_ALIGN_ZERO,    /**< ZARFE: frames start at word 0 of a chunk (LAN865x erratum s3) */
    OA_TC6_RX_ALIGN_CSN,     /**< CSARFE: one frame per CSn assertion */
};

/** Frame timestamping (CONFIG0.FTSE / FTSS). */
enum oa_tc6_timestamp_mode {
    OA_TC6_TS_OFF = 0,
    OA_TC6_TS_32,            /**< 2-bit seconds + 30-bit nanoseconds */
    OA_TC6_TS_64,            /**< 32-bit seconds + 30-bit nanoseconds */
};

/** Driver state. */
enum oa_tc6_state {
    OA_TC6_STATE_OFF = 0,    /**< after oa_tc6_init() or oa_tc6_stop(): no data path */
    OA_TC6_STATE_STARTING,   /**< oa_tc6_start() in progress (reset, configuration) */
    OA_TC6_STATE_RUNNING,    /**< SYNC set, frames flow */
    OA_TC6_STATE_RESET,      /**< the device reset itself; waiting for recovery or oa_tc6_start() */
    OA_TC6_STATE_FAILED,     /**< stopped after repeated errors; call oa_tc6_start() */
};

/** Runtime configuration. Fill with oa_tc6_default_cfg(), then adjust. */
struct oa_tc6_cfg {
    uint8_t chunk_size;              /**< payload bytes per chunk: 8, 16, 32 or 64 (default 64) */
    enum oa_tc6_prote prote;         /**< control protection (default KEEP) */
    enum oa_tc6_rx_align rx_align;   /**< default ANY */
    uint8_t txc_threshold;           /**< TX-credit IRQ threshold: 1, 4, 8 or 16 (default 1) */
    bool tx_cut_through;             /**< CONFIG0.TXCTE (default false) */
    bool rx_cut_through;             /**< CONFIG0.RXCTE (default false) */
    enum oa_tc6_timestamp_mode timestamps;   /**< default OFF */
    bool tx_fcs_by_host;             /**< CONFIG0.TXFCSVE: frames already carry an FCS (default false) */
    bool tx_pad;                     /**< pad TX frames shorter than 60 bytes with zeros (default true).
                                          Not applied with tx_fcs_by_host: the host pads before its FCS */
    bool tx_concat;                  /**< allow the end of one TX frame and the start of the next in one
                                          chunk (default false; LAN865x erratum s4). Reserved: this version
                                          never concatenates and ignores the field */
    bool rx_strip_fcs;               /**< remove the last 4 bytes of every RX frame. Only for devices that
                                          deliver the FCS (default false) */
    bool rx_keep_dropped;            /**< deliver frames the MAC-PHY flagged with FD, with
                                          OA_TC6_RXF_FD set, instead of dropping them (default false) */
    uint32_t irq_unmask0;            /**< STATUS0 bits to unmask in IMSK0 (default OA_TC6_STATUS0_ERRORS;
                                          TTSCAx are added when timestamps are on) */
    uint32_t irq_unmask1;            /**< STATUS1 (vendor) bits to unmask in IMSK1 (default 0) */
    uint8_t mdio_phy_addr;           /**< PHY address for indirect (MDIOACC) access (default 1) */
    bool c22_unsafe;                 /**< refuse every clause-22 access, direct and indirect (ADIN1140
                                          corrupts CONFIG0/2 when C22 is read while receiving) (default false) */
    uint16_t reset_timeout_ms;       /**< RESETC wait after a soft reset (default 1000) */
    uint8_t ctrl_retries;            /**< extra attempts after a failed control command (default 2) */
    uint8_t tx_retries;              /**< resends of a TX frame cut off by a header error (default 2) */
    uint8_t service_max_bursts;      /**< data transactions per oa_tc6_service() call (default 8) */
    uint8_t error_limit;             /**< consecutive data-path errors before FAILED (default 8) */
    bool auto_recover;               /**< on device reset (SYNC = 0) re-run the start sequence from
                                          oa_tc6_service() (default true) */
    uint8_t max_recoveries;          /**< consecutive automatic recoveries before FAILED; 0 = unlimited.
                                          The count restarts after 64 error-free data transactions
                                          (default 4) */
    uint32_t irq_oneshot1;           /**< STATUS1 (vendor) bits that are level sensitive: after each report
                                          they are masked in IMSK1 until oa_tc6_irq_rearm() (default 0).
                                          STATUS0.PHYINT is always handled this way */
};

/** One event, delivered to ops->event(). */
enum oa_tc6_event_type {
    OA_TC6_EV_RX_READY = 0,  /**< one or more frames are queued: call oa_tc6_rx_get() */
    OA_TC6_EV_TX_DONE,       /**< frame (cookie) completely handed to the MAC-PHY */
    OA_TC6_EV_TX_DROPPED,    /**< frame (cookie) given up; code = reason (OA_TC6_E_*) */
    OA_TC6_EV_TX_TIMESTAMP,  /**< TX timestamp of the frame (cookie) sent with tsc != 0; code != 0:
                                  the TTSCx read failed and ts is not valid */
    OA_TC6_EV_STATUS0,       /**< value = STATUS0 bits that were set (already cleared). PHYINT is
                                  then masked until oa_tc6_irq_rearm() */
    OA_TC6_EV_STATUS1,       /**< value = STATUS1 (vendor) bits that were set (already cleared) */
    OA_TC6_EV_DEVICE_RESET,  /**< the device reset itself (SYNC = 0 or RESETC while running) */
    OA_TC6_EV_RECOVERED,     /**< automatic recovery finished; frames flow again */
    OA_TC6_EV_FAILED,        /**< data path stopped; code = last error */
};

struct oa_tc6_timestamp {
    uint32_t sec;            /**< seconds (only 2 bits in 32-bit mode) */
    uint32_t nsec;           /**< nanoseconds, 0..999999999 */
};

struct oa_tc6_event {
    enum oa_tc6_event_type type;
    int32_t code;            /**< OA_TC6_E_* for TX_DROPPED and FAILED (and a failed TX_TIMESTAMP), else 0 */
    uint32_t value;          /**< STATUS0/STATUS1 bits; capture slot (1..3) for TX_TIMESTAMP */
    void *cookie;            /**< tx_opts.cookie for TX_DONE, TX_DROPPED, TX_TIMESTAMP */
    struct oa_tc6_timestamp ts;   /**< TX_TIMESTAMP only */
};

/** Options for one transmitted frame (all zero = defaults). */
struct oa_tc6_tx_opts {
    void *cookie;            /**< returned in TX_DONE / TX_DROPPED / TX_TIMESTAMP */
    uint8_t vs;              /**< header VS bits (vendor: ADIN2111 = destination port) */
    uint8_t tsc;             /**< 0 = no timestamp, 1..3 = capture into TTSCA/B/C */
};

/* Receive frame flags */
#define OA_TC6_RXF_FD        0x01U   /**< MAC-PHY flagged the frame for drop (rx_keep_dropped) */
#define OA_TC6_RXF_TS        0x02U   /**< ts is valid */
#define OA_TC6_RXF_TS_PERR   0x04U   /**< timestamp parity (RTSP) was wrong */

/** A received frame. Owned by the caller between oa_tc6_rx_get() and
 *  oa_tc6_rx_release(); the fields are read-only for the caller. */
struct oa_tc6_rx_frame {
    uint8_t *data;           /**< frame bytes (destination MAC first) */
    uint16_t len;            /**< bytes in data */
    uint8_t vs;              /**< footer VS bits of the start chunk (vendor: port/priority) */
    uint8_t flags;           /**< OA_TC6_RXF_* */
    struct oa_tc6_timestamp ts;
    /* private */
    uint8_t state_;
    uint8_t index_;
};

/** Device identity and capabilities, read during oa_tc6_start(). */
struct oa_tc6_info {
    uint32_t idver;
    uint32_t phyid;
    uint32_t stdcap;
    bool prote_reset_default;    /**< protection the device came out of reset with */
    bool prote_active;           /**< protection used now */
    uint8_t chunk_size;          /**< bytes */
};

/** PLCA (Physical Layer Collision Avoidance) settings, OPEN Alliance TC14. */
struct oa_tc6_plca_cfg {
    bool enable;
    uint8_t node_id;         /**< 0 = coordinator; 255 = not set */
    uint8_t node_count;      /**< coordinator only: nodes on the segment */
    uint8_t to_timer;        /**< transmit opportunity timer, bit times (default 32; LAN865x needs >= 29) */
    uint8_t burst_count;     /**< extra frames per opportunity (default 0) */
    uint8_t burst_timer;     /**< bit times to wait for the next burst frame (default 128) */
};

struct oa_tc6_stats {
    uint32_t tx_frames, tx_bytes, tx_dropped, tx_resends;
    uint32_t rx_frames, rx_bytes;
    uint32_t rx_drop_fd;          /**< FD set by the MAC-PHY */
    uint32_t rx_drop_nobuf;       /**< no free RX slot when a frame started */
    uint32_t rx_drop_oversize;    /**< longer than OA_TC6_RX_FRAME_MAX */
    uint32_t rx_drop_proto;       /**< broken SV/EV sequence, cut-off frames */
    uint32_t irqs, kicks, service_calls;
    uint32_t data_xfers, ctrl_xfers, chunks, empty_chunks;
    uint32_t footer_parity_errors, footer_hdrb, ctrl_errors, ctrl_retries, spi_errors;
    uint32_t sync_lost, recoveries, events_lost;
    uint32_t status0[13];         /**< per STATUS0 bit: how often it was seen set */
    uint32_t status1_events;
};

/** Platform callbacks. `user` is the pointer given to oa_tc6_init(). */
struct oa_tc6_ops {
    /** REQUIRED. One SPI transaction: assert CSn, clock len bytes full duplex
     *  (mode 0, MSB first) from tx into rx, deassert CSn. tx and rx never
     *  overlap and are OA_TC6_BUF_ALIGN aligned. Must keep CSn high for the
     *  device's minimum (about 40 ns) between transactions. May block (DMA).
     *  Return 0 on success, any negative value on failure. Never called from
     *  oa_tc6_irq_handler(). */
    int (*spi_xfer)(void *user, const uint8_t *tx, uint8_t *rx, size_t len);
    /** REQUIRED. Busy-wait or sleep for at least us microseconds. */
    void (*delay_us)(void *user, uint32_t us);
    /** Optional (both or neither). Non-recursive mutual exclusion between
     *  threads calling the driver. Never called from an ISR. */
    void (*lock)(void *user);
    void (*unlock)(void *user);
    /** Optional. Ask the service context to call oa_tc6_service() soon. May be
     *  called from the IRQ handler (ISR context) and from any thread. */
    void (*notify)(void *user);
    /** Optional. Return non-zero while IRQn is asserted (pin low). Lets the
     *  driver close the race of an edge-triggered host interrupt. */
    int (*irq_asserted)(void *user);
    /** Optional. Enable or disable the host interrupt for IRQn. When given,
     *  oa_tc6_irq_handler() disables it and oa_tc6_service() re-enables it
     *  when done: this makes a level-triggered interrupt safe. */
    void (*irq_enable)(void *user, bool enable);
    /** Optional. Pulse the device RESETn pin and wait until it is ready. */
    int (*hw_reset)(void *user);
    /** Optional. Called by oa_tc6_start() (and automatic recovery) after the
     *  standard configuration and before SYNC is set: do vendor set-up here
     *  (MAC enable, address filters, PLCA, PHY fix-ups) with the register API.
     *  Return >= 0 to continue, or a negative value to abort: oa_tc6_start()
     *  then returns that value (preferably an OA_TC6_E_* code), and a
     *  recovery ends in FAILED with it as the event code. */
    int (*vendor_setup)(struct oa_tc6 *tc6, void *user);
    /** Optional. Receives events, without the driver lock, from
     *  oa_tc6_service() (all types, recovery included), oa_tc6_start()
     *  (TX_DROPPED for frames queued before, RX_READY) and oa_tc6_stop()
     *  (TX_DROPPED). Never from an ISR. */
    void (*event)(void *user, const struct oa_tc6_event *ev);
};

/* ---- private layout (sizes from the options above); do not access ---- */

#define OA_TC6_ALIGN_UP_(n)   (((n) + (OA_TC6_BUF_ALIGN - 1U)) & ~(size_t)(OA_TC6_BUF_ALIGN - 1U))
#define OA_TC6_DATA_BUF_LEN   OA_TC6_ALIGN_UP_((size_t)OA_TC6_SPI_BUF_CHUNKS * (OA_TC6_CHUNK_MAX + 4U))
#define OA_TC6_CTRL_BUF_LEN   OA_TC6_ALIGN_UP_(8U + 8U * (size_t)OA_TC6_CTRL_MAX_REGS)

struct oa_tc6_tx_slot_ {
    uint8_t data[OA_TC6_TX_FRAME_MAX];
    uint16_t len;            /* frame bytes (after padding) */
    uint16_t sent;           /* bytes already placed in chunks */
    uint8_t state;           /* free / owned by the caller / queued (sent > 0: in flight) */
    uint8_t vs, tsc, resends;
    void *cookie;
};

struct oa_tc6 {
    uint8_t spi_tx_[OA_TC6_DATA_BUF_LEN] OA_TC6_ALIGNED(OA_TC6_BUF_ALIGN);
    uint8_t spi_rx_[OA_TC6_DATA_BUF_LEN] OA_TC6_ALIGNED(OA_TC6_BUF_ALIGN);
    uint8_t ctrl_tx_[OA_TC6_CTRL_BUF_LEN] OA_TC6_ALIGNED(OA_TC6_BUF_ALIGN);
    uint8_t ctrl_rx_[OA_TC6_CTRL_BUF_LEN] OA_TC6_ALIGNED(OA_TC6_BUF_ALIGN);

    struct oa_tc6_cfg cfg_;
    const struct oa_tc6_ops *ops_;
    void *user_;
    struct oa_tc6_info info_;
    struct oa_tc6_stats stats_;
    volatile uint8_t state_;          /* enum oa_tc6_state */

    /* Interrupt / service hand-off (written by the ISR or other threads). */
    volatile uint8_t irq_pending_;
    volatile uint8_t kick_pending_;
    volatile uint32_t irqs_isr_;       /* written only by oa_tc6_irq_handler() */
    volatile uint32_t kicks_isr_;      /* written only by oa_tc6_kick() */
    uint32_t irqs_base_, kicks_base_;  /* values at oa_tc6_clear_stats() */
    uint32_t gen_;                     /* bumped by start and stop */
    uint32_t start_gen_;               /* gen_ of the start sequence running */

    /* Data-path state, mirrors the MAC-PHY's view (TC6 section 8). */
    uint8_t txc_;            /* TX credits from the last good footer */
    uint8_t rca_;            /* RX chunks available from the last good footer */
    bool exst_;              /* a footer had EXST: read STATUS0/STATUS1 */
    bool need_footer_;       /* a footer was lost or is stale: do one more data chunk */
    bool have_caps_;         /* info_ (STDCAP) was read by oa_tc6_start() */
    bool hdrb_seen_;         /* HDRB since the last status read (explains HDRE) */
    uint8_t errors_;         /* consecutive data-path errors */
    uint8_t irq_stuck_;      /* consecutive answered IRQs with no cause found */
    uint8_t recoveries_;     /* consecutive automatic recoveries */
    uint8_t stable_;         /* error-free data transactions since the last recovery (saturates) */
    uint32_t imsk0_, imsk1_; /* mask values written at start (one-shot bits not included) */
    uint32_t oneshot0_, oneshot1_;   /* one-shot bits masked now */

    /* TX queue: slots plus a FIFO of committed slot indexes. */
    struct oa_tc6_tx_slot_ tx_[OA_TC6_TX_QUEUE_LEN];
    uint8_t tx_fifo_[OA_TC6_TX_QUEUE_LEN];
    uint8_t tx_head_, tx_count_;
    uint8_t tx_prov_;        /* FIFO head frames fully sent, not yet confirmed */
    uint8_t tx_ok_;          /* of those, confirmed by a later good footer */
    uint8_t ts_busy_;        /* TSC capture slots in use (bit 0 = A) */
    void *ts_cookie_[3];     /* TX timestamp capture A/B/C -> frame cookie */
    uint8_t xc_[OA_TC6_SPI_BUF_CHUNKS];   /* per chunk of the last transaction: TX slot (| 0x80 = EV) */

    /* RX pool: slots plus a FIFO of completed frames (arrival order). */
    uint8_t rx_buf_[OA_TC6_RX_QUEUE_LEN][OA_TC6_RX_FRAME_MAX];
    struct oa_tc6_rx_frame rx_[OA_TC6_RX_QUEUE_LEN];
    uint8_t rx_fifo_[OA_TC6_RX_QUEUE_LEN];
    uint8_t rx_head_, rx_count_;
    int16_t rx_cur_;         /* slot being assembled, -1 = none */
    uint16_t rx_ts_need_;    /* timestamp bytes still to strip */
    uint8_t rx_ts_len_;      /* 4 or 8 */
    uint8_t rx_ts_rtsp_;     /* RTSP of the start chunk */
    uint8_t rx_ts_raw_[8];
    bool rx_stashed_;        /* rx_stash_ holds a frame start without a slot */
    uint8_t rx_stash_n_;     /* bytes in rx_stash_ */
    uint32_t rx_stash_ftr_;  /* footer of the chunk the start came in */
    uint8_t rx_stash_[64];   /* at most one chunk of payload */

    /* Events waiting for dispatch (outside the lock). */
    struct oa_tc6_event ev_[OA_TC6_EVENT_QUEUE_LEN];
    uint8_t ev_head_, ev_count_;
    bool dispatching_;
    bool rx_ready_queued_;   /* an RX_READY event is waiting in ev_ */
};

/* ======================================================================== */
/* API                                                                      */
/* ======================================================================== */

/** Fill cfg with the defaults documented in struct oa_tc6_cfg. */
void oa_tc6_default_cfg(struct oa_tc6_cfg *cfg);

/** Set up the descriptor. No SPI traffic. cfg and ops are copied/kept (ops
 *  must stay valid). State becomes OFF. OA_TC6_E_INVAL also when the
 *  caller's struct oa_tc6 layout (compile-time options) differs from the
 *  driver's. oa_tc6_init() is a macro around oa_tc6_init_sized(). */
int oa_tc6_init_sized(struct oa_tc6 *tc6, const struct oa_tc6_cfg *cfg,
                      const struct oa_tc6_ops *ops, void *user, size_t size);
#define oa_tc6_init(tc6, cfg, ops, user) \
    oa_tc6_init_sized((tc6), (cfg), (ops), (user), sizeof(struct oa_tc6))

/**
 * Bring the device up: optional hardware reset (ops->hw_reset), detect the
 * control protection, soft reset and wait for RESETC, clear it, read IDVER,
 * PHYID and STDCAP, check cfg against the capabilities, write CONFIG0 (chunk
 * size, alignment, cut-through, timestamps, FCS, protection), IMSK0/IMSK1,
 * call ops->vendor_setup(), set SYNC, read BUFSTS, and do one empty data
 * chunk to release IRQn. Drops every queued TX frame (TX_DROPPED); received
 * frames stay queued. Blocking: up to about 2 * cfg.reset_timeout_ms (device
 * wake-up, then RESETC) plus ops->hw_reset. State: STARTING, then RUNNING, or
 * OFF on error. Also leaves FAILED. Must not run concurrently with
 * oa_tc6_service(); OA_TC6_E_STATE if oa_tc6_stop() interrupts it.
 */
int oa_tc6_start(struct oa_tc6 *tc6);

/** Stop the data path: mask IMSK0/IMSK1 (if the device answers), disable the
 *  host interrupt, drop queued TX frames (TX_DROPPED events) and in-progress
 *  RX. Frames the caller holds stay valid until released. State becomes OFF
 *  (also from FAILED or during a recovery, which it cancels). The device is
 *  not reset: SYNC stays 1 and a frame it was receiving may stay half done;
 *  oa_tc6_start() resets it. */
int oa_tc6_stop(struct oa_tc6 *tc6);

/** IRQn interrupt handler. ISR safe, never blocks, no SPI. Call it from the
 *  falling-edge or low-level interrupt of the IRQn pin. */
void oa_tc6_irq_handler(struct oa_tc6 *tc6);

/** Ask for a service run (e.g., from a fallback timer). ISR safe. The next
 *  oa_tc6_service() does at least one data chunk to get a fresh footer, so
 *  periodic kicks also work without an interrupt (polling). */
void oa_tc6_kick(struct oa_tc6 *tc6);

/* oa_tc6_service() result flags (a value >= 0) */
#define OA_TC6_SVC_IDLE      0x00   /**< nothing left: wait for notify/IRQ */
#define OA_TC6_SVC_AGAIN     0x01   /**< budget used up with work left: call again soon */
#define OA_TC6_SVC_TX_WAIT   0x02   /**< frames wait for TX credits (an IRQ will come; polling
                                         now and then is a safe fallback) */
#define OA_TC6_SVC_RX_FULL   0x04   /**< RX data waits but every RX slot is taken: release
                                         frames (oa_tc6_rx_release() notifies) */
#define OA_TC6_SVC_STOPPED   0x08   /**< state is not RUNNING (with AGAIN after a device reset when
                                         cfg.auto_recover is set: the next call recovers) */

/**
 * Do the pending work: answer interrupts, move frames, handle status, and
 * recover from a device reset when cfg.auto_recover is set. Runs at most
 * cfg.service_max_bursts data transactions. Dispatches events to
 * ops->event() before it returns. Returns OA_TC6_SVC_* flags (>= 0) or a
 * negative OA_TC6_E_* code. Call it again right away while the result has
 * OA_TC6_SVC_AGAIN; otherwise wait for ops->notify().
 */
int oa_tc6_service(struct oa_tc6 *tc6);

/* ---- transmit ---- */

/** Reserve a TX slot. *buf points to OA_TC6_TX_FRAME_MAX bytes the caller
 *  fills with a frame (destination MAC first, no FCS unless tx_fcs_by_host). */
int oa_tc6_tx_alloc(struct oa_tc6 *tc6, uint8_t **buf);
/** Queue a slot from oa_tc6_tx_alloc() with len bytes. opts may be NULL.
 *  Frames go out in commit order. Notifies the service context.
 *  OA_TC6_E_STATE unless RUNNING; OA_TC6_E_NOBUFS when opts->tsc names a
 *  capture slot whose timestamp is still pending (the slot stays with the
 *  caller in both cases). */
int oa_tc6_tx_commit(struct oa_tc6 *tc6, uint8_t *buf, size_t len,
                     const struct oa_tc6_tx_opts *opts);
/** Give back a slot from oa_tc6_tx_alloc() without sending it. */
int oa_tc6_tx_cancel(struct oa_tc6 *tc6, uint8_t *buf);
/** Copy a frame into a free slot and queue it (alloc + memcpy + commit).
 *  Returns OA_TC6_E_NOBUFS when every slot is in use. */
int oa_tc6_send(struct oa_tc6 *tc6, const void *frame, size_t len,
                const struct oa_tc6_tx_opts *opts);
/** Number of free TX slots. */
unsigned oa_tc6_tx_free(struct oa_tc6 *tc6);

/** Unmask one-shot status bits again after the application has cleared their
 *  source: STATUS0.PHYINT and cfg.irq_oneshot1 bits are masked after each
 *  report so a level cause cannot keep IRQn low. Only bits that are one-shot
 *  and unmasked by cfg are touched. */
int oa_tc6_irq_rearm(struct oa_tc6 *tc6, uint32_t status0, uint32_t status1);

/* ---- receive ---- */

/** Take the oldest received frame (arrival order). OA_TC6_E_NOBUFS if none. */
int oa_tc6_rx_get(struct oa_tc6 *tc6, struct oa_tc6_rx_frame **frame);
/** Return a frame from oa_tc6_rx_get(). Notifies the service context if it
 *  was waiting for a free slot. */
int oa_tc6_rx_release(struct oa_tc6 *tc6, struct oa_tc6_rx_frame *frame);

/* ---- registers (control transactions) ---- */

/** reg = OA_TC6_REG(mms, addr). One command per CSn assertion; the echo (and
 *  the complements in protected mode) is checked; a failed command is
 *  repeated up to cfg.ctrl_retries times. Allowed in every state after
 *  oa_tc6_init(). */
int oa_tc6_reg_read(struct oa_tc6 *tc6, uint32_t reg, uint32_t *val);
int oa_tc6_reg_write(struct oa_tc6 *tc6, uint32_t reg, uint32_t val);
/** Read-modify-write: new = (old & ~mask) | (val & mask). */
int oa_tc6_reg_update(struct oa_tc6 *tc6, uint32_t reg, uint32_t mask, uint32_t val);
/** n consecutive registers (address auto-increment), 1..OA_TC6_CTRL_MAX_REGS. */
int oa_tc6_reg_read_multi(struct oa_tc6 *tc6, uint32_t reg, uint32_t *vals, unsigned n);
int oa_tc6_reg_write_multi(struct oa_tc6 *tc6, uint32_t reg, const uint32_t *vals, unsigned n);

/* ---- PHY ---- */

/** Clause 22 register 0..31: direct (MMS 0 0xFF00) when STDCAP.DPRAC,
 *  else indirect through MDIOACC. OA_TC6_E_NOTSUP when cfg.c22_unsafe.
 *  PHY functions return OA_TC6_E_STATE until oa_tc6_start() has read
 *  STDCAP. Indirect accesses hold the driver lock for the whole MDIOACC
 *  sequence (polling included, about 10 ms at most). */
int oa_tc6_mdio_c22_read(struct oa_tc6 *tc6, uint8_t reg, uint16_t *val);
int oa_tc6_mdio_c22_write(struct oa_tc6 *tc6, uint8_t reg, uint16_t val);
/** Clause 45 MMD register: direct through the MMS map (MMD 3, 1, 31, 7, 13 ->
 *  MMS 2..6) when STDCAP.DPRAC, else indirect through MDIOACC. */
int oa_tc6_mdio_c45_read(struct oa_tc6 *tc6, uint8_t mmd, uint16_t reg, uint16_t *val);
int oa_tc6_mdio_c45_write(struct oa_tc6 *tc6, uint8_t mmd, uint16_t reg, uint16_t val);

/** PLCA settings (TC14 registers in MMD 31). oa_tc6_plca_default() fills
 *  enable = false, node_id = 255, node_count = 8, to_timer = 32,
 *  burst_count = 0, burst_timer = 128. */
void oa_tc6_plca_default(struct oa_tc6_plca_cfg *plca);
int oa_tc6_plca_set(struct oa_tc6 *tc6, const struct oa_tc6_plca_cfg *plca);
int oa_tc6_plca_get(struct oa_tc6 *tc6, struct oa_tc6_plca_cfg *plca);
/** *active = PLCA STATUS.PST (beacons seen / sent). */
int oa_tc6_plca_status(struct oa_tc6 *tc6, bool *active);

/* ---- information ---- */

enum oa_tc6_state oa_tc6_get_state(const struct oa_tc6 *tc6);
int oa_tc6_get_info(struct oa_tc6 *tc6, struct oa_tc6_info *info);
int oa_tc6_get_stats(struct oa_tc6 *tc6, struct oa_tc6_stats *stats);
int oa_tc6_clear_stats(struct oa_tc6 *tc6);

#ifdef __cplusplus
}
#endif

#endif /* OA_TC6_DRIVER_H */
