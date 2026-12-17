/**
 * @file    console.h
 * @brief   USART3 (ST-LINK virtual COM port): printf() retarget and
 *          interrupt-driven receive for the CLI.
 *
 * TX: printf() -> newlib-nano _write() -> blocking HAL_UART_Transmit, with
 * "\n" sent as "\r\n". Thread context only, never from an ISR.
 * RX: the USART3 RXNE interrupt stores bytes in a ring buffer and wakes the
 * task blocked in console_getc_wait() (FreeRTOS task notification).
 * Single reader: only the CLI task reads the console.
 * newlib-nano printf has no %f.
 */
#ifndef CONSOLE_H
#define CONSOLE_H

#include <stdint.h>

#include "stm32f7xx_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

extern UART_HandleTypeDef huart_console;

/** Initialise USART3 at BOARD_UART_BAUD, 8N1, start RX, make stdout unbuffered. */
HAL_StatusTypeDef console_init(void);

/** Raw write, also usable before printf is safe. */
void console_write(const char *buf, uint32_t len);

/** 1 once console_init() succeeded. */
int console_ready(void);

/** Next received byte (0..255), or -1 if none is waiting. Thread context. */
int console_getc(void);

/**
 * Next received byte, waiting up to timeout_ms for one (task context, after
 * the scheduler started). Returns -1 on timeout. The calling task becomes the
 * one the RX interrupt wakes.
 */
int console_getc_wait(uint32_t timeout_ms);

/**
 * 1 if a Ctrl-C (0x03) is waiting in the RX ring: it and everything before it
 * are consumed. Otherwise 0, and the pending input is left for the CLI.
 * Thread context.
 */
int console_take_ctrl_c(void);

/** Bytes dropped because the RX ring was full, or by a UART overrun. */
uint32_t console_rx_dropped(void);

/** USART3 interrupt body, called from USART3_IRQHandler. */
void console_irq_handler(void);

#ifdef __cplusplus
}
#endif

#endif /* CONSOLE_H */
