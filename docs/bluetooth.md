# Bluetooth (BLE) Protocol

Reverse-engineered from the "walkie-talkie tool" Android app v1.3.1.
Package: `com.uniapp.kdh.uniplugin_kdh` (UniApp hybrid with native BLE plugin).

## Physical Layer

BLE (Bluetooth Low Energy) via GATT - **not** Classic Bluetooth SPP.

### GATT Characteristics

| UUID Fragment | Role | Description |
|---------------|------|-------------|
| `ff31` | Control | Authentication, AT commands to BLE module |
| `ffe1` | Data (fallback) | R/W data channel when ff32 absent |
| `ff32` | Data (preferred) | Primary data channel (enabled first if present) |

On connection: MTU negotiated to 512. If `ff32` exists, notifications enabled on
`ff32` and disabled on `ffe1`; otherwise `ffe1` used as data channel.

### BLE Module AT Commands

Sent via `ff31` characteristic:

| Command | Description |
|---------|-------------|
| `AT+BAUD=N` | Set baud rate (N=0-9) |
| `AT+RST` | Reset BLE module |
| `AT+BAUD?` | Query baud rate |

Baud rate mapping: 5=9600, 6=115200, 7=57600, default=query.

## Authentication

### Step 1: Serial Number (App to Radio)

20-byte serial via `ff31`:
- Bytes 0-3: `0x3F`
- Byte 4: Baud rate selector
- Bytes 5-19: Random values 0-98

### Step 2: Secret Key Challenge (Radio to App)

Radio responds with 20-byte challenge. App computes expected key:

**Algorithm 1 (original):**
```
key[0..4] = 0x21
key[i] = sum(serial[0..i]) % (serial[19-(i-5)] + (i-4))   for i >= 5
```

**Algorithm 2 (new):**
```
key[0..4] = 0x21
key[i] = sum(serial[24-i-j] for j=0..5) % (serial[24-i] + (25-i))   for i >= 5
```

App accepts either algorithm match.

### Step 3: Model-Specific Handshake

Fetched from KDH server per-model (see `kdh-server.md`):
```
POST brandModel/findIdentSettingByModel { modelId: <id> }
```
Returns `handCode` array of [TX, RX, TX, RX, ...] pairs.

## Data Transfer

### CRC

Same CRC-CCITT as CPS protocol: polynomial `0x1021`, initial `0x0000`.

### Packet Framing

When `radioAgreement.getCrc() > 0`:
```
[CRC_ID][Len][Payload...][CRC_H][CRC_L]
```

### Read/Write Commands

| Command | Format | Description |
|---------|--------|-------------|
| Read (RT-950) | `[0x52][AddrH][AddrL][0x08]` | Read 8 bytes per packet |
| Write (RT-950) | Same frame as CPS write | Standard write protocol |
| ReadEnd | `[0x54]` | Read complete |
| WriteEnd | `[0x58]` | Write complete |

### Data Encryption (Optional)

When `radioAgreement.getEncry() > 0`:
- 4-byte XOR key from 20-entry lookup table (`encryIndexBuf`)
- Key index from handshake step 2 (type=2 packet)
- Cyclic XOR, skipping: 0x00, 0xFF, key byte, 0x20 (space)

### BLE Chunking

- Default: 20 bytes (BLE minimum)
- With MTU: up to 133 bytes (firmware update)
- `delayTime` ms between chunks

## Firmware Update (BLE Module MCU)

GT12-style protocol over BLE for updating the BLE module itself (not the AT32F403A):

1. Auth via `ff31`, verify secret key
2. Switch to `ffe1`, send `PROGRAMGT12` identifier
3. Read version, read config
4. Erase from `0x001C0000`, block count = ceil(fileLen/64KB)
5. Write 128-byte chunks, 8 per 1KB block with CRC verify
6. Full-file CRC verification
7. Send completion command (0x45)

**Note:** Write addresses (`0x001C0000+`) target the BLE module flash, not the radio MCU.

### Update Frame Format

```
[0x01][Len][Cmd][Params...][CRC_H][CRC_L]
```

| Cmd | Description |
|-----|-------------|
| 0x05 | Write 128-byte data chunk |
| 0x06 | CRC check of 1KB block |
| 0x10 | Identify ("PROGRAMGT12") |
| 0x12 | Set write address |
| 0x13 | Erase flash sectors |
| 0x14 | Full-file CRC verify |
| 0x45 | End update |

## CPS vs BLE Comparison

| Feature | CPS (UART4) | BLE (App) |
|---------|-------------|-----------|
| Transport | UART 115200 | BLE GATT |
| Frame header | 0xA5 | Per-model config |
| CRC | CRC-CCITT | CRC-CCITT (same) |
| Auth | MCU UID XOR | 20-byte serial + key derivation |
| Encryption | None | Optional 4-byte XOR |
| Packet size | 128 bytes | 8 bytes (configurable) |

## Flashing over BLE (working)

`tools/firmware_upload_ble.py` flashes a BTF with no cable. A 27 KB image takes
about 38 seconds.

Two things had to be corrected to get there, and both had misleading symptoms.

**The module's UART is 9600, not 115200.** Measured on the radio with DWT cycle
counting: 12477 cycles at 120 MHz = 104 us per bit period = 9617 baud. The
documented `AT+BAUD` selector in the authentication serial (byte 4) does not
change it. `USART1->BRR` must be 6250.

**The module drops writes it cannot buffer, silently.** There is no flow
control between its BLE side and its UART side. The BLE side accepts data far
faster than 960 bytes/s can drain, and the excess is discarded rather than
refused.

This presented as `model verification failed: no reply`. The probe command is
about nine bytes and fitted in the buffer, so it was acknowledged; the model
command is 41 bytes, overran the buffer on one write, and reached the radio
truncated. The updater then waited for bytes that had never been sent, so the
host saw a timeout -- a dropped-data problem wearing a timeout's clothing. The
timeouts themselves were fine and changing them would have proved nothing.

The fix is to pace writes to the UART's real rate: 20-byte chunks, 22 ms apart.
Chunks stay under 41 bytes because that is the size known to overrun it.

Use `response=False`. Acknowledged writes each cost a BLE connection interval
(~40 ms), which for 1728 chunks meant a 159-second transfer against a 29-second
UART floor -- the radio spent most of it idle. The pacing is what prevents the
overrun, so the acknowledgement buys nothing and costs four times the transfer.

## The "first attempt fails, retry works" behaviour

This was self-inflicted and is fixed. It was not a fault in the module.

rung5.c carried the instrumentation that produced the 9600 measurement above.
Measuring a bit period means taking USART1 off the pin and reading PA10 as a
plain GPIO, and that code ran every two display ticks for 300 ms at a time --
so the Bluetooth UART was dead roughly 80% of the time. A flash could only
start if its handshake happened to land in a gap between measurements.

The transfer itself was never affected, which is why this looked like a
connection problem rather than a firmware one: once a handshake got through,
updater_run() takes over the UART and never returns to the display loop.

Removing it took first-attempt success from consistently failing to 3/3.

The general lesson: diagnostic code that steals a peripheral must be behind an
explicit trigger, never free-running in a loop.

## The module's baud rate, settled

The rate is selectable and the documented mapping is wrong. Byte 4 of the
20-byte authentication serial written to `ff31` selects it. Measured on the
radio by sweeping every selector while streaming `0x55` from the host:

| selector | result |
|---|---|
| 2 | 115200 |
| 0, 5, 8 | 9600 |
| 1, 3, 4, 7 | no traffic forwarded at all |

So `AT+BAUD` was never needed -- the rate was reachable through authentication
all along, and the earlier note that `ff31` is unusable because auth consumes
every write was looking in the wrong place.

Selector 2 plus `USART1->BRR = 521` takes a 27 KB image **from 37 s to 8 s**.

### Chunk size matters more than baud, and must stay at 20

20 bytes is the BLE payload limit on this link. Exceeding it does not degrade
gracefully:

| chunk | result |
|---|---|
| 20 | 8 s |
| 32 | 161 s |
| 120 | fails outright |

### Pacing is no longer the constraint

The overruns that made pacing necessary were a 9600 problem. There the UART
drained at 960 bytes/s while BLE delivered around 4000, and the module could
not hold the difference. At 115200 the UART takes 11520 bytes/s -- faster than
BLE supplies -- so it cannot be overrun. A run with pacing removed entirely
finished in 7 s with zero retries.

2 ms is kept as a cap at 10000 bytes/s, just under the UART rate. It costs a
second and preserves the guarantee if a future connection negotiates a faster
PHY or larger MTU.

    pace 22ms -> 35s   sleep=32.7s ack=2.3s
    pace 10ms -> 19s   sleep=15.7s ack=2.5s
    pace  5ms -> 11s   sleep=8.1s  ack=2.6s
    pace  2ms ->  8s   sleep=3.3s  ack=4.3s
    pace  0ms ->  7s   sleep=0.1s  ack=7.1s

### A wrong turn worth recording

115200 was first measured as four times SLOWER than 9600 -- 161 s against 37 s
-- and written off in the code and in this file as a module that bursts fast
and then idles. That was wrong, and the error was methodological: the
comparison changed the chunk size and the pacing at the same time as the baud.
The 32-byte chunk was doing the damage. Held at the same chunk and pacing,
115200 came in at 35 s against 9600's 37 s.

The reasoning that supported the wrong conclusion looked strong -- a timing
breakdown showing 146 s of 161 spent waiting for block acknowledgements, and a
plausible mechanism for it. It was measurement of a real effect with the cause
misattributed to the variable under study.

One variable at a time. Three moved at once, and the blame landed on the one
being studied.
