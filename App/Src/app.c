/**
 * @file    app.c
 * @brief   OA-SPI CLI on FreeRTOS: brings up the MAC-PHY with no-OS oa_tc6,
 *          services it from its own task and implements the console commands.
 *
 * Tasks (highest priority first):
 *   "oa"   services the MAC-PHY. Woken by the IRQn edge interrupt, by the CLI
 *          after it queued a TX frame, and every poll period as a fallback.
 *          While IRQn stays low it keeps servicing (level semantics). Never
 *          prints: received frames go to the CLI through a message buffer.
 *   "cli"  the console: line editing, commands, and all printing (received
 *          frames and event reports are printed when the console is idle).
 *   "led"  heartbeat on LD1.
 *
 * Locking: s_lock (a mutex, so priority inheritance applies) guards s_oa,
 * s_spi, the counters and every oa_tc6 call, from either task. oa_tc6's own
 * ctrl/data locks (FreeRTOS mutexes via rtos_glue.c) sit inside it.
 *
 * Only OPEN Alliance standard registers (MMS 0) are touched here, so the
 * firmware works with any TC6 MAC-PHY. Vendor set-up (PLCA, PHY tuning,
 * MAC filters) is done with 'wr', or added to cmd_init() for a given part.
 */
#include "app.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "FreeRTOS.h"
#include "board.h"
#include "cli.h"
#include "console.h"
#include "eth.h"
#include "message_buffer.h"
#include "oa_port.h"
#include "oa_tc6.h"
#include "rtos_glue.h"
#include "semphr.h"
#include "task.h"

#ifndef OA_SPI_HZ_DEFAULT
#define OA_SPI_HZ_DEFAULT 13500000U
#endif
#ifndef OA_PROTECTED_SPI_DEFAULT
#define OA_PROTECTED_SPI_DEFAULT 0
#endif

/* OPEN Alliance TC6 CONFIG0 fields (MMS 0, 0x0004). */
#define CFG0_SYNC        NO_OS_BIT(15)
#define CFG0_TXFCSVE     NO_OS_BIT(14)
#define CFG0_PROTE       NO_OS_BIT(5)
#define CFG0_CPS_MASK    NO_OS_GENMASK(2, 0)
#define CFG0_CPS_64      6U          /* 64-byte chunk payload, the only size oa_tc6 supports */
#define IMSK0_ERRORS     (OA_TC6_IMASK0_TXPEM | OA_TC6_IMASK0_TXBOEM | OA_TC6_IMASK0_TXBUEM | \
                          OA_TC6_IMASK0_RXBOEM | OA_TC6_IMASK0_LOFEM | OA_TC6_IMASK0_HDREM)

/* ------------------------------------------------------------- tuning ---- */
#define OA_TASK_PRIO      3U
#define CLI_TASK_PRIO     2U
#define LED_TASK_PRIO     1U
#define OA_TASK_STACK     768U       /* words; oa_tc6_thread + SPI, no printf */
#define CLI_TASK_STACK    1536U      /* words; printf and the command handlers */
#define LED_TASK_STACK    128U       /* words */

#define RX_MB_BYTES       8192U      /* received frames waiting to be printed */
#define CLI_IDLE_MS       20U        /* print pending output after this much console silence */
#define OA_SERVICE_BURST  8U         /* service cycles per wake-up while work remains */
#define TX_BUF_WAIT_MS    500U       /* give up on a frame if no TX buffer frees up */
#define REPORT_PERIOD_MS  1000U      /* event / error reports at most this often */
#define SVC_CYCLES_MAX    64U        /* 'svc' upper bound */
#define TX_STALL_RETRY_MS 2U         /* re-check TX credits this often while a frame waits */
#define HEARTBEAT_MS      500U

typedef enum { RX_OFF, RX_SUMMARY, RX_HEX, RX_FULL } rx_mode_t;

static const char *const k_event_names[] = {
    "RX", "TX", "TXPE (TX protocol error)", "TXBOE (TX buffer overflow)",
    "TXBUE (TX buffer underflow)", "RXBOE (RX buffer overflow)",
    "LOFE (loss of frame)", "HDRE (header error)", "SYNCE (sync lost)",
};
#define EVENT_COUNT (sizeof(k_event_names) / sizeof(k_event_names[0]))

/* A received frame as queued for printing: header, then len bytes. */
typedef struct {
    uint16_t len;
    uint8_t flags;              /* RXF_* */
    uint8_t vs;
} rx_rec_hdr_t;
#define RXF_FD    0x01U         /* frame_drop: the MAC-PHY flagged it invalid */
#define RXF_RTSA  0x02U
#define RXF_RTSP  0x04U
#define RX_REC_MAX (sizeof(rx_rec_hdr_t) + CONFIG_OA_CHUNK_BUFFER_SIZE)

/* ------------------------------------------------------------- state ----- */
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_oa_task;
static MessageBufferHandle_t s_rx_mb;

static struct no_os_spi_desc *s_spi;
static struct oa_tc6_desc *s_oa;

static uint32_t s_spi_hz = OA_SPI_HZ_DEFAULT;
static bool s_prote = (OA_PROTECTED_SPI_DEFAULT != 0);      /* mode to run in */
/* The part's protection mode after a reset, as last detected by 'init'.
 * oa_tc6_init() soft-resets the part and then reads STATUS0 in the mode it
 * was given, so it must be given this one, not s_prote. */
static bool s_rst_prote = (OA_PROTECTED_SPI_DEFAULT != 0);
static enum oa_tc6_bufst_polling s_bufst = OA_TC6_FOOTER_POLL;
/* Locally administered unicast address (bit 1 of the first byte set). */
static uint8_t s_mac[ETH_ALEN] = {0x02, 0x00, 0x00, 0xF7, 0x67, 0x01};

static volatile rx_mode_t s_rx_mode = RX_SUMMARY;
static volatile bool s_poll_on = true;
static volatile uint32_t s_poll_ms = 10U;

static uint8_t s_frame[ETH_MAX_LEN];                     /* CLI task: frame being built */
static uint8_t s_rx_rec[RX_REC_MAX];                     /* under s_lock: record being queued */
static uint8_t s_rx_print[RX_REC_MAX];                   /* CLI task: record being printed */
static uint32_t s_last_report_ms;
static TaskHandle_t s_cli_task;
static TaskHandle_t s_led_task;

/* Written under s_lock; read by the CLI without it (32-bit reads are atomic),
 * or copied under it for 'stats'. */
typedef struct {
    uint32_t events[EVENT_COUNT];
    uint32_t events_reported[EVENT_COUNT];
    uint32_t svc_calls;
    uint32_t svc_errors;
    uint32_t svc_errors_reported;
    int last_svc_error;
    uint32_t tx_queued;
    uint32_t tx_dropped;            /* no TX buffer within TX_BUF_WAIT_MS */
    uint32_t rx_frames;
    uint32_t rx_fd;                 /* frames the MAC-PHY flagged as invalid */
    uint32_t rx_print_dropped;      /* RX message buffer full: frame counted, not printed */
} app_counters_t;
static app_counters_t s_cnt;

/* ----------------------------------------------------------- helpers ----- */
static void lock(void)
{
    (void)xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    (void)xSemaphoreGive(s_lock);
}

/* Wake the OA task (task context). */
static void kick(void)
{
    if (s_oa_task != NULL) {
        xTaskNotifyGive(s_oa_task);
    }
}

/* IRQn falling edge (ISR context). */
static void irq_cb(void)
{
    BaseType_t woken = pdFALSE;
    if (s_oa_task != NULL) {
        vTaskNotifyGiveFromISR(s_oa_task, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

static int need_oa(void)
{
    if (s_oa == NULL) {
        printf("MAC-PHY not initialised: run 'init' first\n");
        return -ENODEV;
    }
    return 0;
}

/* Called inside oa_tc6_thread(), i.e. with s_lock held. */
static void oa_event_cb(struct oa_tc6_desc *desc, uint32_t event, void *arg)
{
    (void)desc;
    (void)arg;
    if (event < EVENT_COUNT) {
        s_cnt.events[event]++;
    }
}

/* Move completed RX frames to the print queue. s_lock held. */
static void drain_rx_locked(void)
{
    struct oa_tc6_frame_buffer *fb;

    while (oa_tc6_get_rx_frame(s_oa, &fb) == 0) {
        s_cnt.rx_frames++;
        if (fb->frame_drop) {
            s_cnt.rx_fd++;
        }
        board_led_toggle(BOARD_LED_BLUE_PIN);
        if (s_rx_mode != RX_OFF) {
            rx_rec_hdr_t h = {
                .len = (uint16_t)fb->len,
                .flags = (uint8_t)((fb->frame_drop ? RXF_FD : 0U) | (fb->rtsa ? RXF_RTSA : 0U) |
                                   (fb->rtsp ? RXF_RTSP : 0U)),
                .vs = fb->vs,
            };
            const uint32_t n = (fb->len <= CONFIG_OA_CHUNK_BUFFER_SIZE) ? fb->len : CONFIG_OA_CHUNK_BUFFER_SIZE;
            memcpy(s_rx_rec, &h, sizeof(h));
            memcpy(&s_rx_rec[sizeof(h)], fb->data, n);
            if (xMessageBufferSend(s_rx_mb, s_rx_rec, sizeof(h) + n, 0U) == 0U) {
                s_cnt.rx_print_dropped++;
            }
        }
        /* oa_tc6 sets frame_drop/rtsa/rtsp only on some RX paths (not for a
         * frame that fits in one chunk), so clear them before the buffer is
         * reused: a later frame must not inherit this one's flags. */
        fb->frame_drop = false;
        fb->rtsa = false;
        fb->rtsp = false;
        fb->vs = 0U;
        (void)oa_tc6_put_rx_frame(s_oa, fb);
    }
}

/* One oa_tc6 service cycle followed by draining the received frames. s_lock held. */
static int service_locked(void)
{
    if (s_oa == NULL) {
        return -ENODEV;
    }
    const int ret = oa_tc6_thread(s_oa);
    s_cnt.svc_calls++;
    if (ret != 0) {
        s_cnt.svc_errors++;
        s_cnt.last_svc_error = ret;
    }
    drain_rx_locked();
    return ret;
}

/* 1 if a queued TX frame waits to go out. s_lock held. */
static bool tx_waiting_locked(void)
{
    for (uint32_t i = 0U; i < OA_TX_FRAME_BUFF_NUM; i++) {
        if (s_oa->user_tx_frame_buffer[i].state == OA_BUFF_TX_READY) {
            return true;
        }
    }
    return false;
}

/* ---------------------------------------------------------------- tasks -- */
static void oa_task(void *arg)
{
    (void)arg;
    bool again = false;                 /* work left that can be done now */
    bool tx_stalled = false;            /* a frame waits, but the MAC-PHY has no TX credits */

    for (;;) {
        TickType_t wait;
        if (again) {
            wait = 1U;                  /* work left: come back next tick, let others run */
        } else if (tx_stalled) {
            /* Not every part raises IRQn when TX credits return: look again soon. */
            wait = pdMS_TO_TICKS(TX_STALL_RETRY_MS);
        } else if (s_poll_on && s_poll_ms != 0U) {
            wait = pdMS_TO_TICKS(s_poll_ms);
        } else {
            wait = portMAX_DELAY;
        }
        (void)ulTaskNotifyTake(pdTRUE, wait);
        again = false;
        tx_stalled = false;
        if (!s_poll_on) {
            continue;                   /* manual mode: only 'svc' and 'send' service */
        }
        lock();
        for (uint32_t k = 0U; k < OA_SERVICE_BURST && s_oa != NULL; k++) {
            (void)service_locked();
            /* One SPI transfer per oa_tc6_thread() call (CONFIG_OA_THREAD_RX_LIMIT=0),
             * so loop here: RX chunks waiting (IRQn low or RCA > 0), or a frame
             * to send with TX credits for it. */
            const bool tx = tx_waiting_locked();
            again = oa_port_irq_asserted() || s_oa->data_rx_credit != 0U ||
                    (tx && s_oa->data_tx_credit != 0U);
            tx_stalled = tx && s_oa->data_tx_credit == 0U;
            if (!again) {
                break;
            }
        }
        unlock();
    }
}

static void led_task(void *arg)
{
    (void)arg;
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&last, pdMS_TO_TICKS(HEARTBEAT_MS));
        board_led_toggle(BOARD_LED_GREEN_PIN);
    }
}

/* ------------------------------------------------------- CLI-side output -- */
static void print_rx_record(const uint8_t *rec, uint32_t size)
{
    rx_rec_hdr_t h;
    memcpy(&h, rec, sizeof(h));
    const uint8_t *data = &rec[sizeof(h)];
    const uint32_t n = size - (uint32_t)sizeof(h);
    const rx_mode_t mode = s_rx_mode;

    eth_print_summary((h.flags & RXF_FD) ? "RX(FD)" : "RX", data, n);
    if (h.vs != 0U || (h.flags & RXF_RTSA) != 0U) {
        printf("  vs=%u rtsa=%u rtsp=%u\n", (unsigned)h.vs, (h.flags & RXF_RTSA) ? 1U : 0U,
               (h.flags & RXF_RTSP) ? 1U : 0U);
    }
    if (mode == RX_HEX) {
        eth_hexdump(data, n, 64U);
    } else if (mode == RX_FULL) {
        eth_hexdump(data, n, 0U);
    }
}

/* Print queued RX frames and due event reports. CLI task only.
 * new_line: the prompt is on screen, so start on a fresh line first.
 * Returns 1 if anything was printed. */
static int print_pending(bool new_line)
{
    int printed = 0;

    for (;;) {
        const size_t size = xMessageBufferReceive(s_rx_mb, s_rx_print, sizeof(s_rx_print), 0U);
        if (size < sizeof(rx_rec_hdr_t)) {
            break;
        }
        if (!printed && new_line) {
            printf("\n");
        }
        printed = 1;
        print_rx_record(s_rx_print, (uint32_t)size);
    }

    const uint32_t now = HAL_GetTick();
    if ((now - s_last_report_ms) >= REPORT_PERIOD_MS) {
        s_last_report_ms = now;
        /* Error events only (RX/TX are routine). */
        for (uint32_t e = OA_TC6_EVENT_TXPE; e < EVENT_COUNT; e++) {
            const uint32_t total = s_cnt.events[e];
            if (total != s_cnt.events_reported[e]) {
                if (!printed && new_line) {
                    printf("\n");
                }
                printed = 1;
                printf("[event] %s x%" PRIu32 " (total %" PRIu32 ")\n", k_event_names[e],
                       total - s_cnt.events_reported[e], total);
                s_cnt.events_reported[e] = total;
                board_led_set(BOARD_LED_RED_PIN, 1);
            }
        }
        const uint32_t errs = s_cnt.svc_errors;
        if (errs != s_cnt.svc_errors_reported) {
            if (!printed && new_line) {
                printf("\n");
            }
            printed = 1;
            printf("[error] oa_tc6_thread failed x%" PRIu32 ", last %d\n",
                   errs - s_cnt.svc_errors_reported, s_cnt.last_svc_error);
            s_cnt.svc_errors_reported = errs;
            board_led_set(BOARD_LED_RED_PIN, 1);
        }
    }
    return printed;
}

static int cli_idle(void)
{
    return print_pending(true);
}

/* Sleep up to ms while printing RX output; returns 1 on Ctrl-C. CLI task. */
static int wait_ms_printing(uint32_t ms)
{
    const uint32_t t0 = HAL_GetTick();
    for (;;) {
        (void)print_pending(false);
        if (cli_abort_requested()) {
            return 1;
        }
        const uint32_t spent = HAL_GetTick() - t0;
        if (spent >= ms) {
            return 0;
        }
        const uint32_t left = ms - spent;
        vTaskDelay(pdMS_TO_TICKS((left < 10U) ? left : 10U) + 1U);
    }
}

/* Queue one frame (zero-padded to 60 bytes). CLI task. */
static int send_frame(const uint8_t *frame, uint32_t len)
{
    struct oa_tc6_frame_buffer *fb = NULL;
    const uint32_t t0 = HAL_GetTick();

    for (;;) {
        lock();
        if (s_oa == NULL) {
            unlock();
            return -ENODEV;
        }
        if (oa_tc6_get_tx_frame(s_oa, &fb) == 0) {
            break;                      /* keep the lock: fill and queue it */
        }
        if (!s_poll_on) {
            (void)service_locked();     /* manual mode: free buffers ourselves */
        }
        if ((HAL_GetTick() - t0) > TX_BUF_WAIT_MS) {
            s_cnt.tx_dropped++;
            unlock();
            return -EBUSY;
        }
        unlock();
        kick();
        vTaskDelay(1U);
    }
    memcpy(fb->data, frame, len);       /* the buffer comes back zeroed: padding is free */
    fb->len = (len < ETH_MIN_LEN) ? ETH_MIN_LEN : len;
    fb->vs = 0U;
    fb->tsc = 0U;
    (void)oa_tc6_put_tx_frame(s_oa, fb);
    s_cnt.tx_queued++;
    board_led_toggle(BOARD_LED_BLUE_PIN);
    if (!s_poll_on) {
        (void)service_locked();
    }
    unlock();
    kick();
    return 0;
}

/* Driver result for the CLI. oa_tc6 returns -EINVAL when a protected-mode
 * reply fails its complement check; the CLI would show that as the usage
 * line, so explain it and report it as a bad message instead. */
static int drv(int ret)
{
    if (ret == -EINVAL) {
        printf("MAC-PHY reply failed the protected-mode check: 'prot' setting does not match the part, or bad SPI signals\n");
        return -EBADMSG;
    }
    return ret;
}

/* Take s_lock for a command that needs the MAC-PHY. On -ENODEV the lock is
 * not held. */
static int lock_oa(void)
{
    lock();
    if (s_oa == NULL) {
        unlock();
        return need_oa();
    }
    return 0;
}

/* key=value argument: returns the value string if argv matches "key=". */
static const char *kv(const char *arg, const char *key)
{
    const size_t n = strlen(key);
    return (strncmp(arg, key, n) == 0 && arg[n] == '=') ? &arg[n + 1] : NULL;
}

static int parse_mms_addr(const char *mms_s, const char *addr_s, uint32_t *reg)
{
    uint32_t mms;
    uint32_t addr;
    if (eth_parse_u32(mms_s, &mms) != 0 || mms > 15U ||
        eth_parse_u32(addr_s, &addr) != 0 || addr > 0xFFFFU) {
        return -EINVAL;
    }
    *reg = OA_MMS_REG(mms, addr);
    return 0;
}

/* s_lock held. */
static void deinit_locked(void)
{
    if (s_oa != NULL) {
        (void)oa_tc6_remove(s_oa);
        s_oa = NULL;
    }
    if (s_spi != NULL) {
        (void)no_os_spi_remove(s_spi);
        s_spi = NULL;
    }
}

/* -------------------------------------------- commands (s_lock held) ----- */
/* Commands listed with LOCKED() in the table run with s_lock held for their
 * whole duration, so the OA task cannot service in the middle of them. */

static int cmd_init(int argc, char **argv)
{
    bool sync = true;
    bool prote = s_prote;
    uint32_t hz = s_spi_hz;
    enum oa_tc6_bufst_polling bufst = s_bufst;

    for (int i = 1; i < argc; i++) {
        const char *v;
        if (strcmp(argv[i], "prot") == 0) {
            prote = true;
        } else if (strcmp(argv[i], "noprot") == 0) {
            prote = false;
        } else if (strcmp(argv[i], "nosync") == 0) {
            sync = false;
        } else if (strcmp(argv[i], "regpoll") == 0) {
            bufst = OA_TC6_REG_POLL;
        } else if (strcmp(argv[i], "footerpoll") == 0) {
            bufst = OA_TC6_FOOTER_POLL;
        } else if ((v = kv(argv[i], "hz")) != NULL) {
            if (eth_parse_u32(v, &hz) != 0 || hz < 100000U) {
                return -EINVAL;
            }
        } else {
            return -EINVAL;
        }
    }

    /* The soft reset is sent in the part's current mode, and the part comes
     * back in its reset-default mode: oa_tc6_init() uses one mode for both.
     * So put a running part back into its reset-default mode first. */
    if (s_oa != NULL && s_oa->prote_spi != s_rst_prote) {
        if (oa_tc6_reg_update(s_oa, OA_TC6_CONFIG0_REG, s_rst_prote ? CFG0_PROTE : 0U, CFG0_PROTE) == 0) {
            s_oa->prote_spi = s_rst_prote;
        }
    }
    deinit_locked();
    s_spi_hz = hz;
    s_prote = prote;
    s_bufst = bufst;

    const struct no_os_spi_init_param spi_ip = {
        .device_id = 1U,
        .max_speed_hz = hz,
        .chip_select = 0U,               /* CSn is fixed on PD14 in oa_port.c */
        .mode = NO_OS_SPI_MODE_0,
        .bit_order = NO_OS_SPI_BIT_ORDER_MSB_FIRST,
        .platform_ops = &oa_port_spi_ops,
    };
    int ret = no_os_spi_init(&s_spi, &spi_ip);
    if (ret != 0) {
        printf("SPI init failed (%d)\n", ret);
        s_spi = NULL;
        return ret;
    }
    printf("SPI1 mode 0, SCK %" PRIu32 " Hz (asked <= %" PRIu32 "), %s control, %s credit polling, DMA %s\n",
           oa_port_spi_actual_hz(hz), hz, prote ? "protected" : "unprotected",
           (bufst == OA_TC6_FOOTER_POLL) ? "footer" : "BUFST register",
           oa_port_dma_enabled() ? "on" : "off");

    /* Soft reset (RESET.SWRESET, wait for STATUS0.RESETC) and CONFIG0.ZARFE,
     * in the reset-default mode last seen; if that fails, in the other one. */
    struct oa_tc6_init_param oa_ip = {
        .comm_desc = s_spi,
        .bufst_polling = bufst,
        .prote_spi = s_rst_prote,
    };
    ret = oa_tc6_init(&s_oa, &oa_ip);
    if (ret == -EINVAL || ret == -ENODEV) {
        oa_ip.prote_spi = !s_rst_prote;
        printf("no answer in %s mode, trying %s\n", s_rst_prote ? "protected" : "unprotected",
               oa_ip.prote_spi ? "protected" : "unprotected");
        ret = oa_tc6_init(&s_oa, &oa_ip);
    }
    if (ret == 0) {
        s_rst_prote = oa_ip.prote_spi;
        printf("reset default: %s control\n", s_rst_prote ? "protected" : "unprotected");
        if (prote != s_rst_prote) {
            ret = oa_tc6_reg_update(s_oa, OA_TC6_CONFIG0_REG, prote ? CFG0_PROTE : 0U, CFG0_PROTE);
            if (ret != 0) {
                printf("switching to %s control failed (%d)\n", prote ? "protected" : "unprotected", ret);
                return drv(ret);
            }
            s_oa->prote_spi = prote;
        }
    }
    if (ret != 0) {
        printf("oa_tc6_init failed (%d)%s\n"
               "Check wiring and power, and that the part is not held in reset.\n", ret,
               (ret == -ENODEV) ? ": no reset-complete from the MAC-PHY" : "");
        s_oa = NULL;
        deinit_locked();
        return drv(ret);
    }
    (void)oa_tc6_register_callback(s_oa, oa_event_cb, NULL);

    uint32_t idver = 0U;
    uint32_t phyid = 0U;
    uint32_t stdcap = 0U;
    (void)oa_tc6_reg_read(s_oa, OA_TC6_IDVER_REG, &idver);
    (void)oa_tc6_reg_read(s_oa, OA_TC6_PHYID_REG, &phyid);
    (void)oa_tc6_reg_read(s_oa, OA_TC6_STDCAP_REG, &stdcap);
    printf("IDVER  0x%08" PRIx32 " (TC6 v%" PRIu32 ".%" PRIu32 ")\n", idver,
           (idver >> 4) & 0xFU, idver & 0xFU);
    printf("PHYID  0x%08" PRIx32 " (OUI-derived 0x%06" PRIx32 ", model 0x%02" PRIx32 ", rev %" PRIu32 ")\n",
           phyid, phyid >> 10, (phyid >> 4) & 0x3FU, phyid & 0xFU);
    printf("STDCAP 0x%08" PRIx32 "\n", stdcap);
    if (idver == 0U || idver == 0xFFFFFFFFU) {
        printf("warning: IDVER looks like an idle bus, is MISO connected?\n");
    }

    /* 64-byte chunks, error interrupts unmasked so their events are reported.
     * oa_tc6_reg_update(desc, addr, value, mask). */
    ret = oa_tc6_reg_update(s_oa, OA_TC6_CONFIG0_REG, CFG0_CPS_64, CFG0_CPS_MASK);
    if (ret == 0) {
        ret = oa_tc6_reg_update(s_oa, OA_TC6_IMSK0_REG, 0U, IMSK0_ERRORS);
    }
    if (ret == 0 && sync) {
        /* SYNC last: the MAC-PHY ignores data chunks until it is set. */
        ret = oa_tc6_reg_update(s_oa, OA_TC6_CONFIG0_REG, CFG0_SYNC, CFG0_SYNC);
    }
    if (ret != 0) {
        printf("CONFIG0/IMSK0 write failed (%d)\n", ret);
        return drv(ret);
    }

    uint32_t cfg0 = 0U;
    (void)oa_tc6_reg_read(s_oa, OA_TC6_CONFIG0_REG, &cfg0);
    printf("CONFIG0 0x%08" PRIx32 "%s\n", cfg0,
           sync ? " (SYNC set: ready for frames)"
                : " (SYNC clear: do vendor set-up with 'wr', then 'sync on')");
    (void)oa_tc6_reset_stats(s_oa);
    memset(&s_cnt, 0, sizeof(s_cnt));
    board_led_set(BOARD_LED_RED_PIN, 0);
    return 0;
}

static int cmd_deinit(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    deinit_locked();
    printf("OA-TC6 and SPI released\n");
    return 0;
}

static int cmd_hwreset(int argc, char **argv)
{
    uint32_t ms = 10U;
    if (argc > 2 || (argc == 2 && (eth_parse_u32(argv[1], &ms) != 0 || ms == 0U || ms > 1000U))) {
        return -EINVAL;
    }
    deinit_locked();
    oa_port_hw_reset(ms, 50U);
    printf("RESETn pulsed low for %" PRIu32 " ms. Run 'init' again.\n", ms);
    return 0;
}

static int on_off(const char *s, bool *on)
{
    if (strcmp(s, "on") == 0) {
        *on = true;
        return 0;
    }
    if (strcmp(s, "off") == 0) {
        *on = false;
        return 0;
    }
    return -EINVAL;
}

static int cmd_sync(int argc, char **argv)
{
    bool on;
    if (need_oa() != 0) {
        return -ENODEV;
    }
    if (argc != 2 || on_off(argv[1], &on) != 0) {
        return -EINVAL;
    }
    return drv(oa_tc6_reg_update(s_oa, OA_TC6_CONFIG0_REG, on ? CFG0_SYNC : 0U, CFG0_SYNC));
}

static int cmd_prot(int argc, char **argv)
{
    bool on;
    if (need_oa() != 0) {
        return -ENODEV;
    }
    if (argc != 2 || on_off(argv[1], &on) != 0) {
        return -EINVAL;
    }
    /* Written in the current mode; the next control transaction uses the new one. */
    const int ret = oa_tc6_reg_update(s_oa, OA_TC6_CONFIG0_REG, on ? CFG0_PROTE : 0U, CFG0_PROTE);
    if (ret == 0) {
        s_oa->prote_spi = on;
        s_prote = on;
        printf("control transactions now %s\n", on ? "protected" : "unprotected");
    }
    return drv(ret);
}

static int cmd_dma(int argc, char **argv)
{
    bool on;
    if (argc == 2) {
        if (on_off(argv[1], &on) != 0) {
            return -EINVAL;
        }
        oa_port_set_dma(on ? 1 : 0);
    } else if (argc > 2) {
        return -EINVAL;
    }
    printf("SPI DMA %s (transfers of %u bytes or more; register access stays polled)\n",
           oa_port_dma_enabled() ? "on" : "off", (unsigned)OA_PORT_DMA_MIN_BYTES);
    return 0;
}

/* Prints without s_lock: the console is slow, and the OA task must keep
 * servicing meanwhile. */
static int cmd_rd(int argc, char **argv)
{
    uint32_t reg;
    uint32_t count = 1U;
    if (argc < 3 || argc > 4 || parse_mms_addr(argv[1], argv[2], &reg) != 0 ||
        (argc == 4 && (eth_parse_u32(argv[3], &count) != 0 || count == 0U || count > 256U))) {
        return -EINVAL;
    }
    for (uint32_t i = 0U; i < count; i++) {
        uint32_t val;
        const uint32_t r = reg + i;
        if ((r & 0xFFFFU) < (reg & 0xFFFFU)) {
            break;                      /* do not wrap into the next MMS */
        }
        if (lock_oa() != 0) {
            return -ENODEV;
        }
        const int ret = oa_tc6_reg_read(s_oa, r, &val);
        unlock();
        if (ret != 0) {
            return drv(ret);
        }
        printf("MMS%-2" PRIu32 " 0x%04" PRIx32 " = 0x%08" PRIx32 "\n", r >> 16, r & 0xFFFFU, val);
    }
    return 0;
}

static int cmd_wr(int argc, char **argv)
{
    uint32_t reg;
    uint32_t val;
    if (need_oa() != 0) {
        return -ENODEV;
    }
    if (argc != 4 || parse_mms_addr(argv[1], argv[2], &reg) != 0 || eth_parse_u32(argv[3], &val) != 0) {
        return -EINVAL;
    }
    return drv(oa_tc6_reg_write(s_oa, reg, val));
}

static int cmd_regs(int argc, char **argv)
{
    /* MMS 0 addresses (OA_MMS_REG() is not a constant expression in no-OS). */
    static const struct { uint16_t addr; const char *name; } k_regs[] = {
        {0x0000U, "IDVER"},   {0x0001U, "PHYID"},   {0x0002U, "STDCAP"},  {0x0003U, "RESET"},
        {0x0004U, "CONFIG0"}, {0x0005U, "CONFIG1"}, {0x0006U, "CONFIG2"}, {0x0008U, "STATUS0"},
        {0x0009U, "STATUS1"}, {0x000BU, "BUFST"},   {0x000CU, "IMSK0"},   {0x000DU, "IMSK1"},
    };
    enum { N = sizeof(k_regs) / sizeof(k_regs[0]) };
    uint32_t val[N];
    int ret = 0;
    (void)argc;
    (void)argv;
    if (lock_oa() != 0) {               /* read all, print after unlocking */
        return -ENODEV;
    }
    for (size_t i = 0U; i < N && ret == 0; i++) {
        ret = oa_tc6_reg_read(s_oa, OA_MMS_REG(0U, k_regs[i].addr), &val[i]);
    }
    unlock();
    if (ret != 0) {
        return drv(ret);
    }
    for (size_t i = 0U; i < N; i++) {
        printf("  %-8s 0x%04x = 0x%08" PRIx32 "\n", k_regs[i].name, (unsigned)k_regs[i].addr, val[i]);
    }
    return 0;
}

static int cmd_phy(int argc, char **argv)
{
    uint32_t reg;
    uint32_t val;
    if (need_oa() != 0) {
        return -ENODEV;
    }
    if (argc < 2 || argc > 3 || eth_parse_u32(argv[1], &reg) != 0 || reg > 31U) {
        return -EINVAL;
    }
    if (argc == 3) {
        if (eth_parse_u32(argv[2], &val) != 0 || val > 0xFFFFU) {
            return -EINVAL;
        }
        return drv(oa_tc6_reg_write(s_oa, OA_TC6_PHY_STD_REG(reg), val));
    }
    const int ret = oa_tc6_reg_read(s_oa, OA_TC6_PHY_STD_REG(reg), &val);
    if (ret == 0) {
        printf("PHY reg %" PRIu32 " = 0x%04" PRIx32 "\n", reg, val & 0xFFFFU);
    }
    return drv(ret);
}

static int cmd_svc(int argc, char **argv)
{
    uint32_t n = 1U;
    int ret = 0;
    if (argc > 2 || (argc == 2 && (eth_parse_u32(argv[1], &n) != 0 || n == 0U || n > SVC_CYCLES_MAX))) {
        return -EINVAL;
    }
    if (lock_oa() != 0) {
        return -ENODEV;
    }
    for (uint32_t i = 0U; i < n && ret == 0; i++) {
        ret = service_locked();
    }
    const uint32_t txc = s_oa->data_tx_credit;
    const uint32_t rca = s_oa->data_rx_credit;
    unlock();
    if (ret != 0) {
        return drv(ret);
    }
    printf("credits: TX %" PRIu32 " chunks, RX %" PRIu32 " chunks\n", txc, rca);
    return 0;
}

static int cmd_stats(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "clear") == 0) {
        lock();
        memset(&s_cnt, 0, sizeof(s_cnt));
        if (s_oa != NULL) {
            (void)oa_tc6_reset_stats(s_oa);
        }
        unlock();
        board_led_set(BOARD_LED_RED_PIN, 0);
        printf("counters cleared\n");
        return 0;
    }
    if (argc != 1) {
        return -EINVAL;
    }

    /* Snapshot under the lock, print without it. */
    struct oa_tc6_stats st;
    oa_port_stats_t ps;
    bool have_oa;
    lock();
    have_oa = (s_oa != NULL);
    if (have_oa) {
        (void)oa_tc6_get_stats(s_oa, &st);
    }
    const app_counters_t c = s_cnt;
    oa_port_get_stats(&ps);
    unlock();

    if (have_oa) {
        /* newlib-nano printf has no 64-bit integers: low 32 bits. */
        printf("oa_tc6: tx %" PRIu32 " frames / %" PRIu32 " bytes, rx %" PRIu32 " frames / %" PRIu32
               " bytes\n", (uint32_t)st.tx_frames, (uint32_t)st.tx_bytes, (uint32_t)st.rx_frames,
               (uint32_t)st.rx_bytes);
        printf("        rx dropped: %" PRIu32 " FD (invalid), %" PRIu32 " no buffer; EXST footers %" PRIu32 "\n",
               st.rx_drop_fd, st.rx_drop_nobuf, st.exst_events);
    }
    printf("app:    queued %" PRIu32 ", gave up %" PRIu32 " (no TX buffer), rx handled %" PRIu32
           " (%" PRIu32 " FD, %" PRIu32 " not printed: queue full)\n", c.tx_queued, c.tx_dropped,
           c.rx_frames, c.rx_fd, c.rx_print_dropped);
    printf("        service cycles %" PRIu32 ", failed %" PRIu32 " (last %d), IRQn edges %" PRIu32
           ", console RX dropped %" PRIu32 "\n", c.svc_calls, c.svc_errors, c.last_svc_error,
           oa_port_irq_edges(), console_rx_dropped());
    printf("SPI:    %" PRIu32 " polled, %" PRIu32 " DMA transfers, %" PRIu32 " errors (SPI1 reset)\n",
           ps.polled, ps.dma, ps.errors);
    printf("events:");
    for (uint32_t e = 0U; e < EVENT_COUNT; e++) {
        if (c.events[e] != 0U) {
            const char *name = k_event_names[e];
            const char *space = strchr(name, ' ');
            printf(" %.*s=%" PRIu32, (int)(space ? (size_t)(space - name) : strlen(name)), name,
                   c.events[e]);
        }
    }
    printf("\n");
    return 0;
}

static int cmd_status(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    char mac[18];
    struct oa_tc6_flags f = {0};
    uint32_t cfg0 = 0U;
    uint32_t st0 = 0U;
    uint32_t bufst = 0U;
    bool have_oa;

    /* Snapshot under the lock, print without it. */
    lock();
    have_oa = (s_oa != NULL);
    if (have_oa) {
        (void)oa_tc6_get_xfer_flags(s_oa, &f, false);
        (void)oa_tc6_reg_read(s_oa, OA_TC6_CONFIG0_REG, &cfg0);
        (void)oa_tc6_reg_read(s_oa, OA_TC6_STATUS0_REG, &st0);
        (void)oa_tc6_reg_read(s_oa, OA_TC6_BUFST_REG, &bufst);
    }
    unlock();

    eth_format_mac(mac, s_mac);
    printf("MAC-PHY: %s, SPI %" PRIu32 " Hz, %s control, DMA %s, IRQn %s, source MAC %s\n",
           have_oa ? "initialised" : "not initialised", oa_port_spi_actual_hz(s_spi_hz),
           s_prote ? "protected" : "unprotected", oa_port_dma_enabled() ? "on" : "off",
           oa_port_irq_asserted() ? "LOW (asserted)" : "high", mac);
    printf("auto service %s (%" PRIu32 " ms), rx printing mode %d\n", s_poll_on ? "on" : "off",
           s_poll_ms, (int)s_rx_mode);
    if (!have_oa) {
        return 0;
    }
    printf("CONFIG0 0x%08" PRIx32 " (SYNC %u, PROTE %u, TXFCSVE %u), STATUS0 0x%08" PRIx32
           ", BUFST 0x%08" PRIx32 " (TXC %" PRIu32 ", RCA %" PRIu32 ")\n",
           cfg0, (cfg0 & CFG0_SYNC) ? 1U : 0U, (cfg0 & CFG0_PROTE) ? 1U : 0U,
           (cfg0 & CFG0_TXFCSVE) ? 1U : 0U, st0, bufst,
           (uint32_t)no_os_field_get(OA_TC6_BUFSTS_TXC_MASK, bufst),
           (uint32_t)no_os_field_get(OA_TC6_BUFSTS_RCA_MASK, bufst));
    printf("footer flags: %s sync=%u exst=%u hdrb=%u\n", f.flags_valid ? "" : "(no data transfer yet)",
           (unsigned)f.sync, (unsigned)f.exst, (unsigned)f.hdrb);
    return 0;
}

/* ------------------------------------------ commands (manage their lock) -- */
static int cmd_help(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    printf("Commands (numbers: decimal or 0x hex; MMS 0..15, register address 0..0xFFFF):\n");
    cli_print_help();
    printf("Example: init / send bc 88b5 \"hello\" n=10 gap=100 / rx hex / stats\n");
    return 0;
}

static int cmd_mac(int argc, char **argv)
{
    if (argc == 2 && eth_parse_mac(argv[1], s_mac) != 0) {
        return -EINVAL;
    }
    if (argc > 2) {
        return -EINVAL;
    }
    char buf[18];
    eth_format_mac(buf, s_mac);
    printf("source MAC %s (used by 'send'; the MAC-PHY's own address filter is not changed)\n", buf);
    return 0;
}

/* Shared by send/raw: the transmit loop. */
static int transmit_loop(uint32_t len, uint32_t count, uint32_t gap_ms, bool seq)
{
    const uint32_t t0 = HAL_GetTick();
    uint32_t sent = 0U;
    int ret = 0;

    eth_print_summary("TX", s_frame, (len < ETH_MIN_LEN) ? ETH_MIN_LEN : len);
    for (uint32_t i = 0U; i < count; i++) {
        if (seq) {
            s_frame[ETH_HDR_LEN + 0U] = (uint8_t)(i >> 24);
            s_frame[ETH_HDR_LEN + 1U] = (uint8_t)(i >> 16);
            s_frame[ETH_HDR_LEN + 2U] = (uint8_t)(i >> 8);
            s_frame[ETH_HDR_LEN + 3U] = (uint8_t)i;
        }
        ret = send_frame(s_frame, len);
        if (ret == -EBUSY) {
            printf("frame %" PRIu32 ": no free TX buffer for %u ms (MAC-PHY not taking data: SYNC set? link up?)\n",
                   i, (unsigned)TX_BUF_WAIT_MS);
            break;
        }
        if (ret != 0) {
            (void)need_oa();
            break;
        }
        sent++;
        if (gap_ms != 0U && (i + 1U) < count) {
            if (wait_ms_printing(gap_ms)) {
                printf("^C\n");
                break;
            }
        } else {
            (void)print_pending(false);
            if (cli_abort_requested()) {
                printf("^C\n");
                break;
            }
        }
    }
    if (count > 1U) {
        printf("queued %" PRIu32 "/%" PRIu32 " frames in %" PRIu32 " ms\n", sent, count, HAL_GetTick() - t0);
    }
    return (ret == -EBUSY || ret == -ENODEV) ? 0 : ret;   /* already explained above */
}

static int parse_loop_opts(const char *arg, uint32_t *count, uint32_t *gap, int *matched)
{
    const char *v;
    *matched = 1;
    if ((v = kv(arg, "n")) != NULL) {
        return (eth_parse_u32(v, count) == 0 && *count > 0U) ? 0 : -EINVAL;
    }
    if ((v = kv(arg, "gap")) != NULL) {
        return eth_parse_u32(v, gap);
    }
    *matched = 0;
    return 0;
}

static int cmd_send(int argc, char **argv)
{
    uint32_t count = 1U;
    uint32_t gap = 0U;
    uint32_t want_len = 0U;
    uint32_t type;
    bool seq = false;

    if (s_oa == NULL) {
        return need_oa();
    }
    if (argc < 3 || eth_parse_mac(argv[1], &s_frame[0]) != 0) {
        return -EINVAL;
    }
    /* EtherType is always hex: "88b5", "0800" and "0x0800" all work. */
    {
        uint8_t t[2];
        const char *ts = argv[2];
        if (ts[0] == '0' && (ts[1] == 'x' || ts[1] == 'X')) {
            ts += 2;
        }
        /* Exactly 4 digits: "800" would otherwise pair as 80 00. */
        if (strlen(ts) != 4U || eth_parse_hex(argv[2], t, sizeof(t)) != 2) {
            printf("EtherType: 4 hex digits, e.g. 88b5 or 0x0800\n");
            return -EINVAL;
        }
        type = ((uint32_t)t[0] << 8) | t[1];
    }
    memcpy(&s_frame[6], s_mac, ETH_ALEN);
    s_frame[12] = (uint8_t)(type >> 8);
    s_frame[13] = (uint8_t)type;

    uint32_t len = ETH_HDR_LEN;
    for (int i = 3; i < argc; i++) {
        int matched;
        const char *v;
        if (parse_loop_opts(argv[i], &count, &gap, &matched) != 0) {
            return -EINVAL;
        }
        if (matched) {
            continue;
        }
        if ((v = kv(argv[i], "len")) != NULL) {
            if (eth_parse_u32(v, &want_len) != 0 || want_len < ETH_HDR_LEN ||
                want_len > ETH_MAX_LEN) {
                printf("len: %u..%u bytes (without FCS)\n", (unsigned)ETH_HDR_LEN,
                       (unsigned)ETH_MAX_LEN);
                return -EINVAL;
            }
            continue;
        }
        if (strcmp(argv[i], "seq") == 0) {
            seq = true;
            continue;
        }
        if (argv[i][0] == '"') {        /* quoted text */
            const size_t n = strlen(&argv[i][1]);
            if (len + n > ETH_MAX_LEN) {
                printf("payload too long\n");
                return -EINVAL;
            }
            memcpy(&s_frame[len], &argv[i][1], n);
            len += (uint32_t)n;
        } else {                        /* hex bytes */
            const int n = eth_parse_hex(argv[i], &s_frame[len], ETH_MAX_LEN - len);
            if (n < 0) {
                printf("bad payload '%s': hex bytes or \"quoted text\"\n", argv[i]);
                return -EINVAL;
            }
            len += (uint32_t)n;
        }
    }
    if (seq) {
        /* Make room for the 4-byte big-endian sequence number in front of the payload. */
        if (len + 4U > ETH_MAX_LEN) {
            printf("payload too long for seq\n");
            return -EINVAL;
        }
        memmove(&s_frame[ETH_HDR_LEN + 4U], &s_frame[ETH_HDR_LEN], len - ETH_HDR_LEN);
        len += 4U;
    }
    if (want_len > len) {               /* pad with an incrementing pattern */
        for (uint32_t i = len; i < want_len; i++) {
            s_frame[i] = (uint8_t)(i - len);
        }
        len = want_len;
    }
    return transmit_loop(len, count, gap, seq);
}

static int cmd_raw(int argc, char **argv)
{
    uint32_t count = 1U;
    uint32_t gap = 0U;
    uint32_t len = 0U;

    if (s_oa == NULL) {
        return need_oa();
    }
    for (int i = 1; i < argc; i++) {
        int matched;
        if (parse_loop_opts(argv[i], &count, &gap, &matched) != 0) {
            return -EINVAL;
        }
        if (matched) {
            continue;
        }
        const int n = eth_parse_hex(argv[i], &s_frame[len], ETH_MAX_LEN - len);
        if (n < 0) {
            return -EINVAL;
        }
        len += (uint32_t)n;
    }
    if (len < ETH_HDR_LEN) {
        printf("raw: at least %u bytes (dst MAC, src MAC, EtherType)\n", (unsigned)ETH_HDR_LEN);
        return -EINVAL;
    }
    return transmit_loop(len, count, gap, false);
}

static int cmd_rx(int argc, char **argv)
{
    static const char *const k_names[] = {"off", "on", "hex", "full"};
    if (argc == 2) {
        size_t i;
        for (i = 0U; i < 4U; i++) {
            if (strcmp(argv[1], k_names[i]) == 0) {
                s_rx_mode = (rx_mode_t)i;
                break;
            }
        }
        if (i == 4U) {
            return -EINVAL;
        }
    } else if (argc > 2) {
        return -EINVAL;
    }
    printf("rx printing: %s\n", k_names[s_rx_mode]);
    return 0;
}

static int cmd_poll(int argc, char **argv)
{
    uint32_t ms;
    if (argc == 2) {
        if (strcmp(argv[1], "on") == 0) {
            s_poll_on = true;
        } else if (strcmp(argv[1], "off") == 0) {
            s_poll_on = false;
        } else if (eth_parse_u32(argv[1], &ms) == 0) {
            s_poll_ms = ms;
            s_poll_on = true;
        } else {
            return -EINVAL;
        }
        kick();                         /* let the OA task pick up the new period */
    } else if (argc > 2) {
        return -EINVAL;
    }
    if (!s_poll_on) {
        printf("auto service: off (use 'svc'; 'send' services by itself)\n");
    } else if (s_poll_ms == 0U) {
        printf("auto service: on, on IRQn only\n");
    } else {
        printf("auto service: on, on IRQn + every %" PRIu32 " ms\n", s_poll_ms);
    }
    return 0;
}

static int cmd_tasks(int argc, char **argv)
{
    static const struct { const char *name; TaskHandle_t *h; uint32_t size; } k_tasks[] = {
        {"oa", &s_oa_task, OA_TASK_STACK},
        {"cli", &s_cli_task, CLI_TASK_STACK},
        {"led", &s_led_task, LED_TASK_STACK},
    };
    (void)argc;
    (void)argv;
    for (size_t i = 0U; i < sizeof(k_tasks) / sizeof(k_tasks[0]); i++) {
        const uint32_t free_words = (uint32_t)uxTaskGetStackHighWaterMark(*k_tasks[i].h);
        printf("  %-4s stack %4" PRIu32 " words, never-used minimum %4" PRIu32 " words\n",
               k_tasks[i].name, k_tasks[i].size, free_words);
    }
    printf("  heap %u bytes free, minimum ever %u of %u\n", (unsigned)xPortGetFreeHeapSize(),
           (unsigned)xPortGetMinimumEverFreeHeapSize(), (unsigned)configTOTAL_HEAP_SIZE);
    return 0;
}

/* Wrappers that hold s_lock for the whole command. */
#define LOCKED(fn)                                      \
    static int fn##_locked(int argc, char **argv)       \
    {                                                   \
        lock();                                         \
        const int r = fn(argc, argv);                   \
        unlock();                                       \
        return r;                                       \
    }
LOCKED(cmd_init)
LOCKED(cmd_deinit)
LOCKED(cmd_hwreset)
LOCKED(cmd_sync)
LOCKED(cmd_prot)
LOCKED(cmd_dma)
LOCKED(cmd_wr)
LOCKED(cmd_phy)

static const cli_cmd_t k_cmds[] = {
    {"help",    "",                                 "this list", cmd_help},
    {"init",    "[prot|noprot] [hz=N] [nosync] [regpoll|footerpoll]", "SPI + soft reset + CONFIG0 (+SYNC)", cmd_init_locked},
    {"deinit",  "",                                 "release the driver and SPI", cmd_deinit_locked},
    {"hwreset", "[ms]",                             "pulse RESETn (PF12), then 'init'", cmd_hwreset_locked},
    {"sync",    "on|off",                           "set/clear CONFIG0.SYNC", cmd_sync_locked},
    {"prot",    "on|off",                           "switch protected control mode", cmd_prot_locked},
    {"dma",     "[on|off]",                         "SPI DMA for data chunks", cmd_dma_locked},
    {"regs",    "",                                 "dump the standard registers (MMS 0)", cmd_regs},
    {"rd",      "<mms> <addr> [count]",             "read register(s)", cmd_rd},
    {"wr",      "<mms> <addr> <value>",             "write a register", cmd_wr_locked},
    {"phy",     "<reg> [value]",                    "Clause 22 PHY register 0..31", cmd_phy_locked},
    {"mac",     "[aa:bb:cc:dd:ee:ff]",              "show/set the source MAC for 'send'", cmd_mac},
    {"send",    "<dst|bc> <type> [payload..] [opts]", "send: payload hex or \"text\"; n= gap= len= seq", cmd_send},
    {"raw",     "<hex bytes..> [n=N] [gap=ms]",     "send bytes as-is from the dst MAC on", cmd_raw},
    {"rx",      "[off|on|hex|full]",                "received-frame printing", cmd_rx},
    {"poll",    "[on|off|<ms>]",                    "automatic servicing (IRQn + period)", cmd_poll},
    {"svc",     "[n]",                              "run n service cycles by hand", cmd_svc},
    {"stats",   "[clear]",                          "driver, SPI and application counters", cmd_stats},
    {"status",  "",                                 "driver, pin and register state", cmd_status},
    {"tasks",   "",                                 "task stacks and heap", cmd_tasks},
};

static void cli_task(void *arg)
{
    (void)arg;
    cli_run(cli_idle, CLI_IDLE_MS);
}

/* ------------------------------------------------------------ public ----- */
void app_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_rx_mb = xMessageBufferCreate(RX_MB_BYTES);
    configASSERT(s_lock != NULL && s_rx_mb != NULL);

    oa_port_init();
    oa_port_set_irq_callback(irq_cb);
    cli_init(k_cmds, sizeof(k_cmds) / sizeof(k_cmds[0]));

    BaseType_t ok = xTaskCreate(oa_task, "oa", OA_TASK_STACK, NULL, OA_TASK_PRIO, &s_oa_task);
    ok &= xTaskCreate(cli_task, "cli", CLI_TASK_STACK, NULL, CLI_TASK_PRIO, &s_cli_task);
    ok &= xTaskCreate(led_task, "led", LED_TASK_STACK, NULL, LED_TASK_PRIO, &s_led_task);
    configASSERT(ok == pdPASS);

    printf("FreeRTOS %s: tasks oa/cli/led, heap %u bytes\n", tskKERNEL_VERSION_NUMBER,
           (unsigned)configTOTAL_HEAP_SIZE);
    printf("SPI1 PA5/PA6/PB5, CSn PD14, IRQn PD15, RESETn PF12. Default SPI %" PRIu32
           " Hz, %s control, DMA %s.\n", oa_port_spi_actual_hz(s_spi_hz),
           s_prote ? "protected" : "unprotected", oa_port_dma_enabled() ? "on" : "off");
    printf("Type 'help'. Start with 'init'.\n");
}
