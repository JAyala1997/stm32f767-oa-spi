/**
  ******************************************************************************
  * @file    stm32f7xx_hal_conf.h
  * @brief   HAL configuration for the stm32f767zi_oa_spi project.
  *
  *          Derived from Drivers/STM32F7xx_HAL_Driver/Inc/stm32f7xx_hal_conf_template.h
  *          (HAL v1.3.4). Only the modules this firmware actually uses are
  *          enabled; CMakeLists.txt compiles exactly the matching HAL sources.
  *
  *          Module list and why it is needed:
  *            HAL     - HAL_Init, tick, HAL_Delay
  *            CORTEX  - NVIC / SysTick
  *            RCC     - main PLL, peripheral clocks
  *            FLASH   - FLASH_LATENCY_7 for 216 MHz (used by HAL_RCC_ClockConfig)
  *            PWR     - voltage scale 1 + over-drive
  *            GPIO    - LEDs, OA IRQ line (EXTI handler lives in gpio.c), SPI/UART pins
  *            DMA     - required by the SPI and UART handle types
  *            SPI     - SPI1 to the OPEN Alliance TC6 MAC-PHY
  *            UART    - USART3 log on the ST-LINK virtual COM port
  *          HAL_EXTI_MODULE is deliberately NOT enabled: HAL_GPIO_EXTI_IRQHandler
  *          and the weak HAL_GPIO_EXTI_Callback are part of stm32f7xx_hal_gpio.c.
  ******************************************************************************
  * Template portions: Copyright (c) 2017 STMicroelectronics. All rights reserved.
  * Licensed under the terms in Drivers/STM32F7xx_HAL_Driver/LICENSE.md.
  ******************************************************************************
  */
#ifndef STM32F7xx_HAL_CONF_H
#define STM32F7xx_HAL_CONF_H

#ifdef __cplusplus
extern "C" {
#endif

/* ########################## Module Selection ############################## */
#define HAL_MODULE_ENABLED
#define HAL_CORTEX_MODULE_ENABLED
#define HAL_RCC_MODULE_ENABLED
#define HAL_FLASH_MODULE_ENABLED
#define HAL_PWR_MODULE_ENABLED
#define HAL_GPIO_MODULE_ENABLED
#define HAL_DMA_MODULE_ENABLED
#define HAL_SPI_MODULE_ENABLED
#define HAL_UART_MODULE_ENABLED

/* ########################## Oscillator Values adaptation ################## */
/* NUCLEO-F767ZI: HSE is the 8 MHz MCO output of the on-board ST-LINK, fed into
 * PH0/OSC_IN (UM1974 6.8.1, default solder bridges: SB148 OFF, SB112/SB149 ON).
 * It is a clock signal, not a crystal, so SystemClock_Config uses RCC_HSE_BYPASS. */
#if !defined(HSE_VALUE)
#define HSE_VALUE              8000000U   /*!< External clock in Hz           */
#endif
#if !defined(HSE_STARTUP_TIMEOUT)
#define HSE_STARTUP_TIMEOUT    100U       /*!< Time out for HSE start up, ms  */
#endif
#if !defined(HSI_VALUE)
#define HSI_VALUE              16000000U  /*!< Internal oscillator in Hz      */
#endif
#if !defined(LSI_VALUE)
#define LSI_VALUE              32000U     /*!< LSI typical value in Hz        */
#endif
#if !defined(LSE_VALUE)
#define LSE_VALUE              32768U     /*!< External LSE value in Hz       */
#endif
#if !defined(LSE_STARTUP_TIMEOUT)
#define LSE_STARTUP_TIMEOUT    5000U      /*!< Time out for LSE start up, ms  */
#endif
/* Frequency of the I2S external clock pin (I2S_CKIN). Unused here, but the
 * I2S clock getter in rcc_ex.c references it, so keep the template value. */
#if !defined(EXTERNAL_CLOCK_VALUE)
#define EXTERNAL_CLOCK_VALUE   12288000U
#endif

/* ########################### System Configuration ######################### */
#define VDD_VALUE                    3300U  /*!< VDD in mV                   */
#define TICK_INT_PRIORITY            0x0FU  /*!< SysTick: lowest priority     */
#define USE_RTOS                     0U
#define PREFETCH_ENABLE              1U     /*!< Flash prefetch               */
#define ART_ACCELERATOR_ENABLE       1U     /*!< ART (only affects ITCM-bus fetches) */

#define USE_HAL_CORTEX_REGISTER_CALLBACKS  0U
#define USE_HAL_DMA_REGISTER_CALLBACKS     0U
#define USE_HAL_SPI_REGISTER_CALLBACKS     0U
#define USE_HAL_UART_REGISTER_CALLBACKS    0U

/* ########################## Assert Selection ############################## */
/* USE_FULL_ASSERT is defined on the compiler command line for Debug builds
 * (see CMakeLists.txt). assert_failed() is implemented in main.c. */

/* ################## SPI peripheral configuration ########################## */
#define USE_SPI_CRC                  0U

/* Includes ------------------------------------------------------------------*/
#ifdef HAL_RCC_MODULE_ENABLED
#include "stm32f7xx_hal_rcc.h"
#endif
#ifdef HAL_GPIO_MODULE_ENABLED
#include "stm32f7xx_hal_gpio.h"
#endif
#ifdef HAL_DMA_MODULE_ENABLED
#include "stm32f7xx_hal_dma.h"
#endif
#ifdef HAL_CORTEX_MODULE_ENABLED
#include "stm32f7xx_hal_cortex.h"
#endif
#ifdef HAL_FLASH_MODULE_ENABLED
#include "stm32f7xx_hal_flash.h"
#endif
#ifdef HAL_PWR_MODULE_ENABLED
#include "stm32f7xx_hal_pwr.h"
#endif
#ifdef HAL_SPI_MODULE_ENABLED
#include "stm32f7xx_hal_spi.h"
#endif
#ifdef HAL_UART_MODULE_ENABLED
#include "stm32f7xx_hal_uart.h"
#endif

/* Exported macro ------------------------------------------------------------*/
#ifdef USE_FULL_ASSERT
/**
  * @brief  The assert_param macro is used for function's parameters check.
  * @param  expr If expr is false, it calls assert_failed function
  *         which reports the name of the source file and the source
  *         line number of the call that failed.
  */
#define assert_param(expr) ((expr) ? (void)0U : assert_failed((uint8_t *)__FILE__, __LINE__))
void assert_failed(uint8_t *file, uint32_t line);
#else
#define assert_param(expr) ((void)0U)
#endif /* USE_FULL_ASSERT */

#ifdef __cplusplus
}
#endif

#endif /* STM32F7xx_HAL_CONF_H */
