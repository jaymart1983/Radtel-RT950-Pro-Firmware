# Web config tool

A browser based CPS for the RT-950 Pro. It speaks the same protocol as
`tools/cps_flash.py` and `src/app/cps.c`, over Web Bluetooth instead of a
cable or a Python BLE stack.

## Running it

It needs a secure context, so open it from https or from localhost. From the
repository root:

    python3 -m http.server -d tools/webcps 8000

then open http://localhost:8000

## Where it works

Web Bluetooth is in Chrome and Edge on desktop, and Chrome on Android.

It is not in Safari, and every browser on iOS is Safari underneath, so an
iPhone or iPad cannot run this whatever browser is installed. That is the one
thing the "just use the phone's browser" plan does not get you, and it is worth
knowing before the mobile layout gets any more attention. Android phones work.

## What it does now

- Picks and connects to a radio through the browser's own device chooser.
  There is no separate scan list because a web page is not allowed one: the
  chooser is the picker.
- Runs the module authentication, which is also what sets the module's UART
  rate. Selector 2 is 115200.
- Opens a CPS session and reads back the identity and model strings.
- Reads and writes channel records, and exports CHIRP compatible CSV.

## The model gate

Writes of anything vendor specific are refused unless the radio answered the
model exchange with `RT-950`. Reading stays available either way.

This matters because the handshake itself is not distinctive. `PROGRAMBT9000U`
is used across several radios from this family, so a successful handshake does
not tell you what you are connected to. The model reply comes from the radio
rather than from the Bluetooth module, which is what makes it worth gating on.

## Not done yet

Settings and themes. Both are listed in the interface with the reason: radio
settings live in the wear levelled configuration region and that layout has not
been verified for writing, and a theme has nowhere to live on the radio yet
because the sizes are RAM defaults rather than something stored in flash.

Neither is difficult, and both are the kind of thing that quietly corrupts a
radio if the structure is guessed rather than proved. The channel table was
proved by setting known values by hand and finding them in flash; the same
method applies to these.
