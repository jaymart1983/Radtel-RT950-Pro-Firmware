# Verifying Our Register Values Against The OEM Firmware

Written after a long session of chasing an audio artefact by hypothesis, which
was slow and produced several confident wrong answers. This is the method that
should have been used first.

## The problem with how we were working

Our BK4829 configuration came from reverse engineering the OEM firmware. Nobody
had checked, afterwards, that each value we write actually appears in that
firmware. So when the audio was wrong, every debugging session started from
"which of these values is doing it" with no way to tell which ones were even
real.

Two things followed from that. Time went into testing values that were correct,
and one fabricated value sat unquestioned for months because it looked exactly
like its neighbours.

## The method

The OEM does not store its register configuration as a data table. It writes
registers from inline code, so the constants are encoded inside Thumb-2
instructions and a plain byte search for them fails. A first pass searching the
binary for 16-bit literals found only 13 of 26 values and concluded, wrongly,
that our table was mostly fabricated.

Decoding the instruction encodings finds them properly. Three forms matter:

- `MOVW` (T3): a full 16-bit immediate split across both halfwords
- `MOV.W` (T2): an 8-bit value plus a rotation, ARM's "modified immediate"
- `MOVS`: 8-bit immediates, for small values

Decode all three across the image, collect the immediates, and check our values
against that set. `tools/verify_registers.py` does this.

A value being present is not proof it is written to the register we think, since
the same constant can occur elsewhere. A value being **absent** is much stronger:
it cannot have come from this firmware.

## Results

Checked against both `V0.27` and `V0.29`, with identical results.

### Initialisation table: 29 of 30 verified

Every value in `init_phase*` appears in both firmwares except one.

    reg 0x1C = 0x0F80   ABSENT from V0.27 and V0.29

That is the only value in our entire BK4829 configuration with no counterpart in
the OEM. It is an audio register, commented "AF gain DAC".

It is now removed rather than corrected, because the OEM's value is unknown.
Sites near a plausible write load `0x0059`, `0x010B` and `0x07C0` into the value
register, but `movs r0, #0x1C` occurs in far too many unrelated contexts for that
to count as evidence. Guessing from it would repeat the mistake that caused the
AGC regression below.

### Audio filter block: all verified

Every value in `bk4829_audio_filter_config` is present in both firmwares:
`0x58`, `0x72`, `0x70`, `0x5D`, `0x59` (both writes), `0x5A`, `0x5B`, `0x5C`,
`0x3F`.

This matters because that block does **not** match Radtel's RT-900 driver, which
never writes four of those registers at all. The mismatch is because they are
different radios, not because our values are wrong. The block was briefly removed
during debugging and has been restored.

## What is safe to borrow from the RT-900 source, and what is not

Radtel's RT-900 source is genuinely useful, but not uniformly so, and getting
this wrong caused a serious regression.

**Structural facts port.** Register `0x43` selects the IF filter, and `0x3028`
and `0x4048` are the two values it takes. That is a fact about the chip, it was
missing from our driver entirely, and adopting it fixed garbled audio.

**Board-specific calibration does not port.** The AGC values differ throughout,
and substituting the RT-900's made reception substantially worse. AGC is matched
to a particular front end: its gain distribution, its filters, its noise floor.
The RT-900 is a different radio.

The rule: borrow what describes the chip, verify anything that describes the
board against our own firmware.

## The filter bandwidth values, corrected

Adopting Radtel's `0x43` pair from the RT-900 fixed garbled audio, but only one
of the two values is right for this radio.

    wide    0x3028   present in RT-900 and in RT-950 V0.27 and V0.29
    narrow  0x4048   RT-900 only. ABSENT from both RT-950 images.

Decoding the immediates loaded beside the register `0x43` write site in both
RT-950 images gives `0x4008` alongside `0x3028`. One bit apart from the RT-900's
narrow value, bit 6. Bandwidth selection itself is bits 5 and 4, so bit 6 is some
other filter property this radio does not set.

This is the same lesson as the AGC regression, caught earlier: half of a borrowed
pair was correct and half was not, and only checking against our own firmware
separated them. The channel under test is narrow, so the radio has been running
with that extra bit set since the bandwidth fix went in.

## Doing this for the rest of the drivers

The same check should be run over every hardcoded register value we write, not
just the BK4829. Anything that comes back absent is either fabricated or was
transcribed wrongly, and both are worth knowing before they are debugged by
hypothesis.

    python3 tools/verify_registers.py <decrypted.bin> <reg>=<value> ...
