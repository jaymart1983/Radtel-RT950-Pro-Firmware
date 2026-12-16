# RT-950 Pro Custom Firmware

Open-source bare-metal firmware for the **Radtel RT-950 Pro** handheld radio.

**Target**: Artery AT32F403A (ARM Cortex-M4F @ 120 MHz, 1 MB flash, 96 KB SRAM)

## Repository Layout

| path | contents |
|---|---|
| `src/`, `include/`, `Makefile` | the firmware, built as a sequence of test ladder rungs |
| `tools/` | flashing over cable and Bluetooth, CPS, BTF encryption, register verification, the web config tool |
| `docs/` | hardware findings; `docs/status.md` records what is verified on the radio |
| `research/` | reverse engineering notes, Ghidra scripts, the function catalogue and the channel plan tools |

`research/` was previously a separate repository, `jaymart1983/rt950-pro-re`, and
was merged here with its history so findings and firmware stop drifting apart.
Its own `STATUS.md` and `FINDINGS.md` are the place to start for the analysis
side; see [research/README.md](research/README.md).

## Status

> [!WARNING]
> Work in progress. The radio receives, can be flashed over Bluetooth, and has a
> working operating screen, but this is bring-up firmware, not a daily driver. It
> does not transmit.

Development follows a test ladder: each rung is built, flashed, and verified on
real hardware before it counts as passed. Rungs 1-5 have passed. Rung 7 is the
operating firmware and is in hardware testing. Rungs 8 and 9 are built and
waiting on their hardware tests. [docs/status.md](docs/status.md) is the detailed
record.

| # | Rung | Proves | State |
|---|---|---|---|
| 1 | Scheduler + inputs | Tasks dispatch; keypad and encoder produce events | Passed |
| 2 | Display from events | The event path drives the screen | Passed |
| 3 | Channel store | 990-channel table decodes against known values | Passed |
| 4 | VFO + settings | Wear-levelled config reads back real frequencies | Passed |
| 5 | Receiver | Tunes a real channel; audible audio from a real transmission | Passed |
| 6 | Operating screen | A drivable radio built only on verified code | Superseded by rung 7 |
| 7 | Full operation | VFO and memory, three radios, menus, channels, zones, scan, naming | In hardware testing |
| 8 | Tone squelch | CTCSS enable, rejection of the wrong tone, the detect flag | Built, not yet tested |
| 9 | Factory calibration | The calibration region is present and decodes; read only | Built, not yet tested |

### Confirmed On Hardware

- **Display**: ST7789V 240x320 over 8080 parallel; fonts read from SPI flash
  (all column-major), including the three CJK faces
- **Inputs**: keypad, rotary encoder (EXTI both-edge quadrature), side keys,
  power knob
- **SPI flash**: full 4 MB map; channel table, VFO records, settings, fonts
- **Receiver**: BK4829 tunes and demodulates real traffic with audible audio. The
  RF relay and LNA for the band (PE13 UHF, PE12 VHF, PB0) are selected on every
  tune; without them register 0x67 reads zero and nothing is heard
- **Bluetooth**: firmware flashing over BLE, 27 KB in 7-8 s, no cable
- **Power saving**: backlight and keypad illumination blank on an idle timeout;
  green LED heartbeat while dark
- **In-app updater**: reflash from the running application, over cable or BLE

### Known Issues

- **Switching the radio off under this firmware has drained a full battery
  overnight.** The bootloader leaves the watchdog running, it keeps running in
  sleep, and each watchdog reset booted the radio fully before it noticed the
  switch was off. A fix is in: the radio now goes straight back to sleep at the
  top of boot and stretches the watchdog to its longest period. It has not been
  verified on hardware, so until it is, do not leave this firmware on a radio
  with the battery in.
- Tone squelch register values come from disassembly of the OEM firmware and have
  not yet been tested on the radio (rung 8)
- AGC and calibration registers are hardcoded where the OEM loads per-radio
  calibration from flash
- The in-app updater buffers the whole image in RAM, so firmware larger than
  64 KB cannot be flashed through it
- Case runs warm after extended use
- FONT_DISPLAY base address unconfirmed
- SI4732 identity unresolved (PN reads 0x3F)

### Not Started

- **Transmit.** No rung keys the PA: it is legally regulated, it can damage a PA
  driven into a bad load, and the calibration data that gives power settings
  their meaning has not been validated. TX gets its own rung, entered
  deliberately, after receive is fully trusted.
- Bluetooth audio streaming (data bridge only)
- Voice prompts (tone patterns only)

### Larger Untested Surface

A great deal of application code exists from earlier work -- APRS, DTMF, DCS,
GPS, SI4732, cross-band repeat, spectrum analyzer, and the original menu and
scanner modules. It compiles and is roughly code-complete, but it has not been
through the ladder and should be treated as unverified until it has.

### Example Hardware Test

![Example Test](docs/screenshots/screenshot_1.jpg)

## Vendor Firmware

Radtel's own firmware images are **not included in this repository**, and the
`binary/` directory is ignored. Those images, the bootloader dump and the
decrypted builds are Radtel's property; forking a GPL project does not grant
the right to redistribute them.

The reverse-engineering notes throughout this tree still cite them by version
and address. That is deliberate and is a different thing -- describing what a
binary does is our own work; shipping the binary is not.

If you need a stock image (to restore the radio, or to follow the RE notes),
get it from Radtel's own updater, `RT-950_EnUPDATE.exe`, and place it wherever
you like. Nothing in the build depends on it.

## Building

### Prerequisites

- `arm-none-eabi-gcc` (12.x or later)
- `python3` with `pyserial`
- `make`

### Build

```bash
make                  # Build release firmware
make DEBUG=1          # Build with debug UART output
make btf              # Generate encrypted .BTF for upload
make btf DEBUG=1      # Generate debug .BTF
make size             # Print flash/RAM usage
make clean            # Remove build artifacts
```

### Upload to Radio

Over the cable:

```bash
# Normal upload (auto-enters bootloader via PROGRAMBT9000U handshake)
python3 tools/firmware_upload.py upload /dev/ttyUSB0 build/rt950-custom.BTF -v

# Radio already in bootloader (side buttons held at power-on)
python3 tools/firmware_upload.py upload /dev/ttyUSB0 build/rt950-custom.BTF --ptt -v

# Reset back to stock firmware.
# The OEM .BTF is not distributed here -- see "Vendor firmware" below.
python3 tools/firmware_upload.py upload /dev/ttyUSB0 /path/to/RT_950Pro_stock.BTF --ptt -v
```

### Upload over Bluetooth

No cable. A 27 KB image takes 7-8 seconds. The radio must already be running
firmware with the in-app updater -- the bootloader itself has no BLE.

```bash
python3 tools/firmware_upload_ble.py scan
```

```bash
python3 tools/firmware_upload_ble.py upload <address> build/rt950-custom.BTF
```

**macOS needs a signed bundle for this.** CoreBluetooth kills any process whose
Info.plist lacks `NSBluetoothAlwaysUsageDescription`, with SIGABRT and no Python
traceback -- it looks like a crash, not a permissions refusal. Build the wrapper
once:

```bash
sh tools/make_ble_app.sh
```

Then grant Bluetooth to "BLEPython" in System Settings > Privacy & Security,
and launch through it (the bundle must go through LaunchServices, not be exec'd
directly, or macOS attributes the request to the parent process):

```bash
open -a ~/.rt950/BLEPython.app --args $PWD/tools/firmware_upload_ble.py upload <address> build/rt950-custom.BTF
```

Output goes to `~/.rt950/ble.log`, because LaunchServices detaches stdout.

See [docs/bluetooth.md](docs/bluetooth.md) for the protocol, the baud-selector
mapping, and why chunk size is not a tuning knob.

### Hardware Tests

```bash
make test TEST=1   # Backlight blinky
make test TEST=2   # UART echo (GPS + BT)
make test TEST=3   # LCD color bars
make test TEST=4   # BK4829 chip ID read
make test TEST=5   # SI4732 revision read
make test TEST=6   # SPI flash JEDEC ID
make test TEST=7   # ADC battery + audio
make test TEST=8   # DAC 1 kHz tone
make test TEST=9   # Keypad + encoder scan
make test TEST=10  # GPS NMEA display
make test TEST=11  # Full system diagnostic
```

### Output Files

| File | Description |
|------|-------------|
| `build/rt950-custom.elf` | Linked ELF with debug symbols |
| `build/rt950-custom.bin` | Raw binary for flashing |
| `build/rt950-custom.hex` | Intel HEX for flashing |
| `build/rt950-custom.BTF` | Encrypted firmware for upload |

## Memory Layout

```
Flash:
  0x08000000  OEM Bootloader (12 KB, permanent)
  0x08003000  Custom firmware starts here <- linker ORIGIN
  0x08100000  End of flash (1 MB)

SRAM:
  0x20000000  .data + .bss + heap
  0x20017BB0  Stack top (matches OEM)
  0x20018000  End of SRAM (96 KB)
```

The bootloader only checks that `[0x08003000]` is a valid SRAM address.
**No CRC, no signature** - custom firmware is flashable via the standard OEM update tool.

## Tools

| Tool | Description |
|------|-------------|
| `tools/firmware_upload.py` | Upload .BTF firmware to radio via serial |
| `tools/encrypt_btf.py` | Encrypt/decrypt BTF firmware files |
| `tools/cps_flash.py` | Read/write radio configuration via CPS protocol |
| `tools/firmware_upload_ble.py` | Upload .BTF firmware over Bluetooth |
| `tools/ble_dump.py` | Read SPI flash over the Bluetooth CPS link |
| `tools/webcps/` | Browser configuration tool over Web Bluetooth (Chrome, Edge, Android) |
| `research/tools/build_channels.py` | Build a channel image from a plan, with an encoder self-test |

See [tools/README.md](tools/README.md) for detailed usage and protocol documentation.

### Dumping SPI Flash (4 MB / Resource Slice)

Stock OEM firmware only supports 16-bit CPS reads (`0x0000–0xFFFF`). With **this custom firmware** running on the radio (`rung7` or newer), both `tools/cps_flash.py` (cable, ~3–4 min for 2.2 MB) and `tools/ble_dump.py` (Bluetooth) support full 24-bit addressing (`0x000000–0x3FFFFF`):

```bash
# Resource slice only (0x090000–0x2CAFFF: splash, fonts, archive — no channels/calibration)
python3 tools/cps_flash.py read /dev/ttyUSB0 rt950_resources_0x090000_0x2CAFFF.bin --addr 0x090000 --len 0x23B000

# Full 4 MB SPI flash backup (private only — contains channels and factory calibration)
python3 tools/cps_flash.py read /dev/ttyUSB0 rt950_spi_4mb_full.bin --addr 0x000000 --len 0x400000
```

See [tools/README.md](tools/README.md#pulling-spi-flash-dumps-full-4-mb--resource-slice) for macOS BLE (`BLEPython.app`) commands and post-dump verification checks.

### Known BTF Encryption Keys

| Version | Key (hex) |
|---------|-----------|
| V0.15 | `71CAEFACD047EF83EFD2141A3512A638` |
| V0.18 | `DC24DEF7CF4F3FED91BCC88BB0613A51` |
| V0.21 | `3C0F640BB03230BB97AF8029C4AD794D` |
| V0.27 | `7E807B1761A4EBC6FC3A8DD33752F305` |

Keys are stored at offset 0x400 in the `.BTF` file. Use `--auto` to extract automatically.

## Key Notes

**GPIO registers**: AT32F403A uses SCR at +0x10 (set pin HIGH) and CLR at +0x14 (clear pin LOW). The OEM GPIO helpers are at 0x080155B2 (set) and 0x080155AE (clear).

**PTT relays are active-low**: All relay pins SET HIGH = deactivated (RX/idle). Pins are CLEARED to activate TX path. Wrong polarity = PA damage.

**SPI1 is unused**: Despite being a standard SPI peripheral, the OEM firmware never configures SPI1. PA7 (SPI1_MOSI) is actually the keypad latch line.

**Dual BK4829 RF chips**: Chip 0 (CS=PE8) handles main VFO, chip 1 (CS=PE15) handles sub-receiver and APRS. They share clock (PE10) and data (PE11) lines.

**Unused peripherals**: SPI1, ADC1, USART2, I2C1/I2C2 hardware, DMA2 CH1 have zero references in the OEM binary.

## Contributing

Please feel free to contribute, we will be working through the hardware testing and implementation but if you have helpful information or would like to make pull requests, please do! Feel free to make PRs or open a discussion.

## License

This project is for educational and amateur radio experimentation purposes.
See [LICENSE](LICENSE) for details.
