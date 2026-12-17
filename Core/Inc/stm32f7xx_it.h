/**
 * @file    stm32f7xx_it.h
 * @brief   Interrupt handler prototypes. The names must match the vector table
 *          in Drivers/CMSIS/Device/ST/STM32F7xx/Source/Templates/gcc/startup_stm32f767xx.s;
 *          a misspelt name silently falls back to the weak Default_Handler.
 */
#ifndef STM32F7xx_IT_H
#define STM32F7xx_IT_H

#ifdef __cplusplus
extern "C" {
#endif

void NMI_Handler(void);
void HardFault_Handler(void);
void MemManage_Handler(void);
void BusFault_Handler(void);
void UsageFault_Handler(void);
void DebugMon_Handler(void);
void SysTick_Handler(void);
void USART3_IRQHandler(void);
void EXTI15_10_IRQHandler(void);
void DMA2_Stream0_IRQHandler(void);
/* SVC_Handler and PendSV_Handler come from the FreeRTOS port (port.c). */

#ifdef __cplusplus
}
#endif

#endif /* STM32F7xx_IT_H */
