/*
 * rung7.c - Operating screen and settings menu.
 *
 * WHAT THIS RUNG ADDS
 *
 * A radio you can actually drive: a readable status screen, and a menu whose
 * settings take effect the moment they change.
 *
 * WHAT IT DELIBERATELY LEAVES OUT
 *
 * The legacy application layer. display.c, menu.c and everything hanging off
 * them compile but have never executed on hardware, and enabling them produced
 * a garbled, flickering screen both times it was tried. This is built only on
 * what the ladder has proven: font rendering, the channel store, the BK4829
 * receive path, rxgate, the backlight module and the battery ADC.
 *
 * NAVIGATION
 *
 *   OK          open the menu, and change the selected setting
 *   Up / Down   move through the menu, or change channel on the main screen
 *   Back        leave the menu
 *   knob        change channel, or move through the menu
 *
 * The key map is not guessed. keypad.c carries it, measured on hardware, along
 * with the finding that the pinmap's matrix table is wrong in every position:
 *
 *   KEY_C_MENU = OK      KEY_A_VFO = ABC     KEY_B_SCAN = Back
 *   KEY_D_BAND = V/M     KEY_C4R0..3 = Up, Down, Left, Right
 *
 * The constant names come from the header's original phone-style layout and do
 * not match this radio's legends, which is why they read oddly here.
 */

#include "tests/rung7.h"
#include "drivers/flash_wearleveling.h"
#include "app/vfo.h"

#include "drivers/lcd.h"
#include "drivers/bk4829.h"
#include "kernel/event.h"
#include "kernel/scheduler.h"
#include "app/font.h"
#include "app/channel.h"
#include "app/audio.h"
#include "app/backlight.h"
#include "app/rxgate.h"
#include "app/power.h"
#include "app/splash.h"
#include "drivers/gpio.h"
#include "rt950_pinmap.h"
#include "app/keypad.h"
#include "debug_uart.h"

#include <stdint.h>

/* Palette.
 *
 * Black and white, with colour reserved for the one thing where colour IS the
 * information: the battery. Everything else is a shade of grey.
 *
 * The previous attempt used pastels throughout, and the result read as
 * uniformly grey -- low saturation across the whole screen removes the contrast
 * that makes a layout legible, and selection became a colour difference too
 * slight to see. Selection is now a filled bar rather than a hue, which works
 * regardless of palette.
 */
#define BG         0x0000      /* black */
#define C_TEXT     0xFFFF      /* white: the thing you are reading */
#define C_DIM      0x6B4D      /* grey: the radios you are not on */
#define C_SEL_BG   0xFFFF      /* selection is white-on-black inverted */
#define C_SEL_FG   0x0000
#define C_BAND     0x2124      /* faint fill marking the selected radio */
#define C_BAR      0xC618      /* signal bar, light grey */
#define C_BAR_BG   0x2124

/* Battery, and only the battery, carries colour. */
#define C_BATT_OK  0x2FE6      /* green */
#define C_BATT_MID 0xFE60      /* amber */
#define C_BATT_LOW 0xF9C6      /* red */

/* Layout: three radios take most of the panel, a status strip above them and a
 * full width action bar below. */
#define X_M        4
#define Y_TOPBAR   4
#define ROW_H      62
#define Y_ROW(n)   (34 + (n) * ROW_H)
#define BOTTOM_H   30
#define Y_BOTTOM   (LCD_HEIGHT - BOTTOM_H)
#define Y_LIST     120
#define BAR_W      150
#define BAR_H      10

#define MENU_IDLE_MS  10000u

/* Battery range, from the OEM's own thresholds in power.c: a resting 2S pack
 * sits between these, and 0xBB is the on-charge level rather than "full". */
#define BATT_RAW_EMPTY  0x86u
#define BATT_RAW_FULL   0xA4u

/* ---- operating mode ---- */

/*
 * MEM plays a programmed channel; VFO tunes a frequency directly. V/M switches
 * between them, which is what the key is labelled and what the OEM does.
 *
 * The three VFOs are read through the same path rung 4 verified: wl_read on the
 * wear levelled config, then vfo_freq_decode on a 32 byte record. That codec is
 * digit-per-byte, which is NOT the packed BCD the channel table uses -- this
 * radio genuinely carries two frequency formats, and rung 4 exists because
 * assuming otherwise produced structured nonsense.
 */
enum { MODE_MEM = 0, MODE_VFO };

static uint8_t  op_mode = MODE_MEM;
static uint8_t  vfo_idx;                 /* 0=A 1=B 2=C */
static uint32_t vfo_hz[3];

/*
 * Carry the frequency across a mode change, in both directions.
 *
 * Switching between memory and VFO should not move you off what you are
 * listening to. Going to VFO adopts the channel's frequency so you can tune away
 * from where you were; coming back picks the channel nearest to where you tuned,
 * which is the closest thing memory mode can offer to "stay put".
 *
 * The nearest search walks the channel table rather than keeping an index. It
 * costs a few hundred SPI reads on one keypress, which is not noticeable, and it
 * needs no cache to invalidate when channels are reprogrammed. Empty channels
 * are skipped: channel_load() reports them and they must not win the comparison
 * by being at frequency zero.
 */
static uint16_t nearest_channel(uint32_t hz)
{
    channel_t ch;
    uint16_t best = 0;                 /* 0 = nothing found, caller keeps mode */
    uint32_t best_delta = 0xFFFFFFFFu;

    if (hz == 0)
        return 0;

    for (uint16_t n = 1; n <= CHANNEL_COUNT; n++) {
        if (channel_load((uint16_t)(n - 1), &ch) != 0)
            continue;                  /* empty slot */
        if (ch.rx_freq_hz == 0)
            continue;

        uint32_t d = (ch.rx_freq_hz > hz) ? (ch.rx_freq_hz - hz)
                                          : (hz - ch.rx_freq_hz);
        if (d < best_delta) {
            best_delta = d;
            best = n;
            if (d == 0)
                break;                 /* exact match, nothing can beat it */
        }
    }
    return best;
}

static void vfo_load_all(void)
{
    /* 98, not 96: wl_read writes a whole record and WL_VFOCFG.record_size is
     * 98. A 96 byte buffer overflows the stack by two bytes, which is enough to
     * hang the radio after the first screen is drawn. */
    uint8_t rec[WL_VFOCFG_RECORD_BYTES];

    if (wl_read(&WL_VFOCFG, rec) != 0) {
        /* Nothing readable: leave them at zero and show EMPTY rather than
         * inventing frequencies that would look like real settings. */
        vfo_hz[0] = vfo_hz[1] = vfo_hz[2] = 0;
        return;
    }

    for (uint8_t v = 0; v < 3; v++)
        vfo_hz[v] = vfo_freq_decode(&rec[v * 32]);
}

/* ---- settings, applied live ---- */

typedef struct {
    uint8_t squelch;        /* 1-9, maps onto the rxgate open level */
    uint8_t backlight_idx;  /* index into backlight_secs[] */
    uint8_t wide;           /* 0 narrow, 1 wide */
} settings_t;

static const uint16_t backlight_secs[] = { 5, 10, 30, 60, 0 };
#define BACKLIGHT_CHOICES (sizeof(backlight_secs)/sizeof(backlight_secs[0]))

static settings_t cfg = { .squelch = 5, .backlight_idx = 1, .wide = 0 };

/*
 * Two levels, as asked for.
 *
 * The channel level holds things that belong to what you are listening to.
 * Arrowing down past it reaches the system level, whose items are stepped with
 * Left and Right rather than opened, so nothing is ever more than one press
 * from being visible.
 */
enum { M_SQUELCH = 0, M_TONE, M_BANDWIDTH, M_STEP, M_BACKLIGHT, M_COUNT };

/*
 * VFO tuning step.
 *
 * The usual channel spacings, smallest first. 12.5 kHz is the default because
 * it is the narrow spacing this radio's channels mostly use, so stepping lands
 * on real channel frequencies rather than between them.
 */
static const uint32_t step_hz_table[] = {
    2500u, 5000u, 6250u, 10000u, 12500u, 25000u, 50000u,
};
#define STEP_COUNT (sizeof(step_hz_table)/sizeof(step_hz_table[0]))
static uint8_t step_idx = 4;            /* 12.5 kHz */

/*
 * Receive tuning limits.
 *
 * Clamped rather than allowed to wrap, so holding a key cannot walk the
 * synthesiser somewhere it will not lock and leave a dead radio with no
 * indication why. These bounds are deliberately generous: this is receive only,
 * and rung 7 never keys the transmitter, so they are about staying inside what
 * the chip can tune rather than about band edges.
 */
#define VFO_MIN_HZ   108000000ul
#define VFO_MAX_HZ   520000000ul

/*
 * NAVIGATION
 *
 * The knob tunes, always. The arrows never touch the frequency or the channel;
 * they drive the bar along the bottom, so tuning and navigating cannot be
 * confused with one another.
 *
 *   Left / Right   choose between MENU, SCAN and LOCK
 *   Down           open the chosen one; its items grow upward from the bar
 *   Up / Down      move within the open list
 *   OK             act on the highlighted item
 *   Back           close
 *
 * All three radios stay on screen, and the top line always says which one the
 * knob is driving, so the selected radio is never hidden behind a menu.
 */
enum { BOT_MENU = 0, BOT_SCAN, BOT_LOCK, BOT_COUNT };

static uint8_t bot_sel;        /* which bottom item is highlighted */
static uint8_t expanded;       /* is its list open */
static uint8_t item_sel;       /* position within the open list */
static uint8_t keylock;
static uint8_t scanning;

/* CTCSS off, then the common tones. Index 0 is off so "no tone" is reachable
 * without a special case. */
static const uint16_t tone_tenths[] = {
    0, 670, 719, 770, 825, 885, 948, 1000, 1035, 1072, 1109, 1148, 1188,
    1230, 1273, 1318, 1365, 1413, 1462, 1514, 1567, 1622, 1679, 1738,
};
#define TONE_COUNT (sizeof(tone_tenths)/sizeof(tone_tenths[0]))
static uint8_t tone_idx;


static uint16_t cur_ch = 1;
static uint32_t tuned_hz;
static uint8_t  drawn_batt = 0xFF;
static uint8_t  last_key = 0xFF;

/* Boots since power was applied. 1 means a clean single start; 2 or more means
 * the radio restarted, which would make the repeated noise a symptom of the
 * reset rather than an audio fault. */
extern uint32_t boot_count;

/* ---- small formatters (rung 5's, kept local rather than shared) ---- */

static void u32_str(uint32_t v, char *out)
{
    char tmp[11];
    uint8_t n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    uint8_t i = 0;
    while (n) out[i++] = tmp[--n];
    out[i] = '\0';
}

static uint8_t str_put(char *d, uint8_t i, const char *s)
{
    while (*s) d[i++] = *s++;
    return i;
}

static uint8_t pad_to(char *d, uint8_t i, uint8_t w)
{
    while (i < w) d[i++] = ' ';
    d[i] = '\0';
    return i;
}

static void freq_str(uint32_t hz, char *out)
{
    uint32_t mhz = hz / 1000000UL, frac = (hz % 1000000UL) / 10UL;
    char a[12], b[12];
    u32_str(mhz, a); u32_str(frac, b);
    uint8_t i = str_put(out, 0, a);
    out[i++] = '.';
    uint8_t bl = 0; while (b[bl]) bl++;
    for (uint8_t k = bl; k < 5; k++) out[i++] = '0';
    i = str_put(out, i, b);
    out[i] = '\0';
}

/* ---- applying settings to the hardware ---- */

static void apply_settings(void)
{
    /* Squelch 1-9 spread across the measured usable span. The noise floor sits
     * at 76-82 and a real signal at 196-226, so a level of 1 must still clear
     * the interference seen at 157-168 or the radio will not sit still. */
    rxgate_set_open_level((uint16_t)(165u + (uint16_t)cfg.squelch * 5u));

    backlight_set_timeout((uint32_t)backlight_secs[cfg.backlight_idx] * 1000u);

    bk4829_set_bandwidth(BK4829_CHIP0, cfg.wide);
}

/*
 * Program the radio for whatever is currently selected.
 *
 * Tuning only: the screen is drawn by draw_radio_row(), which knows the layout.
 * Doing both here is how the old version ended up drawing a channel name over
 * a VFO frequency.
 */
static void tune_current(void)
{
    channel_t ch;

    if (op_mode == MODE_VFO) {
        tuned_hz = vfo_hz[vfo_idx];
        if (tuned_hz == 0) {
            bk4829_standby(BK4829_CHIP0);
            return;
        }
        bk4829_set_frequency(BK4829_CHIP0, tuned_hz);
        apply_settings();
        return;
    }

    if (channel_load((uint16_t)(cur_ch - 1), &ch) != 0) {
        tuned_hz = 0;
        bk4829_standby(BK4829_CHIP0);
        return;
    }

    tuned_hz = ch.rx_freq_hz;
    cfg.wide = ch.bandwidth;
    bk4829_set_frequency(BK4829_CHIP0, tuned_hz);
    apply_settings();
}

static void tune_current(void);
static void draw_radio_row(uint8_t n);
static void draw_list(void);
static void draw_topbar(void);
static void draw_bottom(void);
static void repaint(void);

/*
 * One place that moves the radio, whichever mode it is in.
 *
 * Memory walks channels; VFO moves the frequency by the selected step. Handling
 * this at each call site is how the VFO once ended up unable to tune at all:
 * the memory case was written first and the VFO case was missing from every
 * handler.
 */
static void tune_step(int8_t dir)
{
    if (op_mode == MODE_MEM) {
        if (dir > 0 && cur_ch < CHANNEL_COUNT) cur_ch++;
        if (dir < 0 && cur_ch > 1)             cur_ch--;
        tune_current();
        return;
    }

    uint32_t step = step_hz_table[step_idx];
    uint32_t hz   = vfo_hz[vfo_idx];

    if (hz == 0)
        hz = VFO_MIN_HZ;

    /* Clamped, not wrapped: holding a key must not walk the synthesiser
     * somewhere it will not lock and leave a dead-sounding radio. */
    if (dir > 0) hz = (hz + step > VFO_MAX_HZ) ? VFO_MAX_HZ : hz + step;
    else         hz = (hz < VFO_MIN_HZ + step) ? VFO_MIN_HZ : hz - step;

    vfo_hz[vfo_idx] = hz;
    tune_current();
}

/* ---- drawing ---- */

/*
 * Battery as an icon rather than a number in a sentence.
 *
 * A shape read at a glance is the point of a status bar; the percentage stays
 * beside it because "how long have I got" is a number, not a picture. Drawn
 * from measurement: the OEM's own thresholds put a resting 2S pack between
 * 0x86 and 0xA4, which is what the fill maps.
 */
static void draw_battery(void)
{
    uint8_t raw = power_read_battery_raw();
    uint8_t pct = (raw <= BATT_RAW_EMPTY) ? 0
                : (raw >= BATT_RAW_FULL)  ? 100
                : (uint8_t)(((uint32_t)(raw - BATT_RAW_EMPTY) * 100u)
                            / (BATT_RAW_FULL - BATT_RAW_EMPTY));

    if (pct == drawn_batt)
        return;
    drawn_batt = pct;

    const uint16_t bw = 34, bh = 16;
    const uint16_t bx = (uint16_t)(LCD_WIDTH - bw - 6), by = Y_TOPBAR;

    uint16_t col = (pct > 50) ? C_BATT_OK : (pct > 20) ? C_BATT_MID : C_BATT_LOW;

    /* Body outline, then the nub on the right, then the fill inside. */
    lcd_fill_rect(bx, by, bw, bh, C_DIM);
    lcd_fill_rect((uint16_t)(bx + 1), (uint16_t)(by + 1),
                  (uint16_t)(bw - 2), (uint16_t)(bh - 2), BG);
    lcd_fill_rect((uint16_t)(bx + bw), (uint16_t)(by + 5), 3, 6, C_DIM);

    uint16_t fill = (uint16_t)(((uint32_t)(bw - 4) * pct) / 100u);
    if (fill)
        lcd_fill_rect((uint16_t)(bx + 2), (uint16_t)(by + 2),
                      fill, (uint16_t)(bh - 4), col);

    char buf[16], num[8];
    uint8_t i = 0;
    u32_str(pct, num);
    i = str_put(buf, i, num);
    i = str_put(buf, i, "%");
    pad_to(buf, i, 5);
    font_draw_string(FONT_MEDIUM, (uint16_t)(bx - 40), by, buf, col, BG);
}

/*
 * Status strip: the settings worth seeing without opening a menu.
 *
 * Squelch level lives here because it is the one that explains why the radio is
 * or is not making noise, which is the question a status bar should answer.
 */
static void draw_topbar(void)
{
    char buf[40], num[12];
    uint8_t i = str_put(buf, 0, "SQL ");
    u32_str(cfg.squelch, num);
    i = str_put(buf, i, num);

    i = str_put(buf, i, (op_mode == MODE_VFO) ? "   VFO" : "   MEM");
    if (keylock)  i = str_put(buf, i, " LOCK");
    if (scanning) i = str_put(buf, i, " SCAN");
    pad_to(buf, i, 22);
    font_draw_string(FONT_MEDIUM, X_M, Y_TOPBAR, buf, C_TEXT, BG);

    drawn_batt = 0xFF;
    draw_battery();
}

/* The signal bar, drawn inside the selected radio's band. */
static void draw_signal_in_row(uint16_t y, uint16_t rssi)
{
    const uint16_t lo = 76, hi = 226;
    uint16_t v = (rssi < lo) ? lo : ((rssi > hi) ? hi : rssi);
    uint16_t fill = (uint16_t)(((uint32_t)(v - lo) * BAR_W) / (hi - lo));

    lcd_fill_rect(X_M, y, fill, BAR_H, rxgate_is_open() ? C_TEXT : C_BAR);
    if (fill < BAR_W)
        lcd_fill_rect((uint16_t)(X_M + fill), y,
                      (uint16_t)(BAR_W - fill), BAR_H, C_BAR_BG);
}

/*
 * One radio per band, the selected one filled across the whole width.
 *
 * Full width because a marker beside a line is easy to lose; a filled band is
 * unmistakable from arm's length, which is how a radio is actually read.
 */
static void draw_radio_row(uint8_t n)
{
    char buf[44], num[16];
    uint8_t i;
    const uint8_t sel = (n == vfo_idx);
    const uint16_t y  = Y_ROW(n);
    const uint16_t bg = sel ? C_BAND : BG;

    lcd_fill_rect(0, (uint16_t)(y - 4), LCD_WIDTH, (uint16_t)(ROW_H - 4), bg);

    /* Letter and frequency, large. */
    buf[0] = (char)('A' + n);
    buf[1] = ' ';
    i = 2;

    uint32_t hz = vfo_hz[n];
    if (op_mode == MODE_MEM && sel) {
        channel_t ch;
        if (channel_load((uint16_t)(cur_ch - 1), &ch) == 0)
            hz = ch.rx_freq_hz;
    }

    if (hz) {
        freq_str(hz, num);
        i = str_put(buf, i, num);
    } else {
        i = str_put(buf, i, "------");
    }
    pad_to(buf, i, 14);
    font_draw_string(FONT_LARGE, X_M, y, buf,
                     sel ? C_TEXT : C_DIM, bg);

    /* Second line: channel name in memory, and the tone if one is set. */
    i = 0;
    if (op_mode == MODE_MEM && sel) {
        channel_t ch;
        if (channel_load((uint16_t)(cur_ch - 1), &ch) == 0) {
            i = str_put(buf, i, "CH ");
            u32_str(cur_ch, num);
            i = str_put(buf, i, num);
            buf[i++] = ' ';
            for (uint8_t k = 0; k < 7 && ch.name[k]; k++)
                buf[i++] = ch.name[k];
        }
    } else {
        i = str_put(buf, i, "VFO ");
        buf[i++] = (char)('A' + n);
    }

    /* Tone, shown per radio so it is visible without opening anything. A tone
     * you cannot see is a tone you forget is set, and it silently decides
     * whether you hear anybody. */
    while (i < 16) buf[i++] = ' ';
    if (tone_tenths[tone_idx] && n == vfo_idx) {
        i = str_put(buf, i, "T ");
        u32_str(tone_tenths[tone_idx] / 10u, num);
        i = str_put(buf, i, num);
        buf[i++] = '.';
        u32_str(tone_tenths[tone_idx] % 10u, num);
        i = str_put(buf, i, num);
    }
    pad_to(buf, i, 24);
    font_draw_string(FONT_MEDIUM, X_M, (uint16_t)(y + 26), buf,
                     sel ? C_TEXT : C_DIM, bg);

    /* Signal, only under the radio actually being received. */
    if (sel)
        draw_signal_in_row((uint16_t)(y + 46), rxgate_rssi());
}

static void draw_bottom(void)
{
    /*
     * A bar across the whole width, in the large face, with the selected item
     * inverted rather than tinted.
     *
     * Brackets and a colour change were too subtle at a glance -- and with a
     * near-monochrome palette a tint is barely a difference at all. Inversion
     * reads instantly and does not depend on the palette.
     */
    static const char *names[BOT_COUNT] = { "MENU", "SCAN", "LOCK" };
    const uint16_t cell = LCD_WIDTH / BOT_COUNT;

    lcd_fill_rect(0, Y_BOTTOM, LCD_WIDTH, BOTTOM_H, BG);

    for (uint8_t k = 0; k < BOT_COUNT; k++) {
        const uint16_t x   = (uint16_t)(k * cell);
        const uint8_t  sel = (k == bot_sel);
        const uint16_t bg  = sel ? C_SEL_BG : BG;
        const uint16_t fg  = sel ? C_SEL_FG : C_TEXT;

        if (sel)
            lcd_fill_rect(x, Y_BOTTOM, cell, BOTTOM_H, C_SEL_BG);

        /* Centre each label in its cell: the large face is 13 px wide. */
        uint8_t len = 0;
        while (names[k][len]) len++;
        uint16_t tw = (uint16_t)(len * 13u);
        uint16_t tx = (uint16_t)(x + ((cell > tw) ? (cell - tw) / 2u : 0u));

        font_draw_string(FONT_LARGE, tx, (uint16_t)(Y_BOTTOM + 3),
                         names[k], fg, bg);
    }
}

/* ---- scanning -----------------------------------------------------------
 *
 * Scanning runs on its own frequency, not on the radio you are using.
 *
 * That is the whole design constraint. A scan that walks your selected VFO
 * leaves you somewhere else when it finishes, and losing the channel you were
 * sitting on is worse than not scanning. So the scanner keeps its own current
 * position, tunes the chip to it, and never writes vfo_hz[] or cur_ch. Landing
 * a result in a radio is a separate, deliberate step.
 *
 * The tone scan is honest about what it is: the CTCSS enable value our driver
 * writes to register 0x51 does not appear anywhere in the OEM firmware, so it
 * is fabricated and may simply not decode. It is receive side only and cannot
 * damage anything, which is why it is here at all rather than deferred like
 * transmit.
 */

enum { SCAN_MEM = 0, SCAN_VFO };

/* Dwell per step. Faster than about 60 ms and the squelch has no time to decide,
 * so the scan runs past signals it should have stopped on. */
static const uint16_t scan_speed_ms[5] = { 60, 100, 180, 320, 600 };
static const char *scan_speed_name[5] =
    { "very fast", "fast", "moderate", "slow", "very slow" };

static uint8_t  scan_mode;
static uint8_t  scan_speed = 2;
static uint8_t  scan_pause_s = 3;

static uint16_t scan_ch_from = 1, scan_ch_to = 16;
static uint32_t scan_hz_from = 462000000ul, scan_hz_to = 462725000ul;

static uint8_t  scan_active;
static uint16_t scan_cur_ch;
static uint32_t scan_cur_hz;
static uint16_t scan_timer;
static uint8_t  scan_found;          /* parked on a signal */
static uint32_t found_hz;
static uint8_t  found_tone;          /* 0 = none/unknown */

/* Tone search state, run only while parked on a signal. */
static uint8_t  tone_scan_active;
static uint8_t  tone_try;
static uint16_t tone_timer;

static void scan_tune(void)
{
    uint32_t hz = 0;

    if (scan_mode == SCAN_MEM) {
        channel_t ch;
        if (channel_load((uint16_t)(scan_cur_ch - 1), &ch) == 0)
            hz = ch.rx_freq_hz;
    } else {
        hz = scan_cur_hz;
    }

    if (!hz)
        return;

    bk4829_set_frequency(BK4829_CHIP0, hz);
    apply_settings();
}

static void scan_advance(void)
{
    if (scan_mode == SCAN_MEM) {
        uint16_t n = scan_cur_ch;
        for (uint16_t tries = 0; tries < CHANNEL_COUNT; tries++) {
            n = (uint16_t)((n >= scan_ch_to) ? scan_ch_from : n + 1u);
            channel_t ch;
            if (channel_load((uint16_t)(n - 1), &ch) == 0 && ch.rx_freq_hz)
                break;                  /* skip empty slots rather than dwell */
        }
        scan_cur_ch = n;
    } else {
        uint32_t hz = scan_cur_hz + step_hz_table[step_idx];
        if (hz > scan_hz_to || hz < scan_hz_from)
            hz = scan_hz_from;
        scan_cur_hz = hz;
    }
    scan_tune();
}

static void scan_start(void)
{
    scan_active = 1;
    scan_found  = 0;
    scan_timer  = 0;
    scan_cur_ch = scan_ch_from;
    scan_cur_hz = scan_hz_from;
    scan_tune();
}

static void scan_stop(void)
{
    scan_active      = 0;
    tone_scan_active = 0;
    /* Put the chip back on whatever the user was actually listening to. */
    tune_current();
}

static void tone_scan_poll(void)
{
    if (!tone_scan_active)
        return;

    if (++tone_timer < (300u / TICK_DISPLAY_MS))
        return;                        /* give the decoder time to lock */
    tone_timer = 0;

    if (bk4829_ctcss_detected(BK4829_CHIP0)) {
        found_tone       = tone_try;
        tone_scan_active = 0;
        bk4829_disable_ctcss(BK4829_CHIP0);
        return;
    }

    if (++tone_try >= CTCSS_TONE_COUNT) {
        tone_try         = 0;
        found_tone       = 0;          /* nothing decoded: carrier squelch */
        tone_scan_active = 0;
        bk4829_disable_ctcss(BK4829_CHIP0);
        return;
    }
    bk4829_set_ctcss_rx(BK4829_CHIP0, tone_try);
}

static void scan_poll(void)
{
    tone_scan_poll();

    if (!scan_active)
        return;

    if (scan_found) {
        /* Parked. Stay while the signal is there, then wait out the pause so a
         * station with gaps between overs is not abandoned mid conversation. */
        if (rxgate_is_open()) {
            scan_timer = 0;
            return;
        }
        if (++scan_timer < ((uint16_t)scan_pause_s * 1000u / TICK_DISPLAY_MS))
            return;
        scan_found = 0;
        scan_timer = 0;
        scan_advance();
        return;
    }

    if (rxgate_is_open()) {
        scan_found = 1;
        scan_timer = 0;
        found_hz   = (scan_mode == SCAN_VFO) ? scan_cur_hz : 0;
        if (scan_mode == SCAN_MEM) {
            channel_t ch;
            if (channel_load((uint16_t)(scan_cur_ch - 1), &ch) == 0)
                found_hz = ch.rx_freq_hz;
        }
        found_tone = 0;
        return;
    }

    if (++scan_timer >= (scan_speed_ms[scan_speed] / TICK_DISPLAY_MS)) {
        scan_timer = 0;
        scan_advance();
    }
}

/* ---- modal pickers ------------------------------------------------------
 *
 * Two small screens that take over the arrows while they are open.
 *
 * Left and Right normally move between MENU, SCAN and LOCK, and they keep doing
 * that everywhere else. Inside a picker they choose a column instead, because
 * a picker is a question with a shape of its own and answering it should not
 * require a different set of keys than the one under your thumb.
 */
enum { MODAL_NONE = 0, MODAL_RANGE, MODAL_RADIO };

static uint8_t modal;
static uint8_t modal_col;            /* 0 = from, 1 = to */
static uint8_t modal_radio;          /* 0..2 for A/B/C */

static void draw_modal_range(void)
{
    char buf[32], num[16];
    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);

    font_draw_string(FONT_LARGE, X_M, 6,
                     (scan_mode == SCAN_MEM) ? "Channel range" : "Freq range",
                     C_TEXT, BG);

    for (uint8_t c = 0; c < 2; c++) {
        const uint8_t  sel = (c == modal_col);
        const uint16_t y   = (uint16_t)(70 + c * 60);
        const uint16_t bg  = sel ? C_SEL_BG : BG;
        const uint16_t fg  = sel ? C_SEL_FG : C_TEXT;

        if (sel)
            lcd_fill_rect(0, (uint16_t)(y - 4), LCD_WIDTH, 40, C_SEL_BG);

        uint8_t i = str_put(buf, 0, c ? "To   " : "From ");
        if (scan_mode == SCAN_MEM) {
            u32_str(c ? scan_ch_to : scan_ch_from, num);
            i = str_put(buf, i, num);
        } else {
            freq_str(c ? scan_hz_to : scan_hz_from, num);
            i = str_put(buf, i, num);
        }
        pad_to(buf, i, 17);
        font_draw_string(FONT_LARGE, X_M, y, buf, fg, bg);
    }

    font_draw_string(FONT_MEDIUM, X_M, 250,
                     "L/R column  knob value", C_DIM, BG);
    font_draw_string(FONT_MEDIUM, X_M, 270,
                     "OK set      Back cancel", C_DIM, BG);
}

static void draw_modal_radio(void)
{
    char buf[24];
    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
    font_draw_string(FONT_LARGE, X_M, 6, "Store in radio", C_TEXT, BG);

    for (uint8_t n = 0; n < 3; n++) {
        const uint8_t  sel = (n == modal_radio);
        const uint16_t y   = (uint16_t)(60 + n * 50);
        if (sel)
            lcd_fill_rect(0, (uint16_t)(y - 4), LCD_WIDTH, 34, C_SEL_BG);

        uint8_t i = 0;
        buf[i++] = 'V'; buf[i++] = 'F'; buf[i++] = 'O'; buf[i++] = ' ';
        buf[i++] = (char)('A' + n);
        pad_to(buf, i, 17);
        font_draw_string(FONT_LARGE, X_M, y, buf,
                         sel ? C_SEL_FG : C_TEXT, sel ? C_SEL_BG : BG);
    }

    font_draw_string(FONT_MEDIUM, X_M, 260,
                     "OK store    Back cancel", C_DIM, BG);
}

/* Apply the scan result to the chosen radio: frequency, and the tone if the
 * tone scan found one. */
static void modal_radio_commit(void)
{
    if (found_hz) {
        vfo_hz[modal_radio] = found_hz;
        if (found_tone) {
            /* The tone list here starts with "off" at index 0, so the CTCSS
             * table index is offset by one. */
            for (uint8_t k = 1; k < TONE_COUNT; k++) {
                if (tone_tenths[k] == ctcss_tone_table[found_tone]) {
                    tone_idx = k;
                    break;
                }
            }
        }
        vfo_idx = modal_radio;
        op_mode = MODE_VFO;
    }
    modal = MODAL_NONE;
    scan_stop();
}

/* ---- lists ---- */

enum { SC_STARTSTOP = 0, SC_TONE, SC_SELECT, SC_TYPE, SC_RANGE,
       SC_SPEED, SC_PAUSE, SC_COUNT };

static uint8_t list_count(void)
{
    if (bot_sel == BOT_MENU) return M_COUNT;
    if (bot_sel == BOT_SCAN) return SC_COUNT;
    return 1u;
}

static void list_label(uint8_t k, char *buf)
{
    static const char *mnames[M_COUNT] =
        { "Squelch", "Tone", "Bandw", "Step", "Light" };
    char num[16];
    uint8_t i = 0;

    if (bot_sel == BOT_LOCK) {
        pad_to(buf, str_put(buf, 0, keylock ? "Hold Back 3s" : "Lock keys"), 17);
        return;
    }

    if (bot_sel == BOT_SCAN) {
        switch (k) {
        case SC_STARTSTOP:
            i = str_put(buf, 0, scan_active ? "Stop" : "Start");
            if (scan_found) i = str_put(buf, i, "  FOUND");
            break;
        case SC_TONE:
            i = str_put(buf, 0, "Tone scan ");
            if (tone_scan_active)   i = str_put(buf, i, "...");
            else if (found_tone) {
                u32_str(ctcss_tone_table[found_tone] / 10u, num);
                i = str_put(buf, i, num);
                buf[i++] = '.';
                u32_str(ctcss_tone_table[found_tone] % 10u, num);
                i = str_put(buf, i, num);
            }
            break;
        case SC_SELECT: i = str_put(buf, 0, "Select ->"); break;
        case SC_TYPE:
            i = str_put(buf, 0, "Type ");
            i = str_put(buf, i, (scan_mode == SCAN_MEM) ? "chan" : "VFO");
            break;
        case SC_RANGE:  i = str_put(buf, 0, "Range ->"); break;
        case SC_SPEED:
            i = str_put(buf, 0, "Spd ");
            i = str_put(buf, i, scan_speed_name[scan_speed]);
            break;
        case SC_PAUSE:
            i = str_put(buf, 0, "Pause ");
            u32_str(scan_pause_s, num);
            i = str_put(buf, i, num);
            i = str_put(buf, i, "s");
            break;
        default: break;
        }
        pad_to(buf, i, 17);
        return;
    }

    i = str_put(buf, 0, mnames[k]);
    while (i < 8) buf[i++] = ' ';

    switch (k) {
    case M_SQUELCH: u32_str(cfg.squelch, num); i = str_put(buf, i, num); break;
    case M_TONE:
        if (tone_tenths[tone_idx] == 0) {
            i = str_put(buf, i, "off");
        } else {
            u32_str(tone_tenths[tone_idx] / 10u, num); i = str_put(buf, i, num);
            buf[i++] = '.';
            u32_str(tone_tenths[tone_idx] % 10u, num); i = str_put(buf, i, num);
        }
        break;
    case M_BANDWIDTH: i = str_put(buf, i, cfg.wide ? "wide" : "narrow"); break;
    case M_STEP:
        u32_str(step_hz_table[step_idx] / 1000u, num); i = str_put(buf, i, num);
        i = str_put(buf, i, "k");
        break;
    case M_BACKLIGHT:
        if (backlight_secs[cfg.backlight_idx] == 0) {
            i = str_put(buf, i, "on");
        } else {
            u32_str(backlight_secs[cfg.backlight_idx], num);
            i = str_put(buf, i, num); i = str_put(buf, i, "s");
        }
        break;
    default: break;
    }
    pad_to(buf, i, 17);
}

static void draw_list(void)
{
    char buf[32];
    const uint8_t n = list_count();
    const uint16_t line = 26;          /* large face is 24 px tall */

    lcd_fill_rect(0, Y_LIST, LCD_WIDTH, (uint16_t)(Y_BOTTOM - Y_LIST), BG);

    for (uint8_t k = 0; k < n; k++) {
        list_label(k, buf);
        uint16_t y = (uint16_t)(Y_BOTTOM - line - (n - k) * line);
        if (y < Y_LIST) continue;      /* longer lists clip rather than wrap */

        const uint8_t sel = (k == item_sel);
        if (sel)
            lcd_fill_rect(0, (uint16_t)(y - 1), LCD_WIDTH, line, C_SEL_BG);

        /* Large face: the list is the thing being read, so it gets the bigger
         * type even though it fits fewer characters. */
        font_draw_string(FONT_LARGE, X_M, y, buf,
                         sel ? C_SEL_FG : C_TEXT, sel ? C_SEL_BG : BG);
    }
}

static void repaint(void)
{
    if (modal == MODAL_RANGE) { draw_modal_range(); return; }
    if (modal == MODAL_RADIO) { draw_modal_radio(); return; }

    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
    drawn_batt = 0xFF;

    draw_topbar();
    for (uint8_t k = 0; k < 3; k++) draw_radio_row(k);
    draw_bottom();
    if (expanded) draw_list();
    tune_current();
}

/* ---- actions and input ---- */

static void item_activate(void)
{
    if (bot_sel == BOT_LOCK) {
        if (!keylock) keylock = 1;     /* unlock is hold-Back, not this */
        repaint();
        return;
    }

    if (bot_sel == BOT_SCAN) {
        switch (item_sel) {
        case SC_STARTSTOP:
            if (scan_active) scan_stop(); else scan_start();
            break;

        case SC_TONE:
            /* Only meaningful parked on a signal: there is nothing to identify
             * otherwise, and cycling tones on noise would just waste time. */
            if (scan_found && !tone_scan_active) {
                tone_scan_active = 1;
                tone_try         = 1;
                tone_timer       = 0;
                found_tone       = 0;
                bk4829_set_ctcss_rx(BK4829_CHIP0, tone_try);
            }
            break;

        case SC_SELECT:
            if (found_hz) {
                modal       = MODAL_RADIO;
                modal_radio = 0;
                repaint();
                return;
            }
            break;

        case SC_TYPE:
            scan_mode = (uint8_t)(!scan_mode);
            break;

        case SC_RANGE:
            modal     = MODAL_RANGE;
            modal_col = 0;
            repaint();
            return;

        case SC_SPEED:
            scan_speed = (uint8_t)((scan_speed + 1u) % 5u);
            break;

        case SC_PAUSE:
            scan_pause_s = (uint8_t)((scan_pause_s % 10u) + 1u);
            break;

        default: break;
        }
        draw_topbar();
        draw_list();
        return;
    }

    switch (item_sel) {
    case M_SQUELCH:   cfg.squelch = (uint8_t)((cfg.squelch % 9u) + 1u); break;
    case M_TONE:      tone_idx = (uint8_t)((tone_idx + 1u) % TONE_COUNT); break;
    case M_BANDWIDTH: cfg.wide = (uint8_t)(!cfg.wide); break;
    case M_STEP:      step_idx = (uint8_t)((step_idx + 1u) % STEP_COUNT); break;
    case M_BACKLIGHT:
        cfg.backlight_idx =
            (uint8_t)((cfg.backlight_idx + 1u) % BACKLIGHT_CHOICES);
        break;
    default: break;
    }
    apply_settings();
    draw_topbar();
    draw_list();
}

/* Knob inside a modal edits the highlighted column. */
static void modal_knob(int8_t d)
{
    if (modal == MODAL_RADIO) {
        modal_radio = (uint8_t)((modal_radio + 3u + d) % 3u);
        draw_modal_radio();
        return;
    }

    if (scan_mode == SCAN_MEM) {
        uint16_t *t = modal_col ? &scan_ch_to : &scan_ch_from;
        if (d > 0 && *t < CHANNEL_COUNT) (*t)++;
        if (d < 0 && *t > 1)             (*t)--;
    } else {
        uint32_t *t = modal_col ? &scan_hz_to : &scan_hz_from;
        uint32_t stp = step_hz_table[step_idx];
        if (d > 0 && *t + stp <= VFO_MAX_HZ) *t += stp;
        if (d < 0 && *t >= VFO_MIN_HZ + stp) *t -= stp;
    }
    draw_modal_range();
}

void rung7_init(void)
{
    bot_sel = 0; expanded = 0; item_sel = 0; modal = MODAL_NONE;

    splash_show_with_delay(1000);

    channel_init();
    vfo_load_all();
    backlight_init((uint32_t)backlight_secs[cfg.backlight_idx] * 1000u);
    rxgate_init();

    repaint();
    dbg_puts("[RUNG7] ready\n");
}

void rung7_display(void)
{
    static uint16_t back_held;

    event_t ev;
    while (event_poll(&ev)) {
        switch (ev.type) {
        case EVT_KEY_RELEASE:
            if (ev.param == KEY_B_SCAN) back_held = 0;
            break;

        case EVT_KEY_PRESS:
        case EVT_KEY_LONG_PRESS:
        case EVT_SIDEKEY_PRESS:
            backlight_poke();
            last_key = (uint8_t)ev.param;

            if (ev.param == KEY_B_SCAN && keylock) { back_held = 1; break; }
            if (keylock) break;

            /* A modal owns the arrows while it is open. */
            if (modal != MODAL_NONE) {
                switch (ev.param) {
                case KEY_C4R2: case KEY_C4R3:
                    if (modal == MODAL_RANGE) {
                        modal_col = (uint8_t)(ev.param == KEY_C4R3);
                        draw_modal_range();
                    }
                    break;
                case KEY_C4R0: modal_knob(-1); break;
                case KEY_C4R1: modal_knob(+1); break;
                case KEY_C_MENU:
                    if (modal == MODAL_RADIO) modal_radio_commit();
                    else                      modal = MODAL_NONE;
                    repaint();
                    break;
                case KEY_B_SCAN:
                    modal = MODAL_NONE;
                    repaint();
                    break;
                default: break;
                }
                break;
            }

            switch (ev.param) {
            case KEY_D_BAND:
                if (op_mode == MODE_MEM) {
                    if (tuned_hz) vfo_hz[vfo_idx] = tuned_hz;
                    op_mode = MODE_VFO;
                } else {
                    uint16_t n = nearest_channel(vfo_hz[vfo_idx]);
                    if (n) { cur_ch = n; op_mode = MODE_MEM; }
                }
                repaint();
                break;

            case KEY_A_VFO:
                vfo_idx = (uint8_t)((vfo_idx + 1u) % 3u);
                repaint();
                break;

            /* Left and Right always move between MENU, SCAN and LOCK, open list
             * or not. Having to close a list to reach the next section made the
             * bar feel like three separate menus rather than one bar. */
            case KEY_C4R2:
            case KEY_C4R3: {
                int8_t d = (ev.param == KEY_C4R2) ? -1 : +1;
                bot_sel  = (uint8_t)((bot_sel + BOT_COUNT + d) % BOT_COUNT);
                item_sel = 0;
                repaint();
                break;
            }

            case KEY_C4R0:
                if (expanded) {
                    if (item_sel == 0) { expanded = 0; repaint(); }
                    else               { item_sel--; draw_list(); }
                }
                break;

            case KEY_C4R1:
                if (!expanded)                         { expanded = 1; item_sel = 0; draw_list(); }
                else if (item_sel + 1u < list_count()) { item_sel++;  draw_list(); }
                break;

            case KEY_C_MENU:
                if (expanded) item_activate();
                break;

            case KEY_B_SCAN:
                if (expanded) { expanded = 0; repaint(); }
                break;

            default: break;
            }
            break;

        case EVT_ENCODER_CW:
        case EVT_ENCODER_CCW: {
            backlight_poke();
            if (keylock) break;
            int8_t d = (ev.type == EVT_ENCODER_CW) ? +1 : -1;

            if (modal != MODAL_NONE) {
                modal_knob(d);
            } else {
                tune_step(d);
                draw_topbar();
                draw_radio_row(vfo_idx);
            }
            break;
        }

        default:
            backlight_poke();
            break;
        }
    }

    if (back_held && ++back_held >= (3000u / TICK_DISPLAY_MS)) {
        keylock = 0; back_held = 0;
        repaint();
    }

    if (modal != MODAL_NONE)
        return;                        /* a modal owns the screen entirely */

    scan_poll();

    /* The scan list shows live state, so it is refreshed while running. */
    if (expanded && bot_sel == BOT_SCAN && (scan_active || tone_scan_active)) {
        static uint8_t t;
        if (++t >= 6) { t = 0; draw_list(); }
    }

    if (!expanded)
        draw_signal_in_row((uint16_t)(Y_ROW(vfo_idx) + 46), rxgate_rssi());

    draw_battery();
    backlight_tick(TICK_DISPLAY_MS);
}
