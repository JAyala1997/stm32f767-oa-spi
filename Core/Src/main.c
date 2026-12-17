/**
 * @file    main.c
 * @brief   NUCLEO-F767ZI OA-SPI (OPEN Alliance TC6) CLI: system set-up and RTOS start.
 *
 * Boot sequence:
 *   1. I-cache + D-cache on (before HAL_Init, as CubeMX does).
 *   2. HAL_Init: SysTick at 1 kHz on HSI, NVIC group 4, ART + prefetch.
 *   3. The LEDs are set up.
 *   4. 216 MHz clock tree (VOS1 + over-drive, 7 flash wait states).
 *   5. USART3 console and banner.
 *   6. app_init() creates the RTOS objects and tasks, then the FreeRTOS
 *      scheduler starts and never returns.
 *
 * Until the scheduler runs, SysTick drives only HAL_GetTick(); from then on
 * it also drives the FreeRTOS tick (see SysTick_Handler). After the first
 * FreeRTOS call in app_init(), interrupts at or below
 * configMAX_SYSCALL_INTERRUPT_PRIORITY stay masked until the scheduler
 * starts, so nothing in between may wait on the tick.
 *
 * LEDs:
 *   LD1 green      -> heartbeat (1 Hz, "led" task)
 *   LD2 blue       -> application use (board_led_set)
 *   LD3 red        -> fatal error (blinks forever)
 */
#include "main.h"

#include <inttypes.h>
#include <stdio.h>

#include "FreeRTOS.h"
#include "task.h"

#include "app.h"
#include "board.h"
#include "console.h"

static void SystemClock_Config(void);
static void Board_GPIO_Init(void);
static void print_banner(void);

/* ---------------------------------------------------------------- main --- */
int main(void)
{
    /* Caches first. Code runs from flash at 0x0800_0000 over AXIM, so the
     * I-cache is what makes it fast (ART only helps ITCM-bus fetches).
     * The D-cache is write-back for SRAM1/2. SPI DMA goes through 32-byte
     * aligned bounce buffers with explicit clean/invalidate (oa_port.c). */
    SCB_EnableICache();
    SCB_EnableDCache();

    HAL_Init();
#if defined(DEBUG)
    HAL_DBGMCU_EnableDBGSleepMode();   /* keep the debugger attached across sleep */
#endif
    Board_GPIO_Init();                 /* LEDs as early as possible */
    SystemClock_Config();

    if (console_init() != HAL_OK) {
        Error_Handler();
    }
    print_banner();

    app_init();
    vTaskStartScheduler();

    /* Only reached if the idle task could not be created. */
    Fatal_Error("vTaskStartScheduler returned (heap too small?)");
}

/* --------------------------------------------------------- clock tree ---- */
/**
 * SYSCLK 216 MHz from HSE 8 MHz (bypass) via the main PLL:
 *   VCO in = 8 / 4 = 2 MHz, VCO = 2 * 216 = 432 MHz,
 *   SYSCLK = 432 / 2 = 216 MHz, CK48 = 432 / 9 = 48 MHz.
 *   AHB 216 MHz, APB1 54 MHz (/4, max 54), APB2 108 MHz (/2, max 108).
 * 216 MHz needs voltage scale 1 with over-drive (scale 1 alone stops at 180 MHz)
 * and 7 flash wait states (2.7..3.6 V). The order is PWR clock, VOS1, oscillator and
 * PLL, over-drive, then switch SYSCLK with FLASH_LATENCY_7.
 */
static void SystemClock_Config(void)
{
    RCC_OscInitTypeDef osc = {0};
    RCC_ClkInitTypeDef clk = {0};

    __HAL_RCC_PWR_CLK_ENABLE();
    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

    osc.OscillatorType = RCC_OSCILLATORTYPE_HSE;
    osc.HSEState = RCC_HSE_BYPASS;           /* 8 MHz MCO from the ST-LINK */
    osc.PLL.PLLState = RCC_PLL_ON;
    osc.PLL.PLLSource = RCC_PLLSOURCE_HSE;
    osc.PLL.PLLM = BOARD_PLL_M;
    osc.PLL.PLLN = BOARD_PLL_N;
    osc.PLL.PLLP = BOARD_PLL_P;
    osc.PLL.PLLQ = BOARD_PLL_Q;
    osc.PLL.PLLR = BOARD_PLL_R;              /* must be 2..7 on F767 (asserted) */
    if (HAL_RCC_OscConfig(&osc) != HAL_OK) {
        Error_Handler();
    }

    if (HAL_PWREx_EnableOverDrive() != HAL_OK) {
        Error_Handler();
    }

    clk.ClockType = RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK |
                    RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;
    clk.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
    clk.AHBCLKDivider = RCC_SYSCLK_DIV1;
    clk.APB1CLKDivider = RCC_HCLK_DIV4;
    clk.APB2CLKDivider = RCC_HCLK_DIV2;
    if (HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_7) != HAL_OK) {
        Error_Handler();
    }
}

/* ---------------------------------------------------------------- GPIO --- */
static void Board_GPIO_Init(void)
{
    GPIO_InitTypeDef gpio = {0};

    BOARD_LED_GPIO_CLK_ENABLE();
    HAL_GPIO_WritePin(BOARD_LED_PORT,
                      BOARD_LED_GREEN_PIN | BOARD_LED_BLUE_PIN | BOARD_LED_RED_PIN,
                      GPIO_PIN_RESET);
    gpio.Pin = BOARD_LED_GREEN_PIN | BOARD_LED_BLUE_PIN | BOARD_LED_RED_PIN;
    gpio.Mode = GPIO_MODE_OUTPUT_PP;
    gpio.Pull = GPIO_NOPULL;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(BOARD_LED_PORT, &gpio);
}

/* ------------------------------------------------------------- banner ---- */
static void print_banner(void)
{
    printf("\n=== stm32f767zi_oa_spi: NUCLEO-F767ZI OA-SPI (OPEN Alliance TC6) CLI ===\n");
    printf("SYSCLK %" PRIu32 " Hz, HCLK %" PRIu32 ", PCLK1 %" PRIu32 ", PCLK2 %" PRIu32 "\n",
           HAL_RCC_GetSysClockFreq(), HAL_RCC_GetHCLKFreq(),
           HAL_RCC_GetPCLK1Freq(), HAL_RCC_GetPCLK2Freq());
}

/* ------------------------------------------------------- error paths ----- */
/* Polled transmit straight on the USART registers: works with interrupts
 * disabled and from any exception, and never waits forever. */
static void raw_puts(const char *s)
{
    if (!console_ready()) {
        return;
    }
    USART_TypeDef *u = BOARD_UART_INSTANCE;
    for (; *s != '\0'; s++) {
        for (uint32_t spin = 0U; spin < 100000U && (u->ISR & USART_ISR_TXE) == 0U; spin++) {
        }
        u->TDR = (uint8_t)*s;
    }
    for (uint32_t spin = 0U; spin < 100000U && (u->ISR & USART_ISR_TC) == 0U; spin++) {
    }
}

static void busy_wait_ms(uint32_t ms)
{
    /* SysTick may be dead (IRQs off), so count cycles. Roughly 4 cycles/iter. */
    const uint32_t loops = (SystemCoreClock / 4000U) * ms;
    for (volatile uint32_t i = 0U; i < loops; i++) {
    }
}

void Fatal_Error(const char *why)
{
    __disable_irq();
    raw_puts("\r\nFATAL: ");
    raw_puts(why);
    raw_puts("\r\n");
    Error_Handler();
}

void Error_Handler(void)
{
    __disable_irq();
    /* Make sure the LED port is clocked even if we died before Board_GPIO_Init. */
    __HAL_RCC_GPIOB_CLK_ENABLE();
    const uint32_t pos = (uint32_t)__builtin_ctz(BOARD_LED_RED_PIN);
    BOARD_LED_PORT->MODER = (BOARD_LED_PORT->MODER & ~(3UL << (pos * 2U))) | (1UL << (pos * 2U));
    for (;;) {
        BOARD_LED_PORT->ODR ^= BOARD_LED_RED_PIN;
        busy_wait_ms(100U);
    }
}

#ifdef USE_FULL_ASSERT
void assert_failed(uint8_t *file, uint32_t line)
{
    char num[12];
    uint32_t n = line;
    int i = (int)sizeof(num) - 1;
    num[i] = '\0';
    do {
        num[--i] = (char)('0' + (n % 10U));
        n /= 10U;
    } while (n != 0U && i > 0);

    __disable_irq();
    raw_puts("\r\nassert_failed: ");
    raw_puts((const char *)file);
    raw_puts(":");
    raw_puts(&num[i]);
    Fatal_Error("HAL parameter assert");
}
#endif
