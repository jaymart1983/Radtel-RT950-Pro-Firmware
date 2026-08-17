#!/usr/bin/env python3
"""
Read the radio's debug output over Bluetooth.

WHY THIS EXISTS

Once firmware could be flashed over Bluetooth the serial cable came off the
radio, and with it went all runtime visibility. Diagnosis fell back to flashing
one change at a time and asking the operator what they heard, which is slow and
discards everything the firmware already knows about its own state.

The module is a transparent serial bridge, so anything the firmware writes to
USART1 arrives here as a BLE notification. debug_uart.c mirrors the debug stream
onto USART1 for exactly this reason, so this is the same console that used to
come down the cable, without the cable.

Read only. Nothing is written to the radio, so this cannot disturb what it is
doing, and it can be left running while the radio is used normally.

It does not interfere with flashing either: the updater listens on USART1's
receive side and this only reads. Note though that a BLE connection is exclusive
in practice, so stop this before starting an upload.

USAGE
    python3 tools/ble_console.py <address> [seconds]

On macOS this has to run inside the signed bundle, like the other BLE tools:
    open -a ~/.rt950/BLEPython.app --args $PWD/tools/ble_console.py <address> 60
Output goes to ~/.rt950/console.log, because LaunchServices detaches stdout.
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


async def console(address, seconds):
    async with BleakClient(address, timeout=20.0) as client:
        uuids = {c.uuid.lower()
                 for s in client.services for c in s.characteristics}
        data_uuid = (UUID_DATA_PREFERRED
                     if UUID_DATA_PREFERRED in uuids else UUID_DATA_FALLBACK)

        # The module forwards nothing until authentication completes, and the
        # selector must match the rate the firmware has USART1 running at.
        await authenticate(client, None)
        print(f"connected {address}, listening {seconds:.0f}s")

        pending = bytearray()

        def on_notify(_sender, data):
            # Reassemble lines rather than printing packets. Notifications
            # arrive on BLE boundaries, not line boundaries, so printing them
            # raw splits messages in arbitrary places.
            pending.extend(data)
            while b"\n" in pending:
                line, _, rest = bytes(pending).partition(b"\n")
                pending.clear()
                pending.extend(rest)
                print(line.decode("ascii", "replace").rstrip("\r"))

        await client.start_notify(data_uuid, on_notify)
        await asyncio.sleep(seconds)
        await client.stop_notify(data_uuid)

        if pending:
            print(bytes(pending).decode("ascii", "replace"))
        print("-- console ended --")


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    address = sys.argv[1]
    seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 60.0

    if not sys.stdout.isatty():
        path = os.path.expanduser("~/.rt950/console.log")
        os.makedirs(os.path.dirname(path), exist_ok=True)
        f = open(path, "w", buffering=1)
        sys.stdout = sys.stderr = f

    try:
        asyncio.run(console(address, seconds))
    except Exception as exc:                        # noqa: BLE001
        print(f"failed: {exc!r}")


if __name__ == "__main__":
    main()
