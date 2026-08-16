/*
 * rung1.c - Scheduler bring-up: the first rung of the test ladder.
 *
 * WHY THIS EXISTS
 *
 * Every input subsystem on this radio was verified inside HW_TEST builds, and
 * HW_TEST never calls sched_run(). So the keypad, the encoder and the power
 * button were each proven in a tight polling loop, and the layer that actually
 * drives them in real firmware -- the cooperative scheduler and its task
 * dispatch -- has never executed in any build we have confirmed working.
 *
 * That gap is the most likely explanation for the full firmware failing at
 * everything simultaneously: garbled display, dead keys, dead knobs. A font
 * bug cannot stop a knob working. A task loop that never dispatches can.
 *
 * This build runs the real main(), the real hw_init() and the real
 * sched_run(), with four tasks and nothing else linked in. If input works
 * here, the scheduler is sound and the fault is above it. If input dies here,
 * we have it cornered in the smallest build that can still show the symptom.
 *
 * WHAT IT DELIBERATELY DOES NOT USE
 *
 * The screen is drawn with lcd_draw_string_2x(), which uses the 8x8 font
 * compiled into lcd.c. That is not the nicest font available -- FONT_LARGE
 * from SPI flash is far better and is confirmed working -- but it needs no
 * SPI flash, no font tables and no address arithmetic. A rung that is testing
 * the scheduler should not be able to fail because of a font, so this one
 * cannot.
 *
 * Also absent: radio, VFO, menu, APRS, GPS, CPS, dual-watch, scanner, DTMF,
 * VOX, audio and the settings store.
 */

#include "tests/rung1.h"

#include "drivers/lcd.h"
#include "drivers/adc.h"
#include "kernel/event.h"
#include "app/encoder.h"
#include "debug_uart.h"

#include <stdint.h>

/* Screen colours */
#define BG          0x0000      /* black */
#define C_TITLE     0xFFE0      /* yellow */
#define C_LIVE      0x07E0      /* green  */
#define C_KEY       0xFFFF      /* white  */
#define C_ENC       0x07FF      /* cyan   */
#define C_BAT       0xF81F      /* magenta */

/* Row layout, 16 px per line at 2x scale */
#define ROW(n)      (8 + (n) * 22)

/* Observed state, updated from events */
static uint16_t last_key;
static uint8_t  have_key;
static int32_t  enc_count;
static uint32_t evt_total;
static uint32_t dispatch_count;

/* Small helpers -- no printf in this firmware. */

static void u32_to_dec(uint32_t v, char *out)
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

static void i32_to_dec(int32_t v, char *out)
{
    if (v < 0) {
        *out++ = '-';
        v = -v;
    }
    u32_to_dec((uint32_t)v, out);
}

/* Append src to dst, returning the new end. */
static char *str_cat(char *dst, const char *src)
{
    while (*src)
        *dst++ = *src++;
    *dst = '\0';
    return dst;
}

static void draw_line(uint8_t row, const char *label, const char *value,
                      uint16_t colour)
{
    char buf[32];
    char *p = str_cat(buf, label);
    str_cat(p, value);

    /* Pad to a fixed width so shrinking values do not leave stale pixels
     * behind. Without this, "12" after "123" leaves the trailing 3 on screen,
     * which reads as a stuck counter -- exactly the symptom this rung exists
     * to detect, so it must not be able to fake it. */
    uint8_t len = 0;
    while (buf[len])
        len++;
    while (len < 18)
        buf[len++] = ' ';
    buf[len] = '\0';

    lcd_draw_string_2x(4, ROW(row), buf, colour, BG);
}

void rung1_init(void)
{
    last_key       = 0;
    have_key       = 0;
    enc_count      = 0;
    evt_total      = 0;
    dispatch_count = 0;

    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
    lcd_draw_string_2x(4, ROW(0), "RUNG 1: SCHED", C_TITLE, BG);

    dbg_puts("[RUNG1] scheduler bring-up build\n");
}

/*
 * rung1_display - registered as a scheduler task.
 *
 * Drains the event queue the same way task_ui does in the real firmware, so
 * this exercises the actual path from ISR/poll -> event queue -> consumer,
 * not a private shortcut.
 */
void rung1_display(void)
{
    char num[12];

    dispatch_count++;

    event_t ev;
    while (event_poll(&ev)) {
        evt_total++;

        switch (ev.type) {
        case EVT_KEY_PRESS:
            last_key = ev.param;
            have_key = 1;
            break;

        case EVT_ENCODER_CW:
            enc_count += (int32_t)(ev.param ? ev.param : 1);
            break;

        case EVT_ENCODER_CCW:
            enc_count -= (int32_t)(ev.param ? ev.param : 1);
            break;

        case EVT_POWER_BUTTON:
            /* Logged rather than acted on. power_button_poll owns the actual
             * shutdown; seeing this here proves the event reached a consumer. */
            dbg_puts("[RUNG1] power button event\n");
            break;

        default:
            break;
        }
    }

    /* DISPATCH is the point of the whole rung: if this number is not climbing,
     * the scheduler is not running tasks and nothing below it matters. */
    u32_to_dec(dispatch_count, num);
    draw_line(1, "DISPATCH ", num, C_LIVE);

    if (have_key) {
        u32_to_dec(last_key, num);
        draw_line(2, "KEY  ", num, C_KEY);
    } else {
        draw_line(2, "KEY  ", "none", C_KEY);
    }

    i32_to_dec(enc_count, num);
    draw_line(3, "ENC  ", num, C_ENC);

    u32_to_dec(adc_read_battery(), num);
    draw_line(4, "BAT  ", num, C_BAT);

    u32_to_dec(evt_total, num);
    draw_line(5, "EVENTS ", num, C_LIVE);

    /* Raw encoder pins, straight from PB4/PB5, and a count of every raw state
     * change seen before debounce.
     *
     * This is what separates "the knob is not reaching the CPU" from "the knob
     * reaches the CPU and the decoder throws it away". If EDGES climbs while
     * ENC stays put, the pins are fine and the decode is at fault. If EDGES
     * does not move, nothing above it can. */
    u32_to_dec(encoder_diag_state(), num);
    draw_line(6, "AB   ", num, C_ENC);

    u32_to_dec(encoder_diag_edges(), num);
    draw_line(7, "EDGES ", num, C_ENC);

    /* OK counts transitions the Gray table accepted, BAD counts ones it
     * rejected as impossible. Many BAD with few OK means steps are being lost
     * between polls -- sampling too slowly -- rather than miswiring. */
    u32_to_dec(encoder_diag_decoded(), num);
    draw_line(8, "OK   ", num, C_LIVE);

    u32_to_dec(encoder_diag_rejected(), num);
    draw_line(9, "BAD  ", num, C_BAT);

    /* Emit the same counters over the debug UART whenever any of them moves.
     *
     * Reading numbers off the LCD means a person has to be standing in front
     * of the radio and reading them back, which is slow, error-prone and a
     * waste of their time -- three rounds of this were spent that way before
     * the obvious was pointed out. The serial link is already attached for
     * flashing, so the counters may as well come back down it and be read
     * directly.
     *
     * Only on change: a periodic dump would bury a slow-turning knob in
     * identical lines, and the interesting signal here is movement. */
    static uint32_t last_edges, last_ok, last_bad;
    static int32_t  last_enc;

    uint32_t e = encoder_diag_edges();
    uint32_t o = encoder_diag_decoded();
    uint32_t b = encoder_diag_rejected();

    if (e != last_edges || o != last_ok || b != last_bad || enc_count != last_enc) {
        last_edges = e; last_ok = o; last_bad = b; last_enc = enc_count;

        dbg_puts("[ENCSTAT] edges=");   dbg_dec_u32(e);
        dbg_puts(" ok=");               dbg_dec_u32(o);
        dbg_puts(" bad=");              dbg_dec_u32(b);
        dbg_puts(" enc=");              dbg_dec_i32(enc_count);
        dbg_puts(" ab=");               dbg_dec_u32(encoder_diag_state());
        dbg_newline();
    }
}
