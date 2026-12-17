/**
 * @file    stm32f7xx_it.c
 * @brief   Cortex-M7 exception and peripheral interrupt handlers.
 *
 * Handlers are kept thin: they forward to the console driver, the OA-SPI
 * port and the HAL. SVC_Handler and PendSV_Handler are the FreeRTOS port's
 * vPortSVCHandler/xPortPendSVHandler, renamed in FreeRTOSConfig.h.
 */
#include "stm32f7xx_it.h"

#include "FreeRTOS.h"
#include "task.h"

#include "board.h"
#include "console.h"
#include "main.h"
#include "oa_port.h"

/* FreeRTOS port tick handler (port.c); not declared in a public header. */
extern void xPortSysTickHandler(void);

/* ---------------------------------------------- Cortex-M7 exceptions ---- */
void NMI_Handler(void)
{
    Fatal_Error("NMI");
}

void HardFault_Handler(void)
{
    Fatal_Error("HardFault");
}

void MemManage_Handler(void)
{
    Fatal_Error("MemManage fault");
}

void BusFault_Handler(void)
{
    Fatal_Error("BusFault");
}

void UsageFault_Handler(void)
{
    Fatal_Error("UsageFault");
}

void DebugMon_Handler(void)
{
}

/* 1 kHz: the HAL time base always, the RTOS tick once the scheduler runs. */
void SysTick_Handler(void)
{
    HAL_IncTick();
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
        xPortSysTickHandler();
    }
}

/* ------------------------------------------------ peripheral IRQs ------- */
/* USART3 (ST-LINK virtual COM port): console RX/TX. */
void USART3_IRQHandler(void)
{
    console_irq_handler();
}

/* Open Alliance MAC-PHY IRQ line (active-low, EXTI lines 10..15). */
void EXTI15_10_IRQHandler(void)
{
    HAL_GPIO_EXTI_IRQHandler(BOARD_OA_IRQ_PIN);
}

/* SPI1 RX DMA (DMA2 Stream0): end of an OA-SPI data transfer. */
void DMA2_Stream0_IRQHandler(void)
{
    oa_port_dma_rx_irq_handler();
}
