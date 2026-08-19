#!/usr/bin/env python3
"""
Convert an image into the boot splash the firmware expects.

The splash is not a file the radio parses. splash.c streams raw pixels straight
from SPI flash to the LCD, one row at a time, so what it needs is exactly
240 x 320 pixels of big-endian RGB565 and nothing else: no header, no palette,
no compression. 153,600 bytes, at FLASH_ADDR_SPLASH (0x090000).

FITTING RATHER THAN STRETCHING

Source art is rarely 3:4. Stretching to fit distorts a logo, which is the one
thing a boot screen must not do, so this scales to fit inside the panel and
pads the remainder with a background colour sampled from the image's own
corners. That keeps the padding invisible on artwork that already has a flat
background, which is the common case.

BYTE ORDER

The LCD takes RGB565 most significant byte first. Getting this wrong does not
fail loudly, it produces a picture with plausible shapes in wrong colours,
which is easy to mistake for a bad conversion of the source. Written out
explicitly for that reason.

COMPRESSION

Raw is 153,600 bytes, which is a lot for artwork that is mostly flat colour, and
the cost is not disk but transfer time to the radio. --rle emits run length
encoded pixels behind a short header instead: about 7% of raw on two-tone line
art, around a quarter on a photograph. splash.c detects which form is present,
so a radio still holding the OEM's raw image keeps working.

--twotone thresholds the image to two colours first. Antialiasing from the
resize introduces dozens of near-identical shades that break runs without being
visible, so on line art this makes the file several times smaller and looks the
same.

USAGE
    python3 tools/make_splash.py boot-image.png splash.bin
    python3 tools/make_splash.py boot-image.png splash.bin --rle --twotone
    python3 tools/make_splash.py boot-image.png splash.bin --preview check.png
"""

import sys

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    sys.exit("pillow is required:  python3 -m pip install --user pillow")

WIDTH, HEIGHT = 240, 320


def background_colour(img):
    """The most common colour around the border.

    Averaging the four corners was tried first and gives grey on artwork with a
    light outline, because an average of black and white is neither. The mode of
    the whole border is what "the background" actually means, and it lands
    exactly on the real colour for flat-backed art.
    """
    w, h = img.size
    edge = []
    for x in range(w):
        edge.append(img.getpixel((x, 0)))
        edge.append(img.getpixel((x, h - 1)))
    for y in range(h):
        edge.append(img.getpixel((0, y)))
        edge.append(img.getpixel((w - 1, y)))

    counts = {}
    for px in edge:
        counts[px[:3]] = counts.get(px[:3], 0) + 1
    return max(counts.items(), key=lambda kv: kv[1])[0]


def to_rgb565_be(img):
    out = bytearray()
    for y in range(HEIGHT):
        for x in range(WIDTH):
            r, g, b = img.getpixel((x, y))[:3]
            v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
            out.append((v >> 8) & 0xFF)      # MSB first
            out.append(v & 0xFF)
    return bytes(out)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    src, dst = sys.argv[1], sys.argv[2]

    img = Image.open(src).convert("RGB")
    print(f"source: {img.size[0]}x{img.size[1]}")

    # Trim uniform border rows and columns.
    #
    # The source carried a light edge row. Scaled and thresholded it became a
    # solid white line across the bottom of the panel, which looked like a
    # display fault rather than part of the picture. Cropping the border before
    # anything else removes that class of artefact at the source.
    bg = background_colour(img)
    w, h = img.size
    def row_uniform(y):
        return all(img.getpixel((x, y))[:3] != bg for x in range(w)) or \
               all(img.getpixel((x, y))[:3] == bg for x in range(w))
    top, bottom = 0, h - 1
    while top < bottom and not row_uniform(top) is None and \
            all(img.getpixel((x, top))[:3] != bg for x in range(w)):
        top += 1
    while bottom > top and \
            all(img.getpixel((x, bottom))[:3] != bg for x in range(w)):
        bottom -= 1
    if (top, bottom) != (0, h - 1):
        img = img.crop((0, top, w, bottom + 1))
        print(f"cropped uniform border: rows {top}..{bottom}")

    scale = min(WIDTH / img.size[0], HEIGHT / img.size[1])
    new = (max(1, int(img.size[0] * scale)), max(1, int(img.size[1] * scale)))
    fitted = img.resize(new, Image.LANCZOS)

    canvas = Image.new("RGB", (WIDTH, HEIGHT), background_colour(img))
    canvas.paste(fitted, ((WIDTH - new[0]) // 2, (HEIGHT - new[1]) // 2))

    if "--caption" in sys.argv:
        # Baked into the picture rather than drawn by the firmware.
        #
        # The firmware used to draw this over the image at boot, and that was
        # what produced the ghost: rendering text writes a black background
        # behind its glyphs, so it painted the panel in the same window the
        # image was about to stream into, and the image then wiped over it.
        #
        # Baking it in means it arrives as part of the single image write. One
        # thing touches the panel instead of two, it appears exactly when the
        # picture does, and there is nothing to overwrite it.
        text = sys.argv[sys.argv.index("--caption") + 1]
        draw = ImageDraw.Draw(canvas)
        font = None
        for path in ("/System/Library/Fonts/Helvetica.ttc",
                     "/System/Library/Fonts/Supplemental/Arial.ttf"):
            try:
                font = ImageFont.truetype(path, 28)
                break
            except OSError:
                continue
        if font is None:
            font = ImageFont.load_default()

        box = draw.textbbox((0, 0), text, font=font)
        tw, th = box[2] - box[0], box[3] - box[1]
        # Near the bottom rather than centred: a caption across the middle sits
        # on top of the artwork's subject, which is the part worth looking at.
        draw.text(((WIDTH - tw) // 2 - box[0], HEIGHT - th - 24 - box[1]),
                  text, fill=(255, 255, 255), font=font)
        print(f"caption baked in: {text!r}")

    if "--twotone" in sys.argv:
        canvas = canvas.convert("L").point(
            lambda v: 255 if v > 110 else 0).convert("RGB")
        print("thresholded to two tones")

    raw = to_rgb565_be(canvas)
    assert len(raw) == WIDTH * HEIGHT * 2, len(raw)

    if "--rle" in sys.argv:
        runs = []
        prev = raw[0:2]
        count = 1
        for i in range(2, len(raw), 2):
            px = raw[i:i + 2]
            # 0xFFFF pixels per run is the field limit; split rather than wrap
            if px == prev and count < 0xFFFF:
                count += 1
            else:
                runs.append((count, prev))
                prev, count = px, 1
        runs.append((count, prev))

        body = bytearray()
        for count, px in runs:
            body += bytes(((count >> 8) & 0xFF, count & 0xFF)) + px

        header = bytearray(b"RL\x01\x00")
        header += bytes(((len(body) >> 24) & 0xFF, (len(body) >> 16) & 0xFF,
                         (len(body) >> 8) & 0xFF, len(body) & 0xFF))
        out = bytes(header + body)
        print(f"RLE: {len(runs)} runs, {len(out)} bytes "
              f"({len(out) * 100 // len(raw)}% of raw)")
    else:
        out = raw

    with open(dst, "wb") as f:
        f.write(out)

    print(f"fitted to {new[0]}x{new[1]} on a {WIDTH}x{HEIGHT} canvas")
    print(f"wrote {dst}: {len(out)} bytes")

    if "--preview" in sys.argv:
        out = sys.argv[sys.argv.index("--preview") + 1]
        # Round-trip through RGB565 so the preview shows the real colour depth,
        # not the source. A 24-bit preview would hide banding the radio will show.
        prev = Image.new("RGB", (WIDTH, HEIGHT))
        for y in range(HEIGHT):
            for x in range(WIDTH):
                i = (y * WIDTH + x) * 2
                v = (raw[i] << 8) | raw[i + 1]
                prev.putpixel((x, y), (((v >> 11) & 0x1F) << 3,
                                       ((v >> 5) & 0x3F) << 2,
                                       (v & 0x1F) << 3))
        prev.save(out)
        print(f"preview: {out} (round-tripped through RGB565)")


if __name__ == "__main__":
    main()
