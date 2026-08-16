/*
 * rung4.c - VFO and settings bring-up: the fourth rung of the test ladder.
 *
 * WHAT THIS RUNG PROVES
 *
 * Rung 3 read the channel table and immediately found that its BCD frequency
 * bytes were being decoded in the wrong byte order -- wrong in both directions,
 * and invisible to a round-trip test because the encoder and decoder shared the
 * same mistake.
 *
 * The VFO records have their OWN frequency codec, vfo_freq_decode(), and it
 * does something different again: it treats the field as eight bytes holding
 * one decimal digit each, and returns 0 if any byte exceeds 9. If VFO records
 * actually store packed BCD the way channel records do, every byte fails that
 * guard and every VFO frequency reads as zero -- silently, because zero is a
 * plausible-looking "not set".
 *
 * So this rung does not trust either answer. It dumps the raw 32 bytes of each
 * VFO record over the wire next to whatever the decoder made of them. Reading
 * the raw bytes is what settled the channel format; guessing from struct field
 * names is what got it wrong in the first place.
 *
 * The struct's own comment claims digit-per-byte with the example
 * [1,4,7,2,6,5,0,0] = 147.26500. The channel struct made an equally confident
 * claim and was wrong. The bytes decide.
 */

#include "tests/rung4.h"

#include "drivers/lcd.h"
#include "drivers/spi.h"
#include "drivers/flash_layout.h"
#include "kernel/event.h"
#include "app/font.h"
#include "debug_uart.h"

#include <stdint.h>

/* Palette */
#define BG          0x0000
#define C_TITLE     0xFFE0
#define C_LABEL     0x07FF
#define C_VAL       0xFFFF
#define C_WARN      0xF800

#define X_MARGIN    4
#define Y_TITLE     4
#define Y_VFO(n)    (40 + (n) * 30)
#define Y_NOTE      140

static uint8_t painted;

static void u32_str(uint32_t v, char *out)
{
    char tmp[11];
    uint8_t n = 0;
    if (v == 0)
        tmp[n++] = '0';
    while (v) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    uint8_t i = 0;
    while (n)
        out[i++] = tmp[--n];
    out[i] = '\0';
}

static uint8_t str_put(char *dst, uint8_t i, const char *src)
{
    while (*src)
        dst[i++] = *src++;
    return i;
}

/*
 * Decode 4 bytes of little-endian packed BCD -- the format the channel table
 * actually uses. Applied here as a hypothesis to test against the raw bytes,
 * not as an assumption.
 */
static uint32_t bcd_le_to_hz(const uint8_t b[4])
{
    uint32_t f = 0;
    for (int i = 3; i >= 0; i--)
        f = f * 100 + (uint32_t)((b[i] >> 4) * 10 + (b[i] & 0x0F));
    return f * 10;
}

static void freq_mhz_str(uint32_t hz, char *out)
{
    uint32_t mhz  = hz / 1000000UL;
    uint32_t frac = (hz % 1000000UL) / 10UL;
    char a[12], b[12];
    u32_str(mhz, a);
    u32_str(frac, b);

    uint8_t i = str_put(out, 0, a);
    out[i++] = '.';
    uint8_t bl = 0;
    while (b[bl]) bl++;
    for (uint8_t k = bl; k < 5; k++)
        out[i++] = '0';
    i = str_put(out, i, b);
    out[i] = '\0';
}

void rung4_init(void)
{
    painted = 0;

    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
    font_draw_string(FONT_LARGE, X_MARGIN, Y_TITLE, "RUNG4 VFO", C_TITLE, BG);

    dbg_puts("[RUNG4] VFO records, raw bytes then decodes\n");

    for (uint8_t v = 0; v < VFO_COUNT; v++) {
        uint32_t addr = FLASH_ADDR_VFO + (uint32_t)v * 32UL;
        uint8_t raw[32];
        spi_flash_read(addr, raw, 32);

        /* Raw first. Everything else on this screen is an interpretation of
         * these bytes, and interpretations have been wrong four times now. */
        dbg_puts("[RUNG4] VFO");
        dbg_dec_u32(v);
        dbg_puts(" @0x");
        dbg_hex32(addr);
        dbg_puts(" raw:");
        for (uint8_t k = 0; k < 32; k++) {
            dbg_puts(" ");
            dbg_hex8(raw[k]);
        }
        dbg_newline();

        /* What the existing codec makes of it. */
        uint32_t as_digits = vfo_freq_decode(raw);

        /* What the channel format would make of it. */
        uint32_t as_bcd = bcd_le_to_hz(raw);

        dbg_puts("[RUNG4]   digit-per-byte -> ");
        dbg_dec_u32(as_digits);
        dbg_puts(" Hz   little-endian BCD -> ");
        dbg_dec_u32(as_bcd);
        dbg_puts(" Hz\n");

        /* On screen: label, and both readings so the wrong one is obvious. */
        char buf[40], num[16];
        uint8_t i = str_put(buf, 0, "VFO ");
        buf[i++] = (char)('A' + v);
        buf[i++] = ' ';
        freq_mhz_str(as_bcd, num);
        i = str_put(buf, i, num);
        while (i < 20) buf[i++] = ' ';
        buf[i] = '\0';
        font_draw_string(FONT_LARGE, X_MARGIN, Y_VFO(v), buf,
                         as_digits == 0 ? C_WARN : C_VAL, BG);
    }

    /* Settings block, raw. Same reasoning: it has never been read on the
     * radio, only decoded from a dump on a workstation. */
    {
        uint8_t raw[32];
        spi_flash_read(FLASH_ADDR_SETTINGS, raw, 32);
        dbg_puts("[RUNG4] SETTINGS @0x009000 raw:");
        for (uint8_t k = 0; k < 32; k++) {
            dbg_puts(" ");
            dbg_hex8(raw[k]);
        }
        dbg_newline();
    }

    font_draw_string(FONT_MEDIUM, X_MARGIN, Y_NOTE,
                     "red = digit codec returned 0", C_LABEL, BG);
}

void rung4_display(void)
{
    /* Nothing animates here: the whole point is a static, checkable readout.
     * Events are still drained so the queue cannot fill and stall producers. */
    event_t ev;
    while (event_poll(&ev))
        ;

    (void)painted;
}
