/**
 * @file    app.h
 * @brief   OA-SPI CLI application on FreeRTOS: owns the oa_tc6 instance,
 *          services the MAC-PHY from the "oa" task and runs the console
 *          commands in the "cli" task.
 */
#ifndef APP_H
#define APP_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Configure the OA-SPI pins and DMA, and create the RTOS objects and the
 * oa/cli/led tasks. Call once before vTaskStartScheduler(). The MAC-PHY is
 * brought up later by the 'init' command.
 */
void app_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_H */
