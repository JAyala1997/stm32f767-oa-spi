/**
 * @file    sysmem.c
 * @brief   _sbrk() for newlib's malloc (STM32CubeIDE style).
 *
 * The heap grows up from the end of .bss (linker symbol `_end`) and must stay
 * at least `_Min_Stack_Size` bytes below `_estack`, the top of RAM where the
 * main stack starts. This firmware never calls malloc itself. The newlib-nano
 * stdio may allocate a little on first use.
 */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

void *_sbrk(ptrdiff_t incr);

static uint8_t *__sbrk_heap_end = NULL;

void *_sbrk(ptrdiff_t incr)
{
    extern uint8_t _end;              /* set by the linker script */
    extern uint8_t _estack;           /* set by the linker script */
    extern uint32_t _Min_Stack_Size;  /* set by the linker script */
    const uint32_t stack_limit = (uint32_t)&_estack - (uint32_t)&_Min_Stack_Size;
    const uint8_t *max_heap = (uint8_t *)stack_limit;
    uint8_t *prev_heap_end;

    if (__sbrk_heap_end == NULL) {
        __sbrk_heap_end = &_end;
    }

    if (__sbrk_heap_end + incr > max_heap) {
        errno = ENOMEM;
        return (void *)-1;
    }

    prev_heap_end = __sbrk_heap_end;
    __sbrk_heap_end += incr;
    return (void *)prev_heap_end;
}
