# OA-TC6 driver: design and architecture

This document describes the new OPEN Alliance TC6 driver in [oa_tc6/](../oa_tc6/) (`oa_tc6.h`, `oa_tc6.c`). It is the
reference for the implementation and for porting it to a platform.

The driver is not built yet. The firmware in this repository still uses the ADI no-OS `oa_tc6` from
`Middlewares/Third_Party/no-OS`. The new driver uses the same `oa_tc6_` prefix, so the two cannot be linked into one
image. Switching over is a separate step (see [Porting to this project](#14-porting-to-this-project)).

Contents:

1. [Goals and non-goals](#1-goals-and-non-goals)
2. [Sources and lessons](#2-sources-and-lessons)
3. [Protocol summary](#3-protocol-summary)
4. [Architecture](#4-architecture)
5. [Platform interface](#5-platform-interface)
6. [Concurrency model](#6-concurrency-model)
7. [Interrupts](#7-interrupts)
8. [Data path](#8-data-path)
9. [Control path](#9-control-path)
10. [Start-up, reset and recovery](#10-start-up-reset-and-recovery)
11. [Error handling](#11-error-handling)
12. [Memory and configuration](#12-memory-and-configuration)
13. [API overview and examples](#13-api-overview-and-examples)
14. [Porting to this project](#14-porting-to-this-project)
15. [Device notes](#15-device-notes)
16. [Testing](#16-testing)
17. [Limitations and open questions](#17-limitations-and-open-questions)
18. [Differences from the no-OS driver](#18-differences-from-the-no-os-driver)

---

## 1. Goals and non-goals

Goals:

* **Interrupt driven, done right.** A defined way to use the IRQn pin on bare metal and under an RTOS, with edge- or
  level-triggered host interrupts, that never loses an interrupt and never storms. This was missing from no-OS.
* **Hardware and OS agnostic.** C99 and the standard headers only. Everything platform specific goes through one table of
  callbacks: SPI, delay, and optionally a lock, a wake-up hook and the IRQ pin.
* **Static memory.** No `malloc`. The caller owns `struct oa_tc6`, which holds every buffer, sized at compile time.
* **Protocol complete.** It follows TC6 v1.1 and tolerates v1.0 devices:
  * protected and unprotected control, with protection detected automatically around resets;
  * multi-register access;
  * chunk sizes 8, 16, 32 and 64;
  * RX in any alignment, including two frames in one chunk;
  * FD on every frame;
  * RX and TX timestamps, cut-through, and extended status (STATUS0 and STATUS1);
  * direct and indirect (MDIOACC) PHY access;
  * PLCA helpers.
* **Robust.** Every footer is checked (parity, HDRB, SYNC) and every copy is bounds-checked. RX frames are delivered in
  arrival order. Running out of RX buffers never loses the rest of a transfer. The driver defines how it recovers from
  a device reset.
* **Vendor neutral.** Device set-up (MAC enable, filters, PHY fix-ups, PLCA values) goes in an `ops->vendor_setup` hook.
  The core only touches standard registers.

Non-goals:

* An IP stack, or any interface to one. lwIP or another stack sits on top of the frame API.
* Device-specific register maps beyond the standard ones (MMS 0, the C45 MMS map, PLCA TC14).
* The TX sequence-number feature (SEQ). No known device supports it; the driver keeps CONFIG0.SEQE at 0.
* Chaining several control commands in one CSn assertion. The spec allows it, but LAN865x requires one command per CSn,
  and so do Linux and Zephyr.

## 2. Sources and lessons

The design comes from three research passes (December 2026). Their notes are summarized here; the full notes were
working files and are not part of the repository.

| Source | Used for |
| --- | --- |
| OPEN Alliance TC6 v1.1 (public), especially §7.3–7.9 and the §8 state diagrams | Wire format, credit rules, IRQn rules, errors, reset |
| Microchip LAN8650/1 data sheet and errata DS80001075F | Errata s1, s3, s4, s8; chunk sizes 32/64 only; MAC enable; RX FCS |
| ADI ADIN1110 / ADIN2111 data sheets | v1.0 differences: header-error word 0x40000000, PROTE strapped, no AID, MDIOACC only, filters |
| onsemi NCN26010 data sheet and app note AND90155 | TXC IRQ is armed only after TXC reaches 0; header-bad echo can be retried |
| Linux `drivers/net/ethernet/oa_tc6.c` and `lan865x.c`, `adin1140.c` (2026) | Full-duplex bursts; level IRQ with one-shot masking; fixes after merge |
| Zephyr `oa_tc6.c`, `eth_lan865x.c`, `eth_adin1140.c`, `eth_adin2111.c` | Edge IRQ plus "read until RCA = 0"; fixes for lost IRQs and stalls |
| Microchip oa-tc6-lib V3.1.8 | Static bare-metal design; `TC6_Service()` returns "done"; IRQ released only when done and the pin is high |
| ADI no-OS `oa_tc6` and its `adin1140` driver and examples | The current driver and its weaknesses (section 18) |
| NuttX, onsemi Linux patch | NORX back-pressure; protection detection at probe |

The lessons that shaped the design:

1. **IRQn is released only by a data header with good parity** (TC6 §7.7 and the §8 state diagram, which the spec says
   wins over its prose). Control accesses, CSn rising and clearing STATUS0 do not release it. Zephyr commit `953c5f2`
   fixed stalls caused by answering an interrupt with a BUFSTS read. Every interrupt must therefore be answered with at
   least one data chunk, if necessary an empty one.
2. **IRQn reports only changes from the last footer the host saw.** If that footer showed RCA > 0 or EXST = 1, or a TX
   frame is half sent, no new interrupt comes. The host must keep going on its own (Zephyr `eccc64f`, the ADIN2111
   "zperf hang" comment, the Linux service loop).
3. **The TX-credit interrupt is armed only after a footer showed TXC = 0**, and fires once credits reach TXCTHRESH.
   Waiting for it is correct; busy-looping on TXC = 0 is a known bug (Linux `7d2f320`).
4. **Edge-triggered host interrupts lose events** unless the pin level is checked after servicing (Linux moved to level
   triggering in 2026, `b542d13`). **Level-triggered ones storm** unless masked until the worker finishes.
5. **One owner for the data path.** The Linux races `e592b51` and `5443d9c` came from sharing TX state between contexts.
6. **Check everything in a footer**, in a fixed order. Linux skips parity and FD; Zephyr skips HDRB; no-OS skips most of it.
7. **RX needs a real state machine**: wait for SV after any error, drop a frame that gets a second SV, check bounds before
   every copy, keep partial frames between transfers. The Linux crash after RXBOE (`172c974`) is the example.
8. **Recovery must redo the whole configuration**, including SYNC (the Zephyr LAN865x recovery misses it).
9. **The host's protection setting must follow the device across resets.** The device returns to its reset default
   (Zephyr `dd50270`; also found on this project's hardware).

## 3. Protocol summary

### 3.1 Transactions

Each SPI transaction (CSn low to CSn high) is either **control** (register access) or **data** (frames). Every word is
big-endian. Every header and footer carries **odd parity** in bit 0, computed over bits 31..1.

**Control command**, one per CSn assertion (N = number of registers, 1..128):

```text
MOSI: [header] [D0 (~D0)] ... [D(N-1) (~D(N-1))] [0]          (write; reads send zeros after the header)
MISO: [junk]   [echoed header] [D0 (~D0)] ... [D(N-1) (~D(N-1))]
length = 4 + 4·N·(2 if protected else 1) + 4 bytes
```

| Bits | 31 | 30 | 29 | 28 | 27..24 | 23..8 | 7..1 | 0 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Control header | DNC=0 | HDRB | WNR | AID | MMS | ADDR | LEN = N−1 | P |

**Data transaction**: N whole chunks. TX chunk = 4-byte header + CPS payload bytes. RX chunk = CPS payload bytes + 4-byte
footer. CPS = 2^CONFIG0.CPS = 8, 16, 32 or 64.

| Bits | 31 | 30 | 29 | 28..24 | 23..22 | 21 | 20 | 19..16 | 15 | 14 | 13..8 | 7..6 | 5..1 | 0 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Data header | DNC=1 | SEQ | NORX | 0 | VS | DV | SV | SWO | 0 | EV | EBO | TSC | 0 | P |
| Data footer | EXST | HDRB | SYNC | RCA | VS | DV | SV | SWO | FD | EV | EBO | RTSA,RTSP | TXC | P |

* SWO counts 32-bit words; EBO is the byte offset of the **last** frame byte.
* A chunk may hold the end of one frame and the start of the next (EV and SV with 4·SWO > EBO). It never holds a
  complete frame plus a second start.
* **TXC** is the number of chunks with DV = 1 the host may send in its next transaction.
* **RCA** is the number of additional RX chunks waiting beyond the current one. Both saturate at 31.
* FD on the EV chunk means "drop this frame".
* SYNC = 0 means the device was reset and is not configured.
* A header-parity error makes the device answer `0xC0000001` (v1.1) or `0x40000000` (v1.0) for the rest of the
  transaction. The driver detects it by HDRB (bit 30), not by the value.

### 3.2 IRQn

IRQn is active low and stays low until a data header with good parity arrives. The MAC-PHY only asserts it while CSn is
high, in these cases (TC6 §8 state diagram):

| Condition | Asserted when | Blocked while |
| --- | --- | --- |
| RX | RCA becomes > 0 | the last footer had RCA > 0, or the host is mid-frame on TX and has credits |
| TX credits | free chunks ≥ TXCTHRESH | until a footer showed TXC = 0 (then armed once); also while the last footer had RCA > 0 (`recv`) |
| Extended status | an unmasked STATUS0/STATUS1 bit becomes set | the last footer had EXST = 1 and no control write happened since |
| Reset | RESETC (non-maskable) after any reset | — |

So the host knows from the last footer what is pending, and must act on it without waiting for IRQn.

One combination needs care: TX waiting for credits (TXC = 0) while the RX pool is full and the last footer had RCA > 0.
The RX interrupt is blocked (the device already reported RCA > 0) and so is the TXC interrupt (`recv`). The service
then returns `TX_WAIT | RX_FULL` and no IRQn will come. The driver relies on `oa_tc6_rx_release()`, which notifies the
service when the device holds RX data (or a frame start waits in the driver), and on the periodic `oa_tc6_kick()` as
the fallback.

## 4. Architecture

```mermaid
flowchart TB
    subgraph App["Application"]
        NET["Network layer / CLI<br/>(raw frames, lwIP netif)"]
        VEND["Vendor layer<br/>(ops->vendor_setup: MAC enable, filters,<br/>PLCA, PHY fix-ups, STATUS1 handling)"]
    end
    subgraph Core["oa_tc6.c (portable core)"]
        API["Public API<br/>start/stop · send/tx_alloc/commit · rx_get/release<br/>reg_* · mdio_* · plca_* · stats"]
        SVC["Service engine<br/>oa_tc6_service(): burst planner, IRQ hand-off,<br/>status handling, recovery"]
        TXQ["TX queue<br/>slots + FIFO, chunk builder,<br/>credit accounting, resend"]
        RXA["RX assembler<br/>footer checks, SV/EV state machine,<br/>timestamps, FCS, FIFO of frames"]
        CTL["Control engine<br/>headers, parity, protection,<br/>echo check, retries"]
        EVQ["Event queue<br/>dispatched outside the lock"]
    end
    subgraph Port["Platform (struct oa_tc6_ops)"]
        SPI["spi_xfer: CSn + full-duplex SPI (DMA ok)"]
        SYS["delay_us · lock/unlock · notify"]
        IRQ["IRQn: ISR calls oa_tc6_irq_handler()<br/>irq_asserted · irq_enable · hw_reset"]
    end
    NET --> API
    VEND --> API
    API --> TXQ
    API --> RXA
    API --> CTL
    API --> SVC
    SVC --> TXQ
    SVC --> RXA
    SVC --> CTL
    SVC --> EVQ
    EVQ --> NET
    EVQ --> VEND
    TXQ --> SPI
    RXA --> SPI
    CTL --> SPI
    SVC --> SYS
    IRQ --> SVC
```

| Part | Responsibility |
| --- | --- |
| Public API | Argument checks, locking, state checks. Wakes the service context when there is new work. |
| Service engine | The only code that does data transactions. Plans each burst, answers interrupts, handles extended status, runs automatic recovery, re-enables the host interrupt when done. |
| TX queue | Frame slots owned by the driver. Builds chunks within the credits; tracks which chunks carried which frame; resends frames cut off by a header error. |
| RX assembler | Validates every footer, assembles frames into RX slots, strips timestamps (and the FCS if configured), queues complete frames in arrival order. |
| Control engine | Builds and checks control commands in the active protection mode, with retries. Used by the API, the service engine (STATUS0/1, timestamps) and start-up. |
| Event queue | Collects events while the lock is held; `oa_tc6_service()`, `oa_tc6_start()` and `oa_tc6_stop()` deliver them to `ops->event` afterwards. |

The descriptor holds four separate SPI buffers (data TX, data RX, control TX, control RX). TX and RX are never the same
buffer, so a resend can rebuild chunks and DMA ports can use the buffers directly.

## 5. Platform interface

`struct oa_tc6_ops`. `user` is the pointer given to `oa_tc6_init()`.

| Callback | Required | Context | Contract |
| --- | --- | --- | --- |
| `spi_xfer(user, tx, rx, len)` | yes | thread (the caller's context) | One transaction: CSn low, `len` bytes full duplex, mode 0, MSB first, CSn high. May block (DMA). Must keep CSn high for the device's minimum between transactions (about 40 ns on LAN865x, ADIN, NCN). Return < 0 on failure. |
| `delay_us(user, us)` | yes | thread | Wait at least `us` µs. Used for reset polling and MDIO polling (indirect MDIO polls with the lock held, section 17). |
| `lock(user)` / `unlock(user)` | no (both or neither) | thread | Non-recursive mutex. Needed only if more than one thread calls the driver. Never called from an ISR. |
| `notify(user)` | no | ISR or thread | "Call `oa_tc6_service()` soon". RTOS: give a semaphore or task notification. Bare metal: set a flag the main loop checks. |
| `irq_asserted(user)` | no, but recommended | thread | Non-zero while IRQn is low. Closes the race of edge-triggered host interrupts. |
| `irq_enable(user, en)` | no | ISR or thread | Mask or unmask the host interrupt. When given, the IRQ handler masks it and the service unmasks it when done. Required for level-triggered interrupts. |
| `hw_reset(user)` | no | thread | Pulse RESETn and wait until the device is ready. |
| `vendor_setup(tc6, user)` | no | thread, without the lock | Device set-up between the standard configuration and SYNC. Uses the register API. Also called by automatic recovery. Return ≥ 0 to continue; a negative value aborts: `oa_tc6_start()` returns it (preferably an `OA_TC6_E_*` code), and a recovery ends in FAILED with it as the event code. |
| `event(user, ev)` | no | the context of `oa_tc6_service()` (all events, recovery included), `oa_tc6_start()` (TX_DROPPED, RX_READY) or `oa_tc6_stop()` (TX_DROPPED); never an ISR; without the lock | Event delivery (section 13.5). May call the driver API, except `oa_tc6_service()` and `oa_tc6_start()`. |

## 6. Concurrency model

| Function | May be called from | Notes |
| --- | --- | --- |
| `oa_tc6_irq_handler()` | ISR only | Sets `irq_pending`, calls `irq_enable(false)` and `notify()`. No SPI, no lock. |
| `oa_tc6_kick()` | ISR or thread | Sets `kick_pending`, calls `notify()`. |
| `oa_tc6_service()` | one service context | Never two at once, never from an ISR. |
| `oa_tc6_start()` | a thread | Not concurrently with `oa_tc6_service()`; in an RTOS, call it from the service task or stop that task first. Automatic recovery runs inside `oa_tc6_service()`. |
| `oa_tc6_stop()` | any thread, any time | Also while `oa_tc6_service()` runs or recovers, and while another thread is in `oa_tc6_start()`. A generation counter makes the stop win (below). |
| Everything else | any thread | Serialized by `ops->lock`. Without a lock: call everything from one context. |

Rules inside the driver:

* **The lock covers each SPI transaction plus the state it reads or updates.** `oa_tc6_service()` holds it for one burst
  (data transaction, footer parsing, the status reads that follow), then releases it, so register accesses from other
  threads get in between bursts. Control and data transactions may interleave this way: each has its own CSn framing.
* **No callback runs with the lock held.** Events go into the event queue under the lock and are dispatched after
  unlocking. `vendor_setup` and `event` may therefore use the API.
* **ISR hand-off uses single-byte volatile flags.** The ISR only ever sets them. The service context clears a flag only
  after reading it set, and before the transaction it triggers: `if (flag) { flag = 0; irq = true; }`. A write by the
  ISR between that read and the clear merges into this pass, which is correct: that IRQ was asserted before the
  transaction starts, so its first data header releases IRQn and its footers report the new state. A write after the
  clear sets the flag again and causes another pass. (A plain "read, then clear" would lose a write that lands after
  reading 0.)
* **ISR statistics have a single writer.** `irqs` and `kicks` are counted in volatile counters that only the ISR side
  writes; `oa_tc6_clear_stats()` stores a base and `oa_tc6_get_stats()` subtracts it, so a thread never writes them.
* **Stop wins.** `oa_tc6_stop()` increments a generation counter under the lock. A start sequence or recovery remembers
  the generation it started in and checks it after every unlocked step (delays, `vendor_setup`). If it changed, it
  stops, does not set RUNNING, does not touch the state, and returns `OA_TC6_E_STATE`. RUNNING is set, and
  `irq_enable(true)` is called, only under the lock, only from STARTING and only in the same generation. The service
  also re-enables the host interrupt only under the lock while RUNNING, so a concurrent stop is never undone.
* **Producers never touch SPI.** `oa_tc6_send()`, `oa_tc6_tx_commit()` and `oa_tc6_rx_release()` update the queues under
  the lock, then call `notify()`. Only the service context moves frames (lesson 5).

## 7. Interrupts

### 7.1 State kept by the driver

The driver mirrors the variables of the TC6 §8 state diagram from the footers it has seen:

| Driver field | Meaning | Spec variable |
| --- | --- | --- |
| `rca_` | RCA from the last good footer | `recv = RCA > 0` |
| `txc_` | TXC from the last good footer (seeded from BUFSTS at start) | `tx_stop` when 0 |
| `exst_` | a footer had EXST: STATUS0/STATUS1 must be read | `pexst` |
| `tx_prov_` | frames at the head of the TX FIFO whose EV chunk was sent but which are not yet reported `TX_DONE`; the frame at `tx_prov_` may be partly sent | `xmitting` while the frame at `tx_prov_` has chunks out |
| `tx_ok_` | of those, frames already confirmed by a good footer (section 8.1), waiting only for a pending status read | — |
| `need_footer_` | another footer is needed (a footer was lost, or frames wait for confirmation) | — |
| `irq_pending_`, `kick_pending_` | IRQn fired / a kick was requested since the last pass | — |
| `irq_stuck_` | answered interrupts in a row that had no cause (section 7.2) | — |
| `oneshot0_`, `oneshot1_` | level status bits masked until `oa_tc6_irq_rearm()` (section 8.5) | — |

### 7.2 Service algorithm

```text
oa_tc6_service():
    if state == RESET and cfg.auto_recover: recover (section 10.3)
    if state != RUNNING: return STOPPED
    for burst in 1 .. cfg.service_max_bursts:
        lock
        if irq_pending:  irq_pending = 0;  irq = 1               # clear only after reading 1 (section 6)
        if kick_pending: kick_pending = 0; kick = 1               # a kick also polls one footer
        if ops->irq_asserted and irq_asserted(): irq = 1          # edge race / still low
        move a stashed RX frame start into a free slot (section 8.4)
        rx_ok   = free RX slots (each RX chunk can start at most one new frame),
                  at least 1 while a frame is being assembled
        n_tx    = chunks of queued frames that fit in min(txc_, buffer)   # never more DV=1 chunks than txc_
        n_rx    = min(rca_, rx_ok)
        n       = max(n_tx, n_rx, (irq or kick or exst_ or need_footer) ? 1 : 0)
        if n == 0: unlock; break
        build n chunks: n_tx with frame data, the rest empty (DV=0);
                        NORX = 1 on chunks beyond n_rx when RX slots are short
        spi_xfer(n chunks)          # the first good data header releases IRQn
        parse the n footers in order (section 8.3)
        if exst_: read STATUS0+STATUS1, W1C them, act (section 8.5)
        stuck-IRQ guard (below)
        unlock
        dispatch events
        more = rca_ > 0 and rx_ok > 0
            or (frame data not yet sent) and txc_ > 0
            or irq_pending or kick_pending or exst_ or need_footer or IRQn low
        if not more: break
    if more: return AGAIN                       # budget used up; IRQ stays masked
    flags = (TX queued and txc_ == 0 ? TX_WAIT : 0) | (rca_ > 0 and no free RX slot ? RX_FULL : 0)
    lock; irq_enable(true)                      # level: fires again at once if IRQn is still low
    if irq_asserted(): irq_pending = 1; return AGAIN    # edge: we would never see another edge
    unlock
    return flags                                # IDLE when 0
```

Properties:

* **Every interrupt gets at least one data chunk** (`irq` forces `n ≥ 1`), so IRQn is always released.
* **The loop does not stop while the device holds data it will not signal again.** That covers RCA > 0, a frame half
  sent, and EXST waiting.
* **No busy loop on TXC = 0.** The service returns with TX_WAIT, and the device raises IRQn when credits return
  (armed because a footer showed TXC = 0). A slow periodic `oa_tc6_kick()` is a safe fallback.
* **RX back-pressure.** When every RX slot is taken, the driver stops reading (NORX = 1, or no chunks). The device keeps
  the data; `oa_tc6_rx_release()` notifies the service. Reading fewer chunks than RCA is allowed by the spec. A slow
  consumer eventually causes RXBOE in the device, which is reported, never a buffer overrun in the host. One exception:
  while a frame is being assembled, one chunk is always read, so a caller that holds every other slot until that frame
  completes cannot deadlock. A frame start in that chunk is kept aside (section 8.4), not dropped.
* **Stuck IRQn guard.** A pass that answers an interrupt (ISR flag or pin) but finds no cause counts as stuck. A cause is:
  frame data moved; a good footer showed RCA > 0 or EXST, or TXC came back from 0; status work was done; an error
  happened (errors have their own counter, `cfg.error_limit`); or RX back-pressure keeps data in the device.
  `cfg.error_limit` stuck passes in a row move the driver to FAILED (`OA_TC6_E_FATAL`) instead of spinning; any pass with
  a cause resets the count. It does not need `ops->irq_asserted`: a level interrupt fires again as soon as the service
  re-enables it, so the ISR flag alone shows a stuck line; the pin adds the edge-triggered case. Level status causes
  that stay set (STATUS0.PHYINT and the `cfg.irq_oneshot1` bits) are one-shot masked after each report (section 8.5), so
  they cannot hold IRQn low.
* **A kick polls.** `oa_tc6_kick()` makes the next pass do at least one data chunk, so a periodic kick is a working
  fallback for TX_WAIT and for polling without an interrupt.
* **Device reset.** After SYNC = 0 or RESETC the service returns `STOPPED`, plus `AGAIN` when `cfg.auto_recover` is
  set: the next call runs the recovery.

### 7.3 Host interrupt set-up

| Host interrupt type | `irq_enable` | `irq_asserted` | Behaviour |
| --- | --- | --- | --- |
| Level, active low (preferred) | provide | optional | Handler masks; service unmasks when idle; still low means it fires again at once. Same as Linux `IRQF_ONESHOT`. |
| Falling edge | optional | **provide** | Service re-checks the pin before it reports IDLE and loops while it is low. |
| Falling edge, no pin read | optional | — | Works, but an edge that arrives exactly at the end of a pass can be missed. Use a periodic `oa_tc6_kick()` (for example every 100 ms) as a safety net. |
| No interrupt (polling) | — | — | Call `oa_tc6_kick()` and `oa_tc6_service()` periodically. |

```mermaid
sequenceDiagram
    participant DEV as MAC-PHY
    participant ISR as IRQn ISR
    participant SVC as Service task
    DEV->>ISR: IRQn low (RCA 0 -> 3)
    ISR->>ISR: oa_tc6_irq_handler(): irq_pending = 1, irq_enable(false)
    ISR->>SVC: notify()
    SVC->>DEV: data transaction, 4 chunks (1 for the IRQ + RCA 3)
    Note over DEV: first good data header releases IRQn
    DEV-->>SVC: 4 footers (frame data, last footer RCA = 0, EXST = 1)
    SVC->>DEV: control: read STATUS0+STATUS1
    SVC->>DEV: control: write STATUS0+STATUS1 (W1C)
    SVC->>SVC: dispatch RX_READY, STATUS0 events
    SVC->>SVC: nothing left, irq_enable(true), IRQn high: return IDLE
```

## 8. Data path

### 8.1 TX queue

* `OA_TC6_TX_QUEUE_LEN` slots of `OA_TC6_TX_FRAME_MAX` bytes. `oa_tc6_tx_alloc()` hands out a slot to fill in place;
  `oa_tc6_tx_commit()` queues it. `oa_tc6_send()` copies. Frames leave in **commit order** (FIFO of slot indexes).
* Short frames are padded with zeros to 60 bytes (`cfg.tx_pad`), because some MACs do not pad (ADIN1140). The bytes after
  EBO in the last chunk are zero.
* A slot stays owned by the driver until the frame is confirmed (section 8.3). Then `TX_DONE` is reported with the cookie
  and the slot is freed.
* A frame that asks for a TX timestamp capture slot (TSC A/B/C) that an earlier frame still uses is refused with
  `OA_TC6_E_NOBUFS`, so a `TX_TIMESTAMP` event can always be matched to its frame.

### 8.2 Building TX chunks

* Each frame starts at SWO = 0 of a new chunk with SV = 1 (and TSC when requested). Middle chunks have DV = 1 only. The
  last chunk has EV = 1 and EBO = (bytes in that chunk) − 1. VS comes from the TX options.
* **No concatenation** (`cfg.tx_concat` is reserved and ignored in this version): never the end of one frame and the
  start of the next in one chunk (LAN865x erratum s4; Linux and Zephyr do the same). A later version may let the next
  frame start at word `SWO > EBO/4` of the same chunk when `tx_concat = true`.
* With `cfg.tx_pad`, frames shorter than 60 bytes are padded with zeros, except with `cfg.tx_fcs_by_host` (the host's
  FCS must stay the last 4 bytes, so the host pads).
* **Credits:** at most `txc_` chunks with DV = 1 per transaction (`txc_` from the last good footer). With TXC = 0 the
  transaction carries no frame data. A frame may span transactions; it is continued first in the next one.
* The driver records, for each chunk of the transaction, which slot it carried and whether it was the EV chunk. Section
  8.3 uses this to complete or rewind frames.
* **Never half a frame waiting for an IRQ:** while frame data is not fully sent and `txc_ > 0`, the service keeps going
  (section 3.2: the device does not signal RX while a TX frame is open).
* Chunks are built from `tx_prov_` on: frames whose EV chunk is already out are never sent again unless they are
  rewound (HDRB, SPI error) or resent (section 8.5).

### 8.3 Footer checks (every chunk, in this order)

| # | Check | Action |
| --- | --- | --- |
| 1 | Parity | Bad: count `footer_parity_errors`, drop the RX frame being assembled (wait for SV), ignore this footer's fields, force another transaction (`need_footer`). |
| 2 | HDRB | Header k was bad: the device ignored chunks k..n−1. Count `footer_hdrb`; rewind every frame that had chunks at or after k, plus the frame in progress (the device dropped it), and resend it (up to `cfg.tx_retries`, then `TX_DROPPED`); drop the RX frame in progress; set `exst_` (HDRE follows); stop parsing this transaction. |
| 3 | SYNC | 0: the device was reset. Count `sync_lost`, state = RESET, `DEVICE_RESET` event, stop parsing. Queued TX frames are dropped when recovery starts. |
| 4 | EXST | Set `exst_`. |
| 5 | TXC, RCA | Take them (the last good footer of the transaction wins). |
| 6 | DV | 0: skip the payload. 1: hand the payload to the RX assembler (section 8.4). |

After the loop, TX confirmation:

* A frame whose EV chunk came before the first bad chunk becomes **provisional** (`tx_prov_`): the device took all of
  it.
* It is **confirmed** (`tx_ok_`) once a footer with good parity and HDRB = 0 has been received at or after its EV chunk,
  in this transaction or a later one. Until then `need_footer` forces another transaction. A footer parity error on the
  EV chunk itself is therefore never taken as a confirmation.
* `TX_DONE` is reported for confirmed frames only when no extended status is pending. If a footer showed EXST, the
  frames stay provisional until STATUS0 has been read: TXBOE, TXBUE, LOFE or HDRE there mean the device may have lost
  one of them, and the provisional frames are resent (section 8.5).

A successful transaction clears the consecutive-error counter.

### 8.4 RX assembler

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Frame: SV (slot free)
    Idle --> Discard: SV (no slot: rx_drop_nobuf)
    Frame --> Frame: middle chunk (bounds-checked append)
    Frame --> Idle: EV (FD: drop or flag, else queue)
    Frame --> Frame: SV again (drop old, rx_drop_proto)
    Frame --> Discard: oversize (rx_drop_oversize)
    Frame --> Idle: error (parity, HDRB, SYNC: rx_drop_proto)
    Discard --> Idle: EV
    Discard --> Frame: SV (slot free)
    Idle --> Idle: EV without a frame (cut-off report, ignored)
```

Per chunk with DV = 1 (payload `p[0..CPS−1]`, `s = 4·SWO`):

| Footer | Meaning | Action |
| --- | --- | --- |
| SV, EV, s > EBO | end of the current frame, then a new frame | finish with `p[0..EBO]`, start with `p[s..CPS−1]` |
| SV, EV, s ≤ EBO | a whole frame | (drop an open frame) start, append `p[s..EBO]`, finish |
| SV only | frame start | (drop an open frame) start, append `p[s..CPS−1]` |
| EV only | frame end | append `p[0..EBO]`, finish |
| neither | middle | append `p[0..CPS−1]` |

* **Start** takes the next free slot. With none free the frame is counted in `rx_drop_nobuf` and its chunks are
  discarded until EV. Parsing the rest of the transaction continues: other frames are not affected.
* **Timestamps:** with RTSA on the SV chunk, the first 4 bytes (32-bit mode) or 8 bytes (64-bit mode) at SWO are the
  timestamp. They may continue into the next chunk. They are removed from the frame and stored in the frame's `ts`
  (`OA_TC6_RXF_TS`). RTSP is checked as odd parity over the timestamp (`OA_TC6_RXF_TS_PERR` on mismatch).
* **Finish:**
  * FD = 1: dropped (`rx_drop_fd`), or queued with `OA_TC6_RXF_FD` when `cfg.rx_keep_dropped`.
  * `cfg.rx_strip_fcs`: the last 4 bytes are removed.
  * The frame is appended to the RX FIFO, and one `RX_READY` event is raised per dispatch.
* **Cut-through:** chunks with DV = 0 between SV and EV are normal; the open frame is kept across transactions.
* **Room is guaranteed:** the service never reads more RX chunks than free slots (section 7.2), so even 24 short frames
  in one transaction cannot run out of slots in the middle.
* **The extra chunk:** while a frame is being assembled, one chunk is read even with no free slot (section 7.2). If that
  chunk ends the frame and starts the next one (s > EBO), the start (at most one chunk of payload, with its footer) is
  kept in a small stash. Nothing more is read until a slot is free; the next pass, or the pass that
  `oa_tc6_rx_release()` triggers, moves the stash into the slot and the frame continues. An error that drops the open
  frame drops the stash too.
* **RXBOE** does not touch the frame being assembled: the device reports the frames it lost by itself (FD, or a frame
  that never starts).

### 8.5 Extended status

When a footer had EXST, after the data transaction (CSn goes high in between):

1. Read STATUS0 and STATUS1 in one two-register command.
2. For each TTSCAA/AB/AC bit, read TTSCxH/TTSCxL **before** the clear: once the bit is cleared the capture slot may be
   reused. A failed read is reported, not retried (step 5).
3. **One-shot mask.** STATUS0.PHYINT is level sensitive and read-only (its source is in the PHY), and so may be some
   vendor STATUS1 bits (`cfg.irq_oneshot1`). While such a bit stays set, the device would raise IRQn again after every
   clear. So when one is set and unmasked, the driver masks it in IMSK0/IMSK1 (one write, before the W1C) and reports it
   once. The application clears the source (for PHYINT: reads the PHY's interrupt status) and calls
   `oa_tc6_irq_rearm()`, which unmasks it again. A start or recovery restores the configured masks.
4. W1C STATUS0 and STATUS1 in one two-register write, also when both read 0: the control write clears the device's
   `pexst`, so a status bit that is set later raises IRQn again (otherwise it would wait for a footer with EXST = 0).
5. Act on the bits:

| Bit | Action |
| --- | --- |
| RESETC (while running) | Device reset: same as SYNC = 0. |
| RXBOE | Counted and reported only. The frame being assembled is kept (section 8.4). |
| TXPE | Counted and reported only, no resend: it reports a protocol error by the host (a new SV while a frame was open), which the driver only causes on purpose after dropping a partly sent frame (section 17). |
| TXBOE, TXBUE, LOFE, HDRE | The device may have dropped a frame. Every provisional frame (EV sent, not yet `TX_DONE`, section 8.3) is resent from its first chunk (counts against `tx_retries`), and the partly sent frame after them restarts from SV (not counted). If no frame is provisional, the frame in progress is not rewound. HDRE that only follows an HDRB already handled by the HDRB rewind is not acted on twice. |
| TTSCAA/AB/AC | `TX_TIMESTAMP` event with the cookie of the frame sent with that TSC: code 0 and the time, or a negative code (no time) if reading TTSCx failed. The capture slot is free again. |
| any bit | Counted per bit in `stats.status0[]`. One `STATUS0` event with the bits (RESETC excluded); one `STATUS1` event when STATUS1 was non-zero. |

After the actions, the confirmed frames (section 8.3) are reported `TX_DONE`.

The write is a control write, which re-arms the EXST interrupt in the device (`pexst = FALSE`). If a status bit is
still or again set, IRQn asserts and the next pass handles it.

## 9. Control path

* One command per CSn assertion. Length `4 + 4·N·(2 if protected) + 4`; the host sends zeros after the header on reads
  and in the trailing word.
* **Checks:**
  * The echoed header (word 1) must equal the header sent. This also catches HDRB (both 0xC0000001 and 0x40000000) and
    an idle bus.
  * Writes: the echoed data must equal the data sent.
  * Protected mode: every value must equal the complement of the word after it.
  * A failure returns `OA_TC6_E_PROTO` after `cfg.ctrl_retries` more attempts. SPI failures return `OA_TC6_E_IO`,
    after the same retries.
* **AID** is never set (address auto-increment), so multi-register commands work on devices without AID support (ADIN).
* **Protection** (`cfg.prote`):
  * The driver finds the device's current mode by reading a register with the protected length. The complement check
    tells whether it is protected; the echo check tells whether anything answered. A device in unprotected mode sees
    the trailing word as a bad header and sets HDRE/LOFE, which the following soft reset clears.
  * After the soft reset the device is back to its reset default (a pin strap on ADIN, 0 on LAN865x and NCN26010), so
    the driver detects the mode again. This is `info.prote_reset_default`.
  * If `cfg.prote` asks for the other mode, CONFIG0.PROTE is written in the current mode and checked in the new one.
    If that fails (PROTE is read-only on ADIN), `oa_tc6_start()` returns `OA_TC6_E_NOTSUP`.
* **PHY access:**
  * Clause 22: direct at MMS 0 `0xFF00 + reg` when STDCAP.DPRAC is set.
  * Clause 45: direct through the MMS map (PCS→2, PMA/PMD→3, VEND2→4, AN→5, POWER→6).
  * Otherwise indirect through MDIOACC0/1 (STDCAP.IPRAC; ADIN). The driver writes the address and operation words with
    TRDONE = 0, polls TRDONE with `delay_us`, and checks TAERR.
  * `cfg.c22_unsafe` refuses clause-22 access (ADIN1140 corrupts CONFIG0/CONFIG2 when C22 is read while receiving).
* **PLCA:** TC14 registers in MMD 31: CTRL0 0xCA01 (EN, RST), CTRL1 0xCA02 (node count, node ID), STATUS 0xCA03 (PST),
  TOTMR 0xCA04, BURST 0xCA05.
  * `oa_tc6_plca_set()` disables PLCA, writes CTRL1/TOTMR/BURST, then enables it if asked.
  * The defaults keep TOTMR at 32 (LAN865x erratum s8 needs at least 29). Writing TOTMR = 0, as the no-OS ADIN1140
    example does with a zeroed config, is avoided.

## 10. Start-up, reset and recovery

### 10.1 `oa_tc6_start()`

```mermaid
flowchart TD
    A["state = STARTING<br/>drop queued TX (TX_DROPPED) and RX in progress"] --> B{"ops->hw_reset?"}
    B -- yes --> C["hw_reset()"]
    B -- no --> D
    C --> D["detect protection (protected-length read)<br/>retry every 1 ms up to cfg.reset_timeout_ms<br/>(device still waking up); then E_NODEV"]
    D --> E["write RESET.SWRESET<br/>(takes effect when CSn rises)"]
    E --> F["poll: detect protection again,<br/>read STATUS0 until RESETC<br/>(cfg.reset_timeout_ms)"]
    F --> G["read IDVER, PHYID, STDCAP (one command)<br/>retry while PHYID reads 0 (ADIN quirk)"]
    G --> H["W1C STATUS0 (RESETC and the rest)"]
    H --> I["check cfg against STDCAP<br/>(chunk size, cut-through, timestamps, FCS)"]
    I --> J["switch protection if cfg.prote asks"]
    J --> K["CONFIG0: CPS, ZARFE/CSARFE, TXCTHRESH,<br/>TXCTE/RXCTE, FTSE/FTSS, TXFCSVE, SEQE = 0"]
    K --> L["IMSK0 = ~(irq_unmask0 + TTSCAx if timestamps)<br/>IMSK1 = ~irq_unmask1<br/>(one-shot masks cleared)"]
    L --> M["ops->vendor_setup()"]
    M --> N["CONFIG0.SYNC = 1"]
    N --> O["read BUFSTS: txc_, rca_ (clamped to 31)"]
    O --> P["one empty data chunk: releases IRQn,<br/>first footer must show SYNC = 1"]
    P --> Q["under the lock, if still STARTING in the same generation:<br/>state = RUNNING, irq_enable(true),<br/>notify() if the footer shows work"]
```

Any failure leaves the state at OFF and returns the error. Events raised during start-up (TX drops) are dispatched
before it returns. `oa_tc6_start()` also leaves FAILED.

* **Blocking:** up to about 2 × `cfg.reset_timeout_ms` (device wake-up in step D, then RESETC in step F) plus
  `ops->hw_reset`.
* **`vendor_setup`:** a negative return aborts; `oa_tc6_start()` returns that value.
* **Stop during start:** if `oa_tc6_stop()` runs meanwhile (another thread), the sequence notices the new generation
  after its next unlocked step, returns `OA_TC6_E_STATE` and leaves the state as the stop set it (section 6).
* **Queues:** queued TX frames are dropped (`TX_DROPPED`); received frames stay queued.

### 10.2 Device reset detected while running

A footer with SYNC = 0, or RESETC in STATUS0, means the device reset itself (brown-out, watchdog, RESETn noise, or a
reset by another master). The driver:

1. sets state RESET;
2. raises `DEVICE_RESET`;
3. stops parsing the transaction and drops the RX frame in progress.

From then on `oa_tc6_service()` does no data transactions, except for recovery.

### 10.3 Automatic recovery

With `cfg.auto_recover`, the next `oa_tc6_service()` runs the start sequence again, without the hardware reset. That
includes `vendor_setup` (so PLCA, filters and MAC enable come back) and SYNC.

* **Success:** `RECOVERED`.
* **Failure, or more than `cfg.max_recoveries` recoveries in a row:** FAILED with `FAILED`.
* **In a row** means without a stable period between them: the count is reset after 64 error-free data transactions
  (`TC6_STABLE_XFERS`). On an idle interrupt-driven link, the periodic `oa_tc6_kick()` of sections 13.2 and 13.3
  provides these transactions, so resets that are far apart never add up.
* **Stop during recovery:** `oa_tc6_stop()` wins (section 6). The recovery raises neither `RECOVERED` nor `FAILED`.
* While recovery runs, the state is STARTING: `oa_tc6_send()` and `oa_tc6_tx_commit()` return `OA_TC6_E_STATE`;
  register and PHY access work (`vendor_setup` uses them). PHY access before the first start returns
  `OA_TC6_E_STATE` (STDCAP is not known yet).

Without `auto_recover`, the application calls `oa_tc6_start()` itself.

### 10.4 FAILED

Entered after:

* `cfg.error_limit` consecutive data-path errors: SPI failures, footer parity errors, HDRB, or failed STATUS0/STATUS1
  reads;
* `cfg.error_limit` stuck-IRQn passes in a row (section 7.2);
* a failed recovery, or too many recoveries in a row (section 10.3).

The driver then:

* masks IMSK0/IMSK1 if the device still answers;
* disables the host interrupt;
* drops queued TX frames;
* raises `FAILED`.

This is the interrupt-storm guard. `oa_tc6_start()` leaves FAILED (to RUNNING), and `oa_tc6_stop()` too (to OFF).

## 11. Error handling

| Condition | Detected by | Driver action | Reported |
| --- | --- | --- | --- |
| SPI failure (data) | `spi_xfer < 0` | Rewind frames touched by the transaction (possible duplicate; never a silent loss); drop RX in progress; force a footer | `spi_errors`, error counter → FAILED |
| SPI failure or bad echo (control) | `spi_xfer`, echo/complement | Retry `ctrl_retries` times | `ctrl_errors`, `ctrl_retries`, `E_IO`/`E_PROTO` |
| Footer parity | parity | Ignore the footer, drop RX in progress, force a footer | `footer_parity_errors` |
| Header bad | footer HDRB | Rewind and resend TX, drop RX in progress, read status | `footer_hdrb`, STATUS0.HDRE event |
| Device reset | SYNC = 0, RESETC | RESET state, recovery | `sync_lost`, `DEVICE_RESET`, `RECOVERED` |
| RX FD | footer FD | Drop or flag | `rx_drop_fd` |
| No RX slot | — | Back-pressure; a frame that started anyway is discarded | `rx_drop_nobuf`, `SVC_RX_FULL` |
| Oversize RX | length | Discard to EV | `rx_drop_oversize` |
| Broken SV/EV order | state machine | Drop, wait for SV | `rx_drop_proto` |
| RXBOE, TXPE, CDPE, TXFCSE | STATUS0 | Counted only (section 8.5) | `status0[]`, `STATUS0` event |
| TXBOE, TXBUE, LOFE, HDRE | STATUS0 | Resend provisional TX frames (section 8.5) | `status0[]`, `STATUS0` event |
| Level status bit stays set | STATUS0.PHYINT, `irq_oneshot1` | One-shot mask until `oa_tc6_irq_rearm()` | `STATUS0`/`STATUS1` event |
| IRQn stuck | stuck-IRQ guard (section 7.2) | FAILED after `error_limit` passes | `FAILED` (`E_FATAL`) |
| TX timestamp read fails | control error | Report without a time | `TX_TIMESTAMP` with a negative code |
| Event queue full | queue | Event lost | `events_lost` |
| Vendor status | STATUS1 | None (vendor layer) | `STATUS1` event |
| TX frame resent too often | resend counter | Drop | `tx_dropped`, `TX_DROPPED` |

## 12. Memory and configuration

### 12.1 Compile-time options

| Option | Default | Meaning |
| --- | --- | --- |
| `OA_TC6_SPI_BUF_CHUNKS` | 24 | Chunks per data transaction. Data buffers = chunks × 68 bytes each (TX and RX). Values above 31 only waste RAM: TXC and RCA are at most 31, so a transaction never carries more useful chunks. |
| `OA_TC6_CTRL_MAX_REGS` | 16 | Registers per control command (3..128; start-up reads IDVER, PHYID and STDCAP in one command). |
| `OA_TC6_TX_QUEUE_LEN` / `OA_TC6_TX_FRAME_MAX` | 4 / 1536 | TX slots. |
| `OA_TC6_RX_QUEUE_LEN` / `OA_TC6_RX_FRAME_MAX` | 8 / 1536 | RX slots (FCS and VLAN fit). |
| `OA_TC6_EVENT_QUEUE_LEN` | 16 | Events between dispatches. At least 2 × `OA_TC6_TX_QUEUE_LEN` + 8 (every TX frame can raise TX_DONE or TX_DROPPED and TX_TIMESTAMP in one pass), at most 255. Overflow is counted in `events_lost`. |
| `OA_TC6_BUF_ALIGN` | 4 | SPI buffer alignment and length multiple; 32 for cache-line DMA. |
| `OA_TC6_ALIGNED(n)` | GCC attribute | Alignment syntax for other compilers. |

The options size `struct oa_tc6`, so every translation unit that includes `oa_tc6.h` must see the same values. Two
safeguards:

* `-DOA_TC6_CONFIG_HEADER="my_oa_tc6_cfg.h"` makes the header include that file first; put the options there instead of
  repeating `-D` flags per file.
* `oa_tc6_init()` is a macro that passes `sizeof(struct oa_tc6)` as the caller sees it to `oa_tc6_init_sized()`; the
  driver returns `OA_TC6_E_INVAL` when it differs from its own. A mismatch is caught at run time, before anything is
  written past the caller's object.

`sizeof(struct oa_tc6)` with the defaults is about 23 KB:

| Part | Bytes |
| --- | --- |
| RX slots (8 × 1536) | 12288 |
| TX slots (4 × 1536) | 6144 |
| Data SPI buffers (2 × 1632) | 3264 |
| Control buffers, events, state | ~1.3 K |

The RX pool is the main trade-off. A deeper pool absorbs bursts of short frames; the back-pressure rule keeps a small
pool correct but slower.

### 12.2 Runtime configuration

`oa_tc6_default_cfg()` fills `struct oa_tc6_cfg`. The fields and defaults are documented in the header. The ones to
review per device:

| Field | Typical setting |
| --- | --- |
| `chunk_size` | 64. LAN865x supports only 32 or 64. |
| `prote` | `KEEP`, or `ON` for robustness where the device can switch (LAN865x, NCN26010). ADIN is strapped. |
| `rx_align` | `ZERO` on LAN865x B0 (erratum s3). `ANY` elsewhere. |
| `rx_strip_fcs` | true when the device delivers the FCS (LAN865x by default, ADIN). |
| `tx_fcs_by_host` | false unless the host computes the FCS (ADIN without CONFIG2.CRC_APPEND). |
| `irq_unmask0` | `OA_TC6_STATUS0_ERRORS`. Add PHYINT to receive PHY interrupts (one-shot, section 8.5). |
| `irq_unmask1` | Vendor STATUS1 bits the vendor layer handles. Leave the rest masked so EXST does not keep firing. |
| `irq_oneshot1` | The `irq_unmask1` bits that are level sensitive (stay set until their source is cleared). |
| `max_recoveries` | Recoveries in a row before FAILED (section 10.3). |
| `c22_unsafe` | true on ADIN1140. |
| `auto_recover` | true. |

## 13. API overview and examples

### 13.1 Groups

| Group | Functions |
| --- | --- |
| Life cycle | `oa_tc6_default_cfg`, `oa_tc6_init`, `oa_tc6_start`, `oa_tc6_stop` |
| Interrupt and service | `oa_tc6_irq_handler`, `oa_tc6_kick`, `oa_tc6_service`, `oa_tc6_irq_rearm` |
| TX | `oa_tc6_send`, `oa_tc6_tx_alloc`, `oa_tc6_tx_commit`, `oa_tc6_tx_cancel`, `oa_tc6_tx_free` |
| RX | `oa_tc6_rx_get`, `oa_tc6_rx_release` |
| Registers | `oa_tc6_reg_read`, `_write`, `_update`, `_read_multi`, `_write_multi` |
| PHY | `oa_tc6_mdio_c22_read/write`, `oa_tc6_mdio_c45_read/write`, `oa_tc6_plca_default/set/get/status` |
| Information | `oa_tc6_get_state`, `oa_tc6_get_info`, `oa_tc6_get_stats`, `oa_tc6_clear_stats` |

Return values: `OA_TC6_OK` (0) or a negative `OA_TC6_E_*`. `oa_tc6_service()` returns `OA_TC6_SVC_*` flags (≥ 0) on
success.

### 13.2 FreeRTOS

```c
static struct oa_tc6 s_tc6;                 /* about 23 KB; put it in DMA-capable RAM */
static TaskHandle_t s_svc_task;
static SemaphoreHandle_t s_mutex;

static int  plat_spi(void *u, const uint8_t *tx, uint8_t *rx, size_t n) { return board_spi_xfer(tx, rx, n); }
static void plat_delay(void *u, uint32_t us)
{
    /* At least us: round up to whole ms, plus one tick because the current tick is already partly over. */
    if (us >= 1000U) vTaskDelay(pdMS_TO_TICKS((us + 999U) / 1000U) + 1U); else board_udelay(us);
}
static void plat_lock(void *u)                { xSemaphoreTake(s_mutex, portMAX_DELAY); }
static void plat_unlock(void *u)              { xSemaphoreGive(s_mutex); }
static int  plat_irq_low(void *u)             { return board_irqn_is_low(); }
static void plat_notify(void *u)
{
    if (xPortIsInsideInterrupt()) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(s_svc_task, &woken);
        portYIELD_FROM_ISR(woken);
    } else {
        xTaskNotifyGive(s_svc_task);
    }
}
static void plat_event(void *u, const struct oa_tc6_event *ev)
{
    if (ev->type == OA_TC6_EV_RX_READY) {
        struct oa_tc6_rx_frame *f;
        while (oa_tc6_rx_get(&s_tc6, &f) == OA_TC6_OK) {
            deliver(f->data, f->len);       /* copy into the stack (e.g., a pbuf) */
            oa_tc6_rx_release(&s_tc6, f);
        }
    }
}
static const struct oa_tc6_ops s_ops = {
    .spi_xfer = plat_spi, .delay_us = plat_delay, .lock = plat_lock, .unlock = plat_unlock,
    .notify = plat_notify, .irq_asserted = plat_irq_low, .vendor_setup = my_vendor_setup,
    .event = plat_event,
};

void EXTI15_10_IRQHandler(void) { /* falling edge on IRQn */ board_clear_exti(); oa_tc6_irq_handler(&s_tc6); }

static void svc_task(void *arg)
{
    struct oa_tc6_cfg cfg;
    oa_tc6_default_cfg(&cfg);
    cfg.rx_strip_fcs = true;
    oa_tc6_init(&s_tc6, &cfg, &s_ops, NULL);
    if (oa_tc6_start(&s_tc6) != OA_TC6_OK) { /* report */ }  /* blocks up to about 2 x reset_timeout_ms */
    for (;;) {
        int r = oa_tc6_service(&s_tc6);
        /* Budget used up: one tick lets lower-priority tasks (RX consumers, the CLI) run;
         * taskYIELD() would only reach tasks of the same priority. */
        if (r > 0 && (r & OA_TC6_SVC_AGAIN)) { vTaskDelay(1); continue; }
        /* Wait for IRQn / TX / RX release. Only when nothing woke us for 100 ms, kick: this
         * polls one footer (safety net for a lost edge, TX_WAIT with RX_FULL, and the
         * stable period of section 10.3) without forcing a transaction on every wake-up. */
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)) == 0U) {
            oa_tc6_kick(&s_tc6);
        }
    }
}
```

Other tasks call `oa_tc6_send()`, `oa_tc6_reg_read()` and so on directly. A `STATUS0` event with PHYINT is handled in
the application (read the PHY's interrupt status), then `oa_tc6_irq_rearm(&s_tc6, OA_TC6_STATUS0_PHYINT, 0)`.

### 13.3 Bare metal (super-loop)

```c
static volatile bool s_work;
static void plat_notify(void *u) { s_work = true; }
void EXTI_IRQHandler(void) { clear_flag(); oa_tc6_irq_handler(&s_tc6); }

int main(void)
{
    /* ... init, oa_tc6_start() ... */
    for (;;) {
        if (tick_100ms()) {
            oa_tc6_kick(&s_tc6);                /* polls one footer; notify() sets s_work */
        }
        if (s_work) {
            s_work = false;                     /* clear before servicing */
            int r;
            do { r = oa_tc6_service(&s_tc6); } while (r > 0 && (r & OA_TC6_SVC_AGAIN));
            drain_rx_frames();
        }
        app_work();
    }
}
```

Without a lock, every call except `oa_tc6_irq_handler()` must come from the main loop.

### 13.4 Vendor set-up for a 10BASE-T1S part (ADIN1140 register map as the example)

```c
static int my_vendor_setup(struct oa_tc6 *tc6, void *user)
{
    struct oa_tc6_plca_cfg plca;
    int r = oa_tc6_reg_write(tc6, OA_TC6_REG(1, 0x00C4), 0);           /* MAC loopback off */
    if (r == 0) r = oa_tc6_reg_update(tc6, OA_TC6_REG_CONFIG2, 1U << 2, 1U << 2);   /* promiscuous */
    oa_tc6_plca_default(&plca);
    plca.enable = true; plca.node_id = 1; plca.node_count = 2;         /* never 0 on two nodes */
    if (r == 0) r = oa_tc6_plca_set(tc6, &plca);
    return r;
}
```

Because recovery calls `vendor_setup` again, the PLCA node ID survives a device reset. That is the problem found on
this project's hardware: the node came back with the default ID.

### 13.5 Events

| Event | Fields | Typical handling |
| --- | --- | --- |
| `RX_READY` | — | Drain with `oa_tc6_rx_get()` / `oa_tc6_rx_release()`. |
| `TX_DONE` | cookie | Free the caller's buffer, update counters. |
| `TX_DROPPED` | cookie, code | Count, maybe resend at a higher layer. |
| `TX_TIMESTAMP` | cookie, value = slot, ts, code | PTP. Code 0: `ts` is valid. Negative: reading TTSCx failed, no time. |
| `STATUS0` | value | Log or count. PHYINT is masked after the report: read and clear the PHY's interrupt status, then call `oa_tc6_irq_rearm()`. |
| `STATUS1` | value | Vendor handling. `irq_oneshot1` bits: clear the source, then `oa_tc6_irq_rearm()`. |
| `DEVICE_RESET` | — | Informational with auto recovery; otherwise call `oa_tc6_start()`. |
| `RECOVERED` | — | Informational. |
| `FAILED` | code | Alarm; call `oa_tc6_start()` to try again. |

Events come from the context of `oa_tc6_service()`, `oa_tc6_start()` or `oa_tc6_stop()`, never from an ISR, and never
with the driver lock held.

## 14. Porting to this project

When the firmware switches to this driver:

* **SPI:**
  * `spi_xfer` wraps `spi_xfer()` from `App/Src/oa_port.c` with CSn handling.
  * Set `OA_TC6_BUF_ALIGN=32`. The SPI buffers are then whole, aligned cache lines, so DMA can run on them directly
    (clean TX, invalidate RX) and the bounce buffers can go.
  * Keep `struct oa_tc6` in DTCM or another DMA-reachable RAM.
* **Interrupt:**
  * The EXTI falling-edge ISR calls `oa_tc6_irq_handler()`.
  * `irq_asserted` reads PD15 (`BOARD_OA_IRQ_PIN`, i.e. `oa_port_irq_asserted()`); `notify` gives the oa task's
    notification.
  * The `oa` task's body becomes the loop in section 13.2.
* **Lock:** use a **separate** FreeRTOS mutex for the driver (for example `s_tc6_mutex`, created with
  `xSemaphoreCreateMutex()` in the port) as `ops->lock/unlock`. Do not map `s_lock` to it: the CLI commands in
  `App/Src/app.c` run with `s_lock` held through the `LOCKED()` wrappers, and `ops->lock` is not recursive, so a
  command that calls the driver would take `s_lock` a second time and deadlock. `s_lock` keeps guarding the
  application's own state. Lock order: `s_lock`, then the driver mutex (the driver takes its mutex inside its
  functions). Events and `vendor_setup` run without the driver mutex, so they may take `s_lock`.
  `cmd_init` (`oa_tc6_start()`) must still not run while the oa task is in `oa_tc6_service()`: run it in the oa task, or
  stop that task first.
* **CLI:**
  * `cmd_init` becomes `oa_tc6_start()` with a `vendor_setup` that applies PLCA and filters (see the lock bullet).
  * `send` uses `oa_tc6_send()`.
  * RX printing drains `oa_tc6_rx_get()`.
  * `stats` prints `struct oa_tc6_stats`.
* **Memory:** about 23 KB for the descriptor instead of the 46.8 KB heap descriptor of no-OS plus 3.3 KB of bounce
  buffers.

## 15. Device notes

| Topic | LAN8650/1 | ADIN1110 / ADIN2111 | NCN26010 | ADIN1140 / ADA2457 |
| --- | --- | --- | --- | --- |
| TC6 version | 1.1 | 1.0 (header-error word 0x40000000) | 1.0 | not public (the driver works with both) |
| Chunk sizes | 32, 64 | 8–64 | 8–64 | read STDCAP.MINCPS |
| PROTE default | 0, writable | pin strap (default on), read-only | 0, writable | protected in no-OS (assumed) |
| AID | yes | no (auto-increment always) | yes | — |
| PHY access | direct | MDIOACC only (`mdio_phy_addr` = 1) | direct | direct; C22 unsafe while receiving (`c22_unsafe`) |
| RX FCS | delivered | delivered | MAC setting | — |
| TX FCS | MAC appends | host unless CONFIG2.CRC_APPEND | MAC (FCSA) | MAC (TXFCSVE = 0) |
| Needed set-up (vendor layer) | MAC_NCR TXEN/RXEN, AN1760 PHY fix-ups, address | filters or FWD_UNK2HOST, CRC_APPEND, PHY out of power-down | MACCTRL0 TXEN/RXEN | MAC loopback off, filters or promiscuous, PLCA |
| Errata to tolerate | s1 (PHYID is the PHY's), s3 (`rx_align = ZERO`), s4 (no TX concat, the default), s8 (TOTMR ≥ 29) | registers read 0 shortly after RESETC (start-up retries PHYID) | RESETCM documented as maskable | C22 during RX corrupts CONFIG0/2 |
| VS bits | 0 | ADIN2111: TX VS0 = port; RX VS0 = port, VS1 = priority | 0 | 0 |

## 16. Testing

The driver is tested on the host (gcc) against a simulated MAC-PHY. The simulator implements the TC6 §8 state
diagrams independently of the driver:
* control framing in both protection modes;
* chunks, credits and RCA;
* IRQn assertion and release;
* STATUS0 W1C;
* SYNC and reset.

It can inject faults: footer and header parity errors, HDRB, SYNC loss, RXBOE, slow consumers, and device resets.

Each test drives the public API through fake `ops`, including an ISR that the simulator triggers when its IRQn goes low.
The tests cover:
* start-up in each protection mode;
* single- and multi-chunk TX and RX;
* two frames in one chunk;
* 24 short frames in one burst with a small RX pool;
* TX with TXC = 0, then the credit IRQ;
* EXST handling;
* HDRB resend;
* SYNC loss and automatic recovery;
* timestamps;
* the "RCA > 0 in a TX footer" case that stalled Zephyr;
* an edge that arrives during service.

On target, the first checks are the existing CLI scenarios (`send`, `rx`, `stats`) and a long ping-pong between two
nodes.

## 17. Limitations and open questions

* **IRQn release by a control write:** LAN865x and ADIN data sheets say clearing RESETC releases IRQn; the spec says only
  a data header does. The driver does both (W1C RESETC, then one empty chunk), so either behaviour works.
* **32-bit TX timestamp register:** with FTSS = 0 the spec does not say whether TTSCxL or TTSCxH holds the value. The
  driver uses TTSCxL (seconds in bits 31..30, nanoseconds in 29..0) and keeps it configurable in one place in the code.
* **Control chaining** is not supported (one command per CSn), at a small cost in throughput for status handling.
* **SEQ** is not supported.
* **ADA2457:** its register map and TC6 version are not public. The core needs nothing beyond the standard registers;
  everything device specific belongs in `vendor_setup`.
* **Protection detection** sends a protected-length read to a possibly unprotected device. That raises HDRE/LOFE in the
  device, but the soft reset that follows clears them. A device that cannot be soft reset is not supported.
* **Indirect MDIO is atomic:** the driver holds the lock across the MDIOACC write and the TRDONE polling, so no other
  register access or data transaction runs in between. That can block other threads and the service for up to about
  10 ms (the poll limit). Direct (MMS-mapped) PHY access does not have this cost.
* **`oa_tc6_stop()` leaves CONFIG0.SYNC = 1.** It only stops the driver (state OFF, host interrupt masked, TX dropped).
  The device keeps running; `oa_tc6_start()` soft-resets it.
* **A partly sent TX frame that is dropped** (stop, FAILED, too many retries) is not closed on the wire with an EV
  chunk. The device closes it when the next SV arrives and reports TXPE, which the driver counts but does not act on
  (section 8.5). After stop, start and FAILED, a soft reset follows anyway.
* **Stable period** for `max_recoveries` is counted in data transactions, not time (the driver has no clock); see
  section 10.3.

## 18. Differences from the no-OS driver

| Topic | no-OS `oa_tc6` | This driver |
| --- | --- | --- |
| Interrupts | No API. The application calls `oa_tc6_thread()` and has to work out the IRQn rules itself | `oa_tc6_irq_handler()` + `oa_tc6_service()`, edge or level, with the TC6 §8 rules built in |
| Memory | `calloc` of a 47 KB descriptor (with this project's sizes) | Static, caller-owned, about 23 KB by default |
| Dependencies | no-OS SPI, mutex, alloc, delay layers | C99 + `struct oa_tc6_ops` |
| SPI buffers | One buffer used in place for TX and RX | Separate TX/RX buffers, aligned for DMA |
| Control | No echo check: a header-error reply becomes the register value; one register | Echo and complement checks, retries, up to 128 registers |
| Protection | Fixed by the caller; breaks across resets | Detected before and after reset, switched on request |
| Chunk size | 64 only | 8, 16, 32, 64 |
| RX order | Buffer index order | Arrival order (FIFO) |
| RX bounds | `memcpy` not checked | Every copy checked |
| RX out of buffers | Rest of the transfer lost (-ENOBUFS) | Back-pressure; a frame without a slot is skipped, the rest parsed |
| FD | Only for multi-chunk frames; flag not cleared | Every frame |
| Footer parity, HDRB, SYNC | Not checked / not raised | Checked; resend, recovery |
| EXST | Up to 4 control transactions per chunk | Once per transaction, one read and one write for STATUS0+1 |
| TX | Slot freed when copied | Freed after its EV chunk is confirmed; resend on header errors; TX_DONE with a cookie |
| Timestamps | Flags only | RX timestamp stripped and decoded; TX timestamps read and matched to the frame |
| PHY / PLCA | Not in the core | C22/C45 direct and MDIOACC, PLCA helpers |
| Device reset | Not handled | Detected; automatic recovery including vendor set-up |
