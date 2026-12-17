cmake_minimum_required(VERSION 3.19)

#
# stm32f767zi_oa_spi: NUCLEO-F767ZI UART CLI -> OPEN Alliance TC6 (OA-SPI) 10BASE-T1x MAC-PHY on SPI1.
# Configure and build:  cmake --preset Debug && cmake --build --preset Debug
#

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Debug")
endif()

set(CMAKE_PROJECT_NAME stm32f767zi_oa_spi)
set(CMAKE_EXPORT_COMPILE_COMMANDS TRUE)

project(${CMAKE_PROJECT_NAME} C ASM)
message("Build type: " ${CMAKE_BUILD_TYPE})

# ----------------------------------------------------------------------------
# Options (also shown by `cmake -LH build/Debug`)
# ----------------------------------------------------------------------------
option(OA_PROTECTED_SPI "Start with OA-SPI control-data protection (the CTRL header/data complement) enabled" OFF)
set(OA_SPI_HZ "13500000" CACHE STRING "SPI1 clock to the MAC-PHY in Hz at start-up")
option(OA_SPI_DMA "Start with DMA for OA-SPI data transfers (the 'dma' command switches it at run time)" ON)

# The toolchain file sets the CPU flags only when the cache is first created
# (CMAKE_C_FLAGS_INIT). A build directory configured with an older toolchain
# file would silently build without them.
if(NOT CMAKE_C_FLAGS MATCHES "-mcpu=cortex-m7")
    message(FATAL_ERROR "CMAKE_C_FLAGS in this build directory lacks -mcpu=cortex-m7 (stale cache from an "
                        "older toolchain file?). Reconfigure from scratch: cmake --preset <name> --fresh")
endif()

if(NOT OA_SPI_HZ MATCHES "^[0-9]+$")
    message(FATAL_ERROR "OA_SPI_HZ must be a plain decimal number of Hz, e.g. 12000000 (got '${OA_SPI_HZ}')")
endif()
message(STATUS "OA-SPI: SPI clock ${OA_SPI_HZ} Hz, protected mode ${OA_PROTECTED_SPI}, DMA ${OA_SPI_DMA}")

# ----------------------------------------------------------------------------
# Sources
# ----------------------------------------------------------------------------
set(HAL_DIR   ${CMAKE_SOURCE_DIR}/Drivers/STM32F7xx_HAL_Driver)
set(CMSIS_DIR ${CMAKE_SOURCE_DIR}/Drivers/CMSIS)

set(COMMON_DEFINES
    USE_HAL_DRIVER
    STM32F767xx
    $<$<CONFIG:Debug>:DEBUG>
    $<$<CONFIG:Debug>:USE_FULL_ASSERT>
)
set(COMMON_INCLUDES
    ${CMAKE_SOURCE_DIR}/Core/Inc
    ${CMAKE_SOURCE_DIR}/App/Inc
    ${HAL_DIR}/Inc
    ${CMSIS_DIR}/Device/ST/STM32F7xx/Include
    ${CMSIS_DIR}/Include
)

# Only the HAL modules enabled in Core/Inc/stm32f7xx_hal_conf.h.
add_library(stm32f7_hal STATIC
    ${HAL_DIR}/Src/stm32f7xx_hal.c
    ${HAL_DIR}/Src/stm32f7xx_hal_cortex.c
    ${HAL_DIR}/Src/stm32f7xx_hal_rcc.c
    ${HAL_DIR}/Src/stm32f7xx_hal_rcc_ex.c
    ${HAL_DIR}/Src/stm32f7xx_hal_flash.c
    ${HAL_DIR}/Src/stm32f7xx_hal_flash_ex.c
    ${HAL_DIR}/Src/stm32f7xx_hal_pwr.c
    ${HAL_DIR}/Src/stm32f7xx_hal_pwr_ex.c
    ${HAL_DIR}/Src/stm32f7xx_hal_gpio.c
    ${HAL_DIR}/Src/stm32f7xx_hal_dma.c
    ${HAL_DIR}/Src/stm32f7xx_hal_dma_ex.c
    ${HAL_DIR}/Src/stm32f7xx_hal_spi.c
    ${HAL_DIR}/Src/stm32f7xx_hal_spi_ex.c
    ${HAL_DIR}/Src/stm32f7xx_hal_uart.c
    ${HAL_DIR}/Src/stm32f7xx_hal_uart_ex.c
)
target_compile_definitions(stm32f7_hal PUBLIC ${COMMON_DEFINES})
target_include_directories(stm32f7_hal PUBLIC ${COMMON_INCLUDES})
# Vendor code: keep the toolchain's default -Wall only.

# ----------------------------------------------------------------------------
# no-OS (OA TC6 driver) as its own static library, like the HAL: vendored by
# scripts/fetch_noos.sh, vendor code, toolchain -Wall only, and its headers are
# SYSTEM includes so they add no warnings to project code.
# ----------------------------------------------------------------------------
set(NOOS_DIR ${CMAKE_SOURCE_DIR}/Middlewares/Third_Party/no-OS)
if(NOT EXISTS ${NOOS_DIR}/drivers/net/oa_tc6/oa_tc6.c)
    message(FATAL_ERROR "no-OS not found in ${NOOS_DIR}. Run scripts/fetch_noos.sh")
endif()
add_library(noos STATIC
    ${NOOS_DIR}/drivers/net/oa_tc6/oa_tc6.c
    ${NOOS_DIR}/drivers/api/no_os_spi.c
    ${NOOS_DIR}/util/no_os_util.c
    ${NOOS_DIR}/util/no_os_alloc.c
    ${NOOS_DIR}/util/no_os_mutex.c
)
target_include_directories(noos SYSTEM PUBLIC
    ${NOOS_DIR}/include
    ${NOOS_DIR}/drivers/net/oa_tc6
)
# These size a struct in oa_tc6.h: the library and the application must see the same values.
#  - RX_LIMIT 0: one SPI transfer per oa_tc6_thread() call. The application
#    drains the RX buffers after every call, and the OA task loops instead.
#  - RX_FRAME_BUFF_NUM 25: one transfer (24 chunks) can complete up to 24
#    one-chunk frames, plus one frame in progress. With fewer buffers the
#    driver drops the rest of the transfer (-ENOBUFS).
#  - CHUNK_BUFFER_SIZE 1536 (24 x 64): RX frames can carry the 4-byte FCS,
#    and the driver copies RX data without a bounds check.
set(OA_FRAME_BUFF_DEFINES
    CONFIG_OA_TX_FRAME_BUFF_NUM=4
    CONFIG_OA_RX_FRAME_BUFF_NUM=25
    CONFIG_OA_THREAD_RX_LIMIT=0
    CONFIG_OA_CHUNK_BUFFER_SIZE=1536
)
target_compile_definitions(noos PUBLIC ${OA_FRAME_BUFF_DEFINES})

# ----------------------------------------------------------------------------
# FreeRTOS kernel (vendored by scripts/fetch_freertos.sh): Cortex-M7 r0p1 port,
# heap_4. Vendor code, toolchain -Wall only. FreeRTOSConfig.h is in App/Inc.
# ----------------------------------------------------------------------------
set(RTOS_DIR ${CMAKE_SOURCE_DIR}/Middlewares/Third_Party/FreeRTOS)
if(NOT EXISTS ${RTOS_DIR}/tasks.c)
    message(FATAL_ERROR "FreeRTOS not found in ${RTOS_DIR}. Run scripts/fetch_freertos.sh")
endif()
add_library(freertos STATIC
    ${RTOS_DIR}/tasks.c
    ${RTOS_DIR}/queue.c
    ${RTOS_DIR}/list.c
    ${RTOS_DIR}/timers.c
    ${RTOS_DIR}/event_groups.c
    ${RTOS_DIR}/stream_buffer.c
    ${RTOS_DIR}/portable/GCC/ARM_CM7/r0p1/port.c
    ${RTOS_DIR}/portable/MemMang/heap_4.c
)
target_include_directories(freertos SYSTEM PUBLIC
    ${RTOS_DIR}/include
    ${RTOS_DIR}/portable/GCC/ARM_CM7/r0p1
)
target_include_directories(freertos PRIVATE ${CMAKE_SOURCE_DIR}/App/Inc)

add_executable(${CMAKE_PROJECT_NAME})

target_sources(${CMAKE_PROJECT_NAME} PRIVATE
    # Startup referenced in place from the CMSIS device templates.
    ${CMSIS_DIR}/Device/ST/STM32F7xx/Source/Templates/gcc/startup_stm32f767xx.s
    Core/Src/main.c
    Core/Src/stm32f7xx_it.c
    Core/Src/stm32f7xx_hal_msp.c
    Core/Src/system_stm32f7xx.c
    Core/Src/syscalls.c
    Core/Src/sysmem.c
    App/Src/console.c
    App/Src/cli.c
    App/Src/oa_port.c
    App/Src/eth.c
    App/Src/app.c
    App/Src/rtos_glue.c
)

target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
    OA_PROTECTED_SPI_DEFAULT=$<BOOL:${OA_PROTECTED_SPI}>
    OA_SPI_HZ_DEFAULT=${OA_SPI_HZ}U
    OA_SPI_DMA_DEFAULT=$<BOOL:${OA_SPI_DMA}>
)

# Project code (Core/ and App/) must build warning-free with these.
set(PROJECT_WARNINGS -Wall -Wextra -Wshadow -Wdouble-promotion -Wformat=2 -Wundef)
set(PROJECT_SOURCES
    Core/Src/main.c Core/Src/stm32f7xx_it.c Core/Src/stm32f7xx_hal_msp.c
    Core/Src/system_stm32f7xx.c Core/Src/syscalls.c Core/Src/sysmem.c
    App/Src/console.c App/Src/cli.c App/Src/oa_port.c App/Src/eth.c App/Src/app.c
    App/Src/rtos_glue.c
)
set_source_files_properties(${PROJECT_SOURCES} PROPERTIES COMPILE_OPTIONS "${PROJECT_WARNINGS}")

# Remove wrong libob.a library dependency when using cpp files
list(REMOVE_ITEM CMAKE_C_IMPLICIT_LINK_LIBRARIES ob)

target_link_libraries(${CMAKE_PROJECT_NAME} stm32f7_hal noos freertos m ${TOOLCHAIN_LINK_LIBRARIES})

# ----------------------------------------------------------------------------
# Post-build: .hex, .bin and a size report
# ----------------------------------------------------------------------------
add_custom_command(TARGET ${CMAKE_PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_OBJCOPY} -O ihex $<TARGET_FILE:${CMAKE_PROJECT_NAME}> ${CMAKE_PROJECT_NAME}.hex
    COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:${CMAKE_PROJECT_NAME}> ${CMAKE_PROJECT_NAME}.bin
    COMMAND ${CMAKE_SIZE} --format=berkeley $<TARGET_FILE:${CMAKE_PROJECT_NAME}>
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    BYPRODUCTS ${CMAKE_PROJECT_NAME}.hex ${CMAKE_PROJECT_NAME}.bin
    COMMENT "Generating ${CMAKE_PROJECT_NAME}.hex / .bin"
)
