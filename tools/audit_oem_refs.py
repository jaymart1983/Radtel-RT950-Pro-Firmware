#!/usr/bin/env python3
"""
Check every "@ 0x08xxxxxx" claim in our source against the OEM firmware.

WHY

The tree carries hundreds of comments naming an address in Radtel's firmware as
the origin of some value or behaviour. They read as authority and were treated
as such, but several have turned out to be wrong:

  0x08012FF8  named "OEM keypad scan"      -> actually wear-levelling bitmap code
  0x0802F706  named the key code table     -> unrelated bytes, differs by version
  0x0802F6F2  named the column table       -> reads 0xe8ee where the driver uses 0x0E

A wrong address is worse than no address, because it stops the next person
looking. This checks the cheap, mechanical properties of every claim so the
doubtful ones can be re-derived rather than trusted.

WHAT IT CAN AND CANNOT TELL YOU

It can tell you an address is outside the image, or that it does not begin a
function. It cannot tell you the function does what the comment says. So treat
a pass as "not obviously wrong" and a failure as "do not trust this line".

Thumb function entry is nearly always a push: B5xx (push {..,lr}) or E92D
(push.w). Data tables and mid-function addresses will not match, and plenty of
legitimate references point at data, so the report separates those cases rather
than calling them all errors.

USAGE
    python3 tools/audit_oem_refs.py <decrypted-oem.bin> [source-root]
"""

import os
import re
import struct
import sys

BASE = 0x08003000          # application load address
REF = re.compile(r"@\s*(0x08[0-9A-Fa-f]{6})")


def bl_targets(data):
    """Every address reached by a BL in the image.

    A far stronger test than inspecting the first instruction: leaf functions
    need not start with a push, but a function that is never called from
    anywhere is not the function a comment names.
    """
    out = set()
    for i in range(0, len(data) - 3, 2):
        hw1 = struct.unpack("<H", data[i:i + 2])[0]
        hw2 = struct.unpack("<H", data[i + 2:i + 4])[0]
        if (hw1 & 0xF800) != 0xF000 or (hw2 & 0xD000) != 0xD000:
            continue
        s = (hw1 >> 10) & 1
        j1 = (hw2 >> 13) & 1
        j2 = (hw2 >> 11) & 1
        i1 = 1 - (j1 ^ s)
        i2 = 1 - (j2 ^ s)
        imm = ((s << 24) | (i1 << 23) | (i2 << 22)
               | ((hw1 & 0x3FF) << 12) | ((hw2 & 0x7FF) << 1))
        if s:
            imm -= 1 << 25
        out.add((BASE + i + 4 + imm) & 0xFFFFFFFF)
    return out


def classify(data, addr, called):
    off = addr - BASE
    if off < 0 or off + 4 > len(data):
        return "OUT OF IMAGE"
    if addr in called:
        return "called function"
    hw = struct.unpack("<H", data[off:off + 2])[0]
    if (hw & 0xFF00) == 0xB500 or (hw & 0xFFF0) == 0xB4F0:
        return "function entry"
    if hw == 0xE92D or (hw & 0xFFF0) == 0xE92D:
        return "function entry, never called"
    return "not a function entry"


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    with open(sys.argv[1], "rb") as f:
        data = f.read()
    called = bl_targets(data)
    print(f"distinct BL targets in image: {len(called)}")
    root = sys.argv[2] if len(sys.argv) > 2 else "."

    counts, flagged = {}, []
    for dirpath, _, names in os.walk(root):
        if any(p in dirpath for p in (".git", "build", "binary")):
            continue
        for name in names:
            if not name.endswith((".c", ".h")):
                continue
            path = os.path.join(dirpath, name)
            with open(path, errors="ignore") as fh:
                for n, line in enumerate(fh, 1):
                    for m in REF.finditer(line):
                        addr = int(m.group(1), 16)
                        verdict = classify(data, addr, called)
                        counts[verdict] = counts.get(verdict, 0) + 1
                        if verdict not in ("called function", "function entry, never called"):
                            flagged.append((path, n, addr, verdict,
                                            line.strip()[:80]))

    total = sum(counts.values())
    print(f"OEM address claims checked: {total}")
    for k, v in sorted(counts.items(), key=lambda kv: -kv[1]):
        print(f"  {v:4d}  {k}")

    print("\nClaims that do not begin a function "
          "(data references are legitimate; verify before trusting):")
    for path, n, addr, verdict, text in flagged[:40]:
        print(f"  {path}:{n}  {addr:#010x}  {verdict}")
        print(f"        {text}")
    if len(flagged) > 40:
        print(f"  ... and {len(flagged) - 40} more")


if __name__ == "__main__":
    main()
