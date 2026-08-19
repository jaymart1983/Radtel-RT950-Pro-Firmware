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

#define BG        0x0000
#define C_TITLE   0xFFE0
#define C_NAME    0xFFFF
#define C_FREQ    0x07FF
#define C_OPEN    0x07E0
#define C_SHUT    0xF800
#define C_INFO    0x07FF
#define C_SEL     0xFFE0
#define C_DIM     0x8410

#define X_M       4
#define Y_TOP      4        /* which radio is selected: always visible */
#define Y_RADIO(n) (34 + (n) * 30)
#define Y_SIG      132
#define Y_BAR      154
#define Y_STATE    178
#define Y_BATT     202
#define Y_LIST     120      /* expanded list grows UP from the bottom bar */
#define Y_BOTTOM   290
#define BAR_W      150
#define BAR_H      14

#define MENU_IDLE_MS  10000u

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
static uint8_t  drawn_sql = 0xFF;
static uint8_t  drawn_batt = 0xFF;
static uint16_t drawn_bar = 0xFFFF;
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

/* ---- drawing ---- */

/*
 * One place that moves the radio, whichever mode it is in.
 *
 * In memory it walks channels; in VFO it moves the frequency by the selected
 * step. Both were previously handled at each call site, which is how VFO ended
 * up changing a channel number nothing was displaying.
 */
static void tune_step(int8_t dir)
{
    if (op_mode == MODE_MEM) {
        if (dir > 0 && cur_ch < CHANNEL_COUNT) cur_ch++;
        if (dir < 0 && cur_ch > 1)             cur_ch--;
        return;
    }

    uint32_t step = step_hz_table[step_idx];
    uint32_t hz   = vfo_hz[vfo_idx];

    if (hz == 0)
        hz = VFO_MIN_HZ;                /* nothing stored: start somewhere real */

    if (dir > 0) {
        hz = (hz + step > VFO_MAX_HZ) ? VFO_MAX_HZ : hz + step;
    } else {
        hz = (hz < VFO_MIN_HZ + step) ? VFO_MIN_HZ : hz - step;
    }

    vfo_hz[vfo_idx] = hz;
    tune_current();                     /* redraw and retune immediately */
}

/* ---- drawing ---- */

/* Top line: which radio the knob is driving, plus mode and any active state.
 * Drawn first and never covered, so the selected radio is always visible. */
static void draw_top(void)
{
    char buf[40];
    uint8_t i = str_put(buf, 0, (op_mode == MODE_VFO) ? "VFO " : "MEM ");
    buf[i++] = (char)('A' + vfo_idx);
    if (keylock)  i = str_put(buf, i, "  LOCK");
    if (scanning) i = str_put(buf, i, "  SCAN");
    pad_to(buf, i, 16);
    font_draw_string(FONT_LARGE, X_M, Y_TOP, buf, C_TITLE, BG);
}

/* One line per radio. The selected one is bright, the others dim, so all three
 * are readable at a glance without hunting for a marker. */
static void draw_radio_row(uint8_t n)
{
    char buf[40], num[16];
    uint8_t i;
    uint16_t col = (n == vfo_idx) ? C_NAME : C_DIM;

    buf[0] = (char)('A' + n);
    buf[1] = ' ';
    i = 2;

    if (op_mode == MODE_MEM && n == vfo_idx) {
        channel_t ch;
        if (channel_load((uint16_t)(cur_ch - 1), &ch) == 0) {
            u32_str(cur_ch, num);
            i = str_put(buf, i, num);
            buf[i++] = ' ';
            for (uint8_t k = 0; k < 7 && ch.name[k]; k++) buf[i++] = ch.name[k];
            buf[i++] = ' ';
            freq_str(ch.rx_freq_hz, num);
            i = str_put(buf, i, num);
        } else {
            i = str_put(buf, i, "EMPTY");
        }
    } else if (vfo_hz[n]) {
        freq_str(vfo_hz[n], num);
        i = str_put(buf, i, num);
    } else {
        i = str_put(buf, i, "----");
    }

    pad_to(buf, i, 22);
    font_draw_string(FONT_MEDIUM, X_M, Y_RADIO(n), buf, col, BG);
}

static void draw_bottom(void)
{
    static const char *names[BOT_COUNT] = { "MENU", "SCAN", "LOCK" };
    char buf[40];
    uint8_t i = 0;

    for (uint8_t k = 0; k < BOT_COUNT; k++) {
        if (k == bot_sel) buf[i++] = '[';
        i = str_put(buf, i, names[k]);
        if (k == bot_sel) buf[i++] = ']';
        buf[i++] = ' ';
    }
    pad_to(buf, i, 22);
    font_draw_string(FONT_MEDIUM, X_M, Y_BOTTOM, buf, C_SEL, BG);
}

/* How many items the highlighted bottom entry expands to. SCAN and LOCK are
 * single actions rather than lists, so they expand to one line each: the bar
 * behaves the same way everywhere rather than special casing two of three. */
static uint8_t list_count(void)
{
    return (bot_sel == BOT_MENU) ? M_COUNT : 1u;
}

static void list_label(uint8_t k, char *buf)
{
    static const char *mnames[M_COUNT] =
        { "Squelch", "Tone", "Bandwidth", "Step", "Light" };
    char num[16];
    uint8_t i;

    if (bot_sel == BOT_SCAN) {
        pad_to(buf, str_put(buf, 0, scanning ? "Stop scan" : "Start scan"), 22);
        return;
    }
    if (bot_sel == BOT_LOCK) {
        pad_to(buf, str_put(buf, 0, keylock ? "Unlock keys" : "Lock keys"), 22);
        return;
    }

    i = str_put(buf, 0, mnames[k]);
    while (i < 12) buf[i++] = ' ';

    switch (k) {
    case M_SQUELCH:
        u32_str(cfg.squelch, num); i = str_put(buf, i, num); break;
    case M_TONE:
        if (tone_tenths[tone_idx] == 0) {
            i = str_put(buf, i, "off");
        } else {
            u32_str(tone_tenths[tone_idx] / 10u, num); i = str_put(buf, i, num);
            buf[i++] = '.';
            u32_str(tone_tenths[tone_idx] % 10u, num); i = str_put(buf, i, num);
        }
        break;
    case M_BANDWIDTH:
        i = str_put(buf, i, cfg.wide ? "wide" : "narrow"); break;
    case M_STEP:
        u32_str(step_hz_table[step_idx] / 1000u, num); i = str_put(buf, i, num);
        if (step_hz_table[step_idx] % 1000u) {
            buf[i++] = '.';
            u32_str((step_hz_table[step_idx] % 1000u) / 100u, num);
            i = str_put(buf, i, num);
        }
        i = str_put(buf, i, "k");
        break;
    case M_BACKLIGHT:
        if (backlight_secs[cfg.backlight_idx] == 0) {
            i = str_put(buf, i, "always");
        } else {
            u32_str(backlight_secs[cfg.backlight_idx], num);
            i = str_put(buf, i, num); i = str_put(buf, i, "s");
        }
        break;
    default: break;
    }
    pad_to(buf, i, 22);
}

/* The open list grows upward from the bar, so the bar never moves and the
 * radios above stay where they are. */
static void draw_list(void)
{
    char buf[40];
    uint8_t n = list_count();

    lcd_fill_rect(0, Y_LIST, LCD_WIDTH, (uint16_t)(Y_BOTTOM - Y_LIST), BG);

    for (uint8_t k = 0; k < n; k++) {
        list_label(k, buf);
        uint16_t y = (uint16_t)(Y_BOTTOM - 22 - (n - k) * 22);
        font_draw_string(FONT_MEDIUM, X_M, y, buf,
                         (k == item_sel) ? C_SEL : C_INFO, BG);
    }
}

static void draw_signal(uint16_t rssi)
{
    uint16_t lo = 76, hi = 226;
    uint16_t v = (rssi < lo) ? lo : ((rssi > hi) ? hi : rssi);
    uint16_t fill = (uint16_t)(((uint32_t)(v - lo) * BAR_W) / (hi - lo));

    if (fill == drawn_bar) return;
    drawn_bar = fill;

    if (fill)          lcd_fill_rect(X_M, Y_BAR, fill, BAR_H, C_FREQ);
    if (fill < BAR_W)  lcd_fill_rect(X_M + fill, Y_BAR,
                                     (uint16_t)(BAR_W - fill), BAR_H, 0x2104);

    char buf[32], num[12];
    uint8_t i = str_put(buf, 0, "S ");
    u32_str(rssi, num); i = str_put(buf, i, num);
    pad_to(buf, i, 12);
    font_draw_string(FONT_MEDIUM, X_M, Y_SIG, buf, C_INFO, BG);
}

static void draw_state(uint8_t sql)
{
    if (sql == drawn_sql) return;
    drawn_sql = sql;
    char buf[32];
    pad_to(buf, str_put(buf, 0, sql ? "RX  SQL OPEN" : "    SQL shut"), 20);
    font_draw_string(FONT_MEDIUM, X_M, Y_STATE, buf, sql ? C_OPEN : C_DIM, BG);
}

static void draw_battery(void)
{
    uint8_t raw = power_read_battery_raw();
    uint8_t pct = (raw <= 0x86) ? 0 : (raw >= 0xA4) ? 100
                : (uint8_t)(((uint32_t)(raw - 0x86) * 100u) / (0xA4 - 0x86));
    if (pct == drawn_batt) return;
    drawn_batt = pct;

    uint16_t mv = power_get_battery_mv();
    char buf[40], num[12];
    uint8_t i = str_put(buf, 0, "BATT ");
    u32_str(pct, num); i = str_put(buf, i, num); i = str_put(buf, i, "%  ");
    u32_str(mv / 1000u, num); i = str_put(buf, i, num); buf[i++] = '.';
    u32_str((mv % 1000u) / 100u, num); i = str_put(buf, i, num);
    i = str_put(buf, i, "V");
    pad_to(buf, i, 20);
    font_draw_string(FONT_MEDIUM, X_M, Y_BATT, buf, C_INFO, BG);
}

static void repaint(void)
{
    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
    drawn_sql = 0xFF; drawn_batt = 0xFF; drawn_bar = 0xFFFF;

    draw_top();
    for (uint8_t k = 0; k < 3; k++) draw_radio_row(k);
    draw_bottom();
    if (expanded) draw_list();
    tune_current();
}

/* ---- acting on the highlighted item ---- */

static void item_activate(void)
{
    if (bot_sel == BOT_SCAN) {
        scanning = (uint8_t)(!scanning);
        draw_top(); draw_list();
        return;
    }
    if (bot_sel == BOT_LOCK) {
        keylock = (uint8_t)(!keylock);
        draw_top(); draw_list();
        return;
    }

    switch (item_sel) {
    case M_SQUELCH:   cfg.squelch = (uint8_t)((cfg.squelch % 9u) + 1u); break;
    case M_TONE:      tone_idx = (uint8_t)((tone_idx + 1u) % TONE_COUNT); break;
    case M_BANDWIDTH: cfg.wide = (uint8_t)(!cfg.wide); break;
    case M_STEP:      step_idx = (uint8_t)((step_idx + 1u) % STEP_COUNT); break;
    case M_BACKLIGHT:
        cfg.backlight_idx = (uint8_t)((cfg.backlight_idx + 1u) % BACKLIGHT_CHOICES);
        break;
    default: break;
    }
    apply_settings();
    draw_list();
}

void rung7_init(void)
{
    bot_sel = 0; expanded = 0; item_sel = 0;

    /* Boot image, held long enough to be read.
     *
     * The hold is short. It once doubled as settle time for the power-on audio
     * transient, but that is fixed properly now -- nothing unmutes during boot
     * and the gate waits for a settled receiver -- so the splash no longer has
     * to pad the boot to hide anything. */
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
    event_t ev;
    while (event_poll(&ev)) {
        switch (ev.type) {
        case EVT_KEY_PRESS:
        case EVT_KEY_LONG_PRESS:
        case EVT_SIDEKEY_PRESS:
            backlight_poke();
            last_key = (uint8_t)ev.param;

            /* The lock releases from Back, always. A lock that cannot be
             * released is a brick, and the release must work while the lock is
             * active, which is easy to break by filtering keys first. */
            if (keylock && ev.param != KEY_B_SCAN)
                break;

            switch (ev.param) {
            case KEY_D_BAND:                       /* V/M */
                if (op_mode == MODE_MEM) {
                    if (tuned_hz) vfo_hz[vfo_idx] = tuned_hz;
                    op_mode = MODE_VFO;
                } else {
                    uint16_t n = nearest_channel(vfo_hz[vfo_idx]);
                    if (n) { cur_ch = n; op_mode = MODE_MEM; }
                }
                repaint();
                break;

            case KEY_A_VFO:                        /* ABC */
                vfo_idx = (uint8_t)((vfo_idx + 1u) % 3u);
                repaint();
                break;

            case KEY_C4R2:                         /* Left */
            case KEY_C4R3:                         /* Right */
                if (!expanded) {
                    int8_t d = (ev.param == KEY_C4R2) ? -1 : +1;
                    bot_sel = (uint8_t)((bot_sel + BOT_COUNT + d) % BOT_COUNT);
                    draw_bottom();
                }
                break;

            case KEY_C4R0:                         /* Up */
                if (expanded) {
                    if (item_sel == 0) {
                        expanded = 0;              /* off the top: close */
                        repaint();
                    } else {
                        item_sel--;
                        draw_list();
                    }
                }
                break;

            case KEY_C4R1:                         /* Down */
                if (!expanded) {
                    expanded = 1;
                    item_sel = 0;
                    draw_list();
                } else if (item_sel + 1u < list_count()) {
                    item_sel++;
                    draw_list();
                }
                break;

            case KEY_C_MENU:                       /* OK */
                if (expanded) item_activate();
                break;

            case KEY_B_SCAN:                       /* Back, and lock release */
                if (keylock) {
                    keylock = 0;
                    repaint();
                } else if (expanded) {
                    expanded = 0;
                    repaint();
                }
                break;

            default:
                break;
            }
            break;

        case EVT_ENCODER_CW:
        case EVT_ENCODER_CCW:
            /* The knob tunes, in both modes, and never navigates. */
            backlight_poke();
            if (!keylock) {
                tune_step((ev.type == EVT_ENCODER_CW) ? +1 : -1);
                draw_top();
                draw_radio_row(vfo_idx);
            }
            break;

        default:
            backlight_poke();
            break;
        }
    }

    draw_signal(rxgate_rssi());
    draw_state(rxgate_is_open());
    draw_battery();
    backlight_tick(TICK_DISPLAY_MS);
}
