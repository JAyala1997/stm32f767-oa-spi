/**
 * @file    oa_port.h
 * @brief   NUCLEO-F767ZI port of the no-OS platform layer used by oa_tc6:
 *          SPI1 platform ops (software CS on PD14, polled or DMA2 transfers),
 *          no_os_udelay, and the MAC-PHY IRQn / RESETn pins.
 *
 * Thread safety: the SPI ops are called by oa_tc6 with its own locks held,
 * and the application serialises every oa_tc6 call, so only one transfer is
 * ever in progress.
 */
#ifndef OA_PORT_H
#define OA_PORT_H

#include <stdint.h>

#include "no_os_spi.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Transfers of at least this many bytes use DMA (the data chunks); shorter
 *  ones (control transactions, 12..16 bytes) are polled. */
#define OA_PORT_DMA_MIN_BYTES 64U

/** no-OS SPI platform ops for SPI1 (init/remove/transfer/write_and_read). */
extern const struct no_os_spi_platform_ops oa_port_spi_ops;

/** Configure the SPI1, CS, IRQn and RESETn pins, the DMA streams and the DWT
 *  cycle counter. Call once, before the scheduler starts. */
void oa_port_init(void);

/** SCK frequency the SPI1 prescaler gives for a requested maximum (never above it). */
uint32_t oa_port_spi_actual_hz(uint32_t max_hz);

/** Use DMA for long transfers (1) or poll everything (0). Takes effect at the next transfer. */
void oa_port_set_dma(int enable);
int oa_port_dma_enabled(void);

/** Called from the IRQn EXTI interrupt on every falling edge (ISR context). */
typedef void (*oa_port_irq_cb_t)(void);
void oa_port_set_irq_callback(oa_port_irq_cb_t cb);

/** 1 while the MAC-PHY holds IRQn low. */
int oa_port_irq_asserted(void);

/** Falling edges seen on IRQn since boot (counted in the EXTI ISR). */
uint32_t oa_port_irq_edges(void);

/** Drive RESETn low for low_ms, release it, then wait settle_ms. */
void oa_port_hw_reset(uint32_t low_ms, uint32_t settle_ms);

typedef struct {
    uint32_t polled;        /* transfers done by the CPU */
    uint32_t dma;           /* transfers done by DMA */
    uint32_t errors;        /* timeouts / overruns / DMA errors (SPI1 was reset) */
} oa_port_stats_t;

void oa_port_get_stats(oa_port_stats_t *st);

/** DMA2 Stream 0 (SPI1 RX) interrupt body, called from DMA2_Stream0_IRQHandler. */
void oa_port_dma_rx_irq_handler(void);

#ifdef __cplusplus
}
#endif

#endif /* OA_PORT_H */
