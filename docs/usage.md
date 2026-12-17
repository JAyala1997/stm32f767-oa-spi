# Using the CLI

This is the manual for the command line on USART3. For wiring see the [README](../README.md).
For how it works inside see [design.md](design.md).

## Terminal setup

| Setting | Value |
| --- | --- |
| Port | ST-LINK virtual COM port (USART3, PD8/PD9) |
| Speed | 115200 baud, 8 data bits, no parity, 1 stop bit, no flow control |
| Local echo | Off. The firmware echoes what you type |
| Line end sent | CR or CRLF (a LF right after a CR is ignored) |
| Line end received | CRLF (the firmware turns each `\n` into `\r\n`) |

At reset the firmware prints a banner, the FreeRTOS version and the start-up SPI settings, then
the prompt `oa> `. See [flashing.md](flashing.md) for terminal programs.

```
=== stm32f767zi_oa_spi: NUCLEO-F767ZI OA-SPI (OPEN Alliance TC6) CLI ===
SYSCLK 216000000 Hz, HCLK 216000000, PCLK1 54000000, PCLK2 108000000
FreeRTOS V11.1.0: tasks oa/cli/led, heap 98304 bytes
SPI1 PA5/PA6/PB5, CSn PD14, IRQn PD15, RESETn PF12. Default SPI 13500000 Hz, unprotected control, DMA on.
Type 'help'. Start with 'init'.
oa>
```

The firmware runs on FreeRTOS. The console has its own task, and the MAC-PHY is serviced by
another one in the background, so received frames and event reports can appear while you are
typing. They are printed once the console has been quiet for 20 ms, and the prompt and the
half-typed line are then drawn again.

## Line editing

| Key | Action |
| --- | --- |
| Enter (CR, LF or CRLF) | Run the line |
| Backspace (0x08 or 0x7F) | Delete the last character |
| Ctrl-C | Discard the line and print a new prompt. While a `send` or `raw` loop runs, abort it (see below) |
| Up arrow (ESC [ A) | Recall the previous non-empty line. Other arrow keys are ignored |

Other rules:

* Maximum line length is 4599 characters. A full 1514-byte `raw` frame typed as hex fits. When the
  line is full the terminal beeps (BEL) and drops further characters.
* Maximum 40 arguments per line (`error: more than 40 arguments`).
* Only printable ASCII (0x20..0x7E) is accepted. Other control characters are ignored.
* An empty line, or a line whose first word starts with `#`, does nothing. This lets you paste
  scripts with comments:

  ```
  # bring-up script
  init nosync
  wr 4 0x0100 0x1234
  sync on
  ```

  Only a leading `#` makes a comment. Text after a command on the same line is read as arguments,
  so keep comments on their own lines.
* A pasted script is fine up to the speed of the UART. The input buffer holds 2048 bytes and
  `stats` shows `console RX dropped` if it ever overflows. Lines that arrive while a command runs
  (for example during a `send` loop) wait in that buffer and run afterwards; only a Ctrl-C is
  taken out early, to abort the loop.

### Quoting

Arguments are separated by spaces or tabs. A token that starts with `"` runs to the next `"` and
may contain spaces. Escapes inside quotes:

| Escape | Meaning |
| --- | --- |
| `\n` `\r` `\t` | LF, CR, TAB |
| `\\` | backslash |
| `\"` | double quote |
| `\x` (any other) | the character `x` itself |

Quotes are only meaningful as the start of a token: `"hello world"` is one argument, but text glued
to the closing quote (`"abc"def`) or a missing closing quote gives
`error: unterminated or misplaced quote`. Only `send` uses quoted text, as payload.

### Numbers

Numbers are decimal or `0x` hex (C `strtoul` base 0, so a leading `0` means octal). Negative
numbers are rejected. Exceptions: the EtherType, MAC addresses and payload bytes are always hex.

### Errors

If a command rejects its arguments, it prints `usage: <name> <syntax>`. If it returns another
negative value, the CLI prints `error: <name> failed (<code>)`, where the code is a negative errno
(for example -19 ENODEV, -5 EIO, -16 EBUSY, -77 EBADMSG). Commands that need the MAC-PHY print
`MAC-PHY not initialised: run 'init' first` before `init` has succeeded, then
`error: <name> failed (-19)`.

A register reply that fails the protected-mode complement check prints
`MAC-PHY reply failed the protected-mode check: ...` and then `error: <name> failed (-77)`.

## Commands

Notation: `<x>` required, `[x]` optional, `a|b` choice. `help` prints the list.

### init

```
init [prot|noprot] [hz=N] [nosync] [regpoll|footerpoll]
```

Brings up the MAC-PHY. Any previous session is released first, so `init` can be repeated.

| Option | Meaning | Default |
| --- | --- | --- |
| `prot` / `noprot` | Run with control-transaction protection on or off. `init` finds the part's reset default by itself and then switches, see [Protected mode](#protected-mode) | build option `OA_PROTECTED_SPI` (OFF = `noprot`), then the last value used |
| `hz=N` | Highest SPI clock in Hz, at least 100000. The fastest available clock not above N is used | 13500000 (build option `OA_SPI_HZ`), then the last value used |
| `nosync` | Do not set CONFIG0.SYNC at the end | SYNC is set |
| `regpoll` | Read BUFST (register 0x0B) to learn the credits | off |
| `footerpoll` | Take credits from the data-chunk footer | on (the default) |

`prot`, `hz` and the polling method are remembered between `init` calls.

Sequence:

1. Start SPI1 (mode 0, MSB first) at the requested clock.
2. `oa_tc6_init`: soft reset (RESET.SWRESET), wait for STATUS0.RESETC (1000 polls, about 2 s), set
   CONFIG0.ZARFE. This runs in the part's reset-default protection mode; if it fails, `init`
   prints `no answer in ... mode, trying ...` and tries the other mode. Then it prints the mode
   found and, if `prot`/`noprot` asks for the other one, switches CONFIG0.PROTE.
3. Read and print IDVER, PHYID, STDCAP.
4. Set CONFIG0.CPS to 64-byte chunks. Unmask the error interrupts in IMSK0 (TXPEM, TXBOEM,
   TXBUEM, RXBOEM, LOFEM, HDREM).
5. Unless `nosync`: set CONFIG0.SYNC last. The MAC-PHY ignores data chunks until SYNC is set.
6. Read back CONFIG0, clear the driver and application counters, switch the red LED off.

Example:

```
oa> init
SPI1 mode 0, SCK 13500000 Hz (asked <= 13500000), unprotected control, footer credit polling, DMA on
reset default: unprotected control
IDVER  0x........ (TC6 v.......)
PHYID  0x........ (OUI-derived 0x......, model 0x.., rev .)
STDCAP 0x........
CONFIG0 0x........ (SYNC set: ready for frames)
```

Failure:

```
no answer in unprotected mode, trying protected
oa_tc6_init failed (-19): no reset-complete from the MAC-PHY
Check wiring and power, and that the part is not held in reset.
```

If IDVER reads 0 or 0xFFFFFFFF, `init` also prints
`warning: IDVER looks like an idle bus, is MISO connected?`.

The reported SPI clock is what the hardware divider gives, from PCLK2 = 108 MHz:

| Divider | SCK |
| --- | --- |
| 2 | 54 MHz |
| 4 | 27 MHz |
| 8 | 13.5 MHz (default) |
| 16 | 6.75 MHz |
| 32 | 3.375 MHz |
| 64 | 1.6875 MHz |
| 128 | 843.75 kHz |
| 256 | 421.875 kHz (lowest) |

### deinit

```
deinit
```

Releases the driver and SPI1. Prints `OA-TC6 and SPI released`.

### hwreset

```
hwreset [ms]
```

Releases the driver, then pulls RESETn (PF12) low for `ms` milliseconds (1..1000, default 10) and
waits 50 ms. Run `init` afterwards. Has no effect if RESETn is not wired.

```
oa> hwreset
RESETn pulsed low for 10 ms. Run 'init' again.
```

### sync

```
sync on|off
```

Sets or clears CONFIG0.SYNC (a read-modify-write). Prints nothing on success. Use it after
`init nosync` once the vendor set-up is written.

### prot

```
prot on|off
```

Writes CONFIG0.PROTE and switches the driver to the same mode at run time. The next `init`
keeps this mode (it switches the part back to its reset default for the soft reset, then to
this mode again). See [Protected mode](#protected-mode).

```
oa> prot on
control transactions now protected
```

### dma

```
dma [on|off]
```

Switches SPI DMA for the data transfers. With DMA on, every SPI message of 64 bytes or more (the
data chunks) is moved by DMA2 while the calling task (usually the OA task) sleeps. DMA is used
for messages of 64 to 1632 bytes once the scheduler runs. Register access (control transactions of
at most 16 bytes) is always polled. With DMA off, all transfers are polled by the CPU. The start-up
value comes from the build option `OA_SPI_DMA` (default ON). No argument shows the state. The
setting takes effect with the next transfer: no `init` is needed.

```
oa> dma
SPI DMA on (transfers of 64 bytes or more; register access stays polled)
oa> dma off
SPI DMA off (transfers of 64 bytes or more; register access stays polled)
```

`stats` shows how many transfers went each way. Use `dma off` to rule out DMA when you chase an
SPI problem.

### regs

```
regs
```

Dumps the standard registers in MMS 0: IDVER (0x0000), PHYID (0x0001), STDCAP (0x0002),
RESET (0x0003), CONFIG0 (0x0004), CONFIG1 (0x0005), CONFIG2 (0x0006), STATUS0 (0x0008),
STATUS1 (0x0009), BUFST (0x000B), IMSK0 (0x000C), IMSK1 (0x000D).

```
oa> regs
  IDVER    0x0000 = 0x........
  PHYID    0x0001 = 0x........
  ...
  IMSK1    0x000d = 0x........
```

### rd

```
rd <mms> <addr> [count]
```

Reads `count` consecutive registers (1..256, default 1) starting at address `addr` in memory map
selector `mms` (0..15). `addr` is 0..0xFFFF.

```
oa> rd 0 0x0004
MMS0  0x0004 = 0x........
oa> rd 4 0x0000 3
MMS4  0x0000 = 0x........
MMS4  0x0001 = 0x........
MMS4  0x0002 = 0x........
```

### wr

```
wr <mms> <addr> <value>
```

Writes one 32-bit register. Prints nothing on success. This is the way to do vendor set-up.

```
oa> wr 4 0x0000 0x........
```

### phy

```
phy <reg> [value]
```

Clause 22 PHY register `reg` (0..31) through the standard PHY window of the MAC-PHY (MMS 0, addresses 0xFF00 to 0xFF1F). With a value
(0..0xFFFF) it writes. Without, it reads.

```
oa> phy 2
PHY reg 2 = 0x....
```

### mac

```
mac [aa:bb:cc:dd:ee:ff]
```

Shows or sets the source MAC address that `send` puts in the frame. The default is
`02:00:00:f7:67:01` (locally administered, unicast). It does not change the MAC-PHY's own address
filter. Separators `:` `-` `.` `_` are all accepted.

```
oa> mac
source MAC 02:00:00:f7:67:01 (used by 'send'; the MAC-PHY's own address filter is not changed)
```

### send

```
send <dst|bc> <type> [payload ...] [n=N] [gap=ms] [len=L] [seq]
```

Builds an Ethernet frame (destination, source, EtherType, payload) and sends it.

| Argument | Meaning | Default |
| --- | --- | --- |
| `dst` | Destination MAC, or `bc` / `broadcast` for ff:ff:ff:ff:ff:ff | required |
| `type` | EtherType as 4 hex digits: `88b5`, `0800`, `0x0800` | required |
| `payload` | Any number of tokens. A `"quoted text"` token is sent as ASCII. Any other token is hex bytes (`de:ad:be:ef`, `deadbeef`, `0xdeadbeef`). Separators `: - . _` are allowed. A single digit between separators is one byte (`a:b` = `0a 0b`) | empty |
| `n=N` | Number of frames, at least 1 | 1 |
| `gap=ms` | Wait between frames, in ms | 0 |
| `len=L` | Pad the frame up to L bytes (14..1514, without FCS) with the pattern 00 01 02 ... after the payload. Has no effect if the frame is already longer | off |
| `seq` | Insert a 4-byte big-endian frame counter (0, 1, 2 ...) in front of the payload, updated per frame | off |

The options and payload tokens can be mixed in any order after `type`. Frame rules are in
[Frame format](#frame-format).

Before the first frame, `send` prints a one-line summary. With `n` greater than 1 it prints
`queued X/N frames in T ms` at the end.

```
oa> send bc 88b5 "hello"
TX   60 bytes  02:00:00:f7:67:01 > ff:ff:ff:ff:ff:ff  type 0x88b5
oa> send 02:11:22:33:44:55 88b5 de:ad:be:ef len=200 n=1000 gap=1 seq
TX  200 bytes  02:00:00:f7:67:01 > 02:11:22:33:44:55  type 0x88b5
queued 1000/1000 frames in .... ms
```

The OA task keeps servicing the MAC-PHY during a long send, and received frames are printed
between frames and during the `gap` wait. Press Ctrl-C to abort between frames (it prints `^C`). Note that this check reads and
discards all pending console input.

If no TX buffer frees up within 500 ms, `send` stops:
`frame <i>: no free TX buffer for 500 ms (MAC-PHY not taking data: SYNC set? link up?)`.

### raw

```
raw <hex bytes ...> [n=N] [gap=ms]
```

Sends the bytes exactly as given, starting with the destination MAC. At least 14 bytes (the
Ethernet header). Tokens are hex bytes as for `send` payload. `n` and `gap` work as in `send`.
There is no `seq`, `len` or quoted text. Same padding to 60 bytes as `send`.

```
oa> raw ffffffffffff 020000f76701 88b5 48656c6c6f
TX   60 bytes  02:00:00:f7:67:01 > ff:ff:ff:ff:ff:ff  type 0x88b5
```

If a value is 1500 or less, the summary shows `len` instead of `type`.

### rx

```
rx [off|on|hex|full]
```

Selects how received frames are printed. Without an argument it shows the current mode.
Default is `on`.

| Mode | Output per frame |
| --- | --- |
| `off` | Nothing (frames are still counted) |
| `on` | One summary line |
| `hex` | Summary plus a hex dump of the first 64 bytes |
| `full` | Summary plus a hex dump of the whole frame |

```
oa> rx hex
rx printing: hex
RX  100 bytes  02:11:22:33:44:55 > 02:00:00:f7:67:01  type 0x88b5
  0000: .. .. .. .. .. .. .. .. .. .. .. .. .. .. .. ..
  0010: ...
  ... 36 more bytes
```

Details: `RX(FD)` means the MAC-PHY flagged the frame as invalid. The driver only sets this flag
for frames longer than one 64-byte chunk, so a frame of 64 bytes or less never shows it. If the footer carries vendor-specific
bits or a receive timestamp, a line `  vs=<n> rtsa=<n> rtsp=<n>` follows. Frames from the MAC-PHY
may include the 4-byte FCS, depending on the part (see [Frame format](#frame-format)); the length printed is what the driver delivered.

### poll

```
poll [on|off|<ms>]
```

Controls the automatic servicing of the MAC-PHY by the OA task (see
[design.md](design.md#the-oa-task)). The task always runs on each IRQn falling edge and after
each queued frame, and keeps going while IRQn is low. `on` and `off` enable and disable it. A number sets the
fallback poll period in ms and enables it. `0` means service on IRQn only. The default is on, every
10 ms. No argument shows the state.

```
oa> poll 0
auto service: on, on IRQn only
oa> poll 10
auto service: on, on IRQn + every 10 ms
```

`poll off` prints `auto service: off (use 'svc'; 'send' services by itself)`.

With `poll off` the OA task does nothing, not even on IRQn, and you drive everything with `svc`.
Frames you `send` still go out, since `send` then services the driver itself. Received frames
only appear after `svc` or `send`.

### svc

```
svc [n]
```

Runs `n` service cycles by hand (1..64, default 1). Each cycle does all pending SPI data traffic
and then drains received frames. Prints the credits afterwards.

```
oa> svc
credits: TX 0 chunks, RX 0 chunks
```

### stats

```
stats [clear]
```

Prints the counters. `stats clear` clears them and switches the red LED off.

```
oa> stats
oa_tc6: tx 10 frames / 600 bytes, rx 0 frames / 0 bytes
        rx dropped: 0 FD (invalid), 0 no buffer; EXST footers 0
app:    queued 10, gave up 0 (no TX buffer), rx handled 0 (0 FD, 0 not printed: queue full)
        service cycles ..., failed 0 (last 0), IRQn edges ..., console RX dropped 0
SPI:    ... polled, ... DMA transfers, 0 errors (SPI1 reset)
events: ...
```

| Counter | Meaning |
| --- | --- |
| `oa_tc6: tx/rx` | Frames and bytes the driver moved over SPI |
| `rx dropped ... FD` | Frames the footer marked as invalid |
| `rx dropped ... no buffer` | Frame arrived while all 25 RX buffers were in use (should not happen, see [design.md](design.md#the-oa-task)) |
| `EXST footers` | Data footers with the extended status bit set |
| `queued` | Frames put in the TX queue by the CLI |
| `gave up` | Frames abandoned because no TX buffer freed in 500 ms |
| `rx handled (.. FD, .. not printed)` | Frames taken from the driver. `not printed` counts frames that did not fit in the 8 KB print queue (the console was too slow); they were still received |
| `service cycles ... failed` | Calls of `oa_tc6_thread` (by the OA task, `svc` or `send`), and how many returned an error (last code) |
| `SPI: polled, DMA` | SPI messages moved by the CPU and by DMA. Register access is always polled |
| `SPI: errors` | SPI transfers that timed out, overran or hit a DMA error. Each one resets SPI1 |
| `IRQn edges` | Falling edges counted on PD15 |
| `console RX dropped` | UART bytes lost to overrun or a full input buffer |
| `events:` | Non-zero event counters, by short name (RX, TX, TXPE, TXBOE, TXBUE, RXBOE, LOFE, HDRE). Each counts service cycles in which the event happened, not occurrences: `RX=`/`TX=` are not frame counts (use the `oa_tc6:` line) |

### status

```
status
```

Prints the driver, pin and register state.

```
oa> status
MAC-PHY: initialised, SPI 13500000 Hz, unprotected control, DMA on, IRQn high, source MAC 02:00:00:f7:67:01
auto service on (10 ms), rx printing mode 1
CONFIG0 0x........ (SYNC 1, PROTE 0, TXFCSVE 0), STATUS0 0x........, BUFST 0x........ (TXC ., RCA .)
footer flags:  sync=1 exst=0 hdrb=0
```

`IRQn LOW (asserted)` means the MAC-PHY has something for the host. The rx printing mode is a
number: 0 off, 1 on, 2 hex, 3 full. The footer flags line says `(no data transfer yet)` before the
first data transfer. `status` reads the latched flags without clearing them.

### tasks

```
tasks
```

Shows each task's stack size and the least free stack it has ever had (the high-water mark), and
the FreeRTOS heap. A minimum close to 0 means the stack is too small: increase it in `app.c`. A
real overflow stops the firmware with `FATAL: stack overflow in task <name>`.

```
oa> tasks
  oa   stack  768 words, never-used minimum  ... words
  cli  stack 1536 words, never-used minimum  ... words
  led  stack  128 words, never-used minimum  ... words
  heap ..... bytes free, minimum ever ..... of 98304
```

The heap holds the task stacks, the 8 KB RX print queue and, after `init`, the `oa_tc6`
descriptor (about 46 KB, mostly its 25 RX frame buffers).

### help

```
help
```

Prints all commands with their syntax.

## Bring-up procedure

Do this in order the first time you connect a part.

1. **Check the wiring** against the [README table](../README.md#wiring). Power the MAC-PHY. Check
   with a meter or scope that SCLK, MOSI, MISO, CSn and IRQn reach the right pins.
2. **Pick the protection mode.** `init` finds the part's reset default by itself and prints it
   (`reset default: ...`). Use `init prot` to run protected, `init noprot` (the default) to run
   unprotected.
3. **Run `init`.** It must print IDVER, PHYID, STDCAP and `CONFIG0 ... (SYNC set ...)`.
   If you need vendor writes before traffic, use `init nosync`.
4. **Dump the registers** with `regs`. Look at STATUS0 and IMSK0.
5. **Check IDVER and PHYID.** IDVER must not be 0 or 0xFFFFFFFF. The value must be the one in the
   data sheet (the low byte is the TC6 version). PHYID must show the part's OUI and model. If
   they are wrong, fix the wiring before going on, see [Troubleshooting](#troubleshooting).
6. **Vendor set-up** (only if the part needs it, with SYNC still clear):

   ```
   init nosync
   wr <mms> <addr> <value>     # PLCA, PHY tuning, MAC address filter ... from the data sheet
   wr <mms> <addr> <value>
   sync on
   ```

   The ADA2457 needs such writes. They are not built in: use `wr` or add them to `cmd_init()`.
7. **Send a frame.** `rx on` (default), then `send bc 88b5 "hello"`. Look at the link partner or a
   capture. `stats` must show `queued 1` and `tx 1 frames`.
8. **Receive.** Send a frame from the partner. A line `RX ...` must appear. Use `rx hex` for the
   bytes.
9. **Look at `stats` and `status`.** No `[event]` lines, `failed 0`, `SPI: ... 0 errors`.
   Then try load: `send bc 88b5 len=1000 n=1000 gap=1 seq`.

## Frame format

* **No FCS.** Give the frame without its CRC. The MAC-PHY appends the FCS on transmit while
  CONFIG0.TXFCSVE is 0 (its reset value, and not written by this firmware). `status` shows the
  TXFCSVE bit. Received frames may include the 4-byte FCS, depending on the part: their length
  then counts it.
* **Minimum 60 bytes.** Shorter frames are zero-padded up to 60 bytes. With the FCS this makes the
  64-byte Ethernet minimum.
* **Maximum 1514 bytes** (14-byte header plus 1500 payload), without FCS. `len=` and the payload
  are checked against it. (The driver's frame buffers are 1536 bytes, so received frames with
  FCS or a VLAN tag fit.)
* **EtherType in hex**, exactly 4 digits (an optional `0x` before them): `88b5`, `0800`,
  `0x86dd`. `800` is rejected. Values up to 0x05DC are lengths and the
  summary then says `len` instead of `type`.
* `send` builds destination, source (see `mac`) and EtherType. `raw` sends what you give.
* The frame size you ask for is the size on the wire before FCS, except that anything under 60 is
  padded to 60.

## Protected mode

OA-SPI has an optional protection for control (register) transactions: each data word is followed
by its bitwise complement, and the header has a parity bit. The MAC-PHY and the driver must agree,
or register access fails: `init` fails (no reset-complete, or the complement check), or
registers read back wrong.

* `init` starts with a soft reset, after which the part is in its **reset-default** mode (from
  the data sheet, sometimes a pin strap). `init` tries the reset default it saw last (at first
  the build option `OA_PROTECTED_SPI`) and, if the part does not answer, the other mode. It
  prints `reset default: protected|unprotected control`.
* `init prot` or `init noprot` is the mode to **run** in. If it differs from the reset default,
  `init` switches CONFIG0.PROTE at the end. Without either, the last mode used is kept (at first
  `OA_PROTECTED_SPI`).
* `prot on|off` writes CONFIG0.PROTE in the current mode and then switches the driver, at run
  time. A later `init` keeps that mode.
* A part that is not connected "answers" in unprotected mode (MISO reads all ones), so a failed
  protected attempt followed by an unprotected "success" with IDVER 0xFFFFFFFF means no part.
* Data transfers are not affected.

## Event and error reports

The CLI reports new events at most once per second, when the console is idle. The red LED (LD3) turns on with each report.

```
[event] HDRE (header error) x3 (total 3)
[error] oa_tc6_thread failed x2, last -5
```

| Event | Meaning |
| --- | --- |
| TXPE (TX protocol error) | MAC-PHY found a protocol error in the TX data it was sent |
| TXBOE (TX buffer overflow) | Host sent more data than the TX buffer holds |
| TXBUE (TX buffer underflow) | A frame started but the buffer ran dry before it ended |
| RXBOE (RX buffer overflow) | The MAC-PHY dropped received data: the host was too slow |
| LOFE (loss of frame) | Frame data lost (the host did not read in time) |
| HDRE (header error) | The MAC-PHY received a chunk header with a parity or format error |

RX and TX events are counted in `stats` but never reported. `[error] oa_tc6_thread failed` means a
service cycle returned a negative errno (typically -5, an SPI transfer failed). The IMSK0 bits for
TXPE, TXBOE, TXBUE, RXBOE, LOFE and HDRE are unmasked by `init`. The driver reads and clears
STATUS0 and STATUS1 itself when a footer has EXST set.

LED summary: green toggles every 500 ms (alive), blue toggles per frame sent or received, red is
on after an error report until `init` or `stats clear`. A red LED blinking at about 5 Hz is a
fatal error: any `FATAL: ...` message (clock or UART set-up, CPU fault, stack overflow, heap
exhausted, `configASSERT`), or a failed HAL assert in Debug builds, which also prints the file and
line.

## Troubleshooting

| Symptom | Likely cause | What to do |
| --- | --- | --- |
| `SPI init failed` | Bad init parameters (cannot happen from the CLI) | Report it |
| `oa_tc6_init failed (-19)`: no reset-complete (after about 2 s) | MISO stuck low, MAC-PHY held in reset, part protected but `noprot` given | Check power and the six wires. Try `init prot`. Try `hwreset` and `init`. Try a slower clock: `init hz=1000000` |
| `protected-mode check` message, then `error: init failed (-77)` | `prot` given but the part answers unprotected, or MISO floating | Try `init noprot`. Check MISO and the supply |
| `init` "succeeds" with IDVER 0xFFFFFFFF and the idle-bus warning | MISO floating (pulled up by the MCU), CSn not reaching the part, or part not powered. In `noprot` mode the driver cannot tell: all-ones has STATUS0.RESETC set | Check MISO, SCLK and CSn (PD14) with a scope. Check the supply |
| IDVER 0x00000000 | MISO stuck low (but then `init` normally fails with -19 first) | Check MISO |
| IDVER has odd or changing values | Clock too fast for the wiring, loose wire | `init hz=3000000`. Shorten the wires |
| `init` works but `rd`/`wr` print the `protected-mode check` message (-77) or return wrong data | Protection mismatch after a mode change | Use `init prot` or `init noprot` to match the part |
| `no free TX buffer for 500 ms` | MAC-PHY not accepting data: SYNC clear, no TX credits, link not up, or the part needs vendor set-up | `status`: CONFIG0 SYNC must be 1, check TXC in BUFST. Do the vendor set-up. Use `sync on` |
| Frames sent but nothing received | Link or PLCA not set up, address filter blocks the frame, partner silent | Check `phy 1` and the part's status registers. Disable the MAC address filter with `wr`. `rx on`. Check `IRQn edges` in `stats` |
| `rx` prints nothing but `IRQn edges` rise | `rx off`, or servicing off | `rx on`, `poll on` |
| IRQn stays LOW in `status` | Unserviced event, or EXST is stuck | `svc 4`, `regs`, read STATUS0. Check IMSK0 |
| IRQn edges stay 0 while frames arrive | IRQn not wired | Not fatal: the 10 ms poll covers it. Wire PD15 for low latency |
| `[event] HDRE` | Chunk header parity or format error: noise, clock too high, or protection mismatch | Slower clock, shorter wires, check `prot` |
| SYNC lost (`status` shows SYNC 0 / `sync=0`), frames stop | Reset of the part, or SYNC never set. The driver raises no event for this | `sync on`, or `init` again after a hardware reset |
| `[event] RXBOE`, `LOFE`, `no buffer` count | Host too slow, burst larger than 6 buffered frames | Check IRQn is wired (`IRQn edges`), higher SPI clock, `poll 1`, `dma on` |
| `not printed: queue full` rises | The console (115200 baud) is slower than the frames | Nothing is lost on the link. `rx off` or `rx on` instead of `hex`/`full` for load tests |
| `[event] TXBUE` / `TXBOE` / `TXPE` | SPI errors during a frame, or a TX handling mismatch | Check `SPI: errors` in `stats` and the wiring. Lower the clock. Try `dma off` |
| `SPI: errors` rise only with DMA | DMA set-up problem | `dma off` works around it. Report it with `stats` output |
| `console RX dropped` rises | Pasted text arrives faster than the CLI consumes it, or the CLI task was busy printing | Paste slower, or send smaller scripts. Avoid pasting during a `send` loop |
| Printed RX order differs from arrival order | Known driver behaviour, see [design.md](design.md#known-limitations) | Use `seq` and compare the counters |
| No prompt at all | Wrong COM port, wrong speed, board in reset | 115200 8N1 on the ST-LINK port. Press the black reset button |
| Red LED blinks fast, nothing on the console | Fatal error before the console was up (clock set-up) | Reflash. Both builds print `FATAL: <reason>` once USART3 is initialised; Debug also checks HAL parameters |
| `FATAL: stack overflow in task <name>` | That task's stack is too small | Increase its `*_TASK_STACK` in `app.c`. Check with `tasks` |
| `FATAL: FreeRTOS heap exhausted` | `configTOTAL_HEAP_SIZE` too small for the stacks, queue and `oa_tc6` | Increase it in `App/Inc/FreeRTOSConfig.h` |
| `FATAL: configASSERT <file>:<line>` | A FreeRTOS API misuse caught by the kernel | Report it with the file and line |
