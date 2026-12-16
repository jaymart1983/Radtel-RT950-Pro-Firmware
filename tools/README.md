# RT-950 Pro Tools

## encrypt_btf.py

Encrypts raw firmware binaries into the Radtel `.BTF` update format, or decrypts
`.BTF` files back to raw binary for analysis.

### Usage

**Encrypt** a raw binary to BTF format:
```bash
python3 encrypt_btf.py firmware.bin firmware.BTF --key DC24DEF7CF4F3FED91BCC88BB0613A51
```

**Decrypt** a BTF file to raw binary:
```bash
# Auto-extract key from BTF header (offset 0x400)
python3 encrypt_btf.py --decrypt firmware.BTF firmware.bin --auto

# Manual key
python3 encrypt_btf.py --decrypt firmware.BTF firmware.bin --key DC24DEF7CF4F3FED91BCC88BB0613A51
```

Options:
- `--key <hex>` - 32-character hex encryption key
- `--decrypt` - Decrypt mode (BTF to bin)
- `--auto` - Extract key from BTF header automatically (decrypt only)
- `--verbose` - Print operation details and vector table validation

The tool recognizes all known firmware version keys and prints the version when matched.

## Encryption Scheme

1. The first 0x800 (2048) bytes are **not encrypted** - they contain the vector table and bootloader signature block.
2. From offset 0x800 onward, bytes are XORed with a 128-byte expanded key.
3. Bytes with value `0x00` or `0xFF` are **never encrypted** (preserved as-is).
4. The 128-byte key is generated from a 16-byte seed by iteratively bit-rotating the left and right halves (see key expansion below).

## Known Keys

| Version | Key |
|---------|-----|
| V0.15 | `71CAEFACD047EF83EFD2141A3512A638` |
| V0.18 | `DC24DEF7CF4F3FED91BCC88BB0613A51` |
| V0.21 | `3C0F640BB03230BB97AF8029C4AD794D` |
| V0.27 | `7E807B1761A4EBC6FC3A8DD33752F305` |

Keys are stored at offset **0x400** (16 bytes) in the `.BTF` file.

## Key Expansion

The 16-byte seed is expanded to 128 bytes (8 x 16-byte blocks):

- **Block 0**: original key
- **Blocks 1-7**: per-byte bit rotation from previous block
  - Bytes 0-7: left-rotate by 1 bit (`(b << 1) | (b >> 7)`)
  - Bytes 8-15: right-rotate by 1 bit (`(b >> 1) | (b << 7)`)

---

## cps_flash.py

Reads and writes the radio's configuration memory over the CPS serial
programming protocol. Reverse engineered from the OEM BT-RT950PRO_CPS.exe
(.NET assembly).

Requires: `pyserial` (`pip install pyserial`)

### Usage

```bash
# Show radio model, identity, and connection info
python3 cps_flash.py info /dev/ttyUSB0

# Read 64 KB of flash starting at address 0
python3 cps_flash.py read /dev/ttyUSB0 dump.bin --addr 0x0000 --len 0x10000

# Write a config file to flash (default addr 0x8000, above channel area)
python3 cps_flash.py write /dev/ttyUSB0 config.bin --addr 0x8000

# Write with verification readback
python3 cps_flash.py write /dev/ttyUSB0 config.bin --addr 0x8000 --verify

# Dump all known CPS regions to individual files
python3 cps_flash.py dump /dev/ttyUSB0 flash_dump/

# Dump including calibration probe addresses
python3 cps_flash.py dump /dev/ttyUSB0 flash_dump/ --probe

# Enable verbose protocol debug output
python3 cps_flash.py -v info /dev/ttyUSB0
```

### CPS Protocol Summary

| Parameter | Value |
|-----------|-------|
| Interface | UART4 (PC10 TX, PC11 RX) via Kenwood-style 3.5mm jack, or Bluetooth (USART1) |
| Baud rate | 115,200 8N1, no flow control |
| Handshake | `"PROGRAMBT9000U"` (14 bytes) + ACK + `'F'` (16B identity) + `'M'` (12B model) + 25B key negotiation |
| Encryption | 4-byte XOR key from 20-entry table, negotiated per session (skips space key byte, `0x00`, `0xFF`, `k`, and `k ^ 0xFF`) |
| Read cmd (custom FW) | `{0x52, addr_23_16, addr_15_8, addr_7_0, length}` — 24-bit address (`0x000000–0x3FFFFF`), bare bytes |
| Write cmd (custom FW) | `{0x57, addr_23_16, addr_15_8, addr_7_0, length, data...}` — 24-bit address, bare bytes |
| Block size | 128 bytes max per transfer (`cps_flash.py`), 64 bytes (`ble_dump.py`) |
| Session end | `0x45` (`'E'`) or 2 s idle timeout |

> [!IMPORTANT]
> **Stock OEM firmware vs. custom firmware:** Stock Radtel firmware (V0.27 / V0.29)
> uses 16-bit CPS addressing and can only read `0x0000–0xFFFF` (64 KB). To dump
> anything above `0xFFFF` (splash at `0x090000`, fonts, resource archive at `0x200000`,
> or the full 4 MB chip), the radio must be running **this custom firmware**
> (`rung7`, `rung8`, `rung9`, or a non-`DEBUG` release build — all of which run
> `src/app/cps.c` with 24-bit addressing over both cable and Bluetooth).

### Address Regions (4 MB SPI Flash)

| Address | Size | Contents |
|---------|------|----------|
| `0x000000–0x007BBF` | 31,680 B | Channel data (990 × 32 B = 10 zones × 99 channels, stride `0xC60`/zone) |
| `0x008000–0x008FFF` | 4 KB | VFO config (wear-levelled) |
| `0x009000–0x009FFF` | 4 KB | System settings (wear-levelled) |
| `0x00A000–0x00BFFF` | 8 KB | Extended / DTMF / FM-AM-SSB config |
| `0x00C000–0x00C09F` | 160 B | Zone names (10 × 16 B, 12 B ASCII + `0xFF` pad) |
| `0x00E000–0x00EFFF` | 4 KB | Active state ring (wear-levelled) |
| `0x00F000–0x00FFFF` | 4 KB | **Per-radio factory calibration** (`0xF0E0` flag, `0xF200` battery gauge, `0xF210` tuning/CTCSS gain, `0xF230` TX band edges) |
| `0x090000–0x0B57FF` | 153,600 B | Boot splash (240×320 RGB565) |
| `0x0E0000–0x1D4FFF` | ~980 KB | Fonts (CJK 24×24 / 16×16 / 12×16, ASCII 13×24 @ `0x15C000`, ASCII 6×16 @ `0x1C3C40`, large RGB565 digits @ `0x1CCF00`) |
| `0x200000–0x2CAFFF` | ~812 KB | Resource archive (141 `{size, offset}` entries, offsets biased `-0x180000`) |
| `0x2CB000–0x3FFFFF` | 1,236 KB | Free / erased (`0xFF`) |

---

## Pulling SPI Flash Dumps (Full 4 MB & Resource Slice)

**Prerequisite:** Radio powered on and running custom firmware (`rung7` or newer;
stock OEM firmware cannot read past `0xFFFF`). Never commit flash dumps to git.

### Option A: Serial Cable (`tools/cps_flash.py`) — Recommended for Multi-MB Dumps

At 115,200 baud with 128-byte blocks, reading the 2.23 MB resource slice takes
~3–4 minutes and the full 4 MB chip takes ~6–7 minutes.

```bash
# Find your USB-serial port (macOS: /dev/cu.usbserial-* or /dev/cu.wchusbserial*; Linux: /dev/ttyUSB0)
ls /dev/cu.* 2>/dev/null || ls /dev/ttyUSB*

# 1. Verify connection
python3 tools/cps_flash.py info /dev/cu.usbserial-XXXX

# 2. Stock resource slice ONLY (0x090000–0x2CAFFF, 2,338,816 bytes)
#    Contains splash, fonts, and resource archive. Holds NO personal channels or
#    per-unit calibration (those live below 0x090000).
python3 tools/cps_flash.py read /dev/cu.usbserial-XXXX \
  rt950_resources_0x090000_0x2CAFFF.bin --addr 0x090000 --len 0x23B000

# 3. Full 4 MB SPI flash backup (0x000000–0x3FFFFF, 4,194,304 bytes)
#    PRIVATE ONLY — includes your channels, settings, and factory calibration!
python3 tools/cps_flash.py read /dev/cu.usbserial-XXXX \
  rt950_spi_4mb_full.bin --addr 0x000000 --len 0x400000
```

### Option B: Bluetooth LE (`tools/ble_dump.py`) — Wireless

`tools/ble_dump.py` reads arbitrary 24-bit ranges in 64-byte chunks over BLE.
Great for small reads (4–64 KB); a full 2.23 MB resource dump works too but
takes ~15–25 minutes due to BLE GATT round-trip latency, so prefer the serial
cable above when available.

```bash
# 1. Find the radio's BLE address
python3 tools/firmware_upload_ble.py scan

# 2. Dump a range (Linux / non-bundled Python)
python3 tools/ble_dump.py <BLE_ADDR> 0x090000 0x23B000 rt950_resources_0x090000_0x2CAFFF.bin

# macOS: must launch through the signed BLEPython.app bundle (see root README.md)
# Build once: sh tools/make_ble_app.sh
open -a ~/.rt950/BLEPython.app --args \
  "$PWD/tools/ble_dump.py" <BLE_ADDR> 0x090000 0x23B000 \
  "$PWD/rt950_resources_0x090000_0x2CAFFF.bin"
tail -f ~/.rt950/ble.log
```

### Sanity-Check a Resource Dump Before Sharing

```bash
python3 - <<'PY'
import hashlib, struct
p = "rt950_resources_0x090000_0x2CAFFF.bin"
d = open(p, "rb").read()
assert len(d) == 0x23B000, f"unexpected length {len(d)}"
for name, off in [("splash 0x090000", 0x000000),
                  ("ascii_L 0x15C000", 0x0CC000),
                  ("ascii_M 0x1C3C40", 0x133C40),
                  ("digits  0x1CCF00", 0x13CF00),
                  ("res_tbl 0x200000", 0x170000)]:
    chunk = d[off:off+16]
    print(f"{name:16s}: {chunk.hex(' ')}")
    assert chunk not in (b"\xff"*16, b"\x00"*16), f"{name} looks blank!"
print("SHA-256:", hashlib.sha256(d).hexdigest())
PY
```

*(Note: If you took a full 4 MB backup `rt950_spi_4mb_full.bin`, you can extract
the sanitized resource slice offline without touching the radio again:
`dd if=rt950_spi_4mb_full.bin of=rt950_resources_0x090000_0x2CAFFF.bin bs=4096 skip=144 count=571`.)*

---

## firmware_upload.py

Uploads BTF firmware files to the radio using the bootloader update protocol.
Reverse engineered from `RT-950_EnUPDATE.exe` (.NET assembly) and the OEM
bootloader disassembly.

Requires: `pyserial` (`pip install pyserial`)

### Usage

```bash
# Upload firmware (normal mode - sends PROGRAMBT9000U + UPDATE handshake first)
python3 firmware_upload.py upload /dev/ttyUSB0 RT_950Pro_V0.27.BTF

# Upload firmware (PTT mode - radio already in bootloader via PTT held at power-on)
python3 firmware_upload.py upload /dev/ttyUSB0 RT_950Pro_V0.27.BTF --ptt

# Validate a BTF file without uploading (checks model string, vector table, key)
python3 firmware_upload.py verify RT_950Pro_V0.27.BTF

# Probe if radio is in bootloader mode
python3 firmware_upload.py probe /dev/ttyUSB0

# Verbose output (show raw TX/RX bytes)
python3 firmware_upload.py upload /dev/ttyUSB0 firmware.BTF -v
```

### Bootloader Protocol Summary

| Parameter | Value |
|-----------|-------|
| Interface | Same UART4 as CPS (Kenwood-style 3.5mm jack) |
| Baud rate | 115,200 8N1, no flow control |
| Phase 1 | "PROGRAMBT9000U" + ACK + "UPDATE" + ACK (enters bootloader) |
| Phase 2 | 0xAA-framed packets with CRC-CCITT |
| Packet format | `[0xAA, cmd, args_hi, args_lo, len_hi, len_lo, data..., crc_hi, crc_lo, 0x55]` |
| CRC | CRC-CCITT poly 0x1021, init 0x0000 over cmd through data |
| Response | `[0xAA, cmd, 0x00, result, 0x00, 0x00, crc_hi, crc_lo, 0x55]` |
| Data block size | 1024 bytes per packet |

### Command Sequence

| Step | Cmd | Data | Description |
|------|-----|------|-------------|
| 1 | 0x42 | (none) | Probe bootloader (returns 0xE5 error, expected) |
| 2 | 0x0A | "BOOTLOADER_V3" | Version handshake |
| 3 | 0x02 | 32 bytes from BTF@0x3E0 | Model signature verification |
| 4 | 0x04 | 2 bytes: total_pkgs-1 (BE) | Announce package count |
| 5 | 0x03 | 1024 bytes (repeated) | Firmware data transfer |
| 6 | 0x45 | (none) | Finalize update |

### Response Codes

| Code | Meaning |
|------|---------|
| 0x06 | ACK / success |
| 0xE1 | Wrong data length |
| 0xE2 | Data verification error |
| 0xE3 | Flash write error |
| 0xE5 | Unknown command |
| 0xE6 | Model mismatch |

### Notes

- The BTF file is sent as-is (still encrypted). The bootloader decrypts internally.
- The bootloader has NO read/download commands. Firmware readback is impossible via UART.
- To force bootloader mode: hold keys 3 and 4 (side bottom two buttons) while powering on the radio.
- See `tools/firmware_upload.py` for the upload protocol implementation.

