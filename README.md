# stm32f767zi_oa_spi

NUCLEO-F767ZI firmware that sends and receives raw Ethernet frames through an
[OPEN Alliance TC6](https://opensig.org/) ("OA-SPI") 10BASE-T1x MAC-PHY on SPI1. You control it
from a UART command line on the ST-LINK virtual COM port (USART3, 115200 8N1).

The OA-SPI protocol is handled by the `oa_tc6` driver from Analog Devices
[no-OS](https://github.com/analogdevicesinc/no-OS) (BSD-3-Clause, vendored and pinned). This
project adds the SPI glue, the command line and the frame helpers.

It runs on FreeRTOS (V11.1.0, vendored and pinned): one task services the MAC-PHY on IRQn, one
runs the command line, and the SPI data chunks move by DMA.

The firmware only uses OPEN Alliance standard registers (MMS 0). It works with any TC6 MAC-PHY.
The planned part is the ADI ADA2457. Vendor set-up (PLCA, PHY tuning, MAC filters) is done with
the `wr` command, or by adding code to `cmd_init()` in `App/Src/app.c`.

Status: builds clean in Debug and Release. **Not yet tested on hardware.**

## Hardware

* NUCLEO-F767ZI, USB cable on the ST-LINK port (CN1).
* An OA-SPI MAC-PHY board with a 3.3 V SPI interface (SCLK, SDI, SDO, CSn, IRQn, optional RESETn).
* Six wires plus ground. A 10BASE-T1x link partner or a loopback set-up for the PHY side.

## Wiring

Pins are defined in [App/Inc/board.h](App/Inc/board.h). Connector positions are for the
NUCLEO-144 Zio header CN7. Check them against your board revision.

| Signal | MCU pin | AF | Nucleo pin | MAC-PHY pin |
| --- | --- | --- | --- | --- |
| SPI1_SCK | PA5 | AF5 | CN7-10 (D13) | SCLK |
| SPI1_MISO | PA6 | AF5 | CN7-12 (D12) | SDO / MISO |
| SPI1_MOSI | PB5 | AF5 | CN7-13 (D22) | SDI / MOSI |
| OA_CSn | PD14 | GPIO | CN7-16 (D10) | CSn (software chip select) |
| OA_IRQn | PD15 | EXTI | CN7-18 (D9) | IRQn (open drain, active low) |
| OA_RESETn | PF12 | GPIO | CN7-20 (D8) | RESETn (optional) |
| GND | | | CN7-8 | GND |

Notes:

* **MOSI is on PB5 (D22), not PA7 (D11).** On the NUCLEO-144, PA7 is also the RMII CRS_DV line of
  the on-board Ethernet PHY, which drives it. PA7 cannot be used as an SPI output.
* IRQn has an internal pull-up on the MCU (the MAC-PHY output is open drain).
* MISO has an internal pull-up, so an unconnected MAC-PHY reads as 0xFF instead of noise.
* RESETn is optional. The `hwreset` command pulses it. A floating pin is harmless.
* Use short wires. The default SPI clock is 13.5 MHz.

Other pins in use:

| Function | Pin |
| --- | --- |
| USART3 TX / RX (ST-LINK VCP) | PD8 / PD9, AF7 |
| LD1 green: heartbeat (toggles every 500 ms) | PB0 |
| LD2 blue: toggles on every frame sent or received | PB7 |
| LD3 red: error event or failure; blinks fast on a fatal error | PB14 |

## Quick start

Build (details in [docs/building.md](docs/building.md)):

```bash
cmake --preset Debug
cmake --build --preset Debug      # -> build/Debug/stm32f767zi_oa_spi.elf (+ .hex, .bin)
```

On Windows without WSL, see the Windows section in [docs/building.md](docs/building.md).

Flash (details in [docs/flashing.md](docs/flashing.md)):

```bash
pyocd flash build/Debug/stm32f767zi_oa_spi.elf
```

Or drag `build/Debug/stm32f767zi_oa_spi.bin` onto the NUCLEO USB drive.

Open the ST-LINK virtual COM port at 115200 8N1 and press the reset button. You should see:

```
=== stm32f767zi_oa_spi: NUCLEO-F767ZI OA-SPI (OPEN Alliance TC6) CLI ===
SYSCLK 216000000 Hz, HCLK 216000000, PCLK1 54000000, PCLK2 108000000
FreeRTOS V11.1.0: tasks oa/cli/led, heap 98304 bytes
SPI1 PA5/PA6/PB5, CSn PD14, IRQn PD15, RESETn PF12. Default SPI 13500000 Hz, unprotected control, DMA on.
Type 'help'. Start with 'init'.
oa>
```

Then:

```
oa> init
oa> send bc 88b5 "hello" n=10 gap=100
oa> rx hex
oa> stats
```

`init` resets the MAC-PHY, prints IDVER, PHYID and STDCAP, sets 64-byte chunks and turns SYNC on.
`send` queues ten broadcast frames with EtherType 0x88B5 (IEEE local experimental). `rx hex` makes
received frames print with a hex dump. `stats` shows the counters. The full bring-up procedure is in
[docs/usage.md](docs/usage.md#bring-up-procedure).

## Commands

| Command | Purpose |
| --- | --- |
| `init [prot\|noprot] [hz=N] [nosync] [regpoll\|footerpoll]` | Start SPI, soft-reset the MAC-PHY, configure it |
| `deinit`, `hwreset [ms]` | Release the driver; pulse RESETn |
| `sync on\|off`, `prot on\|off` | Set CONFIG0.SYNC; switch protected control mode |
| `regs`, `rd`, `wr`, `phy` | Read and write registers |
| `mac [addr]` | Show or set the source MAC used by `send` |
| `send <dst\|bc> <type> [payload] [n= gap= len= seq]` | Send frames with a built header |
| `raw <hex bytes> [n= gap=]` | Send bytes as they are |
| `rx [off\|on\|hex\|full]` | Choose how received frames are printed |
| `poll`, `svc` | Automatic or manual servicing |
| `dma [on\|off]` | SPI DMA for the data chunks |
| `stats [clear]`, `status`, `tasks` | Counters, state, task stacks and heap |

Syntax, defaults and examples for every command are in [docs/usage.md](docs/usage.md).

## Project layout

```
stm32f767zi_oa_spi/
|-- App/
|   |-- Inc/    app.h board.h cli.h console.h eth.h oa_port.h rtos_glue.h FreeRTOSConfig.h
|   `-- Src/
|       |-- app.c       tasks, commands, init sequence, locking
|       |-- cli.c       line editor, tokenizer, dispatcher
|       |-- console.c   USART3 retarget (printf) and RX ring buffer
|       |-- eth.c       MAC/hex parsing, frame summary and hex dump
|       |-- oa_port.c   no-OS SPI platform ops: SPI1 polled or DMA, GPIO, IRQn
|       `-- rtos_glue.c no-OS malloc, mutex and mdelay on FreeRTOS; kernel hooks
|-- Core/               startup, main(), clocks, interrupt handlers, HAL config
|-- Drivers/            ST HAL and CMSIS (fetched by scripts/fetch_drivers.sh)
|-- Middlewares/Third_Party/no-OS/     oa_tc6 driver, 5 sources + 7 headers (scripts/fetch_noos.sh)
|-- Middlewares/Third_Party/FreeRTOS/  kernel V11.1.0, ARM_CM7 r0p1 port, heap_4 (scripts/fetch_freertos.sh)
|-- cmake/              arm-none-eabi toolchain file
|-- scripts/            fetch_drivers.sh, fetch_noos.sh, fetch_freertos.sh
|-- docs/               usage.md design.md building.md flashing.md
|-- CMakeLists.txt  CMakePresets.json  STM32F767ZITx_FLASH.ld  pyocd.yaml
```

## Limitations

* **Not tested on hardware yet.** Expect to find bugs during first bring-up.
* One MAC-PHY, one SPI port.
* No IP stack. Frames are raw Ethernet. There is no lwIP.
* Only standard MMS 0 registers are set up. Part-specific configuration is manual.
* The `oa_tc6` driver returns completed frames in buffer-index order, so with several frames
  buffered the print order can differ from the arrival order.
* The driver supports 64-byte chunks only.

See [docs/design.md](docs/design.md#known-limitations) for the full list.

## Documentation

| File | Contents |
| --- | --- |
| [docs/usage.md](docs/usage.md) | CLI manual, bring-up, frame rules, troubleshooting |
| [docs/design.md](docs/design.md) | Architecture, tasks and locking, OA-TC6 protocol use, SPI and DMA glue, memory, extension points |
| [docs/building.md](docs/building.md) | Build on WSL and on Windows, options, vendored code |
| [docs/flashing.md](docs/flashing.md) | pyOCD, drag and drop, STM32CubeProgrammer, serial terminal |

## Licences

* The code in `App/` and `Core/` is the project's own.
* `Middlewares/Third_Party/no-OS/`: Analog Devices no-OS, BSD-3-Clause
  (`Middlewares/Third_Party/no-OS/LICENSE_BSD`). Pinned to commit
  `ad9d5b3e40c243f95ffee25f68d94052a331e08c`.
* `Middlewares/Third_Party/FreeRTOS/`: FreeRTOS kernel V11.1.0, MIT
  (`Middlewares/Third_Party/FreeRTOS/LICENSE.md`). Pinned to commit
  `dbf70559b27d39c1fdb68dfb9a32140b6a6777a0`.
* `Drivers/STM32F7xx_HAL_Driver/`, `Drivers/CMSIS/Device/`: STMicroelectronics, see the
  `LICENSE.md` files there. `Drivers/CMSIS/Include/`: Arm CMSIS core, see `Drivers/CMSIS/LICENSE.txt`.
