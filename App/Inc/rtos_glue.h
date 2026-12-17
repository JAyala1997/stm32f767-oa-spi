/**
 * @file    rtos_glue.h
 * @brief   FreeRTOS integration helpers shared by the application.
 *
 * rtos_glue.c also provides, for the vendored no-OS code:
 *   no_os_malloc/calloc/free  -> FreeRTOS heap_4 (thread safe)
 *   no_os_mutex_*             -> FreeRTOS mutexes (no-ops before the scheduler runs)
 *   no_os_mdelay              -> rtos_delay_ms()
 * and the FreeRTOS hooks (stack overflow, malloc failed, configASSERT).
 */
#ifndef RTOS_GLUE_H
#define RTOS_GLUE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 1 once vTaskStartScheduler() has started the kernel. */
int rtos_running(void);

/** Sleep at least ms: vTaskDelay inside a task, HAL_Delay before the scheduler runs. */
void rtos_delay_ms(uint32_t ms);

#ifdef __cplusplus
}
#endif

#endif /* RTOS_GLUE_H */
