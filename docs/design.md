# Design

How the firmware is built and why. For commands see [usage.md](usage.md).

## Goals and non-goals

Goals:

* Bring up any OPEN Alliance TC6 (OA-SPI) 10BASE-T1x MAC-PHY from a command line.
* Send and receive raw Ethernet frames, and show what the part does (registers, counters, events).
* Be a small, readable base: a bring-up tool first, a network node later.
* Use the vendor-neutral `oa_tc6` driver unmodified. Part-specific code stays out of it.
* Run on FreeRTOS, with the MAC-PHY serviced from its own task and the SPI data chunks moved by DMA.

Non-goals:

* No IP stack (no lwIP) and no application protocols.
* No part-specific set-up built in. Only MMS 0 standard registers are touched.
* No multi-MAC-PHY support: one part on SPI1.
* No throughput tuning beyond DMA. The console at 115200 baud is the slowest part of the system.

## Architecture

```mermaid
flowchart TD
    subgraph Core["Core (boot)"]
        MAIN["main.c: caches, HAL_Init, 216 MHz clocks,<br/>LEDs, console_init, app_init, vTaskStartScheduler"]
        IT["stm32f7xx_it.c: SysTick (HAL + RTOS tick),<br/>USART3, EXTI15_10, DMA2_Stream0"]
    end
    subgraph Tasks["FreeRTOS tasks"]
        OAT["oa task (prio 3):<br/>oa_tc6_thread, RX to message buffer"]
        CLIT["cli task (prio 2):<br/>line editor, commands, all printing"]
        LEDT["led task (prio 1): heartbeat"]
    end
    subgraph App["App"]
        APP["app.c: commands, init sequence,<br/>locking, counters"]
        CLI["cli.c: line editor,<br/>tokenizer, dispatcher"]
        CON["console.c: printf retarget,<br/>RX ring + task notify"]
        ETH["eth.c: parse MAC and hex,<br/>summary, hex dump"]
        PORT["oa_port.c: SPI1 polled or DMA,<br/>CSn, IRQn, RESETn"]
        GLUE["rtos_glue.c: no-OS malloc,<br/>mutex and mdelay on FreeRTOS"]
    end
    subgraph NOOS["no-OS (vendored)"]
        TC6["oa_tc6: control and data<br/>transactions, chunking, credits"]
        SPIAPI["no_os_spi: API wrapper"]
    end
    SPI["SPI1 + DMA2 streams 0/3"]
    PHY["OA-SPI MAC-PHY"]
    UART["USART3 / ST-LINK VCP"]

    MAIN --> APP
    MAIN --> CON
    IT --> CON
    IT --> PORT
    OAT --> APP
    CLIT --> CLI
    CLI --> APP
    APP --> ETH
    APP --> TC6
    APP --> PORT
    CLI --> CON
    CON --> UART
    TC6 --> SPIAPI
    TC6 --> GLUE
    SPIAPI -- "platform ops" --> PORT
    PORT --> SPI
    SPI --> PHY
```

| Layer | Files | Job |
| --- | --- | --- |
| Core | `Core/Src/main.c`, `stm32f7xx_it.c`, `system_stm32f7xx.c` | Boot, clocks, interrupt vectors, scheduler start, fatal error handler |
| console | `App/Src/console.c` | `_write()` for `printf` (LF becomes CRLF). RX interrupt fills a 2048-byte ring and wakes the waiting task |
| cli | `App/Src/cli.c` | Waits for characters, edits the line, splits it into tokens, calls the command function. Calls an idle hook when the console is quiet |
| app | `App/Src/app.c` | The tasks, all commands, the `init` sequence, locking, counters, event reports |
| eth | `App/Src/eth.c` | Number, MAC and hex parsing. Frame summary line and hex dump |
| oa_port | `App/Src/oa_port.c` | no-OS SPI platform ops: SPI1 by registers, polled or DMA. GPIO, EXTI, `no_os_udelay` |
| rtos_glue | `App/Src/rtos_glue.c` | no-OS `no_os_malloc/calloc/free`, mutexes and `no_os_mdelay` on FreeRTOS. Kernel hooks |
| oa_tc6 | `Middlewares/Third_Party/no-OS/drivers/net/oa_tc6/` | OA-TC6 protocol |
| no_os_spi, util | `drivers/api/no_os_spi.c`, `util/*.c` | Thin wrappers that `oa_tc6` needs |
| FreeRTOS | `Middlewares/Third_Party/FreeRTOS/` | Kernel V11.1.0, `ARM_CM7/r0p1` port, `heap_4`. Config in `App/Inc/FreeRTOSConfig.h` |

The boot sequence in `main()`:

1. I-cache and D-cache on, `HAL_Init` (SysTick 1 kHz, NVIC priority group 4).
2. LED GPIO, then `SystemClock_Config`: HSE 8 MHz (ST-LINK MCO, bypass) / 4 x 216 / 2 = 216 MHz
   SYSCLK, over-drive, 7 flash wait states, APB1 54 MHz, APB2 108 MHz.
3. `console_init`, banner.
4. `app_init`: the mutex and RX message buffer, OA-SPI pins, DMA2 clock and its interrupt, the
   IRQn callback, the CLI table, and the three tasks.
5. `vTaskStartScheduler()`. It does not return. If it does (no heap for the idle task), the
   firmware stops in `Fatal_Error`.

After the first FreeRTOS call in `app_init`, the kernel keeps BASEPRI raised until the scheduler
starts. Interrupts at priority 5 and below (numerically 5 or higher) are held off, SysTick
included. Nothing between `app_init` and the scheduler start may wait on the tick.

## RTOS design

### Tasks

| Task | Priority | Stack (words) | Job |
| --- | --- | --- | --- |
| `oa` | 3 (highest app task) | 768 | Services the MAC-PHY. Never prints |
| `cli` | 2 | 1536 | Console input, commands, and every `printf` |
| `led` | 1 | 128 | LD1 heartbeat every 500 ms |
| idle | 0 | 128 | FreeRTOS idle task |

`tasks` prints each task's stack high-water mark and the heap use. The stack sizes leave room
for `printf` (newlib-nano) in the CLI task and for `oa_tc6_thread` plus the SPI path in the OA
task. Overflow is caught by `configCHECK_FOR_STACK_OVERFLOW 2`, which calls `Fatal_Error`.

### The oa task

The task waits on its task notification. Three things wake it:

1. **IRQn falling edge.** The EXTI handler calls `irq_cb()`, which gives the notification
   from the ISR (`vTaskNotifyGiveFromISR`).
2. **The CLI.** `send_frame()` gives it after it queued a TX frame. `poll` gives it so a new
   period takes effect at once.
3. **The poll period** (`poll <ms>`, default 10 ms) as a timeout of the wait. This is the
   fallback for a board without IRQn wired, and it keeps TX credits fresh.

When woken (and automatic servicing is on), the task takes the lock and runs up to 8 service
cycles in a row. It keeps going while there is work left: IRQn still low (level semantics, so a
short edge cannot be lost), RX chunks waiting (RCA > 0), or a queued TX frame and TX credits for
it. If work is still left after 8 cycles, it waits one tick and continues, so lower-priority
tasks can run.

A queued frame without TX credits (for example with SYNC clear) does not keep the task busy: it
looks again every 2 ms, because not every part raises IRQn when TX credits come back.

A service cycle is one `oa_tc6_thread()` call, which does **one** SPI data transfer
(`CONFIG_OA_THREAD_RX_LIMIT=0`): send the queued TX chunks, read the RX chunks the MAC-PHY holds,
handle EXST. Then `drain_rx_locked()` runs: each completed RX frame is counted, copied into the RX
message buffer for printing, and returned to the driver at once. So the RX buffers free up after
every transfer, no matter how slow the console is.

Why one transfer per call, and 25 RX buffers: one transfer carries up to 24 chunks, and each chunk
can end a short frame, so one transfer can complete up to 24 frames while another is in
progress. `oa_tc6` has no buffer to put a 26th in: it stops reading that transfer
(`-ENOBUFS`), and the rest of the chunks, already clocked out of the MAC-PHY, are lost. With the
driver's default (several transfers per call, 5 buffers) a burst of small frames would lose data.

### Printing and the RX message buffer

All printing happens in the CLI task. The OA task never blocks on the UART.

* The RX message buffer (FreeRTOS `MessageBuffer`, 8 KB) carries records of a 4-byte header
  (length, FD/RTSA/RTSP flags, VS) and the frame bytes. With `rx off`, nothing is queued.
* If the message buffer is full, the frame is counted (`not printed: queue full` in `stats`) but
  not queued. Reception is never held up by printing.
* The CLI waits for console input with a 20 ms timeout. Each time it times out, it calls the idle
  hook `print_pending()`: it prints the queued frames, then the event and error reports (at most
  once a second). If anything was printed, the CLI redraws the prompt and the half-typed line.
* While `send` runs, the transmit loop also prints pending output between frames and during the
  `gap=` wait.

### Locking

One FreeRTOS mutex, `s_lock` in `app.c`, guards `s_oa`, `s_spi`, the counters and every
`oa_tc6` call, from both tasks. Because it is a mutex, priority inheritance applies.

* The OA task holds it for a burst of service cycles.
* Set-up and short register commands (`init`, `deinit`, `hwreset`, `sync`, `prot`, `dma`, `wr`,
  `phy`) run with the lock held for the whole command. The table in `app.c` names them through a
  `LOCKED()` wrapper. The OA task cannot service in the middle of them: for example, `init`
  cannot be interleaved with data traffic.
* Commands that print a lot (`rd`, `regs`, `svc`, `stats`, `status`) take the lock only to read:
  they copy the registers or counters, release the lock, and then print. `rd` takes it once per
  register. Printing at 115200 baud is slow (`rd 0 0 256` prints for most of a second), and the
  OA task must keep servicing meanwhile or the MAC-PHY's RX buffer overflows.
* `send` and `raw` take the lock per frame: `get_tx_frame`, fill, `put_tx_frame`, release, wake
  the OA task. Between frames the OA task is free to send and receive.
* `oa_tc6`'s own `ctrl_lock` and `data_lock` are real FreeRTOS mutexes (from `rtos_glue.c`).
  They are taken inside `s_lock`, always in the same order, so there is no deadlock.

The event callback runs inside `oa_tc6_thread()`, so with `s_lock` held. It only counts. The
counters are 32-bit, written under the lock and read by the CLI without it (aligned 32-bit reads
are atomic on the Cortex-M7).

`rx`, `poll` and `mac` change only `volatile` settings or CLI-owned data and do not take the lock.

### TX flow control

`send_frame()` asks `oa_tc6` for a free TX buffer. If none is free, it releases the lock, wakes
the OA task, sleeps one tick and tries again, for up to 500 ms. Then it gives up for that frame
(`gave up ... no TX buffer` in `stats`) and the transmit loop stops with an explanation.

With automatic servicing off (`poll off`), the CLI task services the driver itself while it waits
and after it queues a frame, so `send` still works.

### no-OS on FreeRTOS (`rtos_glue.c`)

| no-OS hook | FreeRTOS implementation |
| --- | --- |
| `no_os_malloc`, `no_os_calloc`, `no_os_free` | `pvPortMalloc` / `vPortFree` from `heap_4` (calloc checks for overflow and zeroes) |
| `no_os_mutex_init/lock/unlock/remove` | `xSemaphoreCreateMutex`. Lock and unlock do nothing before the scheduler runs |
| `no_os_mdelay` | `vTaskDelay` (rounded up one tick) once the scheduler runs, `HAL_Delay` before |

These override the weak defaults in `no_os_alloc.c` and `no_os_mutex.c`. So the `oa_tc6`
descriptor lives in the FreeRTOS heap, and newlib's `malloc` is not used by the application.

Kernel hooks: stack overflow and malloc failure call `Fatal_Error`. `configASSERT` calls
`rtos_assert_failed()`, which prints the file and line without `printf` and stops.

## OA-TC6 protocol as used here

The OPEN Alliance TC6 specification defines a SPI protocol between a host and a 10BASE-T1x
MAC-PHY. There are two kinds of transaction.

### Control transactions

Register access. The host sends a 4-byte header (read or write, memory map selector MMS, address,
length) followed by register data. The MAC-PHY echoes the header and returns the read data on MISO.
With protection (PROTE = 1) each data word is followed by its bitwise complement, and the header
carries a parity bit. The driver builds and checks both. The control buffer is 16 bytes (two
headers, register data and its complement in protected mode).

The firmware reaches registers through `oa_tc6_reg_read/write/update`. Register addresses are
`OA_MMS_REG(mms, addr)`: MMS in bits 19:16, address in bits 15:0. Note the argument order of
`oa_tc6_reg_update(desc, addr, value, mask)`.

`oa_tc6_init()` sends the soft reset and then polls STATUS0 in one mode. The reset is accepted in
the part's current mode, and the part comes back in its reset-default mode, so `init`:

1. puts a running part back into the reset-default mode it detected last time (if `prot` changed it),
2. tries `oa_tc6_init()` in that reset-default mode (first time: the build option `OA_PROTECTED_SPI`),
   and if it fails (complement check or no reset-complete) in the other mode,
3. remembers the mode that worked as the reset default, and
4. switches CONFIG0.PROTE and the driver to the mode asked for (`prot`/`noprot`), like the `prot`
   command.

### Data transactions

Frames travel in **chunks**. Each chunk is a 4-byte header from the host, 64 bytes of payload and
a 4-byte footer from the MAC-PHY, 68 bytes in all. This project uses 64-byte payloads only
(CONFIG0.CPS = 6), which is the only size `oa_tc6` supports.

* The header says: data valid, start of frame, end of frame, and where in the chunk the frame
  starts and ends.
* The footer says: how many TX chunks the MAC-PHY can accept (**TXC**), how many RX chunks it holds
  for the host (**RCA**), whether the data is valid, frame-drop (FD), the extended-status flag
  (**EXST**), header-bad (**HDRB**), and **SYNC**.
* A 1514-byte frame needs at most 24 chunks. The driver data buffer is 1632 bytes (24 x 68), so
  one transfer moves at most 24 chunks.
* Each chunk carries TX data (MOSI) and RX data (MISO) at the same time. A chunk with no valid TX
  data can still be sent to collect RX data and the footer.
* `oa_tc6_thread()` sends the queued TX frames, reads the RX chunks the MAC-PHY has, and
  assembles them into frames. With `CONFIG_OA_THREAD_RX_LIMIT=0` (set in `CMakeLists.txt`) it
  does one data transfer per call; the OA task calls it again while there is work.
* Events reach the application at most once per event type per `oa_tc6_thread()` call (the driver
  collects them in a bit mask). So event counts are service cycles in which the event happened,
  not occurrences.

### Credits

TXC and RCA are the flow-control credits. The driver needs fresh values before each transfer.
There are two ways, chosen at `init`:

| Method | Option | How the credits are read |
| --- | --- | --- |
| Footer polling (default) | `footerpoll` | Send a data chunk (an idle one if there is nothing to send) and take the credits from its footer. One transaction |
| Register polling | `regpoll` | Read BUFST (MMS 0, 0x000B) with a control transaction first. If BUFST shows nothing to send or receive, no data chunk is sent |

`svc` and `status` show the driver's credits and BUFST.

### SYNC

CONFIG0.SYNC tells the MAC-PHY the host has finished configuring it. Until SYNC is set, the
MAC-PHY ignores data chunks and drops frames. `init` sets it as the last step. `init nosync`
leaves it clear so vendor registers can be written first. The footer carries the SYNC state back.
If the MAC-PHY resets by itself, SYNC clears. The driver raises no event for this (its SYNCE event
is defined but never raised): `status` then shows `CONFIG0 ... (SYNC 0 ...)` and
`footer flags: ... sync=0`.

### IRQn

IRQn is an open-drain, active-low output of the MAC-PHY. It is low while the part has RX data or
an event (including EXST) for the host. It stays low until the host reads the data or clears the
cause. The falling edge wakes the OA task, and the task keeps servicing while the level is low.

### EXST (extended status)

When a data footer has EXST = 1, an error or status bit in STATUS0 or STATUS1 is set. The driver
reads STATUS0 and STATUS1, turns the bits it knows (TXPE, TXBOE, TXBUE, RXBOE, LOFE, HDRE) into
events, and writes the values back to clear them (write-1-to-clear). The application callback
counts the events. `init` unmasks those six bits in IMSK0. The CLI idle hook reports new error
events at most once a second.

```mermaid
sequenceDiagram
    participant U as User (UART)
    participant C as cli task
    participant O as oa task
    participant D as oa_tc6
    participant M as MAC-PHY

    Note over U,M: TX path
    U->>C: send bc 88b5 "hello" n=3
    loop each frame
        C->>C: take s_lock
        C->>D: oa_tc6_get_tx_frame
        alt no free TX buffer
            C->>C: release, wake oa, sleep 1 tick, retry (500 ms max)
        end
        C->>D: copy data, len >= 60, oa_tc6_put_tx_frame
        C->>C: release s_lock
        C->>O: task notification
        O->>D: oa_tc6_thread (with s_lock)
        D->>M: data chunks by DMA (header + 64 bytes)
        M-->>D: footers (TXC, RCA, EXST ...)
    end

    Note over U,M: RX path
    M-->>O: IRQn falling edge (EXTI, task notification)
    O->>D: oa_tc6_thread, repeated while IRQn is low
    D->>M: read chunks (RCA credits)
    M-->>D: chunks with frame data
    O->>D: oa_tc6_get_rx_frame
    O->>O: copy to the RX message buffer
    O->>D: oa_tc6_put_rx_frame (buffer back at once)
    C->>U: console idle: print RX summary / hex dump
```

## SPI glue design

`App/Src/oa_port.c` implements the no-OS SPI platform ops (`init`, `remove`, `transfer`,
`write_and_read`) and `no_os_udelay`. `oa_tc6` always does one message of N bytes, in place (the
same buffer for TX and RX), with CSn low for the whole message.

### Why registers, not the HAL

* The HAL SPI API adds per-call overhead and its own state machine, and does not guarantee the
  byte-level behaviour (FIFO depth, in-place buffers) this port relies on.
* Chip select is a plain GPIO (PD14), set and cleared through BSRR. It stays low for the whole
  message with no gaps. The SPI peripheral's NSS handling is not used (software NSS).
* Both engines below fit in about 150 lines and are easy to check against RM0410.

SPI1 is set to 8-bit frames (CR2 DS = 7, FRXTH), master, mode 0, MSB first, software NSS, no CRC.
FRXTH is also what 8-bit DMA needs.

### Two transfer engines

`spi_xfer()` chooses per message:

| Engine | Used when | Notes |
| --- | --- | --- |
| DMA | DMA on, N >= 64 bytes, N <= 1632, scheduler running | The data chunks. The calling task sleeps until the transfer ends |
| Polled | Otherwise | Control transactions (16 bytes at most), DMA off, or before the scheduler starts |

The 64-byte threshold keeps register access polled: for a few bytes, setting up two streams
costs more than the transfer. Every data transaction is at least one 68-byte chunk, so it takes
the DMA path. `dma off` forces the polled engine at run time; the start-up default comes from the
CMake option `OA_SPI_DMA` (ON).

### Polled engine

A full-duplex loop with **at most two bytes in flight**:

* A byte is written to DR when TXE is set and `sent - received < 2`.
* A byte is read from DR when RXNE is set.

Keeping at most two bytes outstanding means the RX FIFO can never overrun, even if an interrupt
delays the CPU. Byte i+1 is read for transmit before the received byte i is stored, so TX and RX
can be the same array. DR is accessed as an 8-bit register, which makes one SPI frame per access.

### DMA engine

DMA2 channel 3: Stream 3 feeds SPI1 TX, Stream 0 drains SPI1 RX. Both byte-wide, memory
increment, high priority, direct mode.

1. Copy the TX bytes into the 32-byte aligned bounce buffer `s_dma_tx`. Clean its cache lines,
   invalidate the lines of `s_dma_rx`.
2. Program both streams. Enable them in the RM0410 order: RXDMAEN, RX stream, TX stream, TXDMAEN.
3. The task blocks on a binary semaphore. The Stream 0 interrupt (transfer complete, transfer
   error or direct-mode error) gives it. RX completing means every byte was clocked both ways.
4. Check the flags, wait for the SPI to go idle (TX FIFO empty, BSY clear), turn the DMA
   requests and streams off.
5. Invalidate `s_dma_rx` again and copy it to the caller's buffer.

Why bounce buffers: the `oa_tc6` chunk buffer sits at an arbitrary offset inside its heap
descriptor. Cache maintenance works on whole 32-byte lines, so invalidating around it could throw
away a neighbour's data. With our own aligned buffers, the maintenance never touches anything
else. (With the current link map, `.bss` and the FreeRTOS heap are in DTCM, which is never cached
and which DMA2 can reach, so the maintenance is a safety net that keeps working if the buffers
move to SRAM1.) The two copies cost about 2 x 1632 bytes of `memcpy` at 216 MHz, a few
microseconds, small next to the 1 ms transfer.

What DMA buys: during a 1632-byte transfer (about 1 ms at 13.5 MHz) the CPU is free. The CLI task
keeps echoing and the console keeps printing while frames move.

### Error handling

* Every transfer has a **50 ms** limit: the polled loop checks the tick, the DMA path is the
  semaphore timeout. The longest transfer, 1632 bytes, takes about 1 ms at 13.5 MHz.
* On a timeout, an OVR error or a DMA error, `spi_recover()` turns off the DMA requests and both
  streams, clears their flags, resets SPI1 through RCC, restores the saved CR1/CR2 set-up and
  drains the semaphore. No stale byte in either FIFO can leak into the next transfer.
  `SPI ... errors` in `stats` counts these. The call returns -EIO.
* After each transfer the code waits for the SPI to go idle (same limit) before CSn goes high.

### SPI clock

SPI1 is on APB2: PCLK2 = 108 MHz. SCK = PCLK2 / 2^(BR+1). `spi_br_for()` picks the smallest
divider whose SCK does not exceed the requested rate.

| BR | Divider | SCK |
| --- | --- | --- |
| 0 | 2 | 54 MHz |
| 1 | 4 | 27 MHz |
| 2 | 8 | **13.5 MHz** (default) |
| 3 | 16 | 6.75 MHz |
| 4 | 32 | 3.375 MHz |
| 5 | 64 | 1.6875 MHz |
| 6 | 128 | 843.75 kHz |
| 7 | 256 | 421.875 kHz |

13.5 MHz is a conservative start. Check the maximum SCK in the data sheet of your part before
going faster. Change the default with `-DOA_SPI_HZ=...` or at run time with `init hz=N`. A request
below 421875 Hz gives 421.875 kHz.

### Pins and delays

* CSn (PD14) is latched high before the pin becomes an output, so it never glitches low.
* MISO has a pull-up. An absent MAC-PHY reads 0xFF.
* MOSI is on PB5, not PA7: on the NUCLEO-F767ZI, PA7 is the on-board Ethernet RMII CRS_DV.
* IRQn (PD15) is `GPIO_MODE_IT_FALLING` with a pull-up.
* `no_os_udelay` counts DWT cycles (the DWT lock access register is unlocked first, which the
  Cortex-M7 needs). `no_os_mdelay` is in `rtos_glue.c` (above). `oa_tc6` calls
  `no_os_mdelay(1)` while it waits for the reset-complete flag.

## Interrupts and priorities

NVIC priority group 4 (4 bits, no sub-priority), 0 = most urgent.
`configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY` is 5 (`configMAX_SYSCALL_INTERRUPT_PRIORITY` =
5 << 4 = 0x50): every interrupt that calls a FreeRTOS `FromISR`
function has priority 5 or a larger number. None of the application interrupts is above it.

| Interrupt | Priority | What it does |
| --- | --- | --- |
| DMA2 Stream 0 (SPI1 RX) | 5 | Clear the flags, give the DMA semaphore |
| USART3 | 6 | RXNE: push the byte into the ring, notify the waiting task. ORE: count and clear |
| EXTI15_10 (PD15, IRQn) | 7 | Count the edge, notify the OA task |
| SysTick | 15 | HAL tick always; FreeRTOS tick once the scheduler runs |
| PendSV | 15 (kernel) | FreeRTOS context switch |
| SVCall | 0 (set by the port) | First-task start only |

`SVC_Handler` and `PendSV_Handler` are the FreeRTOS port's handlers, renamed by `#define` in
`FreeRTOSConfig.h`. SysTick is not renamed: `SysTick_Handler` in `stm32f7xx_it.c` calls
`HAL_IncTick()` and then `xPortSysTickHandler()` once the scheduler has started, so `HAL_GetTick()`
and the HAL timeouts work before and after the start.

UART transmit is polled (`HAL_UART_Transmit`, in 256-byte pieces), so `printf` blocks the CLI task
until the characters are out. At 115200 baud a 60-byte RX summary line takes about 6 ms. Only the
CLI task waits for it; the OA task keeps running.

## Memory

Numbers from the current build. They change with options and toolchain.

| Build | Flash (`.bin`) | Static RAM (`.data` + `.bss`) |
| --- | --- | --- |
| Debug (`-O0 -g3`) | 64332 bytes | 118672 bytes |
| Release (`-Os`) | 40088 bytes | 118696 bytes |

(The `bss` column of `arm-none-eabi-size` is about 2.5 KB larger: it includes the linker's
`._user_heap_stack` check section, which reserves the main stack and the minimum newlib heap.)

Static RAM is dominated by the FreeRTOS heap:

| Item | Size |
| --- | --- |
| FreeRTOS heap (`ucHeap`, `configTOTAL_HEAP_SIZE`) | 98304 bytes |
| `s_line` + `s_prev` (CLI line and history), 2 x 4600 | 9200 bytes |
| DMA bounce buffers `s_dma_tx` + `s_dma_rx`, 2 x 1632 | 3264 bytes |
| RX record buffers `s_rx_rec` + `s_rx_print`, 2 x 1540 | 3080 bytes |
| USART3 RX ring buffer | 2048 bytes |
| `s_frame` (one frame being built) | 1514 bytes |
| Other (counters, HAL, newlib) | the rest |

The FreeRTOS heap holds the task stacks and control blocks, the RX message buffer and the `oa_tc6`
descriptor:

| Part | Size |
| --- | --- |
| Task stacks: oa 768, cli 1536, led 128, idle 128 words | 10240 bytes |
| RX message buffer | 8 KB |
| `oa_tc6` descriptor (while initialised): 4 TX + 25 RX frame buffers of 1552 bytes, the 1632-byte chunk buffer, control buffer and state | 46760 bytes |
| Mutexes, semaphores, task control blocks, SPI descriptor | under 2 KB |

That is about 67 KB of 96 KB while the MAC-PHY is initialised. `tasks` shows the free and
minimum-ever free heap. All static RAM still fits in the 128 KB DTCM.

The driver sizes are set in `CMakeLists.txt` and apply to both the driver library and the
application, because they size a struct in `oa_tc6.h`:

| Define | Value | Driver default | Why |
| --- | --- | --- | --- |
| `CONFIG_OA_TX_FRAME_BUFF_NUM` | 4 | 2 | A few frames queued ahead |
| `CONFIG_OA_RX_FRAME_BUFF_NUM` | 25 | 5 | 24 frames completed in one transfer plus one in progress, see [The oa task](#the-oa-task) |
| `CONFIG_OA_THREAD_RX_LIMIT` | 0 | 5 | One transfer per call, so the buffers are drained after each |
| `CONFIG_OA_CHUNK_BUFFER_SIZE` | 1536 | 1514 | Received frames can carry the 4-byte FCS, and the driver copies RX data without a bounds check |

The linker script reserves 0x800 bytes of main stack (used by `main()` before the scheduler and
by interrupts afterwards) and checks 0x200 bytes of newlib heap.

## Build structure

no-OS has its own build system (Make, with platform projects) and a large tree. This project
instead follows its sibling `stm32f767zi_audio`: a standalone CMake project with the ST HAL and
CMSIS fetched by script and compiled as a static library. Three vendored libraries, each built
with the toolchain's `-Wall` only. The no-OS and FreeRTOS headers are SYSTEM includes, so their
warnings stay out of project code:

| Library | Fetched by | Contents |
| --- | --- | --- |
| `stm32f7_hal` | `scripts/fetch_drivers.sh` | The HAL modules enabled in `stm32f7xx_hal_conf.h` |
| `noos` | `scripts/fetch_noos.sh` (pinned commit) | `oa_tc6.c`, `no_os_spi.c`, `no_os_util.c`, `no_os_alloc.c`, `no_os_mutex.c` and 7 headers |
| `freertos` | `scripts/fetch_freertos.sh` (V11.1.0, pinned commit) | Kernel sources, the `ARM_CM7/r0p1` port, `heap_4` |

Project code (`Core/`, `App/`) builds with `-Wall -Wextra -Wshadow -Wdouble-promotion -Wformat=2
-Wundef` and no warnings. The vendored trees must not be edited by hand.

## Known limitations

* **Untested on hardware so far.** The code builds with no warnings, but no MAC-PHY has been connected.
* **RX print order.** `oa_tc6_get_rx_frame` returns completed frames in buffer-index order. When
  several frames complete in one service cycle, they may be queued (and printed) in a different
  order from their arrival. A frame sequence number (`send ... seq`) lets you see it.
* No lwIP or other stack. Raw frames only.
* One MAC-PHY. Device ID 1 (SPI1) and mode 0 are fixed in `oa_port.c`.
* Only 64-byte chunks (a limit of `oa_tc6`).
* The console is slower than the link. With `rx on` at high frame rates, the RX message buffer
  fills and frames are counted but not printed. Use `rx off` for load tests.
* The TX frame uses the driver buffer for its whole life. `send` waits at most 500 ms for a free
  buffer.
* TXFCSVE is not written. The firmware assumes its reset value (0, MAC-PHY adds the FCS). A part
  that resets with TXFCSVE = 1 needs `wr` to clear it (or vendor set-up in `cmd_init()`).
* Timestamps (TSC, RTSA, RTSP) and vendor-specific footer bits are only displayed, not used.
* `oa_tc6` sets the frame-drop (FD) flag, and counts `rx_drop_fd`, only for frames that span two
  or more chunks. A frame of 64 bytes or less is never reported as FD. (The application clears the
  flags before returning each buffer, so a frame never shows the flags of the previous one.)
* A received frame longer than 1536 bytes (jumbo frames) would overrun its driver buffer: `oa_tc6`
  does not check the length. Standard frames, with FCS and a VLAN tag, fit.
* `oa_tc6` defines a SYNCE event but never raises it: a MAC-PHY reset is seen in `status` (SYNC 0),
  not as an event.

## Extension points

### ADA2457 (or another part) set-up

Add the vendor register writes to `cmd_init()` in `App/Src/app.c`, just before the SYNC write
(after the `oa_tc6_reg_update(... IMSK0 ...)` call and before the `if (ret == 0 && sync)` block).
`cmd_init()` runs with `s_lock` held, so nothing else touches the part meanwhile:

```c
/* ADA2457: PLCA, PHY tuning, MAC filter (values from the data sheet) */
ret = oa_tc6_reg_write(s_oa, OA_MMS_REG(<mms>, <addr>), <value>);
```

Until then, `init nosync`, a series of `wr` lines pasted from a script, and `sync on` do the same.
Keep the vendor code in its own function so the standard path stays vendor-neutral.

### lwIP

The RTOS makes lwIP a natural next step (`NO_SYS = 0`, with the `tcpip` thread):

* **TX:** the netif `linkoutput` function takes `s_lock`, calls `oa_tc6_get_tx_frame()`, copies the
  pbuf chain into `fb->data`, sets `fb->len`, calls `oa_tc6_put_tx_frame()`, releases the lock and
  wakes the OA task. This is what `send_frame()` already does.
* **RX:** in `drain_rx_locked()`, frames with an IP or ARP EtherType go into a pbuf and to
  `tcpip_input()` instead of the print queue. Everything else can still go to the CLI.
* lwIP needs `sys_arch` on FreeRTOS (the contrib port), more heap, and a larger `configTOTAL_HEAP_SIZE`.
* Cost: roughly 40-60 KB of flash and 20 KB or more of RAM, plus the pbuf pool.
* The MAC-PHY has no MAC address of its own to set here: configure the address filter with `wr`,
  and use the same address in the netif.
