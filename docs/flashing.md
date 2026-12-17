# Flashing and serial terminal

The board is a **NUCLEO-F767ZI** with the on-board ST-LINK/V2-1. The firmware image is
`build/Debug/stm32f767zi_oa_spi.elf` (or `build/Release/...`). Build it first, see
[building.md](building.md).

| Item | Value |
| --- | --- |
| MCU | STM32F767ZI (Cortex-M7, 216 MHz) |
| Flash base | `0x08000000` (2 MB), see [STM32F767ZITx_FLASH.ld](../STM32F767ZITx_FLASH.ld) |
| Files | `.elf` (pyOCD), `.bin` (drag and drop, raw binary at 0x08000000), `.hex` (CubeProgrammer) |
| pyOCD target | `stm32f767zi`, built into pyOCD (set in [pyocd.yaml](../pyocd.yaml)) |
| Probe | ST-LINK/V2-1, USB `0483:374b`, port CN1 |

Use the ST-LINK USB connector (CN1), not the user USB connector. The same cable carries the virtual
COM port for the CLI.

## Windows: drag and drop

The simplest way, with no extra software or admin rights. The ST-LINK shows up in Windows as a USB
drive named `NOD_F767ZI`. Copying a `.bin` onto it programs the chip at `0x08000000` and resets the
board.

```powershell
Copy-Item build\Debug\stm32f767zi_oa_spi.bin E:\   # use the drive letter of NOD_F767ZI
```

The drive disconnects and comes back after a few seconds. If a `FAIL.TXT` file appears on it, the
programming failed, and the file says why. The firmware starts at once: the green LED (LD1) toggles
every 500 ms.

## Windows: STM32CubeProgrammer

1. Connect with the ST-LINK port, mode "Normal" (or "Under reset" if connecting fails).
2. Open `build/Debug/stm32f767zi_oa_spi.hex` (or the `.elf`). For the `.bin`, set the address to
   `0x08000000`.
3. Click "Download", then reset the board.

Close any serial terminal first if it fails to connect. Only one tool can own the ST-LINK debug
interface at a time (the virtual COM port is separate and stays usable).

## WSL: pyOCD

WSL2 does not see USB devices on its own. `usbipd-win` forwards the ST-LINK into WSL. (WSL is
currently unavailable on this PC. Use the Windows methods above here.)

### 1. Attach the probe

Plug the board into the PC, then in a Windows PowerShell:

```powershell
usbipd list
```

Find the ST-LINK (VID:PID `0483:374b`) and note its `BUSID` (for example `2-3`).

Once per board (Administrator PowerShell):

```powershell
usbipd bind --busid 2-3
```

Every time you plug the board in (normal PowerShell, WSL running):

```powershell
usbipd attach --wsl --busid 2-3
```

Add `--auto-attach` to re-attach after every replug. While the probe is attached to WSL, Windows
cannot see it: STM32CubeProgrammer and the `COMx` port disappear. Give it back with
`usbipd detach --busid 2-3`.

### 2. Allow non-root access (once per WSL install)

```bash
sudo tee /etc/udev/rules.d/49-stlink.rules >/dev/null <<'EOF'
# ST-LINK/V2-1 (Nucleo), ST-LINK/V3
SUBSYSTEMS=="usb", ATTRS{idVendor}=="0483", ATTRS{idProduct}=="374b", MODE="0666", TAG+="uaccess"
SUBSYSTEMS=="usb", ATTRS{idVendor}=="0483", ATTRS{idProduct}=="374e", MODE="0666", TAG+="uaccess"
SUBSYSTEMS=="usb", ATTRS{idVendor}=="0483", ATTRS{idProduct}=="374f", MODE="0666", TAG+="uaccess"
SUBSYSTEMS=="usb", ATTRS{idVendor}=="0483", ATTRS{idProduct}=="3753", MODE="0666", TAG+="uaccess"
EOF
sudo service udev restart        # or: sudo udevadm control --reload-rules
sudo udevadm trigger
```

Then detach and re-attach the probe. Check it with `pyocd list`.

### 3. Flash

```bash
pyocd flash build/Debug/stm32f767zi_oa_spi.elf
```

From the project root `pyocd.yaml` supplies the target. pyOCD reads the ELF, erases the sectors it
needs, programs, verifies and resets. Useful variations:

```bash
pyocd flash -t stm32f767zi build/Release/stm32f767zi_oa_spi.elf       # Release build
pyocd flash -t stm32f767zi --erase chip build/Debug/stm32f767zi_oa_spi.elf
pyocd flash -t stm32f767zi --base-address 0x08000000 build/Debug/stm32f767zi_oa_spi.bin
pyocd flash -t stm32f767zi --no-reset build/Debug/stm32f767zi_oa_spi.elf
pyocd reset -t stm32f767zi
pyocd erase -t stm32f767zi --chip
```

With more than one probe, select one with `--uid <PROBE_UID>` from `pyocd list`.

### Debugging (optional)

```bash
pyocd gdbserver -t stm32f767zi
# second shell:
gdb-multiarch build/Debug/stm32f767zi_oa_spi.elf -ex "target extended-remote :3333"
```

The Debug build is `-O0 -g3`, so variables are visible. A breakpoint stops SPI traffic in the
middle of a transfer: CSn may stay low and the MAC-PHY can report a header error or lose SYNC.
Run `init` again after a debug stop.

## Serial terminal

The CLI is on USART3, which the ST-LINK bridges to a virtual COM port.

| Setting | Value |
| --- | --- |
| Speed | 115200 baud |
| Format | 8 data bits, no parity, 1 stop bit (8N1) |
| Flow control | none |
| Local echo | **off** (the firmware echoes) |
| Line end sent | CR or CRLF |

Find the port: Windows Device Manager, "STMicroelectronics STLink Virtual COM Port" (`COMx`). In WSL
(with the probe attached) it is usually `/dev/ttyACM0`.

Programs:

```powershell
# Windows: PuTTY, Tera Term, or any terminal. Example with PuTTY:
putty -serial COM5 -sercfg 115200,8,n,1,N
```

```bash
# WSL / Linux
python3 -m serial.tools.miniterm /dev/ttyACM0 115200
picocom -b 115200 /dev/ttyACM0
```

Notes:

* Press the black RESET button (B2) after opening the port to see the banner.
* The terminal must send CR or CRLF on Enter. A terminal that sends only LF also works.
* Pasting a long script works, but the UART is slow: 115200 baud is about 11.5 KB/s, and every
  character is echoed. See [usage.md](usage.md#line-editing).
* Ctrl-C is sent as a normal character (0x03). Make sure the terminal does not capture it for
  copy. In `miniterm`, Ctrl-] quits.

## Troubleshooting

**No prompt after flashing.** Check the port number and 115200 8N1. Press RESET. Check that the
right ST-LINK is selected if several are connected. If LD3 (red) blinks fast, a fatal error
happened at start-up: both builds print `FATAL: <reason>` on USART3 if the console was up; the Debug build also checks the HAL parameters.

**Drag and drop does nothing, or `FAIL.TXT` appears.** Read `FAIL.TXT`. Try the `.bin` of the same
build again. If it keeps failing, use STM32CubeProgrammer with "Under reset", or `pyocd erase`.

**`pyocd list` shows no probes.** Use the ST-LINK port (CN1) and a data cable. In PowerShell,
`usbipd list` must show the ST-LINK as `Attached`. In WSL, `lsusb | grep 0483` must list it.
If it does but pyOCD cannot open it, the udev rule is missing (try `sudo pyocd list`).

**`No ACK received` / connects only sometimes.** Attach under reset:

```bash
pyocd flash -t stm32f767zi --connect under-reset build/Debug/stm32f767zi_oa_spi.elf
```

If that fails, hold RESET, start the command, and release RESET about a second later.

**The probe is busy.** Close STM32CubeIDE, STM32CubeProgrammer and any running `pyocd gdbserver`.
