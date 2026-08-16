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
#include "drivers/flash_wearleveling.h"
#include "drivers/spi_flash.h"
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

static void dump_config(void)
{

    dbg_puts("[RUNG4] VFO records, raw bytes then decodes\n");

    /* Read through the wear-levelling layer, NOT from a fixed address.
     *
     * The first attempt read 0x008000 directly and saw almost nothing change
     * after three VFOs were set on the radio. That address is not where the
     * live data is: VFO config is wear-levelled at FLASH_ADDR_VFOCFG (0x009000)
     * with a 6-byte allocation bitmap padded to 16 bytes, then 96-byte records
     * in rotating slots. Reading slot 0 returns whatever was written when the
     * sector was last erased, which is why it looked static.
     *
     * 96 bytes is 3 x 32 -- one record holds all three VFOs. */
    {
        uint8_t rec[96];
        int rc = wl_read(&WL_VFOCFG, rec);

        dbg_puts("[RUNG4] wl_read(VFOCFG) rc=");
        dbg_dec_i32(rc);
        dbg_newline();

        for (uint8_t v = 0; v < 3; v++) {
            const uint8_t *r = &rec[v * 32];

            dbg_puts("[RUNG4] VFO");
            dbg_puts(v == 0 ? "A" : (v == 1 ? "B" : "C"));
            dbg_puts(" raw:");
            for (uint8_t k = 0; k < 32; k++) { dbg_puts(" "); dbg_hex8(r[k]); }
            dbg_newline();

            dbg_puts("[RUNG4]   digit-per-byte -> ");
            dbg_dec_u32(vfo_freq_decode(r));
            dbg_puts("   LE-BCD -> ");
            dbg_dec_u32(bcd_le_to_hz(r));
            dbg_newline();

            char buf[40], num[16];
            uint8_t i = str_put(buf, 0, "VFO ");
            buf[i++] = (char)('A' + v); buf[i++] = ' ';
            freq_mhz_str(bcd_le_to_hz(r), num);
            i = str_put(buf, i, num);
            while (i < 20) buf[i++] = ' ';
            buf[i] = '\0';
            font_draw_string(FONT_LARGE, X_MARGIN, Y_VFO(v), buf, C_VAL, BG);
        }
    }

    /* Settings block, raw. Same reasoning: it has never been read on the
     * radio, only decoded from a dump on a workstation. */
    {
        /* 128 bytes, not 64: FLASH_SYSCFG_RECORD_SIZE is 0x80 and wl_read()
         * writes a whole record. A 64-byte buffer here overflowed the stack at
         * init and took the radio down silently before it printed anything. */
        uint8_t rec[FLASH_SYSCFG_RECORD_SIZE];
        int rc = wl_read(&WL_SYSCFG, rec);
        dbg_puts("[RUNG4] wl_read(SYSCFG) rc=");
        dbg_dec_i32(rc);
        dbg_puts(" raw:");
        for (uint8_t k = 0; k < 48; k++) { dbg_puts(" "); dbg_hex8(rec[k]); }
        dbg_newline();
    }

    font_draw_string(FONT_MEDIUM, X_MARGIN, Y_NOTE,
                     "config dumped over serial", C_LABEL, BG);
}

/*
 * Search SPI flash for the frequencies that were set on the radio.
 *
 * Every attempt so far has started from an assumed address and an assumed
 * encoding, and both assumptions have been wrong more than once. This inverts
 * it: we know exactly what values were entered (146.520, 446.025, 462.650), so
 * search for their byte patterns and let the flash say where they live and in
 * what form. Whichever pattern hits, hits.
 */
static void find_freqs(void)
{
    /* 146.520, 446.025, 462.650 in the three candidate encodings. */
    static const uint8_t pats[9][8] = {
        { 0x14,0x65,0x20,0x00 },                        /* A packed BCD MSB */
        { 0x00,0x20,0x65,0x14 },                        /* A packed BCD LSB */
        { 0x01,0x04,0x06,0x05,0x02,0x00,0x00,0x00 },    /* A digit-per-byte */
        { 0x44,0x60,0x25,0x00 },
        { 0x00,0x25,0x60,0x44 },
        { 0x04,0x04,0x06,0x00,0x02,0x05,0x00,0x00 },
        { 0x46,0x26,0x50,0x00 },
        { 0x00,0x50,0x26,0x46 },
        { 0x04,0x06,0x02,0x06,0x05,0x00,0x00,0x00 },
    };
    static const uint8_t plen[9] = { 4,4,8, 4,4,8, 4,4,8 };
    static const char *pname[9] = {
        "A-bcdMSB","A-bcdLSB","A-digits",
        "B-bcdMSB","B-bcdLSB","B-digits",
        "C-bcdMSB","C-bcdLSB","C-digits" };

    dbg_puts("[RUNG4] scanning flash 0x000000-0x020000 for the set frequencies\n");

    uint8_t buf[512];
    /* Overlap by 8 bytes so a pattern straddling a chunk boundary is not
     * missed -- an easy way to get a false negative and conclude wrongly. */
    for (uint32_t base = 0; base < 0x20000UL; base += (512 - 8)) {
        spi_flash_read(base, buf, 512);
        for (uint16_t off = 0; off + 8 <= 512; off++) {
            for (uint8_t k = 0; k < 9; k++) {
                uint8_t n = plen[k], m = 0;
                while (m < n && buf[off + m] == pats[k][m]) m++;
                if (m == n) {
                    dbg_puts("[RUNG4]   HIT ");
                    dbg_puts(pname[k]);
                    dbg_puts(" @0x");
                    dbg_hex32(base + off);
                    dbg_newline();
                }
            }
        }
    }
    dbg_puts("[RUNG4] scan complete\n");
}

void rung4_init(void)
{
    painted = 0;
    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
    font_draw_string(FONT_LARGE, X_MARGIN, Y_TITLE, "RUNG4 VFO", C_TITLE, BG);
    dump_config();
    find_freqs();
}

void rung4_display(void)
{
    /* Nothing animates here: the whole point is a static, checkable readout.
     * Events are still drained so the queue cannot fill and stall producers. */
    event_t ev;
    while (event_poll(&ev))
        ;

    /* Re-dump periodically. The dump used to run only at init, and catching a
     * one-shot print means racing the radio's reboot with a serial capture --
     * which was lost three times running. Repeating it removes the race. */
    static uint16_t ticks;
    if (++ticks >= 150) {          /* ~5 s at TICK_DISPLAY_MS = 33 */
        ticks = 0;
        dump_config();
    }

    (void)painted;
}
