/**
 * @file    board.h
 * @brief   NUCLEO-F767ZI pin map for the OA-SPI (OPEN Alliance TC6) CLI.
 *
 * Every pin used by the firmware is defined here, so moving a signal means
 * editing only this file. Connector positions are for the NUCLEO-144 "Zio"
 * CN7 header (UM1974, NUCLEO-F746ZG/F756ZG/F767ZI); check them against your
 * board revision before wiring.
 *
 *  Signal            MCU pin  AF   Nucleo connector     MAC-PHY pin
 *  ----------------  -------  ---  -------------------  -----------------
 *  SPI1_SCK          PA5      AF5  CN7-10 (D13)         SCLK
 *  SPI1_MISO         PA6      AF5  CN7-12 (D12)         SDO / MISO
 *  SPI1_MOSI         PB5      AF5  CN7-13 (D22)         SDI / MOSI
 *  OA_CSn            PD14     GPIO CN7-16 (D10)         CSn  (software chip select)
 *  OA_IRQn           PD15     EXTI CN7-18 (D9)          IRQn (open drain, active low)
 *  OA_RESETn         PF12     GPIO CN7-20 (D8)          RESETn (optional)
 *  GND                                CN7-8              GND
 *
 *  MOSI is on PB5 (D22), NOT on PA7 (D11): on the NUCLEO-144 PA7 is also the
 *  RMII CRS_DV line of the on-board Ethernet PHY, which drives it.
 *
 *  LD1 green  PB0   heartbeat
 *  LD2 blue   PB7   SPI activity (frame sent / received)
 *  LD3 red    PB14  error
 *  USART3 TX  PD8   AF7  -> ST-LINK VCP
 *  USART3 RX  PD9   AF7  <- ST-LINK VCP
 */
#ifndef BOARD_H
#define BOARD_H

#include "stm32f7xx_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------ clock tree -- */
/*
 * HSE 8 MHz (ST-LINK MCO, bypass) -> /4 -> VCO input 2 MHz -> x216 = 432 MHz,
 * /P2 = 216 MHz SYSCLK, /Q9 = 48 MHz CK48, /R2 (unused, must be 2..7).
 * APB1 = 54 MHz (/4), APB2 = 108 MHz (/2). SPI1 is on APB2.
 */
#define BOARD_HSE_HZ               8000000U
#define BOARD_PLL_M                4U
#define BOARD_PLL_N                216U
#define BOARD_PLL_P                RCC_PLLP_DIV2
#define BOARD_PLL_Q                9U
#define BOARD_PLL_R                2U
#define BOARD_SYSCLK_HZ            216000000U

/* ---------------------------------------------------------------- SPI1 --- */
/* SCK = PCLK2 / 2^(BR+1): 54, 27, 13.5, 6.75, 3.375 ... MHz at PCLK2 = 108 MHz. */
#define BOARD_OA_SPI               SPI1
#define BOARD_OA_SPI_CLK_ENABLE()  __HAL_RCC_SPI1_CLK_ENABLE()
#define BOARD_OA_SPI_FORCE_RESET()   __HAL_RCC_SPI1_FORCE_RESET()
#define BOARD_OA_SPI_RELEASE_RESET() __HAL_RCC_SPI1_RELEASE_RESET()
#define BOARD_OA_SPI_AF            GPIO_AF5_SPI1
#define BOARD_OA_SCK_PORT          GPIOA
#define BOARD_OA_SCK_PIN           GPIO_PIN_5
#define BOARD_OA_MISO_PORT         GPIOA
#define BOARD_OA_MISO_PIN          GPIO_PIN_6
#define BOARD_OA_MOSI_PORT         GPIOB
#define BOARD_OA_MOSI_PIN          GPIO_PIN_5

#define BOARD_OA_CS_PORT           GPIOD
#define BOARD_OA_CS_PIN            GPIO_PIN_14

#define BOARD_OA_IRQ_PORT          GPIOD
#define BOARD_OA_IRQ_PIN           GPIO_PIN_15
#define BOARD_OA_IRQ_EXTI_IRQn     EXTI15_10_IRQn

/* SPI1 DMA (RM0410 DMA2 request mapping, channel 3):
 * SPI1_RX = DMA2 Stream 0, SPI1_TX = DMA2 Stream 3. Only the RX stream raises
 * an interrupt: its transfer-complete means every byte has also been sent. */
#define BOARD_OA_DMA_CLK_ENABLE()  __HAL_RCC_DMA2_CLK_ENABLE()
#define BOARD_OA_DMA_CHANNEL       3U
#define BOARD_OA_DMA_RX_STREAM     DMA2_Stream0
#define BOARD_OA_DMA_TX_STREAM     DMA2_Stream3
#define BOARD_OA_DMA_RX_IRQn       DMA2_Stream0_IRQn

#define BOARD_OA_RESET_PORT        GPIOF
#define BOARD_OA_RESET_PIN         GPIO_PIN_12

#define BOARD_OA_GPIO_CLK_ENABLE() do { __HAL_RCC_GPIOA_CLK_ENABLE(); \
                                        __HAL_RCC_GPIOB_CLK_ENABLE(); \
                                        __HAL_RCC_GPIOD_CLK_ENABLE(); \
                                        __HAL_RCC_GPIOF_CLK_ENABLE(); } while (0)

/* -------------------------------------------------------------- LEDs ----- */
#define BOARD_LED_PORT             GPIOB
#define BOARD_LED_GREEN_PIN        GPIO_PIN_0   /* LD1 */
#define BOARD_LED_BLUE_PIN         GPIO_PIN_7   /* LD2 */
#define BOARD_LED_RED_PIN          GPIO_PIN_14  /* LD3 */
#define BOARD_LED_GPIO_CLK_ENABLE() __HAL_RCC_GPIOB_CLK_ENABLE()

/* ------------------------------------------------------------ USART3 ----- */
#define BOARD_UART_INSTANCE        USART3
#define BOARD_UART_IRQn            USART3_IRQn
#define BOARD_UART_PORT            GPIOD
#define BOARD_UART_TX_PIN          GPIO_PIN_8
#define BOARD_UART_RX_PIN          GPIO_PIN_9
#define BOARD_UART_AF              GPIO_AF7_USART3
#define BOARD_UART_BAUD            115200U
#define BOARD_UART_GPIO_CLK_ENABLE() __HAL_RCC_GPIOD_CLK_ENABLE()
#define BOARD_UART_CLK_ENABLE()    __HAL_RCC_USART3_CLK_ENABLE()

/* -------------------------------------------------------- NVIC priorities - */
/* 4 priority bits (NVIC_PRIORITYGROUP_4), 0 = most urgent. All three ISRs
 * call the FreeRTOS ...FromISR() API, so they must be numerically >=
 * configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY (5). Each one only wakes a
 * task; all SPI traffic is started from task context. */
#define BOARD_IRQ_PRIO_OA_DMA      5U
#define BOARD_IRQ_PRIO_UART        6U
#define BOARD_IRQ_PRIO_OA_IRQ      7U

/* ------------------------------------------------------------- helpers --- */
static inline void board_led_set(uint16_t pin, int on)
{
    HAL_GPIO_WritePin(BOARD_LED_PORT, pin, on ? GPIO_PIN_SET : GPIO_PIN_RESET);
}

static inline void board_led_toggle(uint16_t pin)
{
    HAL_GPIO_TogglePin(BOARD_LED_PORT, pin);
}

#ifdef __cplusplus
}
#endif

#endif /* BOARD_H */
