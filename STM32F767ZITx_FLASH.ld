/*
 ******************************************************************************
 * @file    STM32F767ZITx_FLASH.ld
 * @brief   Linker script for STM32F767ZITx: 2048 KB flash, 512 KB RAM.
 *          Written in the STM32CubeIDE layout. The vendored CMSIS templates ship no linker script.
 *
 * Memory map (RM0410, stm32f767xx.h):
 *   FLASH  0x0800_0000  2 MB   (AXIM: the L1 I-cache serves fetches from here)
 *   RAM    0x2000_0000  512 KB = DTCM 128 KB (0x2000_0000, never cached)
 *                              + SRAM1 368 KB (0x2002_0000, cacheable)
 *                              + SRAM2  16 KB (0x2007_C000, cacheable)
 *   The three RAMs are contiguous, so they are one region here (as in CubeMX).
 *
 * The startup code (startup_stm32f767xx.s) expects _sidata, _sdata, _edata,
 * _sbss, _ebss, _estack and a .isr_vector section. sysmem.c uses _end, _estack
 * and _Min_Stack_Size.
 ******************************************************************************
 */

ENTRY(Reset_Handler)

/* Highest address of the user mode stack */
_estack = ORIGIN(RAM) + LENGTH(RAM);    /* 0x20080000 */

_Min_Heap_Size = 0x200;   /* required amount of heap  */
_Min_Stack_Size = 0x800;  /* required amount of stack (printf + ISRs) */

MEMORY
{
  RAM    (xrw)  : ORIGIN = 0x20000000, LENGTH = 512K
  FLASH  (rx)   : ORIGIN = 0x08000000, LENGTH = 2048K
}

SECTIONS
{
  /* Vector table first, at 0x08000000 (boot address). KEEP so that
   * --gc-sections does not drop it. */
  .isr_vector :
  {
    . = ALIGN(4);
    KEEP(*(.isr_vector))
    . = ALIGN(4);
  } >FLASH

  .text :
  {
    . = ALIGN(4);
    *(.text)
    *(.text*)
    *(.glue_7)
    *(.glue_7t)
    *(.eh_frame)

    KEEP (*(.init))
    KEEP (*(.fini))

    . = ALIGN(4);
    _etext = .;
  } >FLASH

  .rodata :
  {
    . = ALIGN(4);
    *(.rodata)
    *(.rodata*)
    . = ALIGN(4);
  } >FLASH

  .ARM.extab (READONLY) :
  {
    *(.ARM.extab* .gnu.linkonce.armextab.*)
  } >FLASH

  .ARM (READONLY) :
  {
    __exidx_start = .;
    *(.ARM.exidx*)
    __exidx_end = .;
  } >FLASH

  .preinit_array (READONLY) :
  {
    PROVIDE_HIDDEN (__preinit_array_start = .);
    KEEP (*(.preinit_array*))
    PROVIDE_HIDDEN (__preinit_array_end = .);
  } >FLASH

  .init_array (READONLY) :
  {
    PROVIDE_HIDDEN (__init_array_start = .);
    KEEP (*(SORT(.init_array.*)))
    KEEP (*(.init_array*))
    PROVIDE_HIDDEN (__init_array_end = .);
  } >FLASH

  .fini_array (READONLY) :
  {
    PROVIDE_HIDDEN (__fini_array_start = .);
    KEEP (*(SORT(.fini_array.*)))
    KEEP (*(.fini_array*))
    PROVIDE_HIDDEN (__fini_array_end = .);
  } >FLASH

  /* Load address of .data in flash, used by the startup copy loop. */
  _sidata = LOADADDR(.data);

  .data :
  {
    . = ALIGN(4);
    _sdata = .;
    *(.data)
    *(.data*)
    *(.RamFunc)
    *(.RamFunc*)
    . = ALIGN(4);
    _edata = .;
  } >RAM AT> FLASH

  .bss :
  {
    . = ALIGN(4);
    _sbss = .;
    __bss_start__ = _sbss;
    *(.bss)
    *(.bss*)
    *(COMMON)
    . = ALIGN(4);
    _ebss = .;
    __bss_end__ = _ebss;
  } >RAM

  /* Only checks that there is enough RAM left for the minimum heap and stack.
   * The stack itself starts at _estack and grows down. */
  ._user_heap_stack :
  {
    . = ALIGN(8);
    PROVIDE ( end = . );
    PROVIDE ( _end = . );
    . = . + _Min_Heap_Size;
    . = . + _Min_Stack_Size;
    . = ALIGN(8);
  } >RAM

  /DISCARD/ :
  {
    libc.a ( * )
    libm.a ( * )
    libgcc.a ( * )
  }

  .ARM.attributes 0 : { *(.ARM.attributes) }
}
