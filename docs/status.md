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

Rung 6, operating screen and settings menu, built only on verified code. It was
superseded by rung 7 rather than passed in its own right.

Rung 7, full operation. VFO and memory modes on three radios, the menus, the
channel browser, zones, scanning and multi-tap naming. It is the firmware in day
to day hardware testing. Reception on it is confirmed, including after a cold
power cycle, now that the RF relays are selected on every tune.

Rung 8, tone squelch. Built and not yet tested. It steps through five phases,
and the one that matters is squelch staying shut on a signal carrying the wrong
tone, because an enable that never rejects anything looks like success. Its RF
front end is confirmed live by register capture.

Rung 9, factory calibration, read only. Built and not yet tested.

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

## Findings From The Radio, Not From Headers

Two things were settled this session by reading the radio rather than reasoning
about it, and both had been wrong in a way that looked right.

Zone names are at 0x00C000, ten of them at a 16 byte pitch, 12 bytes of text,
0xFF padded, reading ZoneOne through ZoneTen. A dump over the Bluetooth CPS
link confirms it. The competing address 0xA200 comes from Radtel's RT-900
source, which is a different radio; 0xA200 is erased here.

Which zone a channel belongs to is still unknown. The map region at 0x00D000 is
entirely erased on the test radio and nothing else found so far carries the
assignment, so the interface leaves the zone line blank rather than defaulting
to zone one. The way to settle it is the method that established the channel
table: make an assignment with the vendor CPS, dump, and diff.

The host side CPS tools were decrypting wrongly. cps_xor in the firmware skips
a byte when the key byte is a space, or when the byte is 0x00, 0xFF, equal to
the key byte, or its complement. tools/ble_dump.py and the web config tool both
applied a plain XOR. Because the key in use has a space at index 0, every fourth
byte came back altered by 0x20 -- which for text is a case flip, so the zone
names read "zonethreE" and it looked like a font or case bug rather than a
decryption one. Both tools now mirror the firmware.

## Register 0x51, And Why The Radio Went Deaf

Recorded in full because it was misdiagnosed twice and the evidence to get it
right was already in the tree.

The symptom was a radio that received nothing at all. The cause was that tone
handling had been added to apply_settings, so register 0x51 was written on
every tune and every channel change. Both values it can write are wrong:

    0x51 = 0x904A   enables the decoder.  ABSENT from V0.27 and V0.29.
    0x51 = 0x0300   written by disable.   Present -- but src/app/cps.c writes
                                          exactly this value, commented
                                          "mute RF while programming".

So the enable value is fabricated, and the disable value is the OEM's RF mute.
Putting either on the tuning path silences the receiver permanently.

An earlier version of the same function also did a read-modify-write clearing
bit 15 of register 0x37, commented "sub-audio enable". 0x37 is the power and
DSP control register. That write is gone and nothing replaces it.

Three process failures, all of them ones this project had already written down:

Register values were changed twice on reasoning rather than by bisecting. The
second change broke something that had been working. Building rung 5 -- the
verified receive-only ladder rung -- answered in one flash which side of the
code the fault was on, and should have been the first move rather than the
third.

"Present" was treated as "correct". verify_registers.py exists precisely
because present is weak evidence and absent is strong, and the tool's own
documentation says so. 0x0300 being present in the OEM says nothing about what
it does there.

The answer was already in the repository. A grep for the value would have found
cps.c writing it as a mute, with a comment saying so.

Tone squelch is therefore unimplemented rather than broken: the tone is stored
and displayed and never programmed, and the tone scan is inert and shows N/A.
Both wait on finding the real enable and disable values in the OEM.

## Fonts And Sizing

The flash holds two ASCII faces, 6x16 and 13x24, and nothing between them.
FONT_SMALL is an alias of the 6x16 face; FONT_DISPLAY is 32x48, digits only,
and unverified. So a built in size step is more than double, which made "a
little smaller" impossible to honour.

There is now a scaling renderer that draws either face at num/den of its stored
size, giving an eleven rung ladder from 6x12 to 26x48. Downscaling ORs the
source pixels covered by each destination pixel rather than sampling one of
them: sampling one bit text drops whole strokes, and a stroke slightly too
thick is legible where a missing one is not. Scaled text gets a pixel of
tracking added outside the scale, because the face's own side bearing shrinks
with everything else.

Sizes live in RAM and are set from a TEXT SIZE list on the radio, so trying one
costs a knob turn rather than a flash cycle. include/app/theme.h holds the
tokens; layout is computed from them rather than written down, after a session
where raising one font size left the battery overlapping the first row and the
signal bar outside its panel.

The OEM has more real faces than are used: the CJK tables carry fullwidth Latin
in GB2312 row 0xA3. Adopting those needs the glyph addressing proved against a
named character on the radio first, because font geometry has produced
convincing wrong output in this project three separate times.

## Redraw

Moving a menu highlight used to clear the whole list panel and repaint every
row, and each row was blanked with a fill before its text was drawn, so the
reader saw a black row for a frame before the new content landed. Neither is
needed: the glyph renderer paints each character's own background and the
strings are padded to the column width, so a row clears itself by being drawn.
Selection movement now redraws two rows, a value change redraws one, and a full
repaint happens only when the view scrolls or the structure changes.

## Configuration Tool

tools/webcps is a browser based CPS speaking the same protocol as cps_flash.py
and src/app/cps.c over Web Bluetooth. It connects, authenticates the module,
opens a session, reads and writes channel records, and exports CHIRP CSV.
Writes of vendor specific structures are refused unless the radio answered the
model exchange with RT-950, because PROGRAMBT9000U is shared across this family
and a successful handshake does not identify what answered.

Web Bluetooth is Chrome and Edge on desktop and Chrome on Android. It is not in
Safari, and every browser on iOS uses Safari's engine, so iPhones and iPads
cannot run it whatever browser is installed.

## Open Issues

Switching off under this firmware drained a full battery overnight. The
bootloader starts the independent watchdog, it keeps counting in STOP mode, and
nothing fed it while asleep, so it reset the radio every few seconds. Each reset
re-latched the power hold on PB9 and ran a full boot, display and splash
included, before the power knob check sent it back to sleep. The fix, not yet
verified on hardware: power_off() leaves a marker in .noinit memory, and
power_boot_check() at the very top of main() goes straight back to sleep if the
marker is present and the switch still reads off; the watchdog is also set to
its longest period, roughly 26 seconds, before sleeping. The next real boot
prints how many times sleep was re-entered, which is how to verify it.

The splash image in the radio's flash still carries a baked in LOADING caption
from before the firmware drew its own. A regenerated image without it is built
locally; until it is written to the radio, both captions appear.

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

The zone to channel assignment is undecoded, so the zone line on the main
screen is always blank.

Radio settings still live in the wear levelled configuration region, whose
layout has not been proved for writing, so the web tool reads but does not edit
them.

FONT_DISPLAY base address is unconfirmed.

The SI4732 reports a part number of 0x3F, which is not a documented value.

The streaming updater rewrite fails at block 16 with a CRC desync and is
stashed. The buffered updater is what is in use.

## Not Started

Transmit, deliberately, for the reasons under Rungs above.

Bluetooth audio. The module is used as a data bridge only.

Voice prompts. Tone patterns only.

## The RF Receive Relays, And Why Reception Kept Coming And Going

The single most expensive thing found so far, because it presented as
intermittent and therefore as several unrelated faults.

Two GPIO pins decide whether anything reaches the front end at all:

    PE13   U6R_EN, the UHF receive relay   (PE12 is the VHF one)
    PB0    V3R_EN, the LNA

With them clear, the chip can be perfectly configured -- REG_30 = 0xBFF1 (RX
on), correct frequency in 0x38/0x39, correct bandwidth in 0x43, correct AF
routing in 0x47/0x48 -- and register 0x67 reads 0x0000. Not a low noise floor.
Zero. Nothing is arriving.

Only rung 5 ever set them. Every other build inherited whatever state boot left
behind.

WHY IT LOOKED INTERMITTENT

GPIO state survives the software reset the updater uses. So flashing rung 5,
which sets the relays, and then flashing rung 7 on top left the relays set and
rung 7 appeared to receive perfectly. A cold power cycle cleared them and the
same image was deaf. That is why reception was repeatedly "fixed" and
repeatedly came back broken with no change that could account for it, and why
several register-level guesses were made chasing a fault that was never in the
registers.

HOW IT WAS FOUND

By capturing the same register and GPIO dump from a build that receives and one
that does not, and diffing. Every chip register was identical. The entire
difference was GPIOE bit 13 and GPIOB bit 0:

    rung 5 (hears)      E=0xA9FF  B=0x13B9  67=0x8A     <- live RSSI
    rung 7/8 (deaf)     E=0x89FF  B=0x13B8  67=0x0000

That comparison took one flash each and should have been the first move rather
than the fifth. Four rounds of reasoning about driver code preceded it, each
plausible and each wrong, because the fault was not in the code being reasoned
about.

The relay selection now lives in rx_path_receive() and is applied on every
tune, since the band decides which relay and a retune can cross the boundary.

## Receiving: One Function, Not Four Scattered Calls

Written down because it was not, and that cost a rung.

Bringing this radio into receive takes four things, and only one of them is
obvious:

  1. Tune chip 0.
  2. Enable chip 0's receiver and route its audio out. Tuning alone reports a
     frequency and demodulates nothing.
  3. Silence chip 1. Two BK4829s share one audio bus; the untuned one mixes
     into the speaker unless its 0x47 and 0x48 are zeroed.
  4. Select the RF relay for the band. PE13 for UHF, PE12 for VHF. On UHF with
     the VHF path selected, RSSI sits at a false floor around 0x37-0x3B instead
     of 0x73-0x7B, which looks like poor sensitivity rather than a wrong relay.

Plus PC12 HIGH to route BK4829 audio to the speaker rather than the DAC beep
path, and PE4 for the amplifier rail. PE7 must be LOW: main.c's comment saying
HIGH means "RX/speaker mode" is wrong for this path and HIGH kills reception.

All of that lived inside one static function in src/tests/rung5.c. Rung 5
worked; nothing else could use what made it work without copying it. Writing
rung 8 from scratch reproduced step 1 and missed 2, 3 and 4, so it tuned
correctly and heard nothing -- which reads as a driver fault, not a missing
call, and sent the search in the wrong direction twice.

It is now src/app/rx_path.c, one documented function, callable from anywhere.
Rung 7 and rung 8 call it. Rung 5 still has its own copy, which pairs the GPIO
work with its own audio and chip initialisation, so it stays as the separate,
verified reference rather than being migrated.

The general lesson: if a thing is only correct in one file, it is not
documented, it is remembered. Anything a future rung will need has to be
callable, not findable.

## Untested Surface

A large body of application code predates the ladder: menus, scanner, APRS,
DTMF, DCS, GPS, the SI4732 receiver, cross band repeat, the spectrum analyser,
zone browsing and text entry. CTCSS now has rung 8 and factory calibration has
rung 9, both because leaving them untested is what allowed a fabricated
register value and an unread calibration byte to sit unnoticed until they took
the receiver down. It compiles and is roughly code
complete. None of it has been through a rung and it should be treated as
unverified. Describing it as implemented is what made the previous README
misleading.
