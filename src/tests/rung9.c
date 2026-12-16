/*
 * rung9.c - factory calibration.
 *
 * WHY THIS IS A RUNG
 *
 * Calibration is per radio. The OEM reads it from flash at 0x00F000 and we
 * hardcode substitutes for most of it, which means every unit gets one radio's
 * numbers -- and not necessarily any real radio's.
 *
 * This is not theoretical. Borrowing the RT-900's AGC values once made
 * reception substantially worse, because AGC is matched to a particular front
 * end: its gain distribution, its filters, its noise floor. Those values sit
 * on the receive path right now, which makes this the most likely remaining
 * source of a fault that presents as "the radio sounds wrong" rather than as
 * anything obviously broken.
 *
 * The CTCSS gain byte is the worked example of why it matters. Its home is
 * this region at 0xF211, the OEM ORs it into the sub-audio enable value, and
 * because we had no reader for it the enable value looked like a constant that
 * did not exist in the firmware -- which is exactly the wrong conclusion, and
 * the one that was drawn.
 *
 * WHAT THIS PROVES, AND WHAT IT DOES NOT
 *
 * It proves the region is present, readable and structured: that the validity
 * flag says programmed, that the TX sub-band edges decode to real amateur and
 * GMRS bands rather than noise, and that the bytes we already depend on hold
 * plausible values.
 *
 * It does NOT prove we know what every byte means. Most of the region is
 * undecoded, so the rest is shown raw, a page at a time, to be read against a
 * second radio. Two units differing in a byte is what identifies it as
 * calibration; two units agreeing says it is a constant and we can stop
 * looking for meaning in it.
 *
 * Nothing here writes. Calibration is factory data with no backup: a wrong
 * write is not a bug you fix, it is a radio you have degraded permanently.
 *
 * HOW TO DRIVE IT
 *
 *   Up / Down     page through the raw region
 *   Left / Right  move a page at a time through the decoded summary
 *   OK            re-read from flash
 */

#include "tests/rung9.h"

#include "app/font.h"
#include "app/keypad.h"
#include "app/theme.h"
#include "drivers/calibration.h"
#include "drivers/lcd.h"
#include "drivers/spi.h"
#include "app/backlight.h"
#include "kernel/event.h"
#include "debug_uart.h"

#define BG    TH_BG
#define FG    TH_FG
#define DIM   TH_DIM
#define OKC   0x07E8
#define BADC  0xF9C6

#define SZ_H  6
#define SZ_B  4
#define SZ_S  2

#define CAL_BASE  0x00F000u
#define PAGE_LEN  64u
#define PAGE_MAX  8u

static calibration_t cal;
static int      cal_ok;
static uint8_t  page;
static uint8_t  raw[PAGE_LEN];

static void u32s(uint32_t v, char *o)
{
    char t[12]; uint8_t n = 0, i = 0;
    if (!v) t[n++] = '0';
    while (v) { t[n++] = (char)('0' + v % 10); v /= 10; }
    while (n) o[i++] = t[--n];
    o[i] = 0;
}

static uint8_t put(char *d, uint8_t i, const char *s)
{
    while (*s) d[i++] = *s++;
    return i;
}

static uint8_t hex2(char *d, uint8_t i, uint8_t v)
{
    static const char H[] = "0123456789ABCDEF";
    d[i++] = H[v >> 4];
    d[i++] = H[v & 0xF];
    return i;
}

static void load_page(void)
{
    spi_flash_read(CAL_BASE + (uint32_t)page * PAGE_LEN, raw, PAGE_LEN);
}

void rung9_init(void)
{
    /*
     * Light the panel. Each rung's own init does this -- main.c does not --
     * and leaving it out is why this rung looked like it would not boot: the
     * code ran, the screen had content on it, and the backlight was never
     * switched on so there was nothing to see.
     *
     * Never blanks, because a test rung is watched rather than operated and a
     * screen that goes dark part way through a measurement is a screen you
     * have to poke to read.
     */
    backlight_init(BACKLIGHT_ALWAYS_ON);

    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
    cal_ok = calibration_load(&cal);
    load_page();
    dbg_puts("[RUNG9] calibration\n");
    dbg_reg("[RUNG9] load_ok=", (uint32_t)(cal_ok == 0 ? 1u : 0u));
    dbg_reg("[RUNG9] flag=0x", cal.validity_flag);
    dbg_reg("[RUNG9] batt_from_flash=", cal.batt_cal_from_flash);
    dbg_puts("[RUNG9] batt[0..6]: ");
    for (uint8_t b = 0; b < 7u; b++) {
        dbg_hex8(cal.batt_thresholds[b]);
        dbg_puts(" ");
    }
    dbg_newline();
    for (uint8_t b = 0; b < CAL_NUM_SUBBANDS; b++) {
        dbg_reg("[RUNG9] sb", b);
        dbg_reg("  en=", cal.subbands[b].enabled);
        dbg_reg("  lo_01m=", cal.subbands[b].low_01mhz);
        dbg_reg("  hi_01m=", cal.subbands[b].high_01mhz);
    }
}

void rung9_display(void)
{
    char buf[64], num[16];
    uint8_t i;
    event_t ev;
    uint8_t dirty = 0;

    while (event_poll(&ev)) {
        if (ev.type != EVT_KEY_PRESS)
            continue;
        switch (ev.param) {
        case KEY_C4R0: page = (uint8_t)((page + PAGE_MAX - 1u) % PAGE_MAX);
                       load_page(); dirty = 1; break;
        case KEY_C4R1: page = (uint8_t)((page + 1u) % PAGE_MAX);
                       load_page(); dirty = 1; break;
        case KEY_C_MENU: cal_ok = calibration_load(&cal);
                         load_page(); dirty = 1; break;
        default: break;
        }
    }

    static uint8_t drawn;
    if (drawn && !dirty)
        return;                 /* static screen: draw it once, not forever */
    drawn = 1;

    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
    lcd_fill_rect(0, 0, LCD_WIDTH, 30, TH_HDR_BG);
    th_draw(SZ_H, 4, 3, "RUNG 9  CALIBRATION", FG, TH_HDR_BG);

    /* Is it programmed at all? Everything below is meaningless if not. */
    i = put(buf, 0, "LOAD  ");
    i = put(buf, i, (cal_ok == 0) ? "valid" : "INVALID");
    i = put(buf, i, "   flag ");
    i = hex2(buf, i, cal.validity_flag);
    buf[i] = 0;
    th_draw(SZ_B, 4, 38, buf, (cal_ok == 0) ? OKC : BADC, BG);

    /*
     * The sub-band edges are the readable part. If these decode to real bands
     * the region is structured and our offsets into it are right; if they come
     * back as nonsense then nothing else on this screen can be trusted.
     */
    uint16_t y = 64;
    for (uint8_t b = 0; b < CAL_NUM_SUBBANDS && b < 4u; b++) {
        i = 0;
        buf[i++] = (char)('0' + b);
        i = put(buf, i, cal.subbands[b].enabled ? " on  " : " off ");
        u32s(cal.subbands[b].low_hz / 100000ul, num);  i = put(buf, i, num);
        i = put(buf, i, " - ");
        u32s(cal.subbands[b].high_hz / 100000ul, num); i = put(buf, i, num);
        i = put(buf, i, " x100k");
        buf[i] = 0;
        th_draw(SZ_S, 4, y, buf, cal.subbands[b].enabled ? FG : DIM, BG);
        y = (uint16_t)(y + 18);
    }

    /* The byte the sub-audio enable is built from. */
    {
        uint8_t g = 0xFF;
        spi_flash_read(0x00F211u, &g, 1);
        i = put(buf, 0, "CTCSS gain ");
        i = hex2(buf, i, g);
        i = put(buf, i, (g == 0xFFu) ? " unprog" : " flash ");
        buf[i] = 0;
        th_draw(SZ_S, 4, (uint16_t)(y + 2), buf,
                (g == 0xFFu) ? DIM : OKC, BG);
    }

    /* Battery gauge thresholds at 0x00F200 (7 bytes). */
    {
        i = put(buf, 0, cal.batt_cal_from_flash ? "BAT " : "BAT* ");
        for (uint8_t b = 0; b < 7u; b++) {
            i = hex2(buf, i, cal.batt_thresholds[b]);
            if (b < 6u) buf[i++] = ' ';
        }
        buf[i] = 0;
        th_draw(SZ_S, 4, (uint16_t)(y + 20), buf,
                cal.batt_cal_from_flash ? OKC : DIM, BG);
    }

    /* The undecoded remainder, raw, to be diffed against a second radio. */
    i = put(buf, 0, "RAW  0x00F");
    i = hex2(buf, i, (uint8_t)((page * PAGE_LEN) >> 4));
    buf[i++] = '0';
    buf[i] = 0;
    th_draw(SZ_S, 4, (uint16_t)(y + 38), buf, DIM, BG);

    uint16_t ry = (uint16_t)(y + 56);
    for (uint8_t r = 0; r < 8u; r++) {
        i = 0;
        for (uint8_t c = 0; c < 8u; c++) {
            i = hex2(buf, i, raw[r * 8u + c]);
            buf[i++] = ' ';
        }
        buf[i] = 0;
        th_draw(SZ_S, 4, ry, buf, FG, BG);
        ry = (uint16_t)(ry + 16);
    }

    th_draw(SZ_S, 4, 300, "Up/Dn page   OK reload   read only", DIM, BG);
}
