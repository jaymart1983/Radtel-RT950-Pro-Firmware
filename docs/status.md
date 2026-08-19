# Completed Work

A record of what has been built and verified on real hardware, what was learned
along the way, and what remains open. Written to be read by someone picking the
project up cold.

The distinction that matters throughout: "verified" means it was observed
working on the radio. A great deal of other code in this tree compiles and
looks reasonable but has never been run, and is listed separately at the end.

## Method

Work proceeds as a test ladder. Each rung is a complete firmware build that
proves one layer, is flashed, and is confirmed on the radio before the next
rung is written. A rung is not considered passed because it compiles.

This came out of a failure. An earlier attempt jumped straight to a full
firmware image, which produced a garbled display, dead keys and an unresponsive
power knob, with no way to tell which of a dozen subsystems was at fault. The
ladder exists so that when something breaks there is exactly one new thing it
can be.

A second rule came out of the same period: change one variable per flash. It
has been broken twice in this project and both times produced a confident wrong
conclusion that took longer to undo than the original problem.

## Rungs

Rung 1, scheduler and inputs. Tasks dispatch at their registered intervals.
The keypad scanner and the rotary encoder produce events. The encoder is read
by both edge interrupts on both lines, giving 546 counts against 546 detents.

Rung 2, display driven from events. Screen content changes in response to the
event queue rather than being drawn inline, which proves the decoupling between
input and rendering.

Rung 3, channel store. The 990 channel table is read from SPI flash and decoded
against channels whose contents were known in advance. Channels that were never
programmed read back as empty rather than as garbage.

Rung 4, VFO and settings. Wear levelled configuration is located and decoded,
and reads back the three frequencies that had been set on the radio by hand.

Rung 5, receiver. The BK4829 is tuned to a channel from the verified table, the
receive path is enabled, and RSSI and squelch track a real transmitter. Audio
from another radio is audible through the speaker.

Rung 5 never transmits. bk4829_enable_tx and bk4829_set_tx_power are not called
anywhere in it and the PTT inputs are not read. Transmitting is legally
regulated, it can damage a PA driven into a bad load, and the calibration data
that gives a power setting its meaning has not been validated. Transmit gets
its own rung, entered deliberately, after receive is fully trusted.

## Verified On Hardware

Display. ST7789V 240x320 over an 8080 parallel bus. Fonts are read from SPI
flash. All faces in this flash are column major, one byte per eight vertical
pixels with bit 0 topmost. Large ASCII is 13 by 24 at stride 39 from
FLASH_ADDR_FONT_ASCII_L. Medium ASCII is 6 by 16 at stride 12. Three CJK faces
are located and rendering.

Inputs. Keypad, rotary encoder, side keys and the power knob all produce
events. Power knob latency was traced and fixed.

SPI flash. The fitted part is 4 MB, not the 2 MB Winbond the code originally
assumed. The full occupancy map is recorded in include/drivers/flash_layout.h.

Receiver. Tunes, locks, demodulates. RSSI tracks signal strength and squelch
opens on a carrier. Audio is audible.

Bluetooth firmware flashing. A 27 KB image transfers in seven to eight seconds
with no cable, first attempt, no retries. See docs/bluetooth.md.

In application updater. The radio can be reflashed from the running
application, over either the cable or Bluetooth, without entering the
bootloader by hand.

Power saving. Backlight and keypad illumination blank after ten seconds idle
and relight on any key, knob detent, PTT, side key or power button. The green
LED pulses while blanked so a dark radio is still visibly powered.

## Findings That Corrected A Wrong Assumption

These are recorded because in each case the code looked correct and produced
plausible output while being wrong.

Frequency registers take 10 Hz units. Registers 0x38 and 0x39 were being
written in Hz, which commanded the synthesiser to ten times the intended
frequency, 4.6 GHz for a 462 MHz channel. The receiver never locked. This one
bug also invalidated several earlier experiments whose null results had been
recorded as exonerating other subsystems: a test that shows no change while the
receiver cannot lock says nothing at all.

RSSI is register 0x67, not 0x0C.

Channel frequencies are packed BCD stored least significant byte first. The
decoder and the encoder shared the same byte order mistake, so a round trip
test passed while both directions were wrong. VFO records use a different
encoding again, one decimal digit per byte, and that codec was correct from the
start. Two different frequency formats genuinely coexist in this firmware.

VFO configuration is wear levelled at 0x008000 with a slot stride of 98 bytes.
Both the base address and the stride had been wrong, and the combination
returned data that looked structured and meant nothing. It was settled by
inverting the method: three known frequencies were set on the radio and flash
was searched for their byte patterns, rather than assuming an address and
judging the output.

UHF receive requires PE13. The relay helper enabled only the VHF path and was
commented as simplified, which held RSSI at a false floor.

The Bluetooth module's UART rate is selected by byte 4 of the authentication
serial, and the documented mapping is wrong. Selector 2 gives 115200, not the
documented 6.

Font geometry produced convincing wrong output three separate times, including
a stride that rendered readable text in an offline preview and garbage on the
radio. The working method is to predict the flash address of a specific named
character and verify that glyph, rather than to judge a screenful by eye.

## Bugs Fixed

The updater never fed the watchdog. It runs with interrupts disabled for the
whole transfer so nothing else could feed it either. A cable flash is short
enough to fit inside the timeout, which is why this went unnoticed.

wl_read was called with a 64 byte buffer for a record that is 0x80 bytes,
overflowing the stack and silencing the radio.

Three UARTs could lock up on an overrun error because the ORE flag was never
cleared. Framing registers were also being inherited rather than set.

A retune produced a loud pop on every knob click. The transient is the audio
stage seeing the demodulator stop and restart, so it is muted at PE1 across the
whole retune rather than sequenced around.

Diagnostic code in rung 5 was taking USART1 off its pin to measure the
Bluetooth line, every two display ticks, for 300 ms at a time. The Bluetooth
UART was therefore dead about 80 percent of the time and a flash could only
start if its handshake landed in a gap. This presented as an intermittent
connection fault rather than a firmware one, because once a handshake got
through the updater takes over the UART and never returns to the display loop.
The measurement is still available but now only when explicitly triggered.

## Boot Audio, Solved

Worth recording because the fix was nowhere near where the search was.

The radio made a burst of noise at power on. The stock firmware does not, so it
was ours. Four separate attempts moved the mute earlier -- into the audio gate,
then the top of main(), then SystemInit ahead of the clock setup -- and none
changed anything.

The cause was that our boot sequence unmuted the speaker three times: an
explicit clear of PE1 in hw_init commented "unmute speaker", and two more in the
audio bring-up. Every mute was being undone further down. Moving it earlier
could never have worked, and nobody checked whether something was clearing it.

Why that code existed is the useful part. It was copied from the OEM's boot
state and the comment says so: PE1=LOW (unmuted). The OEM can afford an unmuted
speaker at boot because it holds a "loading" splash for a second or more first,
long enough for the rails, the PLL and the front end to settle before anything
is audible. We reach a drawn screen in a fraction of that, so the same GPIO
state exposes the transient the delay hides.

Copying the OEM's end state without its timing is the same error as adopting the
RT-900's AGC values: correct in its original context, wrong in ours.

## Open Issues

Audio quality is poor on some channels. The leading suspect is that the channel
bandwidth flag is never programmed into the BK4829. It is parsed from flash,
displayed on screen and stored in VFO state, but no code writes it to the chip,
so every channel receives at whatever fixed value the initialisation table
sets. A receiver stuck wide on a narrow signal is quiet, and stuck narrow on a
wide signal distorts, and both symptoms have been reported.

AGC and calibration registers are hardcoded in the initialisation table where
the OEM loads per radio calibration from flash. Registers 0x49, 0x4A, 0x7E,
0x44 and 0x45 are the specific ones.

Battery scaling is not calibrated. The ADC channel was wrong and has been
corrected to channel 1, but the conversion from the raw reading to volts is
inherited and has never been checked against a meter. It gives a stable
relative reading and an approximate voltage. The level thresholds are worse:
the top threshold is 0xBB, while a charged pack reads about 0x99 on the
corrected channel, so the level enum would under report.

The case runs warm after extended use.

The residual tail on unkey is very short but not silent. The stock firmware has
none, so it is reachable.

FONT_DISPLAY base address is unconfirmed.

The SI4732 reports a part number of 0x3F, which is not a documented value.

The streaming updater rewrite fails at block 16 with a CRC desync and is
stashed. The buffered updater is what is in use.

## Not Started

Transmit, deliberately, for the reasons under Rungs above.

Bluetooth audio. The module is used as a data bridge only.

Voice prompts. Tone patterns only.

## Untested Surface

A large body of application code predates the ladder: menus, scanner, APRS,
DTMF, CTCSS and DCS, GPS, the SI4732 receiver, cross band repeat, the spectrum
analyser, zone browsing and text entry. It compiles and is roughly code
complete. None of it has been through a rung and it should be treated as
unverified. Describing it as implemented is what made the previous README
misleading.
