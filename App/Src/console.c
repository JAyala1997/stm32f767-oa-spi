/**
 * @file    console.c
 * @brief   USART3 console: newlib _write() retarget and an RX ring buffer.
 */
#include "console.h"

#include <stdio.h>

#include "FreeRTOS.h"
#include "board.h"
#include "task.h"

UART_HandleTypeDef huart_console;
static volatile int s_ready;

#define CONSOLE_TX_TIMEOUT_MS 100U

/* RX ring: written by the ISR (head), read by the thread (tail). A pasted
 * 1514-byte frame is ~3000 hex characters; the CLI drains the ring as fast as
 * it fills (the echo runs at the same baud rate), so 2 KiB is plenty. */
#define RX_RING_SIZE 2048U   /* power of two */
static uint8_t s_rx_ring[RX_RING_SIZE];
static volatile uint32_t s_rx_head;
static volatile uint32_t s_rx_tail;
static volatile uint32_t s_rx_dropped;
static TaskHandle_t volatile s_rx_task;   /* woken by the RX interrupt */

HAL_StatusTypeDef console_init(void)
{
    huart_console.Instance = BOARD_UART_INSTANCE;
    huart_console.Init.BaudRate = BOARD_UART_BAUD;
    huart_console.Init.WordLength = UART_WORDLENGTH_8B;
    huart_console.Init.StopBits = UART_STOPBITS_1;
    huart_console.Init.Parity = UART_PARITY_NONE;
    huart_console.Init.Mode = UART_MODE_TX_RX;
    huart_console.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    huart_console.Init.OverSampling = UART_OVERSAMPLING_16;
    huart_console.Init.OneBitSampling = UART_ONE_BIT_SAMPLE_DISABLE;
    huart_console.AdvancedInit.AdvFeatureInit = UART_ADVFEATURE_NO_INIT;

    /* USART3 is clocked from PCLK1 = 54 MHz: BRR = 469, -0.05 % at 115200. */
    HAL_StatusTypeDef st = HAL_UART_Init(&huart_console);
    if (st != HAL_OK) {
        return st;
    }
    setvbuf(stdout, NULL, _IONBF, 0);

    /* Receive with the RXNE interrupt straight on the registers: the HAL
     * receive-IT API re-arms per transfer and would lose bytes between calls.
     * Transmit stays on the polled HAL path, which does not touch RXNEIE. */
    s_rx_head = 0U;
    s_rx_tail = 0U;
    BOARD_UART_INSTANCE->ICR = USART_ICR_ORECF | USART_ICR_FECF | USART_ICR_NCF | USART_ICR_PECF;
    BOARD_UART_INSTANCE->CR1 |= USART_CR1_RXNEIE;
    HAL_NVIC_SetPriority(BOARD_UART_IRQn, BOARD_IRQ_PRIO_UART, 0U);
    HAL_NVIC_EnableIRQ(BOARD_UART_IRQn);

    s_ready = 1;
    return HAL_OK;
}

int console_ready(void)
{
    return s_ready;
}

void console_irq_handler(void)
{
    USART_TypeDef *u = BOARD_UART_INSTANCE;
    const uint32_t isr = u->ISR;

    if ((isr & USART_ISR_ORE) != 0U) {
        s_rx_dropped = s_rx_dropped + 1U;
    }
    if ((isr & (USART_ISR_ORE | USART_ISR_FE | USART_ISR_NE | USART_ISR_PE)) != 0U) {
        u->ICR = USART_ICR_ORECF | USART_ICR_FECF | USART_ICR_NCF | USART_ICR_PECF;
    }
    if ((isr & USART_ISR_RXNE) != 0U) {
        const uint8_t c = (uint8_t)u->RDR;   /* reading RDR clears RXNE */
        const uint32_t head = s_rx_head;
        if ((head - s_rx_tail) < RX_RING_SIZE) {
            s_rx_ring[head & (RX_RING_SIZE - 1U)] = c;
            s_rx_head = head + 1U;
        } else {
            s_rx_dropped = s_rx_dropped + 1U;
        }
        const TaskHandle_t task = s_rx_task;
        if (task != NULL) {
            BaseType_t woken = pdFALSE;
            vTaskNotifyGiveFromISR(task, &woken);
            portYIELD_FROM_ISR(woken);
        }
    }
}

int console_getc_wait(uint32_t timeout_ms)
{
    s_rx_task = xTaskGetCurrentTaskHandle();
    int c = console_getc();
    if (c < 0) {
        /* A byte that arrives between the check and the wait leaves the
         * notification pending, so the take returns at once: nothing is lost. */
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms));
        c = console_getc();
    }
    return c;
}

int console_getc(void)
{
    const uint32_t tail = s_rx_tail;
    if (tail == s_rx_head) {
        return -1;
    }
    const int c = s_rx_ring[tail & (RX_RING_SIZE - 1U)];
    s_rx_tail = tail + 1U;
    return c;
}

int console_take_ctrl_c(void)
{
    const uint32_t head = s_rx_head;
    for (uint32_t t = s_rx_tail; t != head; t++) {
        if (s_rx_ring[t & (RX_RING_SIZE - 1U)] == 0x03U) {
            s_rx_tail = t + 1U;         /* drop the input up to and including it */
            return 1;
        }
    }
    return 0;                           /* leave typed-ahead input alone */
}

uint32_t console_rx_dropped(void)
{
    return s_rx_dropped;
}

/* HAL_UART_Transmit's timeout covers the whole call, and 100 ms is ~1150
 * bytes at 115200 baud: send in pieces well under that. */
#define CONSOLE_TX_CHUNK 256U

static void tx_raw(const char *p, uint32_t n)
{
    while (n > 0U) {
        const uint32_t k = (n > CONSOLE_TX_CHUNK) ? CONSOLE_TX_CHUNK : n;
        (void)HAL_UART_Transmit(&huart_console, (const uint8_t *)p, (uint16_t)k, CONSOLE_TX_TIMEOUT_MS);
        p += k;
        n -= k;
    }
}

void console_write(const char *buf, uint32_t len)
{
    if (!s_ready) {
        return;
    }
    /* Translate "\n" into "\r\n" for terminal programs. */
    uint32_t start = 0U;
    for (uint32_t i = 0U; i < len; i++) {
        if (buf[i] == '\n') {
            tx_raw(&buf[start], i - start);
            tx_raw("\r\n", 2U);
            start = i + 1U;
        }
    }
    tx_raw(&buf[start], len - start);
}

/* newlib system call used by printf/puts. Overrides the weak version in
 * Core/Src/syscalls.c. */
int _write(int file, char *ptr, int len);
int _write(int file, char *ptr, int len)
{
    (void)file;
    if (len > 0) {
        console_write(ptr, (uint32_t)len);
    }
    return len;
}

/* ---------------------------------------------------------- UART MSP ---- */
void HAL_UART_MspInit(UART_HandleTypeDef *huart)
{
    if (huart->Instance != BOARD_UART_INSTANCE) {
        return;
    }
    GPIO_InitTypeDef gpio = {0};
    BOARD_UART_CLK_ENABLE();
    BOARD_UART_GPIO_CLK_ENABLE();

    gpio.Pin = BOARD_UART_TX_PIN | BOARD_UART_RX_PIN;
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    gpio.Alternate = BOARD_UART_AF;
    HAL_GPIO_Init(BOARD_UART_PORT, &gpio);
}
