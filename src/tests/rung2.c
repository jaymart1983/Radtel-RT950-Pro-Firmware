/*
 * rung2.c - Display bring-up: the second rung of the test ladder.
 *
 * WHAT THIS RUNG PROVES
 *
 * Rung 1 showed the scheduler dispatches tasks and that keypad, encoder and
 * power button all work under it. It drew with the 8x8 font compiled into
 * lcd.c, deliberately, so that a font could not be the thing that failed.
 *
 * This rung adds the real display path: flash-backed fonts, a laid-out screen,
 * and fields that change in response to input. It is the first build where the
 * things on screen are driven by state rather than printed once.
 *
 * WHY PARTIAL REDRAW IS THE WHOLE DESIGN
 *
 * lcd_write_data() asserts D/C, asserts CS, drives the bus, pulses WR with
 * ~100 ns of setup and hold, then deasserts CS -- per byte. A full 240x320
 * repaint is 153,600 pixels, so 307,200 of those sequences. That cannot happen
 * at a 33 ms task interval, and trying is what makes a screen flicker: the
 * repaint is still in progress when the next one starts.
 *
 * So nothing here repaints unconditionally. Each field remembers what it last
 * drew and redraws only when its value actually changes. In the steady state,
 * with nothing moving, this task touches the LCD not at all.
 *
 * The redraw cost is measured rather than assumed -- see the benchmark in
 * rung2_init(), which reports milliseconds per full-width line of FONT_LARGE.
 * Every later UI decision depends on that number, so it is worth knowing
 * before the UI is built rather than after it feels slow.
 *
 * FONTS USED
 *
 * FONT_LARGE (13x24) and FONT_MEDIUM (6x16), both confirmed by measurement,
 * plus CJK_FONT_16. FONT_DISPLAY is deliberately NOT used: its base address is
 * still unknown and it renders as noise, so the frequency readout uses
 * FONT_LARGE until that is resolved.
 */

#include "tests/rung2.h"

#include "drivers/lcd.h"
#include "drivers/adc.h"

#include "kernel/event.h"
#include "app/font.h"
#include "app/encoder.h"
#include "debug_uart.h"

#include <stdint.h>

/* SysTick millisecond counter, from system.c. Deliberately not
 * timer_get_fast_tick(): timer_init() is never called anywhere in this
 * firmware, so TIM3 never runs and that counter is permanently zero -- a
 * benchmark against it silently reports 0 ms for any amount of work. */
extern uint32_t get_tick(void);

/* Palette */
#define BG          0x0000
#define C_TITLE     0xFFE0      /* yellow  */
#define C_FREQ      0xFFFF      /* white   */
#define C_CHAN      0x07FF      /* cyan    */
#define C_STAT      0x07E0      /* green   */
#define C_CJK       0xF81F      /* magenta */

/* Layout */
#define X_MARGIN    4
#define Y_TITLE     4
#define Y_FREQ      36
#define Y_CHAN      68
#define Y_STAT      100
#define Y_STAT2     120
#define Y_CJK       150
#define Y_PERF      180

/* Channel range the encoder walks. */
#define CH_MIN      1
#define CH_MAX      99

/* Live state */
static uint8_t  channel;
static uint16_t last_key;
static uint8_t  have_key;
static uint32_t events_seen;

/* Last-drawn values. A field redraws only when its value differs from what is
 * recorded here, which is what keeps the steady state free of LCD traffic. */
static uint8_t  drawn_channel;
static uint16_t drawn_key;
static uint8_t  drawn_key_valid;
static uint8_t  drawn_batt;
static uint32_t drawn_events;

static uint32_t redraws;        /* fields actually repainted */
static uint32_t dispatches;     /* task invocations */

/* ---- small formatting helpers (no printf in this firmware) ---- */

static char *u32_str(uint32_t v, char *out)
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
    return out;
}

/* Zero-padded to width, for fields whose length must not change -- a field
 * that shrinks would leave stale pixels behind, and this rung must not be able
 * to fake a stuck value. */
static void u32_pad(uint32_t v, uint8_t width, char *out)
{
    char digits[11];
    u32_str(v, digits);
    uint8_t len = 0;
    while (digits[len])
        len++;

    uint8_t i = 0;
    while (len + i < width)
        out[i++] = '0';
    for (uint8_t k = 0; k < len; k++)
        out[i + k] = digits[k];
    out[i + len] = '\0';
}

/*
 * Frequency for a channel, as a fixed-width string.
 *
 * 144.000 MHz + 25 kHz per channel, formatted MMM.KKK. Arbitrary but
 * realistic: the point is a value that changes shape as it counts (carries
 * between digit positions), because a field that only ever changes its last
 * character would not exercise the redraw path properly.
 */
static void freq_str(uint8_t ch, char *out)
{
    uint32_t khz = 144000UL + (uint32_t)(ch - 1) * 25UL;
    uint32_t mhz = khz / 1000UL;
    uint32_t frac = khz % 1000UL;

    char a[8], b[8];
    u32_pad(mhz, 3, a);
    u32_pad(frac, 3, b);

    uint8_t i = 0;
    for (uint8_t k = 0; a[k]; k++) out[i++] = a[k];
    out[i++] = '.';
    for (uint8_t k = 0; b[k]; k++) out[i++] = b[k];
    out[i] = '\0';
}

/* ---- drawing ---- */

static void draw_freq(void)
{
    char buf[10];
    freq_str(channel, buf);
    font_draw_string(FONT_LARGE, X_MARGIN, Y_FREQ, buf, C_FREQ, BG);
    redraws++;
}

static void draw_channel(void)
{
    char num[6], buf[12];
    u32_pad(channel, 2, num);

    uint8_t i = 0;
    const char *p = "CH ";
    while (*p) buf[i++] = *p++;
    for (uint8_t k = 0; num[k]; k++) buf[i++] = num[k];
    buf[i] = '\0';

    font_draw_string(FONT_LARGE, X_MARGIN, Y_CHAN, buf, C_CHAN, BG);
    redraws++;
}

static void draw_status(void)
{
    char num[8], buf[40];
    uint8_t i = 0;

    const char *p = "BAT ";
    while (*p) buf[i++] = *p++;
    u32_str(adc_read_battery(), num);
    for (uint8_t k = 0; num[k]; k++) buf[i++] = num[k];

    p = "  KEY ";
    while (*p) buf[i++] = *p++;
    if (have_key) {
        u32_pad(last_key, 2, num);
        for (uint8_t k = 0; num[k]; k++) buf[i++] = num[k];
    } else {
        buf[i++] = '-'; buf[i++] = '-';
    }

    /* Pad to a fixed width: shrinking text must not leave stale pixels. */
    while (i < 24)
        buf[i++] = ' ';
    buf[i] = '\0';

    font_draw_string(FONT_MEDIUM, X_MARGIN, Y_STAT, buf, C_STAT, BG);
    redraws++;
}

static void draw_events(void)
{
    char num[12], buf[32];
    uint8_t i = 0;

    const char *p = "EVENTS ";
    while (*p) buf[i++] = *p++;
    u32_str(events_seen, num);
    for (uint8_t k = 0; num[k]; k++) buf[i++] = num[k];

    p = "  REDRAW ";
    while (*p) buf[i++] = *p++;
    u32_str(redraws, num);
    for (uint8_t k = 0; num[k]; k++) buf[i++] = num[k];

    while (i < 30)
        buf[i++] = ' ';
    buf[i] = '\0';

    font_draw_string(FONT_MEDIUM, X_MARGIN, Y_STAT2, buf, C_STAT, BG);
    /* deliberately not counted in redraws -- it displays that counter */
}

void rung2_init(void)
{
    channel     = CH_MIN;
    last_key    = 0;
    have_key    = 0;
    events_seen = 0;
    redraws     = 0;
    dispatches  = 0;

    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);

    font_draw_string(FONT_LARGE, X_MARGIN, Y_TITLE, "RT-950 RUNG2", C_TITLE, BG);

    /* Static Chinese label, drawn once. Proves the CJK path still works
     * alongside the flash ASCII fonts in a real layout. 频率 = "frequency". */
    cjk_draw_string(CJK_FONT_16, FONT_MEDIUM, X_MARGIN, Y_CJK,
                    "\xC6\xB5\xC2\xCA RT-950", C_CJK, BG);

    /*
     * Benchmark the redraw cost.
     *
     * Fifty full-width FONT_LARGE lines against the millisecond tick, so the
     * result has usable resolution. This is the number that decides whether a
     * 33 ms display task is viable and how much of the screen may be repainted
     * per frame -- worth measuring before building a UI on top of it rather
     * than discovering it later as "the screen feels slow".
     *
     * Also benchmarks a full-screen fill, which is the worst case and the one
     * that decides whether a screen may ever be cleared inside a frame.
     */
    {
        uint32_t t0 = get_tick();
        for (uint8_t i = 0; i < 50; i++)
            font_draw_string(FONT_LARGE, X_MARGIN, Y_PERF,
                             "0123456789ABC", C_STAT, BG);
        uint32_t dt = get_tick() - t0;
        (void)dt;   /* the debug macros compile away in a release build, which
                     * is the only configuration where this looks unused */

        dbg_puts("[RUNG2] 50 x 13-char FONT_LARGE lines: ");
        dbg_dec_u32(dt);
        dbg_puts(" ms  (");
        dbg_dec_u32(dt * 1000UL / 50UL);
        dbg_puts(" us per line)\n");

        t0 = get_tick();
        lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
        dt = get_tick() - t0;
        dbg_puts("[RUNG2] full-screen fill: ");
        dbg_dec_u32(dt);
        dbg_puts(" ms\n");

    }

    /* The fill above cleared the static layout -- redraw it. */
    font_draw_string(FONT_LARGE, X_MARGIN, Y_TITLE, "RT-950 RUNG2", C_TITLE, BG);
    cjk_draw_string(CJK_FONT_16, FONT_MEDIUM, X_MARGIN, Y_CJK,
                    "\xC6\xB5\xC2\xCA RT-950", C_CJK, BG);

    /* Force every field to paint once. */
    drawn_channel   = (uint8_t)(channel + 1);
    drawn_key       = 0xFFFF;
    drawn_key_valid = 0xFF;
    drawn_batt      = 0xFF;
    drawn_events    = 0xFFFFFFFFUL;

    dbg_puts("[RUNG2] display bring-up build\n");
}

void rung2_display(void)
{
    dispatches++;

    event_t ev;
    while (event_poll(&ev)) {
        events_seen++;

        switch (ev.type) {
        case EVT_KEY_PRESS:
            last_key = ev.param;
            have_key = 1;
            break;

        case EVT_ENCODER_CW:
            if (channel < CH_MAX)
                channel++;
            break;

        case EVT_ENCODER_CCW:
            if (channel > CH_MIN)
                channel--;
            break;

        default:
            break;
        }
    }

    /* Repaint only what changed. */
    if (channel != drawn_channel) {
        draw_freq();
        draw_channel();
        drawn_channel = channel;
    }

    uint8_t batt = adc_read_battery();
    if (last_key != drawn_key || have_key != drawn_key_valid ||
        batt != drawn_batt) {
        draw_status();
        drawn_key       = last_key;
        drawn_key_valid = have_key;
        drawn_batt      = batt;
    }

    if (events_seen != drawn_events) {
        draw_events();
        drawn_events = events_seen;
    }
}
