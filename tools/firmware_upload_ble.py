#!/usr/bin/env python3
"""
Flash the RT-950 Pro over Bluetooth LE instead of the serial cable.

The radio's BLE module is a transparent serial bridge on USART1. Anything
written to its data characteristic arrives at the firmware exactly as if it had
come down the wire, and anything the firmware transmits comes back as a
notification. So this speaks the identical protocol to firmware_upload.py --
same handshake, same 0xAA-framed packets, same CRC -- with BLE substituted for
the serial port.

The radio side is already done: update_listener_feed_from() records which UART
carried the handshake and updater_run() replies on that same UART, so a
handshake arriving over Bluetooth transfers over Bluetooth.

WHAT IS DIFFERENT FROM THE WIRE

  Throughput.  The limit is not BLE but the module's UART bridge at 115200
  baud, about 11.5 KB/s. A 21 KB image is roughly two seconds of data plus one
  round trip per 1 KB block, so expect seconds, not minutes.

  Framing.  A serial port delivers a byte stream; BLE delivers discrete
  notifications. Replies are therefore accumulated until a complete packet is
  present rather than read as a fixed count of bytes.

  Permission.  macOS requires Bluetooth access for the process using
  CoreBluetooth. Without it the process is killed with SIGABRT and no Python
  traceback at all, which looks like a crash rather than a permissions problem.

USAGE
    python3 tools/firmware_upload_ble.py scan
    python3 tools/firmware_upload_ble.py upload <address> <file.BTF>
"""

import asyncio
import sys
import os
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

# Neither PYTHONPATH nor the environment survives `open -a`, which is how this
# has to be launched on macOS (see tools/make_ble_app.sh). So find the user's
# site-packages ourselves rather than relying on inherited state.
_site = os.path.expanduser("~/Library/Python/%d.%d/lib/python/site-packages"
                           % sys.version_info[:2])
if os.path.isdir(_site):
    sys.path.append(_site)
from firmware_upload import (          # noqa: E402
    build_packet, parse_response,
    CMD_DATA, CMD_END, CMD_PROBE, CMD_MODEL, CMD_PKG_COUNT,
    RESULT_ACK, HANDSHAKE_STRING, UPDATE_STRING, DATA_BLOCK_SIZE,
    BTF_MODEL_OFFSET, BTF_MODEL_SIZE,
)
import math
import struct

try:
    from bleak import BleakScanner, BleakClient
except ImportError:
    sys.exit("bleak is not installed:  python3 -m pip install --user bleak")

# Characteristic UUIDs, from docs/bluetooth.md. ff32 is preferred when present;
# ffe1 is the fallback the vendor app uses on modules without it.
UUID_DATA_PREFERRED = "0000ff32-0000-1000-8000-00805f9b34fb"
UUID_DATA_FALLBACK  = "0000ffe1-0000-1000-8000-00805f9b34fb"
UUID_CONTROL        = "0000ff31-0000-1000-8000-00805f9b34fb"

ACK_BYTE = 0x06


class BleLink:
    """A byte-stream façade over a BLE characteristic pair."""

    def __init__(self, client, data_uuid):
        self.client = client
        self.data_uuid = data_uuid
        self.rx = bytearray()

    def _on_notify(self, _sender, data):
        self.rx.extend(data)

    async def start(self):
        await self.client.start_notify(self.data_uuid, self._on_notify)

    async def write(self, data: bytes, chunk: int = 180):
        """Write in chunks. A 1 KB data packet exceeds any BLE MTU, so it must
        be split; the radio sees one continuous stream regardless."""
        for i in range(0, len(data), chunk):
            await self.client.write_gatt_char(self.data_uuid, data[i:i + chunk],
                                              response=False)

    def drain(self):
        out = bytes(self.rx)
        self.rx.clear()
        return out

    async def wait_byte(self, value: int, timeout: float) -> bool:
        deadline = time.time() + timeout
        while time.time() < deadline:
            if value in self.rx:
                self.rx.clear()
                return True
            await asyncio.sleep(0.02)
        return False

    async def wait_packet(self, timeout: float):
        """Collect notifications until a complete 0xAA..0x55 reply is present."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            buf = bytes(self.rx)
            start = buf.find(0xAA)
            if start >= 0:
                end = buf.find(0x55, start)
                if end > start:
                    self.rx.clear()
                    return parse_response(buf[start:end + 1])
            await asyncio.sleep(0.02)
        return None


async def cmd_scan():
    print("scanning 12s...")
    found = await BleakScanner.discover(timeout=12.0, return_adv=True)
    rows = []
    for addr, (dev, adv) in found.items():
        rows.append((adv.rssi, dev.name or adv.local_name or "?", addr,
                     ",".join(adv.service_uuids or [])))
    rows.sort(reverse=True)
    for rssi, name, addr, uuids in rows:
        hit = any(u in uuids.lower() for u in ("ff31", "ff32", "ffe1"))
        print(f"  {rssi:4d} dBm  {name[:30]:30} {addr}"
              f"{'   <-- radio' if hit else ''}")
    if not rows:
        print("  nothing found")


async def cmd_upload(address, path):
    """Upload a BTF over BLE.

    Deliberately mirrors CommandUploader.upload() in firmware_upload.py rather
    than reinventing it: same command order, same package count convention
    (total - 1), same zero padding on the final block, same 32-byte model
    signature lifted from BTF offset 0x3E0. Divergence here would be a second
    protocol to debug, and the serial one is known good.
    """
    with open(path, "rb") as f:
        btf = f.read()

    total = math.ceil(len(btf) / DATA_BLOCK_SIZE)
    model_sig = btf[BTF_MODEL_OFFSET:BTF_MODEL_OFFSET + BTF_MODEL_SIZE]
    model_str = model_sig[:12].rstrip(b"\x00").decode("ascii", "replace")
    print(f"{path}: {len(btf)} bytes, {total} blocks, model {model_str!r}")

    async with BleakClient(address) as client:
        uuids = {c.uuid.lower() for s_ in client.services for c in s_.characteristics}
        if UUID_DATA_PREFERRED in uuids:
            data_uuid = UUID_DATA_PREFERRED
        elif UUID_DATA_FALLBACK in uuids:
            data_uuid = UUID_DATA_FALLBACK
        else:
            sys.exit(f"no known data characteristic; module exposes {sorted(uuids)}")
        print(f"connected, data characteristic {data_uuid}")

        # Authenticate first: the module gates the data path behind it, and
        # the same exchange sets its UART baud to match the radio's USART1.
        await authenticate(client, None, baud_sel=6)
        await asyncio.sleep(0.3)

        link = BleLink(client, data_uuid)
        print("  enabling notifications...")
        await link.start()
        print("  notifications on")

        # Burst handshake -- the matcher times out between slow bytes, and a
        # BLE write arrives as one lump in any case.
        print("  sending handshake...")
        await link.write(HANDSHAKE_STRING)
        print("  handshake sent, waiting for ACK")
        if not await link.wait_byte(ACK_BYTE, 3.0):
            sys.exit("no ACK to handshake over BLE")
        await link.write(UPDATE_STRING)
        if not await link.wait_byte(ACK_BYTE, 3.0):
            sys.exit("no ACK to UPDATE over BLE")
        print("update mode entered")

        await asyncio.sleep(0.5)      # radio reaches updater_run()

        await link.write(build_packet(CMD_PROBE))
        r = await link.wait_packet(5.0)
        print(f"  probe: {r['result_name'] if r else 'no reply'}")

        await link.write(build_packet(CMD_MODEL, data=model_sig))
        r = await link.wait_packet(5.0)
        if not r or r["result"] != RESULT_ACK:
            sys.exit(f"model verification failed: {r['result_name'] if r else 'no reply'}")
        print("  model verified")

        await link.write(build_packet(CMD_PKG_COUNT,
                                      data=struct.pack(">H", total - 1)))
        r = await link.wait_packet(5.0)
        if not r or r["result"] != RESULT_ACK:
            sys.exit(f"package count rejected: {r['result_name'] if r else 'no reply'}")
        print(f"  package count {total} accepted")

        t0 = time.time()
        for seq in range(total):
            block = btf[seq * DATA_BLOCK_SIZE:(seq + 1) * DATA_BLOCK_SIZE]
            if len(block) < DATA_BLOCK_SIZE:
                block = block + b"\x00" * (DATA_BLOCK_SIZE - len(block))

            for attempt in range(5):
                await link.write(build_packet(CMD_DATA, seq, block))
                r = await link.wait_packet(10.0)
                if r and r["result"] == RESULT_ACK:
                    break
                print(f"\n  block {seq}: retry {attempt + 1}")
            else:
                sys.exit(f"block {seq} rejected after 5 attempts")

            pct = (seq + 1) * 100 // total
            print(f"\r  {pct:3d}%  {seq + 1}/{total}", end="", flush=True)

        print(f"\n  transferred in {time.time() - t0:.0f}s")
        await link.write(build_packet(CMD_END))
        await link.wait_packet(5.0)
        print("update finalized -- radio should reboot")


async def authenticate(client, link, baud_sel=6):
    """Run the module's authentication, which also sets its UART baud.

    The module does not pass data through until this completes, and step 1 is
    what configures the baud on its serial side -- byte 4 of the 20-byte serial
    is the selector (5=9600, 6=115200, 7=57600). That matters more than the
    authentication itself here: with the module at the wrong rate, a 14-byte
    handshake arrived at the radio as 45 misframed bytes, which is how this was
    found.

    We do not verify the returned key. The check exists so the phone app can
    confirm it is talking to a genuine radio; we already know what we are
    talking to, and the transfer is verified by the CRC on every block and by
    the updater reading back each halfword it writes.

    Format from docs/bluetooth.md: bytes 0-3 = 0x3F, byte 4 = baud selector,
    bytes 5-19 = values 0-98.
    """
    serial = bytearray(20)
    serial[0:4] = b"\x3f\x3f\x3f\x3f"
    serial[4] = baud_sel
    for i in range(5, 20):
        serial[i] = (i * 7) % 99          # deterministic, keeps a rerun identical

    got = bytearray()

    def on_notify(_s, data):
        got.extend(data)

    await client.start_notify(UUID_DATA_FALLBACK, on_notify)
    await client.write_gatt_char(UUID_CONTROL, bytes(serial), response=True)

    for _ in range(30):
        await asyncio.sleep(0.1)
        if len(got) >= 20:
            break

    await client.stop_notify(UUID_DATA_FALLBACK)

    if len(got) >= 5 and all(b == 0x21 for b in got[0:5]):
        print(f"  authenticated (key challenge received, baud selector {baud_sel})")
        return True
    print(f"  authentication unclear, got {bytes(got)!r}")
    return False


async def cmd_setbaud(address, sel):
    """Authenticate, then ask the module to change its UART baud.

    Writes to ff31 are consumed by the authentication exchange until it has
    run -- an AT command sent cold comes back as the key challenge rather than
    an AT reply, which is what happened the first time. So authenticate, then
    send AT+BAUD=N.

    Selector mapping from docs/bluetooth.md: 5=9600, 6=115200, 7=57600.
    """
    async with BleakClient(address) as client:
        await authenticate(client, None, baud_sel=int(sel))
        await asyncio.sleep(0.4)

        got = bytearray()

        def on_notify(_s, data):
            got.extend(data)

        await client.start_notify(UUID_DATA_FALLBACK, on_notify)
        cmd = f"AT+BAUD={sel}"
        print(f"  -> {cmd}")
        await client.write_gatt_char(UUID_CONTROL, cmd.encode(), response=True)
        await asyncio.sleep(1.5)
        print(f"  <- {bytes(got)!r}")
        await client.stop_notify(UUID_DATA_FALLBACK)


async def cmd_at(address, command):
    """Send an AT command to the BLE module over the ff31 control channel.

    The module's UART side is transparent, so its baud rate has to match the
    radio's USART1 (115200). If it does not, bytes arrive misframed: writing a
    14-byte handshake produced 45 bytes at the radio, which is what a wrong
    baud looks like from the far end.

    Mapping from docs/bluetooth.md: AT+BAUD=5 is 9600, 6 is 115200, 7 is 57600.
    """
    async with BleakClient(address) as client:
        got = bytearray()

        def on_notify(_s, data):
            got.extend(data)

        try:
            await client.start_notify(UUID_DATA_FALLBACK, on_notify)
        except Exception as e:
            print(f"  (no notify on data channel: {e})")

        print(f"  -> {command}")
        await client.write_gatt_char(UUID_CONTROL, command.encode(), response=True)
        await asyncio.sleep(1.5)
        print(f"  <- {bytes(got)!r}")


async def cmd_info(address):
    """Connect and list every service and characteristic.

    Worth doing before a flash: it confirms which data characteristic the
    module actually exposes and whether it supports write-without-response,
    rather than assuming from the advertised service UUID.
    """
    async with BleakClient(address) as client:
        for svc in client.services:
            print(f"service {svc.uuid}  {svc.description}")
            for ch in svc.characteristics:
                print(f"   char {ch.uuid}  props={','.join(ch.properties)}")


def _run(coro):
    import traceback
    try:
        asyncio.run(coro)
    except Exception:
        traceback.print_exc()
        sys.stdout.flush()


def main():
    # LaunchServices detaches stdout, so inside the .app bundle print() has
    # nowhere to go and any failure is invisible. When stdout is not a terminal,
    # mirror everything to a known file the caller can read back.
    if not sys.stdout.isatty():
        path = os.path.expanduser("~/.rt950/ble.log")
        os.makedirs(os.path.dirname(path), exist_ok=True)
        f = open(path, "w", buffering=1)
        sys.stdout = f
        sys.stderr = f

    if len(sys.argv) < 2:
        sys.exit(__doc__)
    if sys.argv[1] == "scan":
        _run(cmd_scan())
    elif sys.argv[1] == "setbaud" and len(sys.argv) == 4:
        _run(cmd_setbaud(sys.argv[2], sys.argv[3]))
    elif sys.argv[1] == "at" and len(sys.argv) == 4:
        _run(cmd_at(sys.argv[2], sys.argv[3]))
    elif sys.argv[1] == "info" and len(sys.argv) == 3:
        _run(cmd_info(sys.argv[2]))
    elif sys.argv[1] == "upload" and len(sys.argv) == 4:
        _run(cmd_upload(sys.argv[2], sys.argv[3]))
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
