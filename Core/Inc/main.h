/**
 * @file    main.h
 * @brief   Application entry point and global error handling.
 */
#ifndef MAIN_H
#define MAIN_H

#include "stm32f7xx_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Fatal error: amp to shutdown, interrupts off, red LED blinks forever. */
void Error_Handler(void) __attribute__((noreturn));

/** Like Error_Handler, but prints @p why on the console first (no IRQs needed). */
void Fatal_Error(const char *why) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif

#endif /* MAIN_H */
