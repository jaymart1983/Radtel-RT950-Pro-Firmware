/*
 * rung3.c - Channel store bring-up: the third rung of the test ladder.
 *
 * WHAT THIS RUNG PROVES
 *
 * Rung 1 proved the scheduler dispatches. Rung 2 proved the display can be
 * driven from events without flicker. Both used values this firmware invented
 * -- a counter, a channel number multiplied by 25 kHz. Nothing so far has read
 * anything the radio actually contains.
 *
 * This rung reads the real channel table out of SPI flash and puts it on the
 * screen: number, name, frequency, power, bandwidth, tone. The encoder walks
 * through it.
 *
 * It carries its own correctness check, which is the point. The channel table
 * lives at flash 0x000000 and the very first record's name field reads
 * "GMRS 1" in the raw dump. If the record layout in flash_layout.h is right,
 * that is what channel 1 will show, along with a plausible frequency. If the
 * layout is wrong, names come out as punctuation and frequencies as nonsense --
 * an unmistakable failure rather than a subtle one.
 *
 * That matters because the channel codec was verified by re-encoding a dump
 * on a workstation (91/91 records byte-identical), never by reading it on the
 * radio. Those are different claims: the first tests the codec against itself,
 * the second tests it against the hardware. This codebase has already been
 * caught out three times by geometry that looked right offline and was wrong
 * on the device.
 *
 * Empty channels are shown as EMPTY rather than skipped. Skipping would hide
 * exactly the failure this rung is looking for -- a decode that rejects valid
 * records would silently look like a radio with fewer channels.
 */

#include "tests/rung3.h"

#include "drivers/lcd.h"
#include "kernel/event.h"
#include "app/font.h"
#include "app/channel.h"
#include "debug_uart.h"

#include <stdint.h>

/* Palette */
#define BG          0x0000
#define C_TITLE     0xFFE0      /* yellow  */
#define C_NAME      0xFFFF      /* white   */
#define C_FREQ      0x07FF      /* cyan    */
#define C_DETAIL    0x07E0      /* green   */
#define C_EMPTY     0xF800      /* red     */

/* Layout */
#define X_MARGIN    4
#define Y_TITLE     4
#define Y_CHNUM     36
#define Y_NAME      68
#define Y_FREQ      100
#define Y_DETAIL    134
#define Y_DETAIL2   154
#define Y_FOOT      180

#define CH_FIRST    1
#define CH_LAST     CHANNEL_COUNT

static uint16_t cur_ch;
static uint16_t drawn_ch;
static uint8_t  first_paint;

/* ---- formatting helpers ---- */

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

static uint8_t pad_to(char *dst, uint8_t i, uint8_t width)
{
    while (i < width)
        dst[i++] = ' ';
    dst[i] = '\0';
    return i;
}

/*
 * Frequency in Hz -> "MMM.KKKKK" MHz.
 *
 * Printed to five decimal places because the record stores frequency as eight
 * digit-per-byte values (147.26500), and truncating would hide a decode error
 * in the low digits -- exactly where an off-by-one in the digit array shows up.
 */
static void freq_str(uint32_t hz, char *out)
{
    uint32_t mhz  = hz / 1000000UL;
    uint32_t frac = (hz % 1000000UL) / 10UL;   /* 5 decimal places */

    char a[12], b[12];
    u32_str(mhz, a);
    u32_str(frac, b);

    uint8_t i = str_put(out, 0, a);
    out[i++] = '.';

    /* Leading zeros in the fraction matter: 144.02500 must not print as
     * 144.2500. */
    uint8_t blen = 0;
    while (b[blen]) blen++;
    for (uint8_t k = blen; k < 5; k++)
        out[i++] = '0';
    i = str_put(out, i, b);
    out[i] = '\0';
}

/* ---- drawing ---- */

static void draw_channel(void)
{
    char buf[48], num[12];
    channel_t ch;

    /* Channel number, always shown even when the record is empty. */
    uint8_t i = str_put(buf, 0, "CH ");
    u32_str(cur_ch, num);
    i = str_put(buf, i, num);
    pad_to(buf, i, 8);
    font_draw_string(FONT_LARGE, X_MARGIN, Y_CHNUM, buf, C_TITLE, BG);

    /* channel_load is zero-based; cur_ch is what the user sees. */
    if (channel_load((uint16_t)(cur_ch - 1), &ch) != 0) {
        pad_to(buf, str_put(buf, 0, "EMPTY"), 13);
        font_draw_string(FONT_LARGE, X_MARGIN, Y_NAME, buf, C_EMPTY, BG);
        pad_to(buf, 0, 13);
        font_draw_string(FONT_LARGE, X_MARGIN, Y_FREQ, buf, C_FREQ, BG);
        pad_to(buf, 0, 34);
        font_draw_string(FONT_MEDIUM, X_MARGIN, Y_DETAIL, buf, C_DETAIL, BG);
        font_draw_string(FONT_MEDIUM, X_MARGIN, Y_DETAIL2, buf, C_DETAIL, BG);
        return;
    }

    /* Name. Padded to full width so a shorter name cannot leave the previous
     * channel's trailing characters on screen -- which would read as a decode
     * that half-worked. */
    i = 0;
    for (uint8_t k = 0; k < CHANNEL_NAME_LEN && ch.name[k]; k++)
        buf[i++] = ch.name[k];
    pad_to(buf, i, 13);
    font_draw_string(FONT_LARGE, X_MARGIN, Y_NAME, buf, C_NAME, BG);

    freq_str(ch.rx_freq_hz, num);
    i = str_put(buf, 0, num);
    pad_to(buf, i, 13);
    font_draw_string(FONT_LARGE, X_MARGIN, Y_FREQ, buf, C_FREQ, BG);

    /* Detail line 1: TX frequency, so an offset repeater shows both. */
    i = str_put(buf, 0, "TX ");
    freq_str(ch.tx_freq_hz, num);
    i = str_put(buf, i, num);
    pad_to(buf, i, 34);
    font_draw_string(FONT_MEDIUM, X_MARGIN, Y_DETAIL, buf, C_DETAIL, BG);

    /* Detail line 2: power, bandwidth, tone, scan membership. */
    i = str_put(buf, 0, "PWR ");
    i = str_put(buf, i, ch.tx_power == 0 ? "LO" : (ch.tx_power == 1 ? "MID" : "HI"));
    i = str_put(buf, i, ch.bandwidth ? "  WIDE" : "  NARR");
    i = str_put(buf, i, "  CT ");
    if (ch.ctcss_rx_idx == 0xFF) {
        i = str_put(buf, i, "off");
    } else {
        u32_str(ch.ctcss_rx_idx, num);
        i = str_put(buf, i, num);
    }
    i = str_put(buf, i, ch.scan_add ? "  SCAN" : "      ");
    pad_to(buf, i, 34);
    font_draw_string(FONT_MEDIUM, X_MARGIN, Y_DETAIL2, buf, C_DETAIL, BG);

    /* Same record over the wire, so it can be checked without reading the LCD. */
    dbg_puts("[RUNG3] ch=");
    dbg_dec_u32(cur_ch);
    dbg_puts(" name='");
    for (uint8_t k = 0; k < CHANNEL_NAME_LEN && ch.name[k]; k++) {
        char c[2]; c[0] = ch.name[k]; c[1] = 0; (void)c;
        dbg_puts(c);
    }
    dbg_puts("' rx=");
    dbg_dec_u32(ch.rx_freq_hz);
    dbg_puts(" tx=");
    dbg_dec_u32(ch.tx_freq_hz);
    dbg_puts(" pwr=");
    dbg_dec_u32(ch.tx_power);
    dbg_puts(" bw=");
    dbg_dec_u32(ch.bandwidth);
    dbg_newline();
}

void rung3_init(void)
{
    cur_ch      = CH_FIRST;
    drawn_ch    = 0;
    first_paint = 1;

    channel_init();

    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
    font_draw_string(FONT_LARGE, X_MARGIN, Y_TITLE, "RUNG3 CHANS", C_TITLE, BG);

    /* How many records decode as valid. If the layout is right this should
     * match what the radio actually holds; a wildly low or high number is the
     * first sign it is not. */
    uint16_t used = channel_count_used();

    char buf[40], num[12];
    uint8_t i = str_put(buf, 0, "USED ");
    u32_str(used, num);
    i = str_put(buf, i, num);
    i = str_put(buf, i, " / ");
    u32_str(CH_LAST, num);
    i = str_put(buf, i, num);
    pad_to(buf, i, 34);
    font_draw_string(FONT_MEDIUM, X_MARGIN, Y_FOOT, buf, C_DETAIL, BG);

    dbg_puts("[RUNG3] channels used: ");
    dbg_dec_u32(used);
    dbg_puts(" of ");
    dbg_dec_u32(CH_LAST);
    dbg_newline();
}

void rung3_display(void)
{
    event_t ev;
    while (event_poll(&ev)) {
        switch (ev.type) {
        case EVT_ENCODER_CW:
            if (cur_ch < CH_LAST)
                cur_ch++;
            break;

        case EVT_ENCODER_CCW:
            if (cur_ch > CH_FIRST)
                cur_ch--;
            break;

        case EVT_KEY_PRESS:
            /* Any key returns to channel 1, so a long browse has a way back
             * without winding the knob hundreds of clicks. */
            cur_ch = CH_FIRST;
            break;

        default:
            break;
        }
    }

    /* Reading a channel means an SPI flash transaction, so this must not run
     * every frame -- only when the selection actually moves. */
    if (cur_ch != drawn_ch || first_paint) {
        draw_channel();
        drawn_ch    = cur_ch;
        first_paint = 0;
    }
}
