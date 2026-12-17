# Building stm32f767zi_oa_spi

The build uses CMake and **Ninja**. On WSL it is driven by the presets in
[CMakePresets.json](../CMakePresets.json). On Windows with CMake 3.19 you configure without presets,
see [Building on Windows](#building-on-windows).

```bash
cmake --preset Debug          # configure -> build/Debug
cmake --build --preset Debug  # compile   -> build/Debug/stm32f767zi_oa_spi.elf (+ .hex, .bin, .map)
```

Swap `Debug` for `Release` to get the optimised build (`-Os -g0 -DNDEBUG`). The flags are in
[cmake/gcc-arm-none-eabi.cmake](../cmake/gcc-arm-none-eabi.cmake): Cortex-M7, `-mfpu=fpv5-d16
-mfloat-abi=hard`, newlib-nano, `--gc-sections`, a map file and `--print-memory-usage`.

The post-build step writes `stm32f767zi_oa_spi.hex` and `stm32f767zi_oa_spi.bin` next to the ELF and
prints the section sizes.

| Build | Defines | Flags | Size |
| --- | --- | --- | --- |
| Debug | `DEBUG`, `USE_FULL_ASSERT` | `-O0 -g3` | about 63 KB flash, about 116 KB static RAM |
| Release | `NDEBUG` | `-Os -g0` | about 39 KB flash, about 116 KB static RAM |

Debug has the HAL parameter asserts on. `assert_failed()` prints file:line on USART3 and blinks LD3.
Static RAM is mostly the 96 KB FreeRTOS heap (`configTOTAL_HEAP_SIZE`), which holds the task
stacks, the RX print queue and the `oa_tc6` descriptor (about 46 KB, allocated by `init`). The
linker's 0x800 main-stack reservation is not counted in the `.bss` figure. See
[design.md](design.md#memory).

The toolchain flags are applied when a build directory is first configured. After changing
`cmake/gcc-arm-none-eabi.cmake` (or if configure stops with "lacks -mcpu=cortex-m7"), reconfigure
from scratch: `cmake --preset Debug --fresh` (CMake 3.24 or later), or delete the build directory.

## Which CMake and toolchain

| Item | Needed |
| --- | --- |
| CMake | 3.19 or later for `CMakeLists.txt`. 3.21 or later for `CMakePresets.json` (schema v3) |
| Ninja | any recent version |
| Compiler | `arm-none-eabi-gcc`, Arm GNU Toolchain 14.2.rel1 or compatible |
| binutils | 2.38 or later (Arm GNU Toolchain 11.2 or later). The linker script uses the `(READONLY)` output-section keyword, which older `ld` versions reject with a syntax error |
| bash + git | only for `scripts/fetch_*.sh` |

## Building on WSL

Install `cmake`, `ninja-build` and `gcc-arm-none-eabi` (or the Arm GNU Toolchain) in WSL, then run the
two commands at the top of this page from the project root.

From a Windows terminal you can drive it in one line:

```bash
wsl -e bash -c 'cd /mnt/c/Users/jonat/Documents/ST/stm32f767zi_oa_spi && cmake --preset Debug && cmake --build --preset Debug'
```

## Building on Windows

WSL is currently unavailable on this PC (virtualization is disabled), so the build runs natively.
The Windows CMake here is **3.19**. This `CMakeLists.txt` needs 3.19, but `CMakePresets.json`
version 3 needs CMake 3.21, so on 3.19 you **configure without presets**.

1. Install the **Arm GNU Toolchain 14.2.rel1** for Windows:
   `arm-gnu-toolchain-14.2.rel1-mingw-w64-x86_64-arm-none-eabi.zip` from
   [developer.arm.com](https://developer.arm.com/downloads/-/arm-gnu-toolchain-downloads).
   Unzip it anywhere without spaces in the path, and put its `bin` folder on `PATH`. It ships
   binutils well above 2.38.
2. Install Ninja and put `ninja.exe` on `PATH`.
3. Check the tools in a new terminal:

   ```powershell
   arm-none-eabi-gcc --version
   cmake --version
   ninja --version
   ```

4. Configure and build from the project root:

   ```powershell
   cmake -S . -B build/Debug -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/gcc-arm-none-eabi.cmake -DCMAKE_BUILD_TYPE=Debug
   cmake --build build/Debug
   ```

   For Release use `build/Release` and `-DCMAKE_BUILD_TYPE=Release`.

Output: `build/Debug/stm32f767zi_oa_spi.elf`, `.hex`, `.bin`, `.map`. The `build/Debug` folder
used here is the same one the preset would use, so WSL and Windows builds must not share it: use
separate folders or delete it when you switch (the cache stores absolute paths).

The `scripts/*.sh` fetch scripts need `bash` and `git`. Git for Windows provides both (use Git Bash).

## Build options

These are cache variables. Pass them with `-D` at configure time. `cmake -LH build/Debug` lists them.

| Option | Values (default first) | Effect |
| --- | --- | --- |
| `OA_PROTECTED_SPI` | `OFF`, ON | Start-up OA-SPI control-data protection: the mode `init` runs in when you give neither `prot` nor `noprot`, and the reset default it tries first (it falls back to the other). See [usage.md](usage.md#protected-mode) |
| `OA_SPI_HZ` | `13500000`, any decimal number of Hz | Highest SPI1 clock at start-up. The hardware divider gives the fastest of 54, 27, 13.5, 6.75, 3.375 ... MHz that does not exceed it. Plain decimal only, checked at configure time |
| `OA_SPI_DMA` | `ON`, OFF | Whether SPI data transfers (64 bytes or more) start out using DMA. See [usage.md](usage.md#dma) |

All three only set the start-up defaults. `init prot|noprot`, `init hz=N` and `dma on|off`
override them at run time.

Fixed in `CMakeLists.txt` (change the file to change them):

| Define | Value | Meaning |
| --- | --- | --- |
| `CONFIG_OA_TX_FRAME_BUFF_NUM` | 4 | TX frame buffers in the `oa_tc6` descriptor (driver default 2) |
| `CONFIG_OA_RX_FRAME_BUFF_NUM` | 25 | RX frame buffers (driver default 5): one transfer can complete 24 frames |
| `CONFIG_OA_THREAD_RX_LIMIT` | 0 | One SPI transfer per `oa_tc6_thread()` call (driver default 5) |
| `CONFIG_OA_CHUNK_BUFFER_SIZE` | 1536 | Bytes per frame buffer (driver default 1514): room for the FCS and a VLAN tag |

These four are set on the `noos` library as PUBLIC definitions, so the library and the application see
the same value. They size a struct in `oa_tc6.h`, and a mismatch would corrupt memory.
See [design.md](design.md#memory) for why.

Example:

```powershell
cmake -S . -B build/prot6 -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/gcc-arm-none-eabi.cmake `
      -DCMAKE_BUILD_TYPE=Debug -DOA_PROTECTED_SPI=ON -DOA_SPI_HZ=6000000
cmake --build build/prot6
```

(On bash, use `\` for the line break.) Configure prints
`OA-SPI: SPI clock <Hz> Hz, protected mode <ON|OFF>, DMA <ON|OFF>`. The values stay in the build directory's
`CMakeCache.txt`. To go back to the defaults, configure a fresh directory.

## Vendored dependencies

Nothing outside the project folder is needed to build. The three scripts re-create the vendored
trees if they are missing or damaged. All three need `bash`, `git` and network access, and each deletes
and re-create their target directory.

| Script | Creates | Source | Version |
| --- | --- | --- | --- |
| `scripts/fetch_drivers.sh` | `Drivers/` (ST HAL, CMSIS device, CMSIS core headers) | github.com/STMicroelectronics | HAL `v1.3.4`, CMSIS device F7 `v1.2.11`, CMSIS core `v5.9.0_20250520` (also in `Drivers/VERSIONS.txt`) |
| `scripts/fetch_noos.sh` | `Middlewares/Third_Party/no-OS/` | github.com/analogdevicesinc/no-OS | commit `ad9d5b3e40c243f95ffee25f68d94052a331e08c` (also in `Middlewares/Third_Party/no-OS/VERSION.txt`) |
| `scripts/fetch_freertos.sh` | `Middlewares/Third_Party/FreeRTOS/` | github.com/FreeRTOS/FreeRTOS-Kernel | `V11.1.0`, commit `dbf70559b27d39c1fdb68dfb9a32140b6a6777a0` (also in `Middlewares/Third_Party/FreeRTOS/VERSION.txt`) |

`fetch_noos.sh` checks that the checkout is exactly the pinned commit, copies 12 files in no-OS's own
layout plus `LICENSE_BSD`, and writes `VERSION.txt`. **Do not edit those files.** Run the script
again instead. `CMakeLists.txt` stops with a hint if `oa_tc6.c` is missing.

`fetch_freertos.sh` does the same for the kernel: the six kernel sources, `include/`, the
`portable/GCC/ARM_CM7/r0p1` port, `portable/MemMang/heap_4.c` and `LICENSE.md`. The kernel
configuration is project code: `App/Inc/FreeRTOSConfig.h`.

### What gets compiled

* Library `stm32f7_hal`: only the HAL modules enabled in `Core/Inc/stm32f7xx_hal_conf.h`: hal,
  cortex, rcc(+ex), flash(+ex), pwr(+ex), gpio, dma(+ex), spi(+ex) and uart(+ex).
* Library `noos`: `oa_tc6.c`, `no_os_spi.c`, `no_os_util.c`, `no_os_alloc.c`, `no_os_mutex.c`.
  The weak allocation and mutex functions in the last two are replaced by `App/Src/rtos_glue.c`.
* Library `freertos`: `tasks.c`, `queue.c`, `list.c`, `timers.c`, `event_groups.c`,
  `stream_buffer.c`, the `ARM_CM7/r0p1` `port.c` and `heap_4.c`. Its headers are SYSTEM includes.
* Executable: `Core/Src/*.c`, `App/Src/*.c`, and `startup_stm32f767xx.s` (used in place from the
  CMSIS templates).

## Warnings policy

Project code (`Core/` and `App/`) compiles with
`-Wall -Wextra -Wshadow -Wdouble-promotion -Wformat=2 -Wundef` and must stay warning-free.

* The vendored HAL (`Drivers/`) is built as a separate static library, `stm32f7_hal`, with only the
  toolchain's `-Wall`.
* no-OS is built the same way (library `noos`, toolchain `-Wall` only), and its include
  directories are SYSTEM includes, so its headers add no warnings to project code.
* Do not "fix" vendored code. Pin a newer commit in the fetch script instead.
