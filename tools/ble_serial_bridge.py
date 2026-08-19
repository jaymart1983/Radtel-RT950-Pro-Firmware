#!/usr/bin/env python3
"""
Present the radio's Bluetooth link as a serial port.

WHY THIS SHAPE

CPS is now transport agnostic in the firmware: it answers on whichever port the
handshake arrived on, so a programming session works over Bluetooth. But the
tools that would use it expect a serial port. cps_flash.py takes a device path,
and CHIRP only knows how to open a serial port at all -- it has no concept of a
GATT characteristic.

Rather than teach every tool about BLE, this creates a pseudo-terminal and
forwards bytes between it and the radio. Anything that can open /dev/ttys00N
then works unmodified, including CHIRP.

    python3 tools/ble_serial_bridge.py <address> [seconds]
    -> /dev/ttys004        point CHIRP or cps_flash.py at this

It exits after the given time, default 300 seconds. That is deliberate: an
earlier version ran forever, so every launch left a process alive, and enough of
them wedges LaunchServices into refusing to start the bundle at all with error
-1712. A bridge that ends on its own cannot accumulate.

WHAT IT DOES NOT DO

It does not make CHIRP support this radio. CHIRP needs a driver module that
knows the RT-950's memory layout and protocol; this only gives that driver a
port to talk through. Writing the driver is a separate job, and it is the larger
half.

PACING

Writes are chunked and paced exactly as firmware upload is, for the same reason:
the module has no flow control between its radio side and its UART side and
silently drops whatever it cannot buffer. 20 bytes is the BLE payload limit here
and larger chunks fail, not degrade.
"""

import asyncio
import os
import pty
import sys
import termios
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

_site = os.path.expanduser("~/Library/Python/%d.%d/lib/python/site-packages"
                           % sys.version_info[:2])
if os.path.isdir(_site):
    sys.path.append(_site)

from bleak import BleakClient                          # noqa: E402
from firmware_upload_ble import (                      # noqa: E402
    authenticate, UUID_DATA_PREFERRED, UUID_DATA_FALLBACK, CHUNK, PACE,
)


async def bridge(address, seconds):
    master, slave = pty.openpty()

    # RAW MODE, both ends. Without this the terminal line discipline echoes
    # everything the host writes straight back to it, so the host reads its own
    # transmission as if it were the radio's reply. It shows up as a protocol
    # error rather than an echo: the CPS key exchange failed with "expected ACK,
    # got 0x44", and 0x44 is the 'D' of the "SEND" packet coming back.
    #
    # Raw also stops NL/CR translation, which would silently corrupt binary
    # flash data, and turns off canonical mode so bytes are not held until a
    # newline arrives.
    for fd in (master, slave):
        tty.setraw(fd)
        attrs = termios.tcgetattr(fd)
        attrs[3] &= ~(termios.ECHO | termios.ECHONL | termios.ICANON)
        termios.tcsetattr(fd, termios.TCSANOW, attrs)

    os.set_blocking(master, False)
    print(f"serial port: {os.ttyname(slave)}", flush=True)

    async with BleakClient(address, timeout=20.0) as client:
        uuids = {c.uuid.lower()
                 for s in client.services for c in s.characteristics}
        data_uuid = (UUID_DATA_PREFERRED
                     if UUID_DATA_PREFERRED in uuids else UUID_DATA_FALLBACK)

        await authenticate(client, None)
        print("authenticated, bridging", flush=True)

        def on_notify(_sender, data):
            os.write(master, bytes(data))

        await client.start_notify(data_uuid, on_notify)

        deadline = asyncio.get_event_loop().time() + seconds
        while asyncio.get_event_loop().time() < deadline:
            try:
                data = os.read(master, 4096)
            except BlockingIOError:
                await asyncio.sleep(0.005)
                continue
            except OSError:
                break

            for i in range(0, len(data), CHUNK):
                await client.write_gatt_char(data_uuid, data[i:i + CHUNK],
                                             response=False)
                await asyncio.sleep(PACE)
            await asyncio.sleep(0)

        print("bridge time limit reached, exiting", flush=True)


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    if not sys.stdout.isatty():
        path = os.path.expanduser("~/.rt950/bridge.log")
        os.makedirs(os.path.dirname(path), exist_ok=True)
        f = open(path, "w", buffering=1)
        sys.stdout = sys.stderr = f
    try:
        seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 300.0
        asyncio.run(bridge(sys.argv[1], seconds))
    except Exception as exc:                            # noqa: BLE001
        print(f"failed: {exc!r}")


if __name__ == "__main__":
    main()
