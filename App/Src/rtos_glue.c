/**
 * @file    rtos_glue.c
 * @brief   FreeRTOS hooks and the no-OS platform hooks backed by FreeRTOS.
 *
 * The no-OS util/ files define weak no_os_malloc/calloc/free and
 * no_os_mutex_* (malloc/free and no-op mutexes). The strong definitions here
 * replace them, so oa_tc6's ctrl/data locks and the SPI bus lock are real
 * mutexes and all its allocations come from the FreeRTOS heap.
 */
#include "rtos_glue.h"

#include <stddef.h>
#include <string.h>

#include "FreeRTOS.h"
#include "main.h"
#include "no_os_alloc.h"
#include "no_os_delay.h"
#include "no_os_mutex.h"
#include "semphr.h"
#include "stm32f7xx_hal.h"
#include "task.h"

int rtos_running(void)
{
    return xTaskGetSchedulerState() == taskSCHEDULER_RUNNING;
}

void rtos_delay_ms(uint32_t ms)
{
    if (rtos_running()) {
        /* +1 tick: a delay of n ticks can end up to one tick early. */
        vTaskDelay(pdMS_TO_TICKS(ms) + 1U);
    } else {
        HAL_Delay(ms);
    }
}

/* ------------------------------------------------------- no-OS: delay ---- */
void no_os_mdelay(uint32_t msecs)
{
    rtos_delay_ms(msecs);
}

/* ------------------------------------------------------ no-OS: memory ---- */
void *no_os_malloc(size_t size)
{
    return pvPortMalloc(size);
}

void *no_os_calloc(size_t nitems, size_t size)
{
    if (size != 0U && nitems > (SIZE_MAX / size)) {
        return NULL;
    }
    const size_t total = nitems * size;
    void *p = pvPortMalloc(total);
    if (p != NULL) {
        memset(p, 0, total);
    }
    return p;
}

void no_os_free(void *ptr)
{
    vPortFree(ptr);
}

/* ----------------------------------------------------- no-OS: mutexes ---- */
/* Created on first init (the oa_tc6 descriptor is calloc'd, so *mutex starts
 * NULL). Lock/unlock are no-ops until the scheduler runs: before that there
 * is a single thread of execution. */
void no_os_mutex_init(void **mutex)
{
    if (mutex != NULL && *mutex == NULL) {
        *mutex = xSemaphoreCreateMutex();
        configASSERT(*mutex != NULL);
    }
}

void no_os_mutex_lock(void *mutex)
{
    if (mutex != NULL && rtos_running()) {
        (void)xSemaphoreTake((SemaphoreHandle_t)mutex, portMAX_DELAY);
    }
}

void no_os_mutex_unlock(void *mutex)
{
    if (mutex != NULL && rtos_running()) {
        (void)xSemaphoreGive((SemaphoreHandle_t)mutex);
    }
}

void no_os_mutex_remove(void *mutex)
{
    if (mutex != NULL) {
        vSemaphoreDelete((SemaphoreHandle_t)mutex);
    }
}

/* -------------------------------------------------------------- hooks ---- */
static char *append(char *dst, const char *end, const char *s)
{
    while (*s != '\0' && dst < end) {
        *dst++ = *s++;
    }
    return dst;
}

static char *append_u32(char *dst, const char *end, uint32_t v)
{
    char tmp[11];
    int i = 0;
    do {
        tmp[i++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v != 0U);
    while (i > 0 && dst < end) {
        *dst++ = tmp[--i];
    }
    return dst;
}

/* Fatal_Error() prints with interrupts off, so the message is built here
 * without printf. */
static char s_fatal_msg[96];

void vApplicationStackOverflowHook(TaskHandle_t xTask, char *pcTaskName);
void vApplicationStackOverflowHook(TaskHandle_t xTask, char *pcTaskName)
{
    (void)xTask;
    char *p = s_fatal_msg;
    const char *end = &s_fatal_msg[sizeof(s_fatal_msg) - 1U];
    p = append(p, end, "stack overflow in task ");
    p = append(p, end, (pcTaskName != NULL) ? pcTaskName : "?");
    *p = '\0';
    Fatal_Error(s_fatal_msg);
}

void vApplicationMallocFailedHook(void);
void vApplicationMallocFailedHook(void)
{
    Fatal_Error("FreeRTOS heap exhausted (configTOTAL_HEAP_SIZE)");
}

void rtos_assert_failed(const char *file, int line)
{
    char *p = s_fatal_msg;
    const char *end = &s_fatal_msg[sizeof(s_fatal_msg) - 1U];
    /* Keep the file name only: __FILE__ can be a long path. */
    const char *base = file;
    for (const char *s = file; *s != '\0'; s++) {
        if (*s == '/' || *s == '\\') {
            base = s + 1;
        }
    }
    p = append(p, end, "configASSERT ");
    p = append(p, end, base);
    p = append(p, end, ":");
    p = append_u32(p, end, (uint32_t)line);
    *p = '\0';
    Fatal_Error(s_fatal_msg);
}
