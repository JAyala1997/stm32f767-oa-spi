/**
 * @file    FreeRTOSConfig.h
 * @brief   FreeRTOS V11.1.0 configuration for the NUCLEO-F767ZI OA-SPI CLI.
 *
 * Port GCC/ARM_CM7/r0p1 (correct on every Cortex-M7 revision), heap_4.
 *
 * Interrupt priorities (4 bits, NVIC_PRIORITYGROUP_4 set by HAL_Init):
 *   0..4   above the kernel: must never call FreeRTOS (none used)
 *   5..15  may call the ...FromISR() API: SPI DMA 5, USART3 6, IRQn EXTI 7
 *   15     kernel (PendSV, SysTick)
 *
 * Tick: SysTick at 1 kHz. SysTick_Handler (stm32f7xx_it.c) advances the HAL
 * tick first and then calls xPortSysTickHandler() once the scheduler runs,
 * so HAL_GetTick() keeps working inside tasks.
 *
 * stdio: only the CLI task calls printf/snprintf/strtoul, so newlib
 * reentrancy support is not needed (configUSE_NEWLIB_REENTRANT 0).
 */
#ifndef FREERTOS_CONFIG_H
#define FREERTOS_CONFIG_H

#ifndef __ASSEMBLER__
#include <stdint.h>
extern uint32_t SystemCoreClock;
void rtos_assert_failed(const char *file, int line);
#endif

/* ------------------------------------------------------------- scheduler -- */
#define configUSE_PREEMPTION                    1
#define configUSE_PORT_OPTIMISED_TASK_SELECTION 1
#define configUSE_TICKLESS_IDLE                 0
#define configCPU_CLOCK_HZ                      (SystemCoreClock)
#define configTICK_RATE_HZ                      1000U
#define configMAX_PRIORITIES                    5
#define configMINIMAL_STACK_SIZE                128U          /* words */
#define configMAX_TASK_NAME_LEN                 8
#define configTICK_TYPE_WIDTH_IN_BITS           TICK_TYPE_WIDTH_32_BITS
#define configIDLE_SHOULD_YIELD                 1
#define configUSE_TIME_SLICING                  1
#define configSTACK_DEPTH_TYPE                  uint32_t
#define configMESSAGE_BUFFER_LENGTH_TYPE        uint32_t
#define configENABLE_BACKWARD_COMPATIBILITY     0

/* ---------------------------------------------------------- primitives --- */
#define configUSE_TASK_NOTIFICATIONS            1
#define configTASK_NOTIFICATION_ARRAY_ENTRIES   1
#define configUSE_MUTEXES                       1
#define configUSE_RECURSIVE_MUTEXES             0
#define configUSE_COUNTING_SEMAPHORES           0
#define configUSE_QUEUE_SETS                    0
#define configQUEUE_REGISTRY_SIZE               0
#define configUSE_TIMERS                        0
#define configUSE_CO_ROUTINES                   0
#define configUSE_NEWLIB_REENTRANT              0

/* -------------------------------------------------------------- memory --- */
#define configSUPPORT_DYNAMIC_ALLOCATION        1
#define configSUPPORT_STATIC_ALLOCATION         0
/* Tasks (~10 KB of stacks), the oa_tc6 descriptor (~47 KB with 25 RX buffers), the RX message
 * buffer (8 KB) and small objects. 'tasks' shows the free and minimum heap. */
#define configTOTAL_HEAP_SIZE                   (96U * 1024U)
#define configAPPLICATION_ALLOCATED_HEAP        0

/* --------------------------------------------------------------- hooks --- */
#define configUSE_IDLE_HOOK                     0
#define configUSE_TICK_HOOK                     0
#define configUSE_MALLOC_FAILED_HOOK            1
#define configCHECK_FOR_STACK_OVERFLOW          2
#define configUSE_TRACE_FACILITY                0
#define configGENERATE_RUN_TIME_STATS           0
#define configUSE_STATS_FORMATTING_FUNCTIONS    0

/* -------------------------------------------------------- API includes --- */
#define INCLUDE_vTaskDelay                      1
#define INCLUDE_vTaskDelayUntil                 1
#define INCLUDE_vTaskDelete                     0
#define INCLUDE_vTaskSuspend                    1
#define INCLUDE_xTaskGetSchedulerState          1
#define INCLUDE_xTaskGetCurrentTaskHandle       1
#define INCLUDE_uxTaskGetStackHighWaterMark     1
#define INCLUDE_uxTaskPriorityGet               0
#define INCLUDE_vTaskPrioritySet                0

/* ------------------------------------------------- interrupt priorities --- */
#define configPRIO_BITS                         4
#define configLIBRARY_LOWEST_INTERRUPT_PRIORITY      15
#define configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY 5
#define configKERNEL_INTERRUPT_PRIORITY \
    (configLIBRARY_LOWEST_INTERRUPT_PRIORITY << (8 - configPRIO_BITS))
#define configMAX_SYSCALL_INTERRUPT_PRIORITY \
    (configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY << (8 - configPRIO_BITS))

/* ------------------------------------------------------------- asserts --- */
#define configASSERT(x) do { if ((x) == 0) { rtos_assert_failed(__FILE__, __LINE__); } } while (0)

/* --------------------------------------------- port handler name mapping -- */
/* SVC and PendSV go straight to the port. SysTick is NOT mapped: the handler
 * in stm32f7xx_it.c also drives the HAL tick, then calls xPortSysTickHandler(). */
#define vPortSVCHandler    SVC_Handler
#define xPortPendSVHandler PendSV_Handler

#endif /* FREERTOS_CONFIG_H */
