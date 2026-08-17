#!/usr/bin/env python3
"""
Stream a known bit pattern over BLE so the radio can measure the module's
actual UART rate.

WHY THIS EXISTS

The module's UART bridge was measured at 9600 baud, which is the binding
constraint on Bluetooth flashing -- about 29 seconds of the 37 a 27 KB image
takes. Raising it is the only remaining speedup, and byte 4 of the
authentication serial is documented as the rate selector. Selector 6 is
documented as 115200 and did not change the measured rate, so either the
mapping is wrong or the selector is ignored.

Guessing one rebuild at a time is the method that has already failed here.
This turns it into a sweep: authenticate with a given selector, hold the line
busy, and let the radio report what rate it actually sees.

HOW TO USE IT

The radio side measures on demand -- send 'm' down the serial port and it takes
one 300 ms sample of PA10 and prints the implied baud. So:

    1. start this, which authenticates and then streams continuously
    2. send 'm' over serial while it runs
    3. read the reported baud

Run one selector at a time and compare. The measurement needs traffic present
during its window, which is the whole reason this streams rather than sending a
burst and stopping.

THE PATTERN

0x55 is alternating ones and zeros, so every bit is an edge and the shortest
interval between edges is exactly one bit period. A pattern with runs of
repeated bits would hide the bit period behind multi-bit intervals and read as
a slower rate than the truth.

USAGE
    python3 tools/ble_baud_probe.py <address> [selector] [seconds]
"""

import asyncio
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

_site = os.path.expanduser("~/Library/Python/%d.%d/lib/python/site-packages"
                           % sys.version_info[:2])
if os.path.isdir(_site):
    sys.path.append(_site)

from bleak import BleakClient                      # noqa: E402
from firmware_upload_ble import (                  # noqa: E402
    BleLink, authenticate, UUID_DATA_PREFERRED, UUID_DATA_FALLBACK,
)


async def probe(address, selector, seconds):
    async with BleakClient(address, timeout=20.0) as client:
        uuids = {c.uuid.lower()
                 for s in client.services for c in s.characteristics}
        data_uuid = (UUID_DATA_PREFERRED
                     if UUID_DATA_PREFERRED in uuids else UUID_DATA_FALLBACK)
        print(f"connected, data characteristic {data_uuid}")

        link = BleLink(client, data_uuid)
        await authenticate(client, link, baud_sel=selector)
        print(f"authenticated with baud selector {selector}")
        await link.start()

        print(f"streaming 0x55 for {seconds}s -- send 'm' over serial now")
        loop = asyncio.get_event_loop()
        end = loop.time() + seconds
        sent = 0
        while loop.time() < end:
            # Deliberately not link.write(): that paces itself to 9600 on
            # purpose, and pacing to the rate we are trying to measure would
            # beg the question. Keep the line as busy as the module will take.
            await client.write_gatt_char(data_uuid, b"\x55" * 20,
                                         response=False)
            sent += 20
            await asyncio.sleep(0.015)

        print(f"done, {sent} bytes written")


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    address = sys.argv[1]
    selector = int(sys.argv[2]) if len(sys.argv) > 2 else 6
    seconds = float(sys.argv[3]) if len(sys.argv) > 3 else 20.0

    # Launched through `open -a`, stdout is detached (see make_ble_app.sh), so
    # send it somewhere readable instead of losing it.
    if not sys.stdout.isatty():
        path = os.path.expanduser("~/.rt950/baud.log")
        os.makedirs(os.path.dirname(path), exist_ok=True)
        f = open(path, "w", buffering=1)
        sys.stdout = sys.stderr = f

    try:
        asyncio.run(probe(address, selector, seconds))
    except Exception as exc:                        # noqa: BLE001
        print(f"failed: {exc!r}")


if __name__ == "__main__":
    main()
