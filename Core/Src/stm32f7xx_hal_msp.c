/**
 * @file    stm32f7xx_hal_msp.c
 * @brief   Global MSP (MCU support package) initialisation.
 *
 * Peripheral-specific MSP callbacks live next to their drivers so that each
 * driver is self-contained:
 *   HAL_UART_MspInit  -> App/Src/console.c   (USART3 on PD8/PD9)
 *   HAL_SPI_MspInit   -> App/Src/oa_port.c   (SPI1 pins, OA IRQ/RESET GPIOs)
 */
#include "main.h"

void HAL_MspInit(void)
{
    __HAL_RCC_PWR_CLK_ENABLE();
    __HAL_RCC_SYSCFG_CLK_ENABLE();
}
