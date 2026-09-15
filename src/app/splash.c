/*
 * splash.c - Boot splash display for the RT-950 Pro
 *
 * Reads a raw RGB565 image (240x320, 153,600 bytes) from SPI flash
 * starting at FLASH_ADDR_SPLASH and streams it to the LCD one row
 * at a time to keep stack usage low.
 *
 * RE reference: 0x0800E928 reads 10 blocks of 32 rows (15,360 B each),
 * pixel-by-pixel write to ST7789V GRAM, no compression, no DMA.
 */

#include "app/splash.h"
#include "app/font.h"
#include "debug_uart.h"
#include "rt950_pinmap.h"
#include "drivers/lcd.h"
#include "drivers/spi.h"
#include "drivers/flash_layout.h"

extern void delay_ms(uint32_t ms);

/* How long the image is held once painted.
 *
 * Short: the streaming itself already takes a moment, so the image is on screen
 * for longer than this number suggests. It exists to stop the splash flicking
 * past, not to pad the boot. */
#define SPLASH_DEFAULT_DELAY_MS  1000
#define SPLASH_ROW_BYTES         (LCD_WIDTH * 2)   /* 240 px x 2 B = 480 B */

/* Static row buffer - avoids large stack allocation */
static uint8_t row_buf[SPLASH_ROW_BYTES];

void splash_show(void)
{
    splash_show_with_delay(SPLASH_DEFAULT_DELAY_MS);
}

/*
 * Two formats, chosen by what is actually in flash.
 *
 * Raw is 240 x 320 x 2 = 153,600 bytes, which is what the OEM stores and what
 * this originally assumed. That is a great deal of data for artwork that is
 * mostly flat colour, and it matters beyond disk: writing it to the radio is
 * the slow part, especially over Bluetooth.
 *
 * The compressed form is run length encoded 16-bit pixels behind a short
 * header. On two-tone line art it comes to about 7% of raw -- 11 KB rather than
 * 150 -- and on a photograph it would still be around a quarter.
 *
 * Which one is present is detected rather than configured, so a radio still
 * carrying the OEM's raw splash renders it correctly and nothing has to be
 * migrated. An unrecognised header simply means raw.
 */
#define SPLASH_MAGIC0  'R'
#define SPLASH_MAGIC1  'L'
#define SPLASH_HDR_LEN 8

static void splash_stream_raw(void)
{
    uint32_t addr = FLASH_ADDR_SPLASH;

    for (uint16_t row = 0; row < LCD_HEIGHT; row++) {
        spi_flash_read(addr, row_buf, SPLASH_ROW_BYTES);
        addr += SPLASH_ROW_BYTES;
        for (uint16_t i = 0; i < SPLASH_ROW_BYTES; i++)
            lcd_write_data(row_buf[i]);
    }
}

/*
 * Runs are [count:16][pixel:16], both big-endian, count in pixels and never
 * zero. Decoding is bounded by the pixel total rather than by the byte count,
 * so a truncated or corrupt image paints a partial screen instead of running
 * off the end of the region.
 */
static void splash_stream_rle(uint32_t payload_bytes)
{
    uint32_t addr = FLASH_ADDR_SPLASH + SPLASH_HDR_LEN;
    uint32_t left = (uint32_t)LCD_WIDTH * LCD_HEIGHT;

    while (left && payload_bytes >= 4u) {
        uint8_t rec[4];
        spi_flash_read(addr, rec, 4);
        addr          += 4u;
        payload_bytes -= 4u;

        uint32_t count = ((uint32_t)rec[0] << 8) | rec[1];
        if (count == 0u || count > left)
            count = left;              /* clamp rather than trust the data */

        while (count--) {
            lcd_write_data(rec[2]);
            lcd_write_data(rec[3]);
            left--;
        }
    }

    /* Anything missing is painted black, so a short image looks deliberate
     * rather than leaving the previous frame showing through. */
    while (left--) {
        lcd_write_data(0);
        lcd_write_data(0);
    }
}

/*
 * Centred by measurement rather than a guessed offset, so it stays centred if
 * the text or the font changes.
 *
 * On a black plate, wider than the text on every side. Drawn straight onto the
 * artwork the letters sat on whatever the picture happened to be behind them,
 * which is unreadable wherever that is light and busy. The plate is the same
 * black the screen is cleared to, so it reads as part of the boot sequence
 * rather than as a box pasted over the image.
 */
static void splash_caption(void)
{
    static const char caption[] = "LOADING...";
    const uint16_t glyph_w = 13u;
    const uint16_t glyph_h = 24u;
    const uint16_t pad_x = 14u, pad_y = 8u;

    /*
     * Near the bottom, over the lower strokes of the drawing rather than across
     * the face, on a plate just larger than the text.
     *
     * The stored image used to carry its own LOADING baked in at this spot, and
     * the plate was full width to hide it. The image has been regenerated
     * without one, from boot-image.png beside the repository with
     * tools/make_splash.py --twotone and no --caption, so the plate now only
     * has to separate the text from the lines behind it.
     *
     * A radio still holding the old image will show both captions until the new
     * image is written, so write the splash before flashing this.
     */
    uint16_t text_w = (uint16_t)((sizeof(caption) - 1u) * glyph_w);
    uint16_t x = (uint16_t)((LCD_WIDTH > text_w)
                            ? ((LCD_WIDTH - text_w) / 2u) : 0u);
    uint16_t y = (uint16_t)(LCD_HEIGHT - 50u - glyph_h);      /* text top */

    uint16_t bx = (x > pad_x) ? (uint16_t)(x - pad_x) : 0u;
    uint16_t bw = (uint16_t)(text_w + 2u * pad_x);
    if ((uint32_t)bx + bw > LCD_WIDTH) bw = (uint16_t)(LCD_WIDTH - bx);

    lcd_fill_rect(bx, (uint16_t)(y - pad_y), bw,
                  (uint16_t)(glyph_h + 2u * pad_y), 0x0000);
    font_draw_string(FONT_LARGE, x, y, caption, 0xFFFF, 0x0000);
}

void splash_show_with_delay(uint16_t ms)
{
    uint8_t hdr[SPLASH_HDR_LEN];

    /*
     * No caption, for now.
     *
     * Removed to see the boot image on its own. It is also one fewer thing
     * painting in the window where the ghost appears, since drawing text writes
     * a black background behind its glyphs.
     */

    /*
     * Light the panel here, not after the image.
     *
     * lcd_init() has already cleared to black, so at this point the screen
     * holds exactly black plus the caption -- nothing stale. Waiting for the
     * image to finish streaming means waiting for 76,800 pixels written a byte
     * at a time, which is most of the delay before anything appears.
     *
     * So the sequence is: clear, caption, light, then stream the picture in
     * behind it. Nothing stale is ever revealed and the screen comes alive
     * almost immediately.
     */
    /*
     * A short settle before lighting it.
     *
     * Writing the controller's memory is not the same as the glass showing it:
     * the panel refreshes from that memory a frame at a time, so raising the
     * backlight the instant after a write can catch the previous contents still
     * on screen. That is the ghost. A few frames is enough.
     */
    /*
     * Light the panel promptly, as the OEM does, so turning the knob gives
     * immediate feedback that the radio is powering up rather than a second of
     * darkness.
     *
     * Safe now: lcd_init has cleared to black and the caption is drawn, and
     * shutdown leaves a black panel so even the bootloader's window before us
     * has nothing to show.
     */
    lcd_backlight_on();

    /* (was) BISECT: the backlight is not touched here at all.
     *
     * Three attempts at controlling when the panel lights have not moved the
     * ghost -- deferring Display ON, clearing the backlight pin in SystemInit,
     * and settling before switching on. So the assumption that this code
     * controls when the panel first lights is itself suspect.
     *
     * With this removed the panel should stay dark until backlight_init runs,
     * after the splash and the first UI paint. If a ghost still appears, then
     * something other than this is lighting it and the search moves there. */

    lcd_set_window(0, 0, LCD_WIDTH - 1, LCD_HEIGHT - 1);
    lcd_gram_write();

    spi_flash_read(FLASH_ADDR_SPLASH, hdr, SPLASH_HDR_LEN);


    if (hdr[0] == SPLASH_MAGIC0 && hdr[1] == SPLASH_MAGIC1) {
        uint32_t len = ((uint32_t)hdr[4] << 24) | ((uint32_t)hdr[5] << 16)
                     | ((uint32_t)hdr[6] << 8)  |  (uint32_t)hdr[7];
        splash_stream_rle(len);
    } else {
        splash_stream_raw();
    }

    /*
     * The caption goes on last, over the finished picture.
     *
     * Drawn before the image it was overwritten by it; drawn before the
     * backlight it was part of the window where the ghost used to appear. On
     * top of a picture that is already on screen it is neither.
     */
    splash_caption();

    /* Hold splash on screen for the requested duration */
    uint16_t hold = (ms == 0) ? SPLASH_DEFAULT_DELAY_MS : ms;
    delay_ms(hold);
}
