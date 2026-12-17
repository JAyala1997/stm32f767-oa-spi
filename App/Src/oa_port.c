/**
 * @file    oa_port.c
 * @brief   no-OS platform glue for oa_tc6 on the NUCLEO-F767ZI.
 *
 * oa_tc6 needs only no_os_spi_transfer() (through these platform ops),
 * no_os_mdelay/no_os_udelay, no_os_calloc/free and the mutex hooks. The
 * memory, mutex and mdelay hooks live in rtos_glue.c (FreeRTOS backed).
 *
 * oa_tc6 always transfers one message, in place (tx_buff == rx_buff), with
 * cs_change = 1: CSn low, N bytes full duplex, CSn high. SPI1 runs in 8-bit
 * frames, mode 0, MSB first, with RXNE at one byte (FRXTH).
 *
 * Two transfer engines:
 *  - Polled (short transfers, or DMA off, or before the scheduler runs): the
 *    CPU keeps at most two bytes in flight so the RX FIFO cannot overrun.
 *  - DMA (>= OA_PORT_DMA_MIN_BYTES, i.e. the data chunks): DMA2 Stream 3
 *    feeds SPI1 TX and Stream 0 drains RX into 32-byte aligned bounce
 *    buffers. The calling task blocks on a semaphore that the RX
 *    transfer-complete interrupt gives, so the CPU is free meanwhile.
 *    The bounce buffers keep the D-cache maintenance on whole cache lines
 *    (the oa_tc6 chunk buffer sits at an arbitrary offset in its heap
 *    descriptor, and invalidating its lines could destroy neighbouring data).
 *
 * After any failure (timeout, overrun, DMA error) SPI1 and both streams are
 * reset and SPI1's set-up is restored, so nothing stale leaks into the next
 * transfer.
 */
#include "oa_port.h"

#include <errno.h>
#include <string.h>

#include "FreeRTOS.h"
#include "board.h"
#include "no_os_alloc.h"
#include "no_os_delay.h"
#include "oa_tc6.h"
#include "rtos_glue.h"
#include "semphr.h"

#ifndef OA_SPI_DMA_DEFAULT
#define OA_SPI_DMA_DEFAULT 1
#endif

#define SPI_XFER_TIMEOUT_MS 50U   /* 1632 bytes take ~1 ms at 13.5 MHz, 2 ms at 6.75 MHz */

/* Largest oa_tc6 transfer: OA_SPI_BUFF_LEN (1632 bytes, 24 chunks of 68). */
#define DMA_BUF_LEN OA_SPI_BUFF_LEN
#define CACHE_LINE  32U
_Static_assert((DMA_BUF_LEN % CACHE_LINE) == 0U, "DMA bounce buffers must be whole cache lines");

static uint8_t s_dma_tx[DMA_BUF_LEN] __attribute__((aligned(CACHE_LINE)));
static uint8_t s_dma_rx[DMA_BUF_LEN] __attribute__((aligned(CACHE_LINE)));

static SemaphoreHandle_t s_dma_done;
static volatile uint32_t s_dma_isr_flags;   /* LISR bits of stream 0 at completion */
static volatile int s_dma_enabled = OA_SPI_DMA_DEFAULT;

static volatile uint32_t s_irq_edges;
static volatile oa_port_irq_cb_t s_irq_cb;
static oa_port_stats_t s_stats;
static uint32_t s_spi_cr1;      /* configuration restored after an SPI error */
static uint32_t s_spi_cr2;

/* DMA2 stream 0 / stream 3 flag groups in LISR/LIFCR. */
#define RX_STREAM_FLAGS (DMA_LIFCR_CFEIF0 | DMA_LIFCR_CDMEIF0 | DMA_LIFCR_CTEIF0 | \
                         DMA_LIFCR_CHTIF0 | DMA_LIFCR_CTCIF0)
#define TX_STREAM_FLAGS (DMA_LIFCR_CFEIF3 | DMA_LIFCR_CDMEIF3 | DMA_LIFCR_CTEIF3 | \
                         DMA_LIFCR_CHTIF3 | DMA_LIFCR_CTCIF3)

/* ------------------------------------------------------------ delays ---- */
void no_os_udelay(uint32_t usecs)
{
    const uint32_t start = DWT->CYCCNT;
    const uint32_t cycles = usecs * (SystemCoreClock / 1000000U);
    while ((DWT->CYCCNT - start) < cycles) {
    }
}

/* -------------------------------------------------------------- pins ---- */
void oa_port_init(void)
{
    GPIO_InitTypeDef gpio = {0};

    BOARD_OA_GPIO_CLK_ENABLE();

    /* CSn: idle high. Latch first, then switch to output, so it never glitches low. */
    HAL_GPIO_WritePin(BOARD_OA_CS_PORT, BOARD_OA_CS_PIN, GPIO_PIN_SET);
    gpio.Pin = BOARD_OA_CS_PIN;
    gpio.Mode = GPIO_MODE_OUTPUT_PP;
    gpio.Pull = GPIO_NOPULL;
    gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    HAL_GPIO_Init(BOARD_OA_CS_PORT, &gpio);

    /* RESETn: released (high). Harmless if the pin is not wired. */
    HAL_GPIO_WritePin(BOARD_OA_RESET_PORT, BOARD_OA_RESET_PIN, GPIO_PIN_SET);
    gpio.Pin = BOARD_OA_RESET_PIN;
    gpio.Mode = GPIO_MODE_OUTPUT_PP;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(BOARD_OA_RESET_PORT, &gpio);

    /* IRQn: open drain on the MAC-PHY side, so pull it up here. The EXTI edge
     * wakes the OA task; the task keeps servicing while the LEVEL is low. */
    gpio.Pin = BOARD_OA_IRQ_PIN;
    gpio.Mode = GPIO_MODE_IT_FALLING;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(BOARD_OA_IRQ_PORT, &gpio);
    HAL_NVIC_SetPriority(BOARD_OA_IRQ_EXTI_IRQn, BOARD_IRQ_PRIO_OA_IRQ, 0U);
    HAL_NVIC_EnableIRQ(BOARD_OA_IRQ_EXTI_IRQn);

    /* SPI1 SCK/MOSI push-pull, MISO with a pull-up so an absent MAC-PHY reads
     * as 0xFF instead of noise (in protected mode oa_tc6 then rejects the
     * control replies; unprotected, IDVER reads 0xFFFFFFFF). */
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Pull = GPIO_NOPULL;
    gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    gpio.Alternate = BOARD_OA_SPI_AF;
    gpio.Pin = BOARD_OA_SCK_PIN;
    HAL_GPIO_Init(BOARD_OA_SCK_PORT, &gpio);
    gpio.Pin = BOARD_OA_MOSI_PIN;
    HAL_GPIO_Init(BOARD_OA_MOSI_PORT, &gpio);
    gpio.Pin = BOARD_OA_MISO_PIN;
    gpio.Pull = GPIO_PULLUP;
    HAL_GPIO_Init(BOARD_OA_MISO_PORT, &gpio);

    /* DMA2 clock and the RX-complete interrupt. Stream set-up is per transfer. */
    BOARD_OA_DMA_CLK_ENABLE();
    s_dma_done = xSemaphoreCreateBinary();
    configASSERT(s_dma_done != NULL);
    HAL_NVIC_SetPriority(BOARD_OA_DMA_RX_IRQn, BOARD_IRQ_PRIO_OA_DMA, 0U);
    HAL_NVIC_EnableIRQ(BOARD_OA_DMA_RX_IRQn);

    /* DWT cycle counter for no_os_udelay(). The Cortex-M7 needs the lock
     * access register unlocked first. */
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->LAR = 0xC5ACCE55U;
    DWT->CYCCNT = 0U;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

void oa_port_set_irq_callback(oa_port_irq_cb_t cb)
{
    s_irq_cb = cb;
}

int oa_port_irq_asserted(void)
{
    return HAL_GPIO_ReadPin(BOARD_OA_IRQ_PORT, BOARD_OA_IRQ_PIN) == GPIO_PIN_RESET;
}

uint32_t oa_port_irq_edges(void)
{
    return s_irq_edges;
}

void HAL_GPIO_EXTI_Callback(uint16_t GPIO_Pin)
{
    if (GPIO_Pin == BOARD_OA_IRQ_PIN) {
        s_irq_edges = s_irq_edges + 1U;
        const oa_port_irq_cb_t cb = s_irq_cb;
        if (cb != NULL) {
            cb();
        }
    }
}

void oa_port_hw_reset(uint32_t low_ms, uint32_t settle_ms)
{
    HAL_GPIO_WritePin(BOARD_OA_RESET_PORT, BOARD_OA_RESET_PIN, GPIO_PIN_RESET);
    rtos_delay_ms(low_ms);
    HAL_GPIO_WritePin(BOARD_OA_RESET_PORT, BOARD_OA_RESET_PIN, GPIO_PIN_SET);
    rtos_delay_ms(settle_ms);
}

void oa_port_set_dma(int enable)
{
    s_dma_enabled = (enable != 0);
}

int oa_port_dma_enabled(void)
{
    return s_dma_enabled;
}

void oa_port_get_stats(oa_port_stats_t *st)
{
    *st = s_stats;
}

/* --------------------------------------------------------------- SPI1 --- */
static uint32_t spi_br_for(uint32_t max_hz, uint32_t *actual_hz)
{
    const uint32_t pclk = HAL_RCC_GetPCLK2Freq();
    uint32_t br = 0U;
    /* SCK = PCLK2 >> (BR + 1); take the fastest that does not exceed max_hz. */
    while (br < 7U && (pclk >> (br + 1U)) > max_hz) {
        br++;
    }
    if (actual_hz != NULL) {
        *actual_hz = pclk >> (br + 1U);
    }
    return br;
}

uint32_t oa_port_spi_actual_hz(uint32_t max_hz)
{
    uint32_t hz;
    (void)spi_br_for(max_hz, &hz);
    return hz;
}

static inline void cs_low(void)
{
    BOARD_OA_CS_PORT->BSRR = (uint32_t)BOARD_OA_CS_PIN << 16U;
}

static inline void cs_high(void)
{
    BOARD_OA_CS_PORT->BSRR = BOARD_OA_CS_PIN;
}

static void stream_disable(DMA_Stream_TypeDef *s)
{
    s->CR &= ~DMA_SxCR_EN;
    while ((s->CR & DMA_SxCR_EN) != 0U) {
    }
}

/* Reset SPI1 and the DMA streams and restore SPI1's configuration. */
static void spi_recover(void)
{
    BOARD_OA_SPI->CR2 &= ~(SPI_CR2_TXDMAEN | SPI_CR2_RXDMAEN);
    stream_disable(BOARD_OA_DMA_TX_STREAM);
    stream_disable(BOARD_OA_DMA_RX_STREAM);
    DMA2->LIFCR = RX_STREAM_FLAGS | TX_STREAM_FLAGS;
    BOARD_OA_SPI_FORCE_RESET();
    BOARD_OA_SPI_RELEASE_RESET();
    BOARD_OA_SPI->CR2 = s_spi_cr2;
    BOARD_OA_SPI->CR1 = s_spi_cr1;
    BOARD_OA_SPI->CR1 |= SPI_CR1_SPE;
    if (s_dma_done != NULL) {
        (void)xSemaphoreTake(s_dma_done, 0U);   /* drop a late completion */
    }
    s_stats.errors++;
}

/* Wait until the TX FIFO is empty and the last frame has left the shifter. */
static int spi_wait_idle(uint32_t t0)
{
    SPI_TypeDef *spi = BOARD_OA_SPI;
    while ((spi->SR & (SPI_SR_FTLVL | SPI_SR_BSY)) != 0U) {
        if ((HAL_GetTick() - t0) > SPI_XFER_TIMEOUT_MS) {
            return -ETIMEDOUT;
        }
    }
    return 0;
}

static int spi_xfer_polled(const uint8_t *tx, uint8_t *rx, uint32_t n)
{
    SPI_TypeDef *spi = BOARD_OA_SPI;
    volatile uint8_t *dr = (volatile uint8_t *)&spi->DR;   /* 8-bit access: one frame */
    uint32_t sent = 0U;
    uint32_t recvd = 0U;
    uint32_t spins = 0U;
    const uint32_t t0 = HAL_GetTick();

    while (recvd < n) {
        const uint32_t sr = spi->SR;
        if (sent < n && (sent - recvd) < 2U && (sr & SPI_SR_TXE) != 0U) {
            *dr = (tx != NULL) ? tx[sent] : 0x00U;
            sent++;
        }
        if ((sr & SPI_SR_RXNE) != 0U) {
            const uint8_t b = *dr;
            if (rx != NULL) {
                rx[recvd] = b;
            }
            recvd++;
        }
        if ((sr & SPI_SR_OVR) != 0U) {
            break;
        }
        /* Check the tick only now and then: it is a slow volatile read. */
        if (++spins >= 4096U) {
            spins = 0U;
            if ((HAL_GetTick() - t0) > SPI_XFER_TIMEOUT_MS) {
                break;
            }
        }
    }
    if (recvd != n || spi_wait_idle(t0) != 0) {
        spi_recover();
        return -EIO;
    }
    s_stats.polled++;
    return 0;
}

void oa_port_dma_rx_irq_handler(void)
{
    const uint32_t flags = DMA2->LISR & RX_STREAM_FLAGS;
    DMA2->LIFCR = flags;
    /* Wake the task on completion or on an error; ignore FIFO-error noise
     * (direct mode) and the unused half-transfer flag. */
    if ((flags & (DMA_LISR_TCIF0 | DMA_LISR_TEIF0 | DMA_LISR_DMEIF0)) != 0U) {
        s_dma_isr_flags = flags;
        BaseType_t woken = pdFALSE;
        (void)xSemaphoreGiveFromISR(s_dma_done, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

static int spi_xfer_dma(const uint8_t *tx, uint8_t *rx, uint32_t n)
{
    SPI_TypeDef *spi = BOARD_OA_SPI;
    DMA_Stream_TypeDef *rxs = BOARD_OA_DMA_RX_STREAM;
    DMA_Stream_TypeDef *txs = BOARD_OA_DMA_TX_STREAM;
    const uint32_t lines = (n + CACHE_LINE - 1U) & ~(CACHE_LINE - 1U);
    const uint32_t chsel = BOARD_OA_DMA_CHANNEL << DMA_SxCR_CHSEL_Pos;
    const uint32_t t0 = HAL_GetTick();

    if (tx != NULL) {
        memcpy(s_dma_tx, tx, n);
    } else {
        memset(s_dma_tx, 0, n);
    }
    /* TX: push the bytes out to RAM for the DMA. RX: drop any cached copy so
     * no dirty line can be evicted over the DMA's data. */
    SCB_CleanDCache_by_Addr((uint32_t *)(void *)s_dma_tx, (int32_t)lines);
    SCB_InvalidateDCache_by_Addr((uint32_t *)(void *)s_dma_rx, (int32_t)lines);

    (void)xSemaphoreTake(s_dma_done, 0U);
    s_dma_isr_flags = 0U;
    DMA2->LIFCR = RX_STREAM_FLAGS | TX_STREAM_FLAGS;

    /* Byte-wide both sides, memory increment, high priority, direct mode. */
    rxs->CR = chsel | DMA_SxCR_MINC | DMA_SxCR_PL_1 | DMA_SxCR_TCIE | DMA_SxCR_TEIE | DMA_SxCR_DMEIE;
    rxs->PAR = (uint32_t)&spi->DR;
    rxs->M0AR = (uint32_t)s_dma_rx;
    rxs->NDTR = n;
    rxs->FCR = 0U;

    txs->CR = chsel | DMA_SxCR_MINC | DMA_SxCR_PL_1 | DMA_SxCR_DIR_0;   /* memory to peripheral */
    txs->PAR = (uint32_t)&spi->DR;
    txs->M0AR = (uint32_t)s_dma_tx;
    txs->NDTR = n;
    txs->FCR = 0U;

    /* RM0410 order: RX DMA request on, streams on, then the TX request. */
    spi->CR2 |= SPI_CR2_RXDMAEN;
    rxs->CR |= DMA_SxCR_EN;
    txs->CR |= DMA_SxCR_EN;
    spi->CR2 |= SPI_CR2_TXDMAEN;

    const BaseType_t got = xSemaphoreTake(s_dma_done, pdMS_TO_TICKS(SPI_XFER_TIMEOUT_MS));
    const uint32_t flags = s_dma_isr_flags;

    if (got != pdTRUE || (flags & DMA_LISR_TCIF0) == 0U ||
        (flags & (DMA_LISR_TEIF0 | DMA_LISR_DMEIF0)) != 0U || spi_wait_idle(t0) != 0) {
        spi_recover();
        return -EIO;
    }
    spi->CR2 &= ~(SPI_CR2_TXDMAEN | SPI_CR2_RXDMAEN);
    stream_disable(txs);
    stream_disable(rxs);

    SCB_InvalidateDCache_by_Addr((uint32_t *)(void *)s_dma_rx, (int32_t)lines);
    if (rx != NULL) {
        memcpy(rx, s_dma_rx, n);
    }
    s_stats.dma++;
    return 0;
}

static int spi_xfer(const uint8_t *tx, uint8_t *rx, uint32_t n)
{
    if (n == 0U) {
        return 0;
    }
    if (s_dma_enabled && n >= OA_PORT_DMA_MIN_BYTES && n <= DMA_BUF_LEN && rtos_running()) {
        return spi_xfer_dma(tx, rx, n);
    }
    return spi_xfer_polled(tx, rx, n);
}

static int32_t port_spi_init(struct no_os_spi_desc **desc, const struct no_os_spi_init_param *param)
{
    if (desc == NULL || param == NULL) {
        return -EINVAL;
    }
    if (param->device_id != 1U || param->mode != NO_OS_SPI_MODE_0 ||
        param->bit_order != NO_OS_SPI_BIT_ORDER_MSB_FIRST || param->max_speed_hz == 0U) {
        return -EINVAL;   /* this port drives SPI1, mode 0, MSB first only */
    }

    struct no_os_spi_desc *d = no_os_calloc(1, sizeof(*d));
    if (d == NULL) {
        return -ENOMEM;
    }
    d->device_id = param->device_id;
    d->max_speed_hz = param->max_speed_hz;
    d->chip_select = param->chip_select;
    d->mode = param->mode;
    d->bit_order = param->bit_order;
    d->lanes = param->lanes;
    d->extra = NULL;

    BOARD_OA_SPI_CLK_ENABLE();
    BOARD_OA_SPI_FORCE_RESET();
    BOARD_OA_SPI_RELEASE_RESET();

    SPI_TypeDef *spi = BOARD_OA_SPI;
    const uint32_t br = spi_br_for(param->max_speed_hz, NULL);
    /* 8-bit frames, RXNE at 1 byte (FRXTH, also required for 8-bit DMA), Motorola, no CRC. */
    s_spi_cr2 = (7U << SPI_CR2_DS_Pos) | SPI_CR2_FRXTH;
    /* Master, software NSS held high, CPOL = 0, CPHA = 0, MSB first. */
    s_spi_cr1 = SPI_CR1_MSTR | SPI_CR1_SSM | SPI_CR1_SSI | (br << SPI_CR1_BR_Pos);
    spi->CR2 = s_spi_cr2;
    spi->CR1 = s_spi_cr1;
    spi->CR1 |= SPI_CR1_SPE;

    *desc = d;
    return 0;
}

static int32_t port_spi_remove(struct no_os_spi_desc *desc)
{
    BOARD_OA_SPI->CR1 &= ~SPI_CR1_SPE;
    cs_high();
    no_os_free(desc);
    return 0;
}

static int32_t port_spi_transfer(struct no_os_spi_desc *desc, struct no_os_spi_msg *msgs, uint32_t len)
{
    int ret = 0;
    int selected = 0;

    (void)desc;
    for (uint32_t i = 0U; i < len; i++) {
        if (!selected) {
            cs_low();
            selected = 1;
            if (msgs[i].cs_delay_first != 0U) {
                no_os_udelay(msgs[i].cs_delay_first);
            }
        }
        ret = spi_xfer(msgs[i].tx_buff, msgs[i].rx_buff, msgs[i].bytes_number);
        if (ret != 0) {
            break;
        }
        if (msgs[i].cs_change != 0U || i == (len - 1U)) {
            if (msgs[i].cs_delay_last != 0U) {
                no_os_udelay(msgs[i].cs_delay_last);
            }
            cs_high();
            selected = 0;
            if (msgs[i].cs_change_delay != 0U) {
                no_os_udelay(msgs[i].cs_change_delay);
            }
        }
    }
    cs_high();
    return ret;
}

static int32_t port_spi_write_and_read(struct no_os_spi_desc *desc, uint8_t *data, uint16_t bytes_number)
{
    (void)desc;
    cs_low();
    const int ret = spi_xfer(data, data, bytes_number);
    cs_high();
    return ret;
}

const struct no_os_spi_platform_ops oa_port_spi_ops = {
    .init = port_spi_init,
    .write_and_read = port_spi_write_and_read,
    .transfer = port_spi_transfer,
    .remove = port_spi_remove,
};
