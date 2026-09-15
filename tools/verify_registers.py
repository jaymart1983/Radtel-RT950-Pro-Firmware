#!/usr/bin/env python3
"""
Check whether register values we write actually appear in the OEM firmware.

WHY

Our register configuration came from reverse engineering, and nobody checked
afterwards that each value really occurs in the firmware it supposedly came
from. So when behaviour was wrong, debugging started from "which of these is
doing it" with no way to tell which values were even real. One fabricated value
sat unnoticed for months because it looked like its neighbours.

HOW

The OEM writes registers from inline code rather than a data table, so the
constants live inside Thumb-2 instructions and a plain byte search misses them.
A first attempt at this searched for 16-bit literals, found half our values, and
concluded wrongly that the table was mostly fabricated.

Three encodings matter:

    MOVW  (T3)   full 16-bit immediate, split across both halfwords
    MOV.W (T2)   8-bit value plus rotation, ARM's "modified immediate"
    MOVS         8-bit immediates

This decodes all three and reports which of the given values are present.

WHAT THIS CANNOT SEE, AND WHY IT MATTERS

Values the firmware BUILDS rather than loads are invisible here. The BK4829
CTCSS enable is the example that cost real time: the OEM never materialises a
16-bit constant for it, it does

    and.w r0, r1, #0x7f        ; r1 = gain byte from calibration
    orr.w r1, r0, #0x9000      ; <- the value, assembled at runtime
    movs  r0, #0x51

so every candidate enable value came back ABSENT and was written off as
fabricated. It was not; it was a legal value of a form this scan does not
reach. ORR.W, ADD, LSL-and-combine and anything else that composes a constant
from parts will all read as absent.

So ABSENT means "not loaded as a literal", not "not used". When a value comes
back absent and you still believe in it, disassemble around the register write
before concluding anything.

READING THE RESULT

Present is weak evidence: the same constant can occur for unrelated reasons.
ABSENT is strong: the value cannot have come from this firmware, so it was
either invented or transcribed wrongly.

USAGE
    python3 tools/verify_registers.py firmware.bin 0x1C=0x0F80 0x48=0xB3FF
    python3 tools/verify_registers.py firmware.bin --values 0x3028 0x4048
"""

import struct
import sys


def thumb_expand(i, imm3, imm8):
    """ARM's ThumbExpandImm: 8 bits plus a rotation, or a repeated byte."""
    v = (i << 11) | (imm3 << 8) | imm8
    if ((v >> 10) & 3) == 0:
        sel = (v >> 8) & 3
        if sel == 0:
            return imm8
        if sel == 1:
            return (imm8 << 16) | imm8
        if sel == 2:
            return (imm8 << 24) | (imm8 << 8)
        return (imm8 << 24) | (imm8 << 16) | (imm8 << 8) | imm8
    unrot = 0x80 | (v & 0x7F)
    rot = (v >> 7) & 0x1F
    return ((unrot >> rot) | (unrot << (32 - rot))) & 0xFFFFFFFF


def immediates(data):
    """Every 16-bit immediate loadable by MOVW, MOV.W or MOVS in the image."""
    found = set()

    for i in range(0, len(data) - 3, 2):
        hw1 = struct.unpack("<H", data[i:i + 2])[0]
        hw2 = struct.unpack("<H", data[i + 2:i + 4])[0]
        if hw2 & 0x8000:
            continue
        if (hw1 & 0xFBF0) == 0xF240:                       # MOVW T3
            found.add(((hw1 & 0xF) << 12) | (((hw1 >> 10) & 1) << 11)
                      | (((hw2 >> 12) & 7) << 8) | (hw2 & 0xFF))
        elif (hw1 & 0xFBEF) == 0xF04F:                     # MOV.W T2
            found.add(thumb_expand((hw1 >> 10) & 1,
                                   (hw2 >> 12) & 7, hw2 & 0xFF) & 0xFFFF)

    for i in range(0, len(data) - 1, 2):                   # MOVS imm8
        hw = struct.unpack("<H", data[i:i + 2])[0]
        if (hw & 0xF800) == 0x2000:
            found.add(hw & 0xFF)

    return found


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)

    with open(sys.argv[1], "rb") as f:
        data = f.read()

    present = immediates(data)
    print(f"{sys.argv[1]}: {len(data)} bytes, "
          f"{len(present)} distinct immediates")

    args = sys.argv[2:]
    if args and args[0] == "--values":
        pairs = [(None, int(a, 0)) for a in args[1:]]
    else:
        pairs = []
        for a in args:
            reg, _, val = a.partition("=")
            pairs.append((int(reg, 0), int(val, 0)))

    missing = 0
    for reg, val in pairs:
        ok = val in present
        missing += 0 if ok else 1
        label = f"reg {reg:#04x} = " if reg is not None else ""
        print(f"  {label}{val:#06x}  {'present' if ok else 'ABSENT'}")

    print(f"\n{len(pairs) - missing}/{len(pairs)} verified"
          + (f", {missing} ABSENT and therefore not from this firmware"
             if missing else ""))


if __name__ == "__main__":
    main()
