#!/usr/bin/env python3
"""
Read radio flash over Bluetooth, using the CPS protocol.

WHY THIS EXISTS

cps_flash.py talks to a serial port. When the only link is Bluetooth there was
no way to read flash at all, which meant questions about what is actually
stored where got answered from headers instead of from the radio. Two of those
headers already disagree with each other about the zone map, and the project's
own history says the way that gets settled is a dump, not an argument.

USAGE
    ble_dump.py <address> <addr_hex> <len_hex> <outfile>

Output goes to the file; progress goes to ~/.rt950/ble.log as with the other
BLE tools, because LaunchServices detaches stdout from an .app bundle.
"""

import asyncio
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

_site = os.path.expanduser("~/Library/Python/%d.%d/lib/python/site-packages"
                           % sys.version_info[:2])
if os.path.isdir(_site):
    sys.path.append(_site)

from bleak import BleakClient                                   # noqa: E402
from firmware_upload_ble import (                               # noqa: E402
    BleLink, authenticate, UUID_DATA_PREFERRED, UUID_DATA_FALLBACK,
)

ACK = 0x06

# The key table and its derivation are the OEM's, reproduced in src/app/cps.c.
XOR_KEY_TABLE = [
    b'BHT ', b'CO 7', b'A ES', b' EIY', b'M PQ', b'XN Y', b'RVB ', b' HQP',
    b'W RC', b'MS N', b' SAT', b'K DH', b'ZO R', b'C SL', b'6RB ', b' JCG',
    b'PN V', b'J PK', b'EK L', b'I LZ',
]


async def expect(link, n, what, timeout=4.0):
    waited = 0.0
    while len(link.rx) < n:
        await asyncio.sleep(0.02)
        waited += 0.02
        if waited > timeout:
            raise SystemExit(f"timed out waiting for {what}: "
                             f"got {bytes(link.rx)!r}")
    out = bytes(link.rx[:n])
    del link.rx[:n]
    return out


async def run(address, addr, length, outpath):
    async with BleakClient(address) as client:
        uuids = {c.uuid.lower() for s in client.services for c in s.characteristics}
        data_uuid = (UUID_DATA_PREFERRED if UUID_DATA_PREFERRED in uuids
                     else UUID_DATA_FALLBACK)

        await authenticate(client, None, baud_sel=2)
        link = BleLink(client, data_uuid)
        await link.start()

        link.rx.clear()
        await link.write(b"PROGRAMBT9000U")
        if (await expect(link, 1, "handshake ack"))[0] != ACK:
            raise SystemExit("handshake refused")

        await link.write(b"F")
        ident = await expect(link, 16, "identity")
        await link.write(b"M")
        model = await expect(link, 12, "model")
        print(f"  identity {ident!r}")
        print(f"  model    {model!r}")

        # Selector 0x10 makes index_encry 1, so the key index is byte 5.
        key_idx = 3
        pkt = bytearray(25)
        pkt[0:4] = b"SEND"
        pkt[4] = 0x10
        pkt[5] = key_idx
        await link.write(bytes(pkt))
        if (await expect(link, 1, "key ack"))[0] != ACK:
            raise SystemExit("key exchange refused")

        key = XOR_KEY_TABLE[key_idx]
        print(f"  session key {key!r}")

        def unxor(buf, base):
            """Mirror cps_xor in src/app/cps.c, skip rules and all.

            A plain XOR is wrong and fails quietly: the key byte at index 0 of
            this table entry is a space, which the firmware never applies, so
            every fourth character came back with its case flipped and the zone
            names read "zonethreE". That looks like a font or a case bug rather
            than a decryption one, which is exactly why it is worth mirroring
            the firmware rather than reimplementing the idea of it.
            """
            out = bytearray(len(buf))
            for i, b in enumerate(buf):
                k = key[(base + i) & 3]
                if k == 0x20 or b in (0x00, 0xFF) or b == k or b == (k ^ 0xFF):
                    out[i] = b
                else:
                    out[i] = b ^ k
            return bytes(out)

        out = bytearray()
        CH = 64
        while len(out) < length:
            n = min(CH, length - len(out))
            a = addr + len(out)
            await link.write(bytes([0x52, (a >> 16) & 0xFF,
                                    (a >> 8) & 0xFF, a & 0xFF, n]))
            await expect(link, 5, "read echo")
            enc = await expect(link, n, "read data")
            out.extend(unxor(enc, 0))
            print(f"  {len(out)}/{length}")

        await link.write(b"E")

        with open(outpath, "wb") as f:
            f.write(out)
        print(f"wrote {len(out)} bytes to {outpath}")


def main():
    if not sys.stdout.isatty():
        path = os.path.expanduser("~/.rt950/ble.log")
        os.makedirs(os.path.dirname(path), exist_ok=True)
        f = open(path, "w", buffering=1)
        sys.stdout = f
        sys.stderr = f

    if len(sys.argv) != 5:
        sys.exit(__doc__)

    asyncio.run(run(sys.argv[1], int(sys.argv[2], 0),
                    int(sys.argv[3], 0), sys.argv[4]))


if __name__ == "__main__":
    main()
