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
#include "app/theme.h"
#include "app/rx_path.h"
#include "drivers/spi.h"
#include "drivers/flash_layout.h"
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
/* Every value below comes from app/theme.h. Nothing here is a second copy of
 * a size or a colour; the aliases exist so the drawing code reads as prose. */
#define BG         TH_BG
#define C_TEXT     TH_FG
#define C_DIM      TH_DIM
#define C_SEL_BG   TH_SEL_BG
#define C_SEL_FG   TH_SEL_FG
#define C_BAND     TH_BAND
#define C_BAR      TH_BAR
#define C_BAR_BG   TH_BAR_TRACK
#define C_HDR_BG   TH_HDR_BG
#define C_BATT_OK  TH_BATT_OK
#define C_BATT_MID TH_BATT_MID
#define C_BATT_LOW TH_BATT_LOW


/*
 * Three radios take most of the panel, an information bar above them and a
 * full width action bar below.
 *
 * The first row starts below the information bar rather than at a number typed
 * in here, so growing the bar pushes the rows down instead of drawing over
 * them, which is what happened the last time the battery got taller.
 */
#define X_M        THEME_GUTTER
#define Y_TOPBAR   2u
#define BOTTOM_H   30
#define Y_BOTTOM   (LCD_HEIGHT - BOTTOM_H)
#define BAR_W      150
#define BAR_H      14

/*
 * Layout is computed, not written down.
 *
 * Every size is now settable on the radio, so none of these can be constants:
 * the battery has to grow with the bar's font, the rows have to start below
 * whatever height that makes the bar, and the list has to start below whatever
 * is above it. The last time these were literals, raising one font size left
 * the battery overlapping the first row and the signal bar outside its panel.
 */
static uint16_t info_h(void)   { return (uint16_t)(TH_H(TH_EL_INFO) + 6u); }
static uint16_t batt_h(void)   { return info_h(); }
static uint16_t batt_w(void)   { return (uint16_t)(3u * TH_W(TH_EL_INFO) + 10u); }
static uint16_t batt_nub_w(void){ return 3u; }
static uint16_t batt_nub_h(void){ return (uint16_t)(batt_h() / 4u); }
static uint16_t batt_x(void)   { return (uint16_t)(LCD_WIDTH - batt_nub_w()
                                                   - batt_w() - 4u); }

/* Digits have no descender, so their ink sits high in the cell and a centred
 * cell still reads high. One pixel down corrects it at every size. */
static uint16_t batt_text_dy(void)
{
    return (uint16_t)(((batt_h() - TH_H(TH_EL_INFO)) / 2u) + 1u);
}

static uint16_t info_text_y(void)
{
    return (uint16_t)(Y_TOPBAR + (info_h() - TH_H(TH_EL_INFO)) / 2u);
}

/*
 * A radio row is a headline and two lines under it, then the signal bar.
 *
 *   CH  - 1  "GMRS 1"
 *   FREQ - 462.5750
 *   TONE - 0
 */
/*
 * Four lines now: name, frequency, zone, and the channel's own settings. The
 * signal moved to a vertical bar down the right of the selected row, which is
 * where the space came from.
 */
/*
 * The signal bar runs down the LEFT of the selected radio, so every row's text
 * starts clear of it and all three line up whether they are selected or not.
 *
 * It sits directly against the row's border with nothing between them: a gap
 * there made the bar look like it had come loose from the panel rather than
 * being part of its edge.
 */
#define BORDER_W    3u
#define VBAR_GAP    BORDER_W
#define VBAR_W      9u
#define ROW_X       (VBAR_GAP + VBAR_W + 7u)

/*
 * The border needs room, and the sizes are the user's to choose, so the row
 * makes room rather than assuming there is some.
 *
 * Four lines at the chosen sizes plus a 3 px border on both edges is more than
 * a third of the screen at several perfectly reasonable size combinations. The
 * result was line one drawn over the top border and line four drawn over the
 * bottom one -- the border was not wrong, it was being painted over by content
 * that had nowhere else to go.
 *
 * So the sub line steps down a size at a time until the whole row, borders
 * included, fits in the space a row actually has. It only ever gives up as
 * much as it has to, and if the sub line cannot get small enough the headline
 * follows it down.
 */
#define ROW_INSET (BORDER_W + 2u)

static uint16_t row_avail(void)
{
    return (uint16_t)((Y_BOTTOM - (Y_TOPBAR + info_h() + 6u)) / 3u);
}

static uint16_t row_needs(uint8_t main_sz, uint8_t sub_sz)
{
    return (uint16_t)(th_h(main_sz) + 1u + 3u * th_h(sub_sz)
                      + 2u * ROW_INSET);
}

static uint8_t row_main_sz(void)
{
    uint8_t m = th_size[TH_EL_MAIN];

    while (m > TH_SZ_MIN && row_needs(m, TH_SZ_MIN) > row_avail())
        m--;
    return m;
}

static uint8_t row_sub_sz(void)
{
    const uint8_t m = row_main_sz();
    uint8_t sz = th_size[TH_EL_SUB];

    while (sz > TH_SZ_MIN && row_needs(m, sz) > row_avail())
        sz--;
    return sz;
}

static uint16_t row_l2_dy(void) { return (uint16_t)(th_h(row_main_sz()) + 1u); }
static uint16_t row_l3_dy(void) { return (uint16_t)(row_l2_dy()
                                                    + th_h(row_sub_sz())); }
static uint16_t row_l4_dy(void) { return (uint16_t)(row_l3_dy()
                                                    + th_h(row_sub_sz())); }
static uint16_t row_content_h(void)
{
    return (uint16_t)(row_l4_dy() + th_h(row_sub_sz()));
}
/*
 * Tall enough for its content and no taller.
 *
 * It used to be a fixed number that happened to exceed what the lines needed,
 * which put a band of empty panel under every radio. It is also clamped to a
 * third of the space available, so raising a text size cannot push the last
 * row through the action bar.
 */
/* Half of whatever the row has spare, so the gap above line one matches the
 * gap below line four. It used to be all of it, above. */
static uint16_t row_pad(void);

static uint16_t row_h(void)
{
    const uint16_t want = (uint16_t)(row_content_h() + 2u * ROW_INSET);
    const uint16_t have = row_avail();
    return (want < have) ? want : have;
}

/*
 * Half the spare, and never less than the border plus a pixel: the content
 * must not be drawn on the outline, which is what it was doing.
 */
static uint16_t row_pad(void)
{
    const uint16_t h = row_h();
    const uint16_t c = row_content_h();
    const uint16_t p = (h > c) ? (uint16_t)((h - c) / 2u) : 0u;

    return (p < BORDER_W + 1u) ? (uint16_t)(BORDER_W + 1u) : p;
}

/*
 * The dash column.
 *
 * Every line is a label, a dash, and a value, and the dashes have to sit in
 * one column or the three lines read as three unrelated things. The widest
 * label decides where that column is -- in pixels, not characters, because the
 * headline is drawn at a different size from the two lines under it.
 */
/*
 * The dash column.
 *
 * Only two lines carry a dash now -- the channel number and FREQ -- because
 * CH and VFO moved into the information bar. Losing that prefix is what let
 * this move left, which is most of the width the fourth line needed.
 */
static uint16_t dash_x(void)
{
    uint16_t a = th_text_w(row_main_sz(), "990");
    uint16_t b = th_text_w(row_sub_sz(),  "FREQ");
    return (uint16_t)(ROW_X + ((a > b) ? a : b) + 6u);
}

static uint16_t value_x(void)
{
    /* One dash width at the largest size in use, so the values line up with
     * each other as well as the dashes do. */
    return (uint16_t)(dash_x() + th_w(row_main_sz()) + 6u);
}

static uint16_t y_row(uint8_t n)
{
    return (uint16_t)(Y_TOPBAR + info_h() + 6u + n * row_h());
}
#define Y_ROW(n)   y_row((uint8_t)(n))
#define ROW_H      row_h()


/*
 * Where the list starts depends on what is above it.
 *
 * The radio menu keeps the full radio row above it, because that row is what
 * you are editing. The other sections collapse it to one line, and the scan
 * section then spends the difference on its own state strip.
 */
static uint16_t list_top(void);
#define Y_LIST     list_top()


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

/*
 * Mode and channel are per radio, not per set.
 *
 * They were single globals, so whichever radio was selected showed memory and
 * the other two showed VFO -- and moving to B made B show A's channel. Three
 * radios that all have to agree about which channel they are on are not three
 * radios.
 */
static uint8_t  op_mode_v[3] = { MODE_MEM, MODE_MEM, MODE_MEM };
static uint16_t cur_ch_v[3]  = { 1, 1, 1 };

#define op_mode  op_mode_v[vfo_idx]
#define cur_ch   cur_ch_v[vfo_idx]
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
} settings_t;

static const uint16_t backlight_secs[] = { 5, 10, 30, 60, 0 };
#define BACKLIGHT_CHOICES (sizeof(backlight_secs)/sizeof(backlight_secs[0]))

static settings_t cfg = { .squelch = 5, .backlight_idx = 3 };  /* 60 s */

/* Bandwidth, per radio. It left settings_t for the same reason it left the
 * system menu: it belongs to the channel, not to the set. */
static uint8_t wide_v[3];

/*
 * Two levels, as asked for.
 *
 * The channel level holds things that belong to what you are listening to.
 * Arrowing down past it reaches the system level, whose items are stepped with
 * Left and Right rather than opened, so nothing is ever more than one press
 * from being visible.
 */
/*
 * Tone, bandwidth and step moved out to the per radio menu, where they belong:
 * they are properties of the radio you are listening to, not of the set, and
 * having them here meant three radios silently shared one value.
 */
enum { M_SQUELCH = 0, M_BACKLIGHT, M_CHANNELS, M_ZONES, M_TEXTSIZE, M_COUNT };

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
/* Per radio, for the same reason mode and channel are: these are properties
 * of what you are listening to. Sharing them meant changing the step on A
 * changed it on B and C without saying so. */
static uint8_t step_idx_v[3] = { 4, 4, 4 };     /* 12.5 kHz */
#define step_idx step_idx_v[vfo_idx]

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
/*
 * BOT_RADIO sits past BOT_COUNT deliberately. The three bottom items are what
 * the arrows cycle through and what the bar draws; the radio menu is reached
 * by OK from the main screen and is not one of them, so it must not be part of
 * the count that drives either.
 */
enum { BOT_MENU = 0, BOT_SCAN, BOT_LOCK, BOT_COUNT,
       BOT_RADIO = BOT_COUNT, BOT_TEXT, BOT_ZONES, BOT_CHANS };

/*
 * Per radio menu, opened with OK from the main screen.
 *
 * The channel, its name and its zone are rows here rather than a screen of
 * their own: they are what you came to change, and putting them behind another
 * press meant the menu you opened to edit a channel did not show the channel.
 *
 * Committing is the bottom bar, not a row. SAVE when there is no channel yet,
 * UPDATE when there is, plus COPY and DELETE which only mean anything once
 * there is something to copy or delete.
 */
enum { R_CHANNEL = 0, R_NAME, R_ZONE, R_TONE, R_BW, R_STEP, R_COUNT };

enum { RB_SAVE = 0, RB_COPY, RB_DELETE, RB_COUNT };

static uint8_t bot_sel;        /* which bottom item is highlighted */
static uint8_t tone_scan_active;

static uint8_t list_fullscreen(void)
{
    return (bot_sel == BOT_CHANS);
}

static uint8_t chan_row_sz(void)
{
    /* A notch under the menu text: two lines per row need the height back. */
    const uint8_t s = th_size[TH_EL_LIST];
    return (s > TH_SZ_MIN + 1u) ? (uint8_t)(s - 2u) : TH_SZ_MIN;
}

static uint16_t list_line_h(void)
{
    if (bot_sel == BOT_CHANS)
        return (uint16_t)(2u * th_h(chan_row_sz()) + 6u);
    return (uint16_t)(TH_H(TH_EL_LIST) + 2u);
}


/*
 * Radio menu working state.
 *
 * There is no Save or Cancel: a change applies the moment it is made, which is
 * what the radio does anyway when you turn the knob on the main screen. What
 * is kept instead is a mask of which items you have touched since the menu
 * opened, so the list can colour them and you can see what you changed.
 */
static uint8_t  radio_changed;     /* bit per R_ item touched this visit */
static uint8_t  radio_focus_bot;   /* the buttons have the highlight */
static uint8_t  radio_btn;
static uint8_t  radio_naming;      /* the name row is being typed into */
static uint8_t  radio_is_update;   /* a channel exists, so it can be updated */
static uint8_t  chans_show_all;    /* browse every slot, not just used ones */
static uint8_t  chans_return;      /* the radio menu should come back here */
static uint16_t chans_base = 1;    /* first slot shown when showing all */
static uint8_t  chans_row;         /* row to return to */
static uint8_t  del_arm;           /* DELETE has been pressed once */

/*
 * The working copy of a channel being edited.
 *
 * Shared by the radio menu, the zone editor and the channel screen, because
 * all three edit the same thing and a second copy of it would be a second
 * thing to keep in step.
 */
static uint16_t save_ch = 1;
static uint8_t  save_zone;
static char     save_name[CHANNEL_NAME_LEN + 1];
static uint8_t  save_cursor;
static uint8_t  save_len;

static uint8_t  mt_key = 0xFF;     /* multi-tap: key being cycled */
static uint8_t  mt_idx;
static uint16_t mt_timer;
static uint8_t  mt_lower;          /* # toggles case for what you type next */

static uint16_t next_free_ch(uint16_t from, int8_t dir);
static void     mt_press(uint8_t d);
static void     mt_put(char c);
static void     mt_delete(void);
static void     mt_settle(void);

/* Drawing the one selected radio in slot 0 while a list is open. Left where it
 * sits it would be half under the list, or entirely under it for radio C. */
static uint8_t row_compact;

/*
 * Keypad entry, typed left to right into a fixed width field.
 *
 * The old form accumulated a number and grew it as you typed, so 462.650 had
 * to be entered as "462" and the kHz could not be reached at all. This lays
 * out the digits the frequency actually has, shows the untyped ones as zeros,
 * and commits when the last one is filled.
 */
static uint8_t  entry_dig[6];
static uint8_t  entry_pos;
static uint8_t  entry_on;
static uint8_t  entry_bad;      /* ticks of red left to show a rejected entry */

/* Where the digits are going: the radio, or a scan range endpoint. */
enum { ENT_RADIO = 0, ENT_SC_START, ENT_SC_END };
static uint8_t  entry_target;
static uint16_t entry_timer;

static uint8_t entry_width(void);
static void    entry_text(char *out);
static uint8_t expanded;       /* is its list open */
static uint8_t item_sel;       /* position within the open list */
static uint8_t keylock;
static uint8_t scanning;

/* CTCSS off, then the common tones. Index 0 is off so "no tone" is reachable
 * without a special case. */
/*
 * The tone list is the chip's table with "off" in front of it.
 *
 * It used to be a hand copied subset: it stopped at 173.8, skipped 69.3, and
 * had drifted from the table the chip is actually programmed from. Two lists
 * of the same thing is one list too many, and the copy is the one that goes
 * stale.
 *
 * Index 0 is off; index n is ctcss_tone_table[n - 1]. Every other place that
 * converts between the two assumes exactly that offset.
 */
#define TONE_COUNT (CTCSS_TONE_COUNT + 1u)

static uint16_t tone_of(uint8_t idx)
{
    return idx ? ctcss_tone_table[idx - 1u] : 0u;
}
static uint8_t tone_idx_v[3];
#define tone_idx tone_idx_v[vfo_idx]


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

/*
 * Three decimals: 462.650 rather than 462.65000.
 *
 * Channel spacing here is 2.5 kHz at finest, so the fourth and fifth decimals
 * are always zero and only make the number harder to read at a glance.
 */
static void freq_str4(uint32_t hz, char *out)
{
    uint32_t mhz  = hz / 1000000ul;
    uint32_t frac = (hz % 1000000ul) / 100ul;       /* hundreds of Hz */
    char a[12], b[12];
    u32_str(mhz, a);
    u32_str(frac, b);

    uint8_t i = str_put(out, 0, a);
    out[i++] = '.';
    uint8_t bl = 0; while (b[bl]) bl++;
    for (uint8_t k = bl; k < 4; k++) out[i++] = '0';
    i = str_put(out, i, b);
    out[i] = '\0';
}


/*
 * The tuning step as it is actually named: 12.5k, not 12k.
 *
 * Dividing by 1000 in integers turned every half-step spacing into the whole
 * number below it, so 12.5 kHz and 12 kHz -- which is not a spacing this radio
 * has -- were indistinguishable on screen.
 */
static void step_str(uint32_t hz, char *out)
{
    char num[12];
    uint8_t i;
    uint16_t frac = (uint16_t)((hz % 1000ul) / 10u);   /* hundredths of a kHz */

    u32_str(hz / 1000ul, num);
    i = str_put(out, 0, num);

    if (frac) {
        out[i++] = '.';
        u32_str(frac, num);
        i = str_put(out, i, num);
        while (i > 1 && out[i - 1] == '0') i--;        /* 2.50 reads as 2.5 */
    }
    out[i++] = 'K';
    out[i] = 0;
}

/*
 * The channel sitting exactly on this frequency, or 0.
 *
 * Cached on the frequency asked for, because this walks all 990 records out of
 * SPI flash and it is called from the row drawing, which now runs on every
 * knob frame. Uncached it would put a flash scan in the path of every detent.
 */
static uint16_t exact_channel(uint32_t hz)
{
    static uint32_t cached_hz = 0xFFFFFFFFu;
    static uint8_t  cached_wide = 0xFF;
    static uint8_t  cached_tone = 0xFF;
    static uint16_t cached_ch;

    const uint8_t wide = wide_v[vfo_idx];
    const uint8_t tone = tone_idx;

    if (hz == cached_hz && wide == cached_wide && tone == cached_tone)
        return cached_ch;

    cached_hz   = hz;
    cached_wide = wide;
    cached_tone = tone;
    cached_ch   = 0;

    if (hz) {
        channel_t ch;
        for (uint16_t n = 1; n <= CHANNEL_COUNT; n++) {
            if (channel_load((uint16_t)(n - 1), &ch) != 0)
                continue;
            if (ch.rx_freq_hz != hz)
                continue;

            /*
             * Every setting, not just the frequency.
             *
             * Matching on frequency alone claimed you were on a stored channel
             * while the bandwidth or the tone differed from it, so the screen
             * said one thing and the radio did another. A match now means the
             * VFO really is that channel, which is what makes it safe to treat
             * as one for editing.
             *
             * The channel's tone index is 0xFF for none; ours is 0.
             */
            if (ch.bandwidth != wide)
                continue;
            {
                const uint8_t ch_tone = (ch.ctcss_rx_idx == 0xFFu)
                                        ? 0u : (uint8_t)(ch.ctcss_rx_idx + 1u);
                if (ch_tone != tone)
                    continue;
            }

            cached_ch = n;
            break;
        }
    }
    return cached_ch;
}

/*
 * Zone names.
 *
 * Confirmed by dumping this radio over the CPS link: 0x00C000 holds ten names
 * at a 16 byte pitch, 12 bytes of text, 0xFF padded, reading ZoneOne through
 * ZoneTen. That address had been changed to 0xA200 at one point on the
 * strength of Radtel's RT-900 source, which is a different radio; 0xA200 is
 * erased here.
 *
 * What is NOT known is which zone a channel belongs to. The map region at
 * 0x00D000 is entirely erased on this radio, and nothing else found so far
 * carries the assignment, so this returns an empty string rather than a
 * plausible guess. Putting ZoneOne on every channel would look like a working
 * feature and be wrong on every line.
 */
static void zone_name(uint8_t idx, char *out)
{
    uint8_t raw[FLASH_ZONE_NAME_SIZE];
    uint8_t i = 0;

    out[0] = 0;
    if (idx >= FLASH_ZONE_MAX)
        return;

    spi_flash_read(FLASH_ADDR_ZONE_NAMES + (uint32_t)idx * FLASH_ZONE_NAME_STRIDE,
                   raw, sizeof raw);

    while (i < sizeof raw && raw[i] && raw[i] != 0xFFu) {
        out[i] = (char)raw[i];
        i++;
    }
    out[i] = 0;
}

/*
 * Which zone a channel is in.
 *
 * The OEM's own answer to this is not decoded: the map region at 0x00D000 is
 * erased on the radio this was developed against, and nothing else found so
 * far carries the assignment. So we keep our own, immediately after the zone
 * names in the same sector, where it is obviously ours and cannot be mistaken
 * for the vendor's.
 *
 * One byte per channel: 0 means no zone, n means zone n - 1. 990 bytes from
 * 0x00C0A0 runs to 0x00C47E, well inside the 4 KB sector the names already
 * live in, and clear of the ten 16 byte name slots at the start of it.
 *
 * When the vendor's format is decoded this should move to it. Until then this
 * is a feature that works and is honest about being ours, rather than a guess
 * written into a byte of the channel record whose meaning nobody knows.
 */
#define ZONE_MAP_ADDR   (FLASH_ADDR_ZONE_NAMES + 0xA0u)
#define ZONE_SECTOR     (FLASH_ADDR_ZONE_NAMES & ~0xFFFu)
#define ZONE_SECTOR_LEN 4096u

/*
 * The map, cached.
 *
 * Listing the channels in a zone means asking about all 990 of them, and a
 * single byte read per channel is 990 SPI transactions with their overhead --
 * slow enough to be felt on a screen that redraws. One read of the whole run,
 * invalidated whenever it is written.
 */
static uint8_t  zone_map[CHANNEL_COUNT];
static uint8_t  zone_map_valid;

static void zone_map_load(void)
{
    if (zone_map_valid)
        return;

    for (uint16_t off = 0; off < CHANNEL_COUNT; off += 256u) {
        uint16_t n = (uint16_t)(CHANNEL_COUNT - off);
        if (n > 256u) n = 256u;
        spi_flash_read(ZONE_MAP_ADDR + off, &zone_map[off], n);
    }

    for (uint16_t i = 0; i < CHANNEL_COUNT; i++)
        if (zone_map[i] == 0xFFu) zone_map[i] = 0u;   /* erased = unassigned */

    zone_map_valid = 1;
}

static uint8_t zone_of(uint16_t ch_num)
{
    if (ch_num < 1u || ch_num > CHANNEL_COUNT)
        return 0;

    zone_map_load();
    return zone_map[ch_num - 1u];
}

static void zone_name_for(uint16_t ch_num, char *out)
{
    const uint8_t z = zone_of(ch_num);

    out[0] = 0;
    if (z)
        zone_name((uint8_t)(z - 1u), out);
}

/*
 * Rewriting anything in the zone sector means rewriting all of it.
 *
 * Flash erases by sector, and the names and the map share one. Writing a byte
 * without the read-modify-write would either AND into what is already there --
 * which is how the boot splash silently kept its old image -- or erase the
 * names to change a map entry.
 */
static uint8_t zone_sector[ZONE_SECTOR_LEN];

static void zone_sector_rmw(uint32_t addr, const uint8_t *data, uint16_t len)
{
    if (addr < ZONE_SECTOR || addr + len > ZONE_SECTOR + ZONE_SECTOR_LEN)
        return;

    for (uint16_t off = 0; off < ZONE_SECTOR_LEN; off += 256u)
        spi_flash_read(ZONE_SECTOR + off, &zone_sector[off], 256u);

    for (uint16_t i = 0; i < len; i++)
        zone_sector[addr - ZONE_SECTOR + i] = data[i];

    spi_flash_erase_4k(ZONE_SECTOR);
    for (uint16_t off = 0; off < ZONE_SECTOR_LEN; off += 256u)
        spi_flash_write_page(ZONE_SECTOR + off, &zone_sector[off], 256u);
}

static void zone_set(uint16_t ch_num, uint8_t z)
{
    if (ch_num < 1u || ch_num > CHANNEL_COUNT)
        return;
    zone_sector_rmw(ZONE_MAP_ADDR + (ch_num - 1u), &z, 1);
    zone_map_valid = 0;
}

/*
 * Remove a zone: clear its name and unassign every channel that was in it.
 *
 * The channels themselves are untouched. A channel does not need a zone and a
 * zone does not need channels, so deleting one is only ever about the grouping
 * and never about the contents.
 */
static void zone_delete(uint8_t idx)
{
    uint8_t blank[FLASH_ZONE_NAME_STRIDE];

    if (idx >= FLASH_ZONE_MAX)
        return;

    zone_map_load();

    for (uint8_t k = 0; k < FLASH_ZONE_NAME_STRIDE; k++) blank[k] = 0xFFu;

    /* One read-modify-write for the whole change: the names and the map share
     * a sector, and erasing it once per channel would be 990 erase cycles. */
    for (uint16_t off = 0; off < ZONE_SECTOR_LEN; off += 256u)
        spi_flash_read(ZONE_SECTOR + off, &zone_sector[off], 256u);

    for (uint8_t k = 0; k < FLASH_ZONE_NAME_STRIDE; k++)
        zone_sector[(FLASH_ADDR_ZONE_NAMES - ZONE_SECTOR)
                    + (uint32_t)idx * FLASH_ZONE_NAME_STRIDE + k] = blank[k];

    for (uint16_t c = 0; c < CHANNEL_COUNT; c++)
        if (zone_map[c] == (uint8_t)(idx + 1u))
            zone_sector[(ZONE_MAP_ADDR - ZONE_SECTOR) + c] = 0u;

    spi_flash_erase_4k(ZONE_SECTOR);
    for (uint16_t off = 0; off < ZONE_SECTOR_LEN; off += 256u)
        spi_flash_write_page(ZONE_SECTOR + off, &zone_sector[off], 256u);

    zone_map_valid = 0;
}

static void zone_name_set(uint8_t idx, const char *name)
{
    uint8_t raw[FLASH_ZONE_NAME_STRIDE];
    uint8_t i = 0;

    if (idx >= FLASH_ZONE_MAX)
        return;

    while (i < FLASH_ZONE_NAME_SIZE && name[i]) { raw[i] = (uint8_t)name[i]; i++; }
    while (i < FLASH_ZONE_NAME_STRIDE) raw[i++] = 0xFFu;

    zone_sector_rmw(FLASH_ADDR_ZONE_NAMES
                    + (uint32_t)idx * FLASH_ZONE_NAME_STRIDE,
                    raw, sizeof raw);
    /* Channels store the zone INDEX, not its name, so renaming one updates
     * everything that refers to it with nothing else to do. */
}

/* ---- applying settings to the hardware ---- */

/*
 * Program the selected tone, but only when it changes.
 *
 * Never on a plain tune. At boot no tone is set and nothing is written at all,
 * so the register that made the radio deaf is not touched unless you ask for a
 * tone, and turning the tone off writes the disable once and then stops.
 *
 * That restraint is deliberate. The values are now evidence-based rather than
 * guessed, but the last two attempts at this each cost a working receiver, and
 * a write that only happens on a deliberate change is one you can undo by
 * making the opposite change.
 */
static void apply_tone(void)
{
    static uint8_t applied;

    if (tone_scan_active)
        return;                        /* the scan owns the decoder */
    if (tone_idx == applied)
        return;

    if (tone_idx) bk4829_set_ctcss_rx(BK4829_CHIP0, (uint8_t)(tone_idx - 1u));
    else          bk4829_disable_ctcss(BK4829_CHIP0);

    applied = tone_idx;
}

/*
 * HISTORY, kept because it was got wrong twice.
 *
 * There was an apply_tone() here that programmed register 0x51 from the menu's
 * tone setting on every tune. It made the radio deaf, and the reason is worth
 * writing down because it was diagnosed twice from the wrong end.
 *
 *   - 0x51 = 0x904A is the value that enables the decoder. It is ABSENT from
 *     both V0.27 and V0.29, so it is fabricated. Verified with
 *     tools/verify_registers.py.
 *
 *   - 0x51 = 0x0300 is what bk4829_disable_ctcss writes. It is present in the
 *     OEM -- but src/app/cps.c writes exactly that value, commented "mute RF
 *     while programming". It is a mute, not a disable.
 *
 * So the disable path silenced the receiver on every tune, and the enable path
 * is a value that does not exist in the firmware it supposedly came from.
 * Neither is usable, and putting either on the tuning path is what turned a
 * working radio into one that hears nothing.
 *
 * The tone is therefore stored and displayed and not programmed, which is
 * where it was before, and tone squelch stays unimplemented until the real
 * enable and disable values are found in the OEM rather than assumed.
 *
 * The lesson, again: this project's rule is to verify a register value before
 * writing it, and to bisect rather than reason about which change broke a
 * behaviour. Rung 5 answered in one flash what two rounds of hypothesis did
 * not.
 */

static void apply_settings(void)
{
    /* Squelch 1-9 spread across the measured usable span. The noise floor sits
     * at 76-82 and a real signal at 196-226, so a level of 1 must still clear
     * the interference seen at 157-168 or the radio will not sit still. */
    rxgate_set_open_level((uint16_t)(165u + (uint16_t)cfg.squelch * 5u));

    backlight_set_timeout((uint32_t)backlight_secs[cfg.backlight_idx] * 1000u);

    bk4829_set_bandwidth(BK4829_CHIP0, wide_v[vfo_idx]);
    apply_tone();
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
        rx_path_receive(tuned_hz);
        apply_settings();
        return;
    }

    if (channel_load((uint16_t)(cur_ch - 1), &ch) != 0) {
        tuned_hz = 0;
        bk4829_standby(BK4829_CHIP0);
        return;
    }

    tuned_hz = ch.rx_freq_hz;
    wide_v[vfo_idx] = ch.bandwidth;

    /*
     * The channel's tone, every time we land on it.
     *
     * Tone was per radio, so setting it in the menu without pressing UPDATE
     * left it set on the radio and it followed you onto every other channel
     * you scrolled to. A tone belongs to a channel: changing channel adopts
     * the new one's, which is also what makes an unsaved change temporary --
     * navigating away is what discards it, with nothing to undo.
     *
     * The channel stores 0xFF for no tone; our list uses index 0.
     */
    tone_idx_v[vfo_idx] = (ch.ctcss_rx_idx == 0xFFu)
                          ? 0u : (uint8_t)(ch.ctcss_rx_idx + 1u);

    rx_path_receive(tuned_hz);
    apply_settings();
}

static void tune_current(void);
static void draw_radio_row(uint8_t n);
static void draw_list(void);
static void draw_topbar(void);
static void draw_bottom(void);
static uint16_t next_stored_ch(uint16_t from, int8_t dir);
static uint8_t ch_is_free(uint16_t n);
static uint16_t save_target(uint32_t hz, uint8_t *is_update);
static void save_screen_open_for(uint16_t ch_num);
static void zone_edit_open(uint8_t idx);
static void radio_menu_open(void);
static void repaint(void);

/*
 * One place that moves the radio, whichever mode it is in, by n steps at once.
 *
 * Memory walks channels; VFO moves the frequency by the selected step. Handling
 * this at each call site is how the VFO once ended up unable to tune at all:
 * the memory case was written first and the VFO case was missing from every
 * handler.
 *
 * n is however many detents arrived this frame.
 * See the knob handling in rung7_display for why this takes a count rather
 * than being called n times: the chip is retuned once at the end, not once per
 * detent, which is what made a fast spin keep going after the knob stopped.
 */
static void tune_step_n(int32_t n)
{
    if (n == 0)
        return;

    if (op_mode == MODE_MEM) {
        /*
         * Only channels that hold something.
         *
         * Stepping through all 990 slots means scrolling past hundreds of
         * empty ones to get from one programmed group to the next, and an
         * empty channel is not a thing the radio can be on.
         */
        const int8_t dir = (n > 0) ? (int8_t)1 : (int8_t)-1;
        int32_t steps = (n > 0) ? n : -n;

        while (steps--) {
            uint16_t next = next_stored_ch(cur_ch, dir);
            if (next == cur_ch) break;          /* nothing programmed at all */
            cur_ch = next;
        }
        tune_current();
        return;
    }

    uint32_t step = step_hz_table[step_idx];
    uint32_t hz   = vfo_hz[vfo_idx];

    if (hz == 0)
        hz = VFO_MIN_HZ;

    /* Clamped, not wrapped: holding a key must not walk the synthesiser
     * somewhere it will not lock and leave a dead-sounding radio. */
    if (n > 0) {
        uint32_t up = (uint32_t)n * step;
        hz = (hz + up > VFO_MAX_HZ || up / step != (uint32_t)n)
             ? VFO_MAX_HZ : hz + up;
    } else {
        uint32_t dn = (uint32_t)(-n) * step;
        hz = (hz < VFO_MIN_HZ + dn) ? VFO_MIN_HZ : hz - dn;
    }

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
    /*
     * The reading is held for a minute at a time.
     *
     * The ADC moves a count or two on its own and the pack sags under receive
     * audio, so the raw percentage flickered between 96 and 97 continuously.
     * A battery meter that changes twice a second is reporting noise, not
     * charge: nothing you can act on happens to a pack in under a minute.
     */
    static uint16_t hold;
    static uint8_t  held_pct = 0xFF;

    if (held_pct == 0xFF || hold == 0u) {
        uint8_t raw = power_read_battery_raw();
        held_pct = (raw <= BATT_RAW_EMPTY) ? 0
                 : (raw >= BATT_RAW_FULL)  ? 100
                 : (uint8_t)(((uint32_t)(raw - BATT_RAW_EMPTY) * 100u)
                             / (BATT_RAW_FULL - BATT_RAW_EMPTY));
        hold = (uint16_t)(60000u / TICK_DISPLAY_MS);
    } else {
        hold--;
    }

    const uint8_t pct = held_pct;

    if (pct == drawn_batt)
        return;
    drawn_batt = pct;

    const uint16_t bw = batt_w(), bh = batt_h();
    const uint16_t bx = batt_x(), by = Y_TOPBAR;
    const uint16_t col = (pct > 50) ? C_BATT_OK
                       : (pct > 20) ? C_BATT_MID : C_BATT_LOW;

    /* Outline, nub, then the charge fill. */
    lcd_fill_rect(bx, by, bw, bh, C_DIM);
    lcd_fill_rect((uint16_t)(bx + 1), (uint16_t)(by + 1),
                  (uint16_t)(bw - 2), (uint16_t)(bh - 2), BG);
    lcd_fill_rect((uint16_t)(bx + bw),
                  (uint16_t)(by + (bh - batt_nub_h()) / 2u),
                  batt_nub_w(), batt_nub_h(), C_DIM);

    const uint16_t inner_x = (uint16_t)(bx + 2);
    const uint16_t inner_w = (uint16_t)(bw - 4);
    const uint16_t fill    = (uint16_t)(((uint32_t)inner_w * pct) / 100u);

    if (fill)
        lcd_fill_rect(inner_x, (uint16_t)(by + 2), fill,
                      (uint16_t)(bh - 4), col);

    /*
     * The number sits inside the icon, and inverts across the fill boundary:
     * dark on the charged part, coloured on the empty part.
     *
     * Done per character rather than per pixel, because the font renderer draws
     * whole glyphs with one foreground and one background. A glyph is coloured
     * by which side of the boundary its own centre falls on, which lands on the
     * right answer for every digit except one straddling the edge.
     */
    char txt[8], num[8];
    uint8_t i = 0;
    u32_str(pct, num);
    i = str_put(txt, i, num);
    txt[i] = 0;

    /*
     * Sized and positioned from th_size[TH_EL_INFO], so the icon and its digits
     * track the rest of the information bar rather than being set here.
     */
    const uint16_t gw = TH_W(TH_EL_INFO);
    uint16_t tw = (uint16_t)(i * gw);
    uint16_t tx = (uint16_t)(inner_x + ((inner_w > tw) ? (inner_w - tw) / 2u : 0u));
    uint16_t ty = (uint16_t)(by + batt_text_dy());

    for (uint8_t c = 0; c < i; c++) {
        uint16_t cx     = (uint16_t)(tx + c * gw);
        uint8_t  filled = ((uint16_t)(cx + gw / 2u) < (uint16_t)(inner_x + fill));
        char one[2] = { txt[c], 0 };

        th_draw(th_size[TH_EL_INFO], cx, ty, one,
                         filled ? BG : col,          /* dark on the charge */
                         filled ? col : BG);         /* coloured on the gap */
    }
}

/*
 * Status strip: the settings worth seeing without opening a menu.
 *
 * Squelch level lives here because it is the one that explains why the radio is
 * or is not making noise, which is the question a status bar should answer.
 */
/*
 * The information bar is now the radio and its mode, and the battery.
 *
 * Squelch, step and bandwidth moved down to the radio's own fourth line,
 * where they belong: they are per radio, and up here they described whichever
 * one happened to be selected without saying so.
 */
static void draw_topbar(void)
{
    char buf[16];
    uint8_t i = 0;

    lcd_fill_rect(0, Y_TOPBAR, LCD_WIDTH, info_h(), BG);

    /*
     * In the full screen channel list the radio marker is replaced by the
     * section name. The radio is not on screen there, so a label for it is a
     * label for nothing.
     */
    if (expanded && list_fullscreen()) {
        i = str_put(buf, 0, "CHANNELS");
    } else {
        buf[i++] = (char)('A' + vfo_idx);
        i = str_put(buf, i, " - ");
        i = str_put(buf, i, (op_mode == MODE_MEM) ? "CH" : "VFO");
        if (keylock)  i = str_put(buf, i, " L");
        if (scanning) i = str_put(buf, i, " S");
    }
    buf[i] = 0;

    const uint16_t w = (uint16_t)(th_text_w(th_size[TH_EL_INFO], buf) + 10u);
    lcd_fill_rect(0, Y_TOPBAR, w, info_h(), C_SEL_BG);
    th_draw(th_size[TH_EL_INFO], 5, info_text_y(), buf, C_SEL_FG, C_SEL_BG);

    drawn_batt = 0xFF;
    draw_battery();
}

/*
 * Every section keeps the full radio above it, and the header sits in the same
 * place in all of them.
 *
 * Sections used to collapse the radio to one line and the scan section then
 * spent the difference on a strip of its own, so the header moved depending on
 * where you were and the radio you were listening to was reduced to a caption.
 * You can still hear and work the active radio from inside a menu, so it
 * should still look like the radio.
 */
/*
 * The channel browser takes the whole screen under the information bar.
 *
 * A list of 990 is the one place where showing the radio above it costs more
 * than it gives: you are not listening while you scroll a channel table, and
 * the rows are what you came for. Its own header replaces the radio strip and
 * the battery stays.
 */
static uint16_t list_top(void)
{
    if (list_fullscreen())
        return (uint16_t)(Y_TOPBAR + info_h() + 2u);

    return (uint16_t)(Y_ROW(0) - row_pad() + ROW_H + 4u);
}

/*
 * The signal, as a bar down the right of the selected radio.
 *
 * Horizontal it needed a line of its own, which is a whole line's worth of
 * height spent on one number. Vertical it uses the margin that was there
 * anyway, and it only appears on the radio being received, which is the only
 * one it could describe.
 */
static void draw_vbar(uint16_t y, uint16_t h, uint16_t rssi)
{
    const uint16_t lo = 76, hi = 226;
    const uint16_t x  = VBAR_GAP;
    uint16_t v = (rssi < lo) ? lo : ((rssi > hi) ? hi : rssi);
    uint16_t fill = (uint16_t)(((uint32_t)(v - lo) * h) / (hi - lo));

    if (fill > h) fill = h;

    /*
     * Redrawn only when it has something new to say.
     *
     * This runs on every display tick, and RSSI jitters by a count or two at
     * rest, so an unguarded redraw repainted the bar several times a second
     * for no visible change. That is a real part of "the screen is always
     * rewriting": nothing had happened, but pixels were still moving.
     */
    {
        static uint16_t last_fill = 0xFFFFu;
        static uint8_t  last_open = 0xFFu;
        const uint8_t   open = rxgate_is_open();

        if (fill == last_fill && open == last_open)
            return;
        last_fill = fill;
        last_open = open;
    }

    /*
     * Grows from the bottom, which is the direction a level is read in, and
     * the empty part keeps a visible track. Drawn in the band colour it was
     * invisible against the band, so at a noise floor reading there was
     * nothing on screen at all and the bar looked like it was missing.
     */
    lcd_fill_rect(x, y, VBAR_W, (uint16_t)(h - fill), C_BAR_BG);
    lcd_fill_rect(x, (uint16_t)(y + h - fill), VBAR_W, fill,
                  rxgate_is_open() ? C_TEXT : TH_VALUE);

    /* Outline last, so the fill cannot paint over it. Only the right hand
     * edge is drawn: the left one is the row's own border, which the bar is
     * flush against. */
    lcd_fill_rect(x, y, VBAR_W, 1, TH_VALUE);
    lcd_fill_rect(x, (uint16_t)(y + h - 1u), VBAR_W, 1, TH_VALUE);
    lcd_fill_rect((uint16_t)(x + VBAR_W - 1u), y, 1, h, TH_VALUE);
}


/*
 * One radio per band, the selected one filled across the whole width.
 *
 * Full width because a marker beside a line is easy to lose; a filled band is
 * unmistakable from arm's length, which is how a radio is actually read.
 */
/*
 * One line of a radio: a label, a dash, and a value.
 *
 * The dash sits in its own column so the three lines align, and it is drawn in
 * the label's colour rather than the value's -- it is punctuation between the
 * two, not part of either. The value is drawn proportionally, which is what
 * stops a period occupying a whole cell.
 */
static void row_line_c(uint8_t size, uint16_t y, const char *label,
                       const char *value, uint8_t sel, uint16_t bg,
                       uint16_t vc)
{
    const uint16_t fg = sel ? C_TEXT : C_DIM;
    lcd_fill_rect(ROW_X, y, (uint16_t)(LCD_WIDTH - ROW_X - BORDER_W),
                  th_h(size), bg);

    if (label && label[0]) {
        th_draw(size, ROW_X, y, label, fg, bg);
        th_draw(size, dash_x(), y, "-", fg, bg);
        th_draw_prop(size, value_x(), y, value, vc, bg);
    } else {
        /* No dash to align against, so the value starts at the margin. */
        th_draw_prop(size, ROW_X, y, value, vc, bg);
    }
}

static void row_line(uint8_t size, uint16_t y, const char *label,
                     const char *value, uint8_t sel, uint16_t bg)
{
    row_line_c(size, y, label, value, sel, bg, sel ? TH_VALUE : C_DIM);
}

/* A line with no label and no dash, in the label colour: the zone. */
static void row_plain(uint8_t size, uint16_t y, const char *text,
                      uint8_t sel, uint16_t bg)
{
    lcd_fill_rect(ROW_X, y, (uint16_t)(LCD_WIDTH - ROW_X - BORDER_W),
                  th_h(size), bg);
    th_draw_prop(size, ROW_X, y, text, sel ? C_TEXT : C_DIM, bg);
}

static void draw_radio_row(uint8_t n)
{
    char lbl[16], val[64], num[24];
    uint8_t i;
    const uint8_t  sel = (n == vfo_idx);
    const uint16_t y   = row_compact ? Y_ROW(0) : Y_ROW(n);
    const uint16_t bg  = sel ? C_BAND : BG;

    const uint16_t top = (uint16_t)(y - row_pad());

    lcd_fill_rect(0, top, LCD_WIDTH, ROW_H, bg);

    /* A blue outline says which radio the keys and the knob are talking to,
     * which the fill alone only says relative to the other two. */
    if (sel) {
        lcd_fill_rect(0, top, LCD_WIDTH, BORDER_W, TH_VALUE);
        lcd_fill_rect(0, (uint16_t)(top + ROW_H - BORDER_W), LCD_WIDTH,
                      BORDER_W, TH_VALUE);
        lcd_fill_rect(0, top, BORDER_W, ROW_H, TH_VALUE);
        lcd_fill_rect((uint16_t)(LCD_WIDTH - BORDER_W), top, BORDER_W,
                      ROW_H, TH_VALUE);
    }

    const uint8_t mem = (op_mode_v[n] == MODE_MEM);

    uint32_t  hz = vfo_hz[n];
    channel_t ch;
    uint8_t   have_ch = 0;

    if (mem && channel_load((uint16_t)(cur_ch_v[n] - 1), &ch) == 0) {
        hz      = ch.rx_freq_hz;
        have_ch = 1;
    }

    /*
     * While typing, the entry takes the headline. There is only one number on
     * this row and you are replacing it, so showing both at once says the
     * radio is on two frequencies.
     */
    if (entry_on && sel) {
        const uint16_t ebg = entry_bad ? C_BATT_LOW : C_SEL_BG;
        entry_text(num);
        lcd_fill_rect(0, (uint16_t)(y - 2), LCD_WIDTH,
                      (uint16_t)(th_h(row_main_sz()) + 4u), ebg);
        th_draw_prop(row_main_sz(), ROW_X, y, num,
                     entry_bad ? C_TEXT : C_SEL_FG, ebg);
    } else if (mem) {
        /* 990 - GMRS 1 */
        u32_str(cur_ch_v[n], lbl);

        i = 0;
        if (have_ch)
            for (uint8_t k = 0; ch.name[k] && i < (uint8_t)(sizeof val - 2); k++)
                val[i++] = ch.name[k];
        val[i] = 0;

        row_line(row_main_sz(), y, lbl, val, sel, bg);
    } else {
        /* Just the frequency: nothing to put a dash between. */
        if (hz) freq_str4(hz, val);
        else    str_put(val, 0, "--------");
        row_line(row_main_sz(), y, 0, val, sel, bg);
    }

    /*
     * Second line. Memory names the frequency it is on; VFO has already shown
     * that on the headline, so it says which stored channel this frequency is,
     * if it is one at all.
     */
    if (mem) {
        if (hz) freq_str4(hz, val);
        else    str_put(val, 0, "--------");
        row_line(row_sub_sz(), (uint16_t)(y + row_l2_dy()),
                 "FREQ", val, sel, bg);
    } else {
        uint16_t m = exact_channel(hz);
        if (m && channel_load((uint16_t)(m - 1), &ch) == 0) {
            i = str_put(val, 0, "CH ");
            u32_str(m, num);
            i = str_put(val, i, num);
            if (ch.name[0]) {
                i = str_put(val, i, " \"");
                for (uint8_t k = 0; ch.name[k] && i < (uint8_t)(sizeof val - 3); k++)
                    val[i++] = ch.name[k];
                val[i++] = '"';
            }
            val[i] = 0;
            row_line(row_sub_sz(), (uint16_t)(y + row_l2_dy()),
                     "MEM", val, sel, bg);
        } else {
            row_plain(row_sub_sz(), (uint16_t)(y + row_l2_dy()),
                      "", sel, bg);
        }
    }

    /*
     * Third line, the tone. Green when it differs from what the channel holds,
     * so a setting you have not saved looks different from one you have.
     */
    uint8_t tone_temp = 0;
    if (mem && have_ch) {
        const uint8_t stored = (ch.ctcss_rx_idx == 0xFFu)
                               ? 0u : (uint8_t)(ch.ctcss_rx_idx + 1u);
        tone_temp = (stored != tone_idx_v[n]);
    }

    i = 0;
    if (tone_of(tone_idx_v[n]) == 0) {
        val[i++] = '0';
    } else {
        u32_str(tone_of(tone_idx_v[n]) / 10u, num); i = str_put(val, i, num);
        val[i++] = '.';
        u32_str(tone_of(tone_idx_v[n]) % 10u, num); i = str_put(val, i, num);
    }
    val[i] = 0;
    row_line_c(row_sub_sz(), (uint16_t)(y + row_l3_dy()),
               "TONE", val, sel, bg,
               tone_temp ? TH_CHANGED : (sel ? TH_VALUE : C_DIM));

    /*
     * Fourth line: the rest of what this radio is set to, spaced rather than
     * punctuated. Nothing here is a label and a value, so there is nothing for
     * a dash to sit between and no column to line it up with.
     */
    i = 0;
    i = str_put(val, i, "SQL ");
    u32_str(cfg.squelch, num); i = str_put(val, i, num);
    i = str_put(val, i, "   ");
    step_str(step_hz_table[step_idx_v[n]], num); i = str_put(val, i, num);
    i = str_put(val, i, "   ");
    i = str_put(val, i, wide_v[n] ? "WIDE" : "NARROW");

    /* The zone, when the channel has one, on the end of the same line. */
    if (mem) {
        char z[FLASH_ZONE_NAME_SIZE + 1];
        zone_name_for(cur_ch_v[n], z);
        if (z[0]) {
            i = str_put(val, i, "   ");
            i = str_put(val, i, z);
        }
    }
    val[i] = 0;
    row_plain(row_sub_sz(), (uint16_t)(y + row_l4_dy()), val, sel, bg);

    /* Sized to the row, not to the content, so it cannot run past the bottom
     * edge when the row is clamped shorter than its content wants. */
    if (sel)
        draw_vbar((uint16_t)(top + BORDER_W),
                  (uint16_t)(ROW_H - 2u * BORDER_W), rxgate_rssi());
}

static void draw_bottom(void)
{
    /*
     * A bar across the whole width, with the selected item inverted rather
     * than tinted. Brackets and a colour change were too subtle at a glance,
     * and with a near-monochrome palette a tint is barely a difference at all.
     */
    static const char *names[BOT_COUNT] = { "MENU", "SCAN", "LOCK" };

    lcd_fill_rect(0, Y_BOTTOM, LCD_WIDTH, BOTTOM_H, BG);

    /*
     * The radio menu commits from the bar rather than from a row.
     *
     * SAVE when this frequency is not a channel yet, UPDATE when it is. COPY
     * and DELETE only appear alongside UPDATE, because there is nothing to
     * copy or delete until something exists. Delete asks once: the label turns
     * into the question and the second press answers it.
     */
    /*
     * Locked, the bar offers the only thing that works.
     *
     * Showing MENU, SCAN and LOCK while every one of them is refused says the
     * radio is broken rather than locked, and nothing on screen said how to
     * get out. The size steps down until the whole instruction fits, because a
     * truncated instruction is worse than a smaller one.
     */
    if (keylock) {
        static const char *u = "Hold BACK 3s to Unlock";
        uint8_t sz = th_size[TH_EL_BOTTOM];

        while (sz > TH_SZ_MIN && th_text_w(sz, u) > LCD_WIDTH - 4u) sz--;

        const uint16_t tw = th_text_w(sz, u);
        const uint16_t tx = (LCD_WIDTH > tw) ? (uint16_t)((LCD_WIDTH - tw) / 2u)
                                             : 0u;
        lcd_fill_rect(0, Y_BOTTOM, LCD_WIDTH, BOTTOM_H, C_SEL_BG);
        th_draw(sz, tx,
                (uint16_t)(Y_BOTTOM + (BOTTOM_H - th_h(sz)) / 2u),
                u, C_SEL_FG, C_SEL_BG);
        return;
    }

    const uint16_t cell = (uint16_t)(LCD_WIDTH / BOT_COUNT);

    for (uint8_t k = 0; k < (uint8_t)BOT_COUNT; k++) {
        const uint16_t x   = (uint16_t)(k * cell);
        const uint8_t  sel = (bot_sel != BOT_RADIO) && (bot_sel != BOT_TEXT)
                             && (k == bot_sel);
        const uint16_t bg  = sel ? C_SEL_BG : BG;
        const uint16_t fg  = sel ? C_SEL_FG : C_TEXT;

        if (sel)
            lcd_fill_rect(x, Y_BOTTOM, cell, BOTTOM_H, C_SEL_BG);

        const uint16_t tw = th_text_w(th_size[TH_EL_BOTTOM], names[k]);
        const uint16_t tx = (uint16_t)(x + ((cell > tw) ? (cell - tw) / 2u : 0u));

        th_draw(th_size[TH_EL_BOTTOM], tx,
                (uint16_t)(Y_BOTTOM + (BOTTOM_H - TH_H(TH_EL_BOTTOM)) / 2u),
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
    { "V FAST", "FAST", "MODERATE", "SLOW", "V SLOW" };

static uint8_t  scan_mode;
static uint8_t  scan_type;      /* SCT_ */
static uint8_t  scan_focus_bot; /* the SCAN/LOAD/SAVE row has focus */
static uint8_t  scan_btn;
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

/*
 * The next channel that actually holds something, in either direction.
 *
 * The range endpoints used to step one number at a time through 990 slots,
 * most of which are empty. The scanner already skips empties when it runs; the
 * range should not be able to name one in the first place.
 */
static uint16_t next_stored_ch(uint16_t from, int8_t dir)
{
    uint16_t n = from;

    for (uint16_t tries = 0; tries < CHANNEL_COUNT; tries++) {
        if (dir > 0) n = (uint16_t)((n >= CHANNEL_COUNT) ? 1u : n + 1u);
        else         n = (uint16_t)((n <= 1u) ? CHANNEL_COUNT : n - 1u);

        channel_t ch;
        if (channel_load((uint16_t)(n - 1u), &ch) == 0 && ch.rx_freq_hz)
            return n;
    }
    return from;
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

/*
 * Stopping while parked on something keeps it.
 *
 * There used to be a Select item and a picker asking which radio to store it
 * in, so a scan you did not finish with a deliberate extra press threw away
 * the only thing it found. Stopping on a signal is the answer to "put me on
 * this", so that is what it does.
 */
static void scan_stop(void)
{
    /*
     * Stopping keeps where the sweep had got to, found or not.
     *
     * It used to keep only a signal it had stopped on, so pressing STOP part
     * way through a sweep threw the position away and put you back where you
     * started. Stop means "this one", whether the radio agreed there was
     * something there or not.
     */
    if (!found_hz && scan_active) {
        if (scan_mode == SCAN_MEM) {
            cur_ch  = scan_cur_ch;
            op_mode = MODE_MEM;
        } else if (scan_cur_hz) {
            vfo_hz[vfo_idx] = scan_cur_hz;
            op_mode         = MODE_VFO;
        }
    }

    if (found_hz) {
        vfo_hz[vfo_idx] = found_hz;
        op_mode         = MODE_VFO;
        if (found_tone) {
            /* Our list carries "off" at index 0, so it runs one ahead of the
             * CTCSS table. */
            tone_idx = (uint8_t)(found_tone + 1u);
        }
    }

    scan_active      = 0;
    tone_scan_active = 0;
    /* Put the chip back on whatever the user was actually listening to. */
    apply_settings();
    tune_current();
}

static void tone_scan_poll(void)
{
    if (!tone_scan_active)
        return;

    if (++tone_timer < (300u / TICK_DISPLAY_MS))
        return;                        /* give the decoder time to lock */
    tone_timer = 0;

    /*
     * Three in a row, which is what the OEM requires before it acts on this
     * flag. One reading is noise: the decoder asserts briefly on tones it is
     * not locked to, so a single hit walks the scan onto the wrong answer.
     */
    static uint8_t hits;

    if (bk4829_ctcss_detected(BK4829_CHIP0)) {
        if (++hits < 3u)
            return;
        hits = 0;

        found_tone       = tone_try;
        tone_scan_active = 0;

        /* Adopt it, and let apply_settings program the decoder. This path used
         * to leave the decoder enabled on the found tone without going through
         * apply_settings at all, which is how it stayed enabled forever. */
        tone_idx = (uint8_t)(found_tone + 1u);
        apply_settings();
        return;
    }

    hits = 0;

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

/*
 * The scan section fills the radio block with what the scan is doing.
 *
 * Four lines and the bar, in the same place the radio's own four lines are,
 * so the shape of the screen does not change when you enter it. Blank until a
 * scan is started: before that there is nothing to report, and inventing
 * something to fill the space would be noise.
 *
 * Each line is drawn on its own so a running scan updates the one line that
 * changed. Repainting the block every tick is what made the display flash and
 * what made the OK press to stop a scan feel like it had been ignored -- the
 * key was queued behind a full redraw that was already in progress.
 */
static void draw_scan_line(uint8_t n, const char *text)
{
    uint16_t y;

    switch (n) {
    case 0:  y = Y_ROW(0); break;
    case 1:  y = (uint16_t)(Y_ROW(0) + row_l2_dy()); break;
    case 2:  y = (uint16_t)(Y_ROW(0) + row_l3_dy()); break;
    default: y = (uint16_t)(Y_ROW(0) + row_l4_dy()); break;
    }

    const uint8_t sz = (n == 0) ? row_main_sz() : row_sub_sz();

    lcd_fill_rect(ROW_X, y, (uint16_t)(LCD_WIDTH - ROW_X - BORDER_W),
                  th_h(sz), C_BAND);
    th_draw_prop(sz, ROW_X, y, text, C_TEXT, C_BAND);
}

static void draw_scan_block(void)
{
    const uint16_t top = (uint16_t)(Y_ROW(0) - row_pad());

    lcd_fill_rect(0, top, LCD_WIDTH, ROW_H, C_BAND);
    lcd_fill_rect(0, top, LCD_WIDTH, BORDER_W, TH_VALUE);
    lcd_fill_rect(0, (uint16_t)(top + ROW_H - BORDER_W), LCD_WIDTH,
                  BORDER_W, TH_VALUE);
    lcd_fill_rect(0, top, BORDER_W, ROW_H, TH_VALUE);
    lcd_fill_rect((uint16_t)(LCD_WIDTH - BORDER_W), top, BORDER_W,
                  ROW_H, TH_VALUE);

    draw_vbar((uint16_t)(top + BORDER_W),
              (uint16_t)(ROW_H - 2u * BORDER_W), rxgate_rssi());

    for (uint8_t k = 0; k < 4u; k++)
        draw_scan_line(k, "");
}

/*
 * The lines a running scan shows, refreshed individually.
 *
 * Only what changed is written: the position line moves every step, the rest
 * only when the scan finds something or stops.
 */
static void draw_scan_status(uint8_t full)
{
    char buf[48], num[24];
    uint8_t i;

    if (!scan_active && !scan_found && !tone_scan_active) {
        if (full) draw_scan_block();
        return;
    }

    /* Line 1: where the sweep is now. */
    i = 0;
    if (scan_mode == SCAN_MEM) {
        channel_t ch;
        i = str_put(buf, i, "CH ");
        u32_str(scan_cur_ch, num);
        i = str_put(buf, i, num);
        if (channel_load((uint16_t)(scan_cur_ch - 1), &ch) == 0 && ch.name[0]) {
            buf[i++] = ' ';
            for (uint8_t k = 0; ch.name[k] && i < (uint8_t)(sizeof buf - 2); k++)
                buf[i++] = ch.name[k];
        }
    } else {
        freq_str4(scan_cur_hz, buf);
        i = 0; while (buf[i]) i++;
    }
    buf[i] = 0;
    draw_scan_line(0, buf);

    if (!full)
        return;

    /* Line 2: what it is doing. */
    draw_scan_line(1, tone_scan_active ? "TONE SCAN"
                     : (scan_found ? "FOUND" : "SCANNING"));

    /* Line 3: the tone, once one is identified. */
    i = 0;
    if (found_tone) {
        i = str_put(buf, i, "TONE ");
        u32_str(ctcss_tone_table[found_tone] / 10u, num); i = str_put(buf, i, num);
        buf[i++] = '.';
        u32_str(ctcss_tone_table[found_tone] % 10u, num); i = str_put(buf, i, num);
    }
    buf[i] = 0;
    draw_scan_line(2, buf);

    /* Line 4: the range being swept. */
    i = 0;
    if (scan_mode == SCAN_MEM) {
        u32_str(scan_ch_from, num); i = str_put(buf, i, num);
        buf[i++] = '-';
        u32_str(scan_ch_to, num);   i = str_put(buf, i, num);
    } else {
        freq_str4(scan_hz_from, num); i = str_put(buf, i, num);
        buf[i++] = '-';
        freq_str4(scan_hz_to, num);   i = str_put(buf, i, num);
    }
    buf[i] = 0;
    draw_scan_line(3, buf);
}

/*
 * The channel browser's row-to-channel mapping.
 *
 * Row 0 is the SHOW ALL switch. After that, either a window of 60 slots
 * starting at chans_base -- 990 rows is not a list anyone scrolls -- or the
 * programmed channels in order.
 */
static uint8_t chans_used_count(void)
{
    uint16_t n = 0;

    for (uint16_t c = 1; c <= CHANNEL_COUNT; c++)
        if (!ch_is_free(c) && ++n >= 60u) break;
    return (uint8_t)n;
}

static uint16_t chans_row_ch(uint8_t row)
{
    if (!row)
        return 0;

    if (chans_show_all) {
        const uint32_t c = chans_base + row - 1u;
        return (c <= CHANNEL_COUNT) ? (uint16_t)c : 0u;
    }

    {
        uint8_t n = 0;
        for (uint16_t c = 1; c <= CHANNEL_COUNT; c++) {
            if (ch_is_free(c)) continue;
            if (++n == row) return c;
        }
    }
    return 0;
}

/* ---- lists ---- */

/*
 * Start and End are their own lines rather than one "Range" row behind a
 * picker.
 *
 * A range you cannot see without opening something is a range you set once and
 * then mistrust, and the picker could only be driven by the knob, so entering
 * a range meant clicking to it one channel at a time. These take the keypad.
 */
/*
 * No Type item: V/M switches between channel and frequency scanning, the same
 * key that switches the radio between them, and the header says which you are
 * in. A mode selector inside a list you reach through that mode was one place
 * too many to look.
 */
/*
 * Freq scan and Tone scan were two rows that could not both be running, which
 * is a mode dressed up as two switches. One Type row now says what a run
 * looks for, and the buttons under the header start and stop it.
 */
enum { SC_TYPE = 0, SC_START, SC_END, SC_SPEED, SC_PAUSE, SC_COUNT };

enum { SCT_FREQ = 0, SCT_TONE, SCT_BOTH, SCT_COUNT };
enum { SB_SCAN = 0, SB_LOAD, SB_SAVE, SB_COUNT };

static uint8_t list_count(void)
{
    /* The zones, then (NEW) to add one, then (UNKNOWN) for everything with no
     * zone at all -- which is a list you need precisely because it is the one
     * nothing else shows you. */
    /*
     * The channel browser: a SHOW ALL switch, then either every slot or only
     * the programmed ones. All 990 is the useful view when you are adding a
     * channel by number and the wrong one the rest of the time, which is why
     * it is a switch rather than a decision made for you.
     */
    if (bot_sel == BOT_CHANS)
        return (uint8_t)(1u + (chans_show_all ? 60u : chans_used_count()));

    if (bot_sel == BOT_ZONES) return FLASH_ZONE_MAX + 2u;
    if (bot_sel == BOT_TEXT)  return TH_EL_COUNT;
    if (bot_sel == BOT_MENU)  return M_COUNT;
    if (bot_sel == BOT_SCAN)  return SC_COUNT;
    if (bot_sel == BOT_RADIO) return R_COUNT;
    return 1u;
}

/*
 * Names on the left, values on the right.
 *
 * A single string with the value tacked on wraps at a different point on every
 * row and the values never line up, which makes a settings list hard to read at
 * a glance. Two columns is the whole reason this is split in two.
 */
static void list_name(uint8_t k, char *buf)
{
    static const char *mnames[M_COUNT] =
        { "Squelch", "Light", "Channels", "Zones", "Text size" };
    static const char *snames[SC_COUNT] =
        { "Type", "Start", "End", "Speed", "Pause" };
    static const char *rnames[R_COUNT] =
        { "Channel", "Name", "Zone", "Tone", "Bandwidth", "Step" };

    if (bot_sel == BOT_CHANS) {
        char num[8];
        uint8_t i = 0;
        const uint16_t c = chans_row_ch(k);

        if (!k) { str_put(buf, 0, "SHOW ALL"); return; }
        if (!c) { buf[0] = 0; return; }

        u32_str(c, num);
        i = str_put(buf, i, num);
        i = str_put(buf, i, "  ");
        {
            channel_t ch;
            if (channel_load((uint16_t)(c - 1u), &ch) == 0)
                for (uint8_t j = 0; ch.name[j] && i < 14u; j++)
                    buf[i++] = ch.name[j];
            else
                i = str_put(buf, i, "-");
        }
        buf[i] = 0;
        return;
    }

    if (bot_sel == BOT_ZONES) {
        /* The name is the whole row, left justified. Numbering them added a
         * column that meant nothing: zones are referred to by name. */
        if (k == FLASH_ZONE_MAX)        str_put(buf, 0, "(NEW)");
        else if (k == FLASH_ZONE_MAX + 1u) str_put(buf, 0, "(UNKNOWN)");
        else {
            zone_name(k, buf);
            if (!buf[0]) str_put(buf, 0, "-");
        }
        return;
    }

    if (bot_sel == BOT_TEXT) {
        /* The number leads, so it is the thing you quote back at me. */
        char num[8];
        uint8_t i = 0;
        if (k >= TH_EL_COUNT) { buf[0] = 0; return; }
        buf[i++] = '(';
        u32_str(th_size[k], num);
        i = str_put(buf, i, num);
        i = str_put(buf, i, ") ");
        i = str_put(buf, i, th_el_name[k]);
        buf[i] = 0;
        return;
    }
    if (bot_sel == BOT_RADIO) {
        pad_to(buf, str_put(buf, 0, rnames[k]), 12);
        return;
    }
    if (bot_sel == BOT_LOCK) {
        pad_to(buf, str_put(buf, 0, keylock ? "Hold Back 3s" : "Lock keys"), 12);
        return;
    }
    if (bot_sel == BOT_SCAN) {
        pad_to(buf, str_put(buf, 0, snames[k]), 12);
        return;
    }
    pad_to(buf, str_put(buf, 0, mnames[k]), 12);
}

static void list_value(uint8_t k, char *buf)
{
    char num[16];
    uint8_t i = 0;

    if (bot_sel == BOT_LOCK) { buf[0] = 0; return; }

    if (bot_sel == BOT_CHANS) {
        const uint16_t c = chans_row_ch(k);

        if (!k) { str_put(buf, 0, chans_show_all ? "YES" : "NO"); return; }
        if (!c) { buf[0] = 0; return; }

        if (ch_is_free(c)) { str_put(buf, 0, "empty"); return; }
        {
            channel_t ch;
            if (channel_load((uint16_t)(c - 1u), &ch) == 0)
                freq_str4(ch.rx_freq_hz, buf);
            else
                buf[0] = 0;
        }
        return;
    }

    if (bot_sel == BOT_ZONES) {
        /* How many channels are in it. The name is the row itself. */
        uint16_t n = 0;

        if (k == FLASH_ZONE_MAX) { buf[0] = 0; return; }

        zone_map_load();
        for (uint16_t c = 0; c < CHANNEL_COUNT; c++)
            if (zone_map[c] == ((k == FLASH_ZONE_MAX + 1u) ? 0u
                                                           : (uint8_t)(k + 1u)))
                n++;

        if (k == FLASH_ZONE_MAX + 1u) {
            /* Unassigned only counts channels that exist. Everything else is
             * an empty slot, and 900-odd of those is not information. */
            n = 0;
            for (uint16_t c = 0; c < CHANNEL_COUNT; c++)
                if (!zone_map[c] && !ch_is_free((uint16_t)(c + 1u))) n++;
        }

        u32_str(n, num);
        i = str_put(buf, 0, num);
        buf[i] = 0;
        return;
    }

    if (bot_sel == BOT_TEXT) {
        /*
         * A sample, drawn at the size it names. Pixel dimensions told you
         * nothing about whether a size was the one you wanted; seeing the
         * letters does. Short enough that even the largest sample fits beside
         * its own row.
         */
        str_put(buf, 0, "Ab.12");
        return;
    }

    if (bot_sel == BOT_RADIO) {
        switch (k) {
        case R_TONE:
            if (tone_of(tone_idx) == 0) i = str_put(buf, i, "OFF");
            else {
                u32_str(tone_of(tone_idx) / 10u, num);
                i = str_put(buf, i, num); buf[i++] = '.';
                u32_str(tone_of(tone_idx) % 10u, num);
                i = str_put(buf, i, num);
            }
            break;
        case R_BW:   i = str_put(buf, i, wide_v[vfo_idx] ? "WIDE" : "NARROW"); break;
        case R_STEP:
            step_str(step_hz_table[step_idx], num);
            i = str_put(buf, i, num);
            break;
        case R_CHANNEL:
            u32_str(save_ch, num); i = str_put(buf, i, num);
            break;
        case R_NAME:
            for (uint8_t c = 0; c < save_len && i < 12u; c++)
                buf[i++] = save_name[c] ? save_name[c] : ' ';
            if (!i) buf[i++] = '-';
            break;
        case R_ZONE:
            if (save_zone) {
                char z[FLASH_ZONE_NAME_SIZE + 1];
                zone_name((uint8_t)(save_zone - 1u), z);
                i = str_put(buf, i, z[0] ? z : "-");
            } else {
                i = str_put(buf, i, "NONE");
            }
            break;


        default: break;
        }
        buf[i] = 0;
        return;
    }

    if (bot_sel == BOT_SCAN) {
        switch (k) {
        case SC_TYPE:
            /* The tone options are listed and refused: the registers that would
             * make them work are not known, and hiding them would hide the
             * feature rather than its blocker. */
            i = str_put(buf, 0, (scan_type == SCT_FREQ) ? "FREQ ONLY"
                              : (scan_type == SCT_TONE) ? "TONE ONLY"
                                                        : "FREQ+TONE");
            break;
        case SC_START:
        case SC_END: {
            const uint8_t end = (k == SC_END);
            if (entry_on && entry_target == (end ? ENT_SC_END : ENT_SC_START)) {
                entry_text(num);
                i = str_put(buf, i, num);
            } else if (scan_mode == SCAN_MEM) {
                u32_str(end ? scan_ch_to : scan_ch_from, num);
                i = str_put(buf, i, num);
            } else {
                freq_str4(end ? scan_hz_to : scan_hz_from, num);
                i = str_put(buf, i, num);
            }
            break;
        }
        case SC_SPEED: i = str_put(buf, 0, scan_speed_name[scan_speed]); break;
        case SC_PAUSE:
            u32_str(scan_pause_s, num); i = str_put(buf, i, num);
            i = str_put(buf, i, "S");
            break;
        default: break;
        }
        buf[i] = 0;
        return;
    }

    switch (k) {
    case M_SQUELCH: u32_str(cfg.squelch, num); i = str_put(buf, i, num); break;
    case M_BACKLIGHT:
        if (backlight_secs[cfg.backlight_idx] == 0) i = str_put(buf, i, "LIT");
        else {
            u32_str(backlight_secs[cfg.backlight_idx], num);
            i = str_put(buf, i, num); i = str_put(buf, i, "S");
        }
        break;
    default: break;
    }
    buf[i] = 0;
}

/*
 * Header, two columns, and a marker when the list does not fit.
 *
 * The header exists because three sections share one bar and there is otherwise
 * nothing saying which list you are in. The markers exist because a list that
 * simply stops at the bottom of the screen looks complete when it is not.
 */
#define LIST_LINE  (list_line_h())

/* A channel row is two lines: number and name, then frequency and tone. */
static uint8_t chan_row_sz(void);
static uint16_t list_line_h(void);
#define LIST_HDR   (list_fullscreen() ? 0u : (TH_H(TH_EL_LIST) + 4u))

/* SCAN carries a row of buttons directly under its header. */
#define SCAN_BTN_H (TH_H(TH_EL_LIST) + 6u)
/* SCAN and the radio menu both carry a strip of buttons under the header. */
#define BTN_STRIP_H ((bot_sel == BOT_SCAN || bot_sel == BOT_RADIO) \
                     ? SCAN_BTN_H : 0u)
#define LIST_ROWS  ((Y_BOTTOM - Y_LIST - LIST_HDR - 4 - BTN_STRIP_H) \
                    / LIST_LINE)

/*
 * One list row, drawn in place.
 *
 * Split out of draw_list because moving the highlight was clearing and
 * repainting the whole panel, which is what the flicker is. Two rows change
 * when the selection moves -- the one you left and the one you arrived at --
 * and nothing else on the screen does.
 *
 * Note there is no fill before the text. The renderer paints each glyph's own
 * background, and the strings are padded to the full column width, so the row
 * is cleared by being drawn rather than by being blanked first. Blanking first
 * is the other half of the flicker: it shows the reader a black row for one
 * frame before the new content lands.
 */
/*
 * SCAN, LOAD and SAVE, directly under the header.
 *
 * SCAN becomes STOP while a scan runs. LOAD puts what the scan found onto the
 * radio you are on; SAVE takes it into the channel editor so it can be kept.
 * Both are refused until there is something found to act on, which is most of
 * the time and worth showing rather than leaving them looking live.
 */
/*
 * The radio menu's actions, directly under its header.
 *
 * They were the bottom bar, which put them at the far end of the screen from
 * the rows they act on and made the menu look like the main screen. Under the
 * header they read as part of this menu, and they sit in the same place SCAN's
 * do -- one convention rather than two.
 */
static void draw_radio_buttons(void)
{
    const char *lbl[RB_COUNT];
    const uint8_t  cnt  = radio_is_update ? (uint8_t)RB_COUNT : 1u;
    const uint16_t y    = (uint16_t)(Y_LIST + LIST_HDR);
    const uint16_t cell = (uint16_t)(LCD_WIDTH / cnt);

    lbl[RB_SAVE]   = radio_is_update ? "UPDATE" : "SAVE";
    lbl[RB_COPY]   = "COPY";
    lbl[RB_DELETE] = del_arm ? "SURE?" : "DELETE";

    lcd_fill_rect(0, y, LCD_WIDTH, SCAN_BTN_H, BG);

    for (uint8_t k = 0; k < cnt; k++) {
        const uint8_t  sel = radio_focus_bot && (k == radio_btn);
        const uint16_t x   = (uint16_t)(k * cell);
        const uint16_t tw  = th_text_w(th_size[TH_EL_LIST], lbl[k]);
        const uint16_t fg  = (k == RB_DELETE) ? (sel ? C_SEL_FG : C_BATT_LOW)
                                              : (sel ? C_SEL_FG : C_TEXT);

        if (sel) lcd_fill_rect(x, y, cell, SCAN_BTN_H, C_SEL_BG);

        th_draw(th_size[TH_EL_LIST],
                (uint16_t)(x + ((cell > tw) ? (cell - tw) / 2u : 0u)),
                (uint16_t)(y + 3), lbl[k], fg, sel ? C_SEL_BG : BG);
    }
}

static void draw_scan_buttons(void)
{
    static const char *names[SB_COUNT] = { "SCAN", "LOAD", "SAVE" };
    const uint16_t y    = (uint16_t)(Y_LIST + LIST_HDR);
    const uint16_t cell = (uint16_t)(LCD_WIDTH / SB_COUNT);

    lcd_fill_rect(0, y, LCD_WIDTH, SCAN_BTN_H, BG);

    for (uint8_t k = 0; k < SB_COUNT; k++) {
        const char *lbl = (k == SB_SCAN && scan_active) ? "STOP" : names[k];
        const uint8_t sel  = scan_focus_bot && (k == scan_btn);
        const uint8_t live = (k == SB_SCAN) || found_hz;
        const uint16_t x   = (uint16_t)(k * cell);
        const uint16_t tw  = th_text_w(th_size[TH_EL_LIST], lbl);

        if (sel) lcd_fill_rect(x, y, cell, SCAN_BTN_H, C_SEL_BG);

        th_draw(th_size[TH_EL_LIST],
                (uint16_t)(x + ((cell > tw) ? (cell - tw) / 2u : 0u)),
                (uint16_t)(y + 3), lbl,
                sel ? C_SEL_FG : (live ? C_TEXT : C_DIM),
                sel ? C_SEL_BG : BG);
    }
}

static void draw_list_row(uint8_t k, uint8_t first)
{
    char name[24], val[24];

    if (k < first || (uint8_t)(k - first) >= LIST_ROWS)
        return;

    const uint8_t  sel = (k == item_sel);
    const uint16_t y   = (uint16_t)(Y_LIST + LIST_HDR + 4
                                    + BTN_STRIP_H
                                    + (k - first) * LIST_LINE);
    const uint16_t bg  = sel ? C_SEL_BG : BG;
    const uint16_t fg  = sel ? C_SEL_FG : C_TEXT;

    lcd_fill_rect(0, (uint16_t)(y - 1), LCD_WIDTH, LIST_LINE, bg);

    /*
     * Channels are two lines: number and name, then frequency and tone under
     * the name. A channel has four facts worth seeing and one line cannot hold
     * them at a size anyone reads from arm's length.
     */
    if (bot_sel == BOT_CHANS) {
        /* Every row here is drawn by this branch, including row zero, so a
         * shorter value can never leave the tail of a longer one behind --
         * which is what turned SHOW ALL's "NO" into "NO2.5625". */
        if (!k) {
            char sw[24];
            const uint8_t sz = chan_row_sz();
            uint8_t j = str_put(sw, 0, "SHOW ALL");
            sw[j] = 0;
            th_draw(sz, X_M, y, sw, fg, bg);
            th_draw(sz, (uint16_t)(LCD_WIDTH - 6u
                                   - th_text_w(sz, chans_show_all ? "YES" : "NO")),
                    y, chans_show_all ? "YES" : "NO",
                    sel ? C_SEL_FG : TH_VALUE, bg);
            return;
        }
    }

    if (bot_sel == BOT_CHANS && k) {
        const uint16_t c  = chans_row_ch(k);
        const uint8_t  sz = chan_row_sz();
        const uint16_t nx = (uint16_t)(X_M + th_text_w(sz, "990  "));
        channel_t ch;
        char num[16];
        uint8_t j;

        if (!c) return;

        u32_str(c, num);
        th_draw(sz, X_M, y, num, fg, bg);

        if (channel_load((uint16_t)(c - 1u), &ch) != 0 || !ch.rx_freq_hz) {
            th_draw(sz, nx, y, "- empty -", sel ? C_SEL_FG : C_DIM, bg);
            return;
        }

        j = 0;
        for (uint8_t q = 0; ch.name[q] && j < 14u; q++) name[j++] = ch.name[q];
        name[j] = 0;
        th_draw(sz, nx, y, name, fg, bg);

        /* Second line, aligned with the name. */
        freq_str4(ch.rx_freq_hz, num);
        j = str_put(val, 0, num);
        val[j++] = ' '; val[j++] = ' ';
        if (ch.ctcss_rx_idx == 0xFFu) {
            j = str_put(val, j, "T 0");
        } else {
            j = str_put(val, j, "T ");
            u32_str(ctcss_tone_table[ch.ctcss_rx_idx] / 10u, num);
            j = str_put(val, j, num);
            val[j++] = '.';
            u32_str(ctcss_tone_table[ch.ctcss_rx_idx] % 10u, num);
            j = str_put(val, j, num);
        }
        val[j] = 0;
        th_draw_prop(sz, nx, (uint16_t)(y + th_h(sz) + 2u), val,
                     sel ? C_SEL_FG : TH_VALUE, bg);
        return;
    }

    list_name(k, name);
    list_value(k, val);

    /* Names in the size list are a notch smaller: they share the row with a
     * sample that may be much larger than the list's own text. */
    const uint8_t nsz = (bot_sel == BOT_TEXT && th_size[TH_EL_LIST] > TH_SZ_MIN)
                        ? (uint8_t)(th_size[TH_EL_LIST] - 1u)
                        : th_size[TH_EL_LIST];
    th_draw(nsz, X_M, y, name, fg, bg);

    /*
     * The value carries the colour, the name does not. Blue says "this is the
     * setting"; green says "and you changed it since you opened this menu",
     * which is what replaced the Save button that used to sit under it.
     *
     * In the text size list the value is a sample of the size itself, drawn at
     * that size, because a number tells you nothing about whether it is the
     * one you wanted.
     */
    uint8_t vl = 0; while (val[vl]) vl++;
    if (!vl)
        return;

    const uint8_t chg = (bot_sel == BOT_RADIO) &&
                        (radio_changed & (uint8_t)(1u << k));
    const uint16_t vc = chg ? (sel ? TH_CHANGED_INV : TH_CHANGED)
                            : (sel ? TH_VALUE_INV   : TH_VALUE);

    const uint8_t vsz = (bot_sel == BOT_TEXT && k < TH_EL_COUNT)
                        ? th_size[k] : th_size[TH_EL_LIST];
    /* Measured the way it is drawn: the cell based width overstates it and
     * pushed values off centre, and the period read as a full character. */
    uint16_t vx = (uint16_t)(LCD_WIDTH - 6 - th_text_w_prop(vsz, val));

    /* A big sample would sit off the top of its row otherwise. */
    uint16_t vy = y;
    /* th_h, not TH_H: TH_H takes an ELEMENT index and this is a SIZE. Passing
     * one for the other indexed past the end of th_size[] and returned
     * whatever followed it, which is what pushed every value half a line out
     * of its row. */
    if (th_h(vsz) > LIST_LINE) vy = (uint16_t)(y - (th_h(vsz) - LIST_LINE) / 2u);

    th_draw_prop(vsz, vx, vy, val, vc, bg);
}

static uint8_t list_first(void)
{
    const uint8_t n = list_count();
    uint8_t first = 0;

    if (n > LIST_ROWS) {
        if (item_sel >= LIST_ROWS) first = (uint8_t)(item_sel - LIST_ROWS + 1u);
        if (first + LIST_ROWS > n) first = (uint8_t)(n - LIST_ROWS);
    }
    return first;
}

static void draw_list(void)
{
    char title[20];
    uint8_t t = 0;
    const uint8_t n = list_count();
    const uint8_t first = list_first();

    lcd_fill_rect(0, Y_LIST, LCD_WIDTH, (uint16_t)(Y_BOTTOM - Y_LIST), BG);

    /*
     * A full width grey bar in the same face as the items. Small grey text
     * over the background read as a row with no value beside it; white was
     * legible but collided with the highlight, so two different things on
     * screen were white and only one meant "you are here".
     */
    if      (bot_sel == BOT_SCAN)  t = str_put(title, 0,
                                       (scan_mode == SCAN_MEM) ? "SCAN (CHANNEL)"
                                                               : "SCAN (VFO)");
    else if (bot_sel == BOT_LOCK)  t = str_put(title, 0, "LOCK");
    else if (bot_sel == BOT_TEXT)  t = str_put(title, 0, "TEXT SIZE");
    else if (bot_sel == BOT_ZONES) t = str_put(title, 0, "ZONES");
    else if (bot_sel == BOT_CHANS) t = str_put(title, 0, "CHANNELS");
    else if (bot_sel == BOT_RADIO) { t = str_put(title, 0, "RADIO ");
                                     title[t++] = (char)('A' + vfo_idx); }
    else                           t = str_put(title, 0, "MENU");
    title[t] = 0;

    if (!list_fullscreen()) {
        lcd_fill_rect(0, Y_LIST, LCD_WIDTH, LIST_HDR, C_HDR_BG);
        th_draw(th_size[TH_EL_LIST], X_M, (uint16_t)(Y_LIST + 2),
                title, C_TEXT, C_HDR_BG);
    }

    if (bot_sel == BOT_SCAN)       draw_scan_buttons();
    else if (bot_sel == BOT_RADIO) draw_radio_buttons();

    for (uint8_t r = 0; r < LIST_ROWS && (uint8_t)(first + r) < n; r++)
        draw_list_row((uint8_t)(first + r), first);

    /*
     * Both markers live in the header.
     *
     * The down one used to sit at the bottom right of the panel, which is
     * where the last row's value is: it landed on top of the text as a couple
     * of stray pixels over a letter, and read as a rendering fault rather than
     * as a marker.
     */
    font_draw_string(FONT_MEDIUM, (uint16_t)(LCD_WIDTH - 22),
                     (uint16_t)(Y_LIST + 4), first ? "^" : " ",
                     C_TEXT, C_HDR_BG);
    font_draw_string(FONT_MEDIUM, (uint16_t)(LCD_WIDTH - 12),
                     (uint16_t)(Y_LIST + 4),
                     ((uint8_t)(first + LIST_ROWS) < n) ? "v" : " ",
                     C_TEXT, C_HDR_BG);
}

/*
 * Move the highlight without repainting the panel.
 *
 * Falls back to a full draw only when the view actually scrolled, because
 * then every row moved and there is nothing to preserve.
 */
static void list_move(uint8_t from, uint8_t to)
{
    const uint8_t before = list_first();
    item_sel = to;
    if (list_first() != before) { draw_list(); return; }

    draw_list_row(from, before);
    draw_list_row(to, before);
}

static void repaint(void)
{
    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
    drawn_batt = 0xFF;

    draw_topbar();

    /* With a list open, only the radio you are on is drawn. The other two are
     * not information you need while changing a setting, and the space is
     * better spent on the list. */
    if (!expanded) {
        for (uint8_t k = 0; k < 3; k++) draw_radio_row(k);
    } else if (bot_sel == BOT_SCAN) {
        draw_scan_block();
        draw_scan_status(1);
    } else {
        /* Drawn in slot 0, not where it normally sits: radio C's own slot is
         * entirely under the list, which is why hiding the others looked like
         * it was not happening. Full size here because this list edits it. */
        row_compact = 1;
        draw_radio_row(vfo_idx);
        row_compact = 0;
    }

    /*
     * The action bar is hidden while the radio menu is open. MENU, SCAN and
     * LOCK are not reachable from there any more -- the arrows belong to the
     * list -- so drawing three things you cannot press to label keys that do
     * something else is worse than the space it costs.
     */
    /* Sections with their own button strip do not also get the action bar:
     * two rows of things to press, only one of which does anything here. */
    if (!(expanded && (bot_sel == BOT_TEXT || bot_sel == BOT_ZONES
                       || bot_sel == BOT_CHANS || bot_sel == BOT_RADIO)))
        draw_bottom();
    else
        lcd_fill_rect(0, Y_BOTTOM, LCD_WIDTH, BOTTOM_H, BG);

    if (expanded) draw_list();
    tune_current();
}

/* ---- actions and input ---- */

/*
 * One place that changes a setting, used by both OK and the knob.
 *
 * OK steps forward and wraps; the knob steps either way. Having OK and the knob
 * reach separate code is how the scan items ended up doing nothing from one of
 * them -- the value logic lived only in the OK path.
 *
 * Returns non-zero if the item was a value that changed, so the caller knows
 * whether to redraw the list or whether the item opened something instead.
 */
static uint8_t item_adjust(int8_t dir)
{
    if (bot_sel == BOT_LOCK)
        return 0;

    if (bot_sel == BOT_CHANS) {
        if (!item_sel) {
            chans_show_all = (uint8_t)(!chans_show_all);
            chans_base = 1;
            item_sel = 0;
            repaint();
            return 0;
        }
        return 0;                      /* the knob moves the list, see below */
    }

    if (bot_sel == BOT_TEXT) {
        if (item_sel >= TH_EL_COUNT) return 0;
        int8_t v = (int8_t)((int8_t)th_size[item_sel] + dir);
        if (v < TH_SZ_MIN) v = TH_SZ_MAX;
        if (v > TH_SZ_MAX) v = TH_SZ_MIN;
        th_size[item_sel] = (uint8_t)v;

        /* A size change moves everything, so redraw everything rather than
         * the list alone. Returning 0 stops the caller redrawing on top. */
        repaint();
        return 0;
    }

    if (bot_sel == BOT_RADIO) {
        switch (item_sel) {
        case R_TONE:
            tone_idx = (uint8_t)((tone_idx + TONE_COUNT + dir) % TONE_COUNT);
            break;
        case R_BW:   wide_v[vfo_idx] = (uint8_t)(!wide_v[vfo_idx]); break;
        case R_STEP:
            step_idx = (uint8_t)((step_idx + STEP_COUNT + dir) % STEP_COUNT);
            break;
        case R_CHANNEL:
            /* Free slots only when saving something new; anything at all when
             * updating, because you may be moving a channel deliberately. */
            save_ch = radio_is_update
                      ? next_stored_ch(save_ch, dir)
                      : next_free_ch(save_ch, dir);
            radio_changed |= (uint8_t)(1u << R_CHANNEL);
            return 1;

        case R_ZONE: {
            int16_t v = (int16_t)(save_zone + dir);
            if (v < 0) v = FLASH_ZONE_MAX;
            if (v > (int16_t)FLASH_ZONE_MAX) v = 0;
            save_zone = (uint8_t)v;
            radio_changed |= (uint8_t)(1u << R_ZONE);
            return 1;
        }

        case R_NAME: {
            /* The knob edits the character under the cursor; the keypad types.
             * Both are here so a name can be corrected without leaving. */
            char c = (save_cursor < save_len) ? save_name[save_cursor] : ' ';
            if (c < ' ' || c > 'Z') c = ' ';
            c = (char)(c + dir);
            if (c < ' ') c = 'Z';
            if (c > 'Z') c = ' ';
            save_name[save_cursor] = c;
            if (save_cursor >= save_len) save_len = (uint8_t)(save_cursor + 1u);
            save_name[save_len] = 0;
            radio_changed |= (uint8_t)(1u << R_NAME);
            return 1;
        }

        default: return 0;
        }
        /* Live: a tone you have to commit before hearing is a tone you cannot
         * tune by ear, which is the only way anyone actually finds one. */
        radio_changed |= (uint8_t)(1u << item_sel);
        apply_settings();
        return 1;
    }

    if (bot_sel == BOT_SCAN) {
        switch (item_sel) {
        case SC_TYPE:
            scan_type = (uint8_t)((scan_type + SCT_COUNT + dir) % SCT_COUNT);
            return 1;

        case SC_START:
        case SC_END: {
            const uint8_t end = (item_sel == SC_END);
            if (scan_mode == SCAN_MEM) {
                uint16_t *v = end ? &scan_ch_to : &scan_ch_from;
                *v = next_stored_ch(*v, dir);
            } else {
                uint32_t *v = end ? &scan_hz_to : &scan_hz_from;
                int32_t  nv = (int32_t)(*v / 1000ul) + dir * (int32_t)
                              (step_hz_table[step_idx] / 1000ul);
                if (nv < (int32_t)(VFO_MIN_HZ / 1000ul))
                    nv = (int32_t)(VFO_MIN_HZ / 1000ul);
                if (nv > (int32_t)(VFO_MAX_HZ / 1000ul))
                    nv = (int32_t)(VFO_MAX_HZ / 1000ul);
                *v = (uint32_t)nv * 1000ul;
            }
            return 1;
        }
        case SC_SPEED:
            scan_speed = (uint8_t)((scan_speed + 5u + dir) % 5u);
            return 1;
        case SC_PAUSE:
            if (dir > 0) scan_pause_s = (uint8_t)((scan_pause_s % 10u) + 1u);
            else         scan_pause_s = (uint8_t)(scan_pause_s > 1u
                                                  ? scan_pause_s - 1u : 10u);
            return 1;
        default: return 0;
        }
    }

    switch (item_sel) {
    case M_SQUELCH:
        if (dir > 0) cfg.squelch = (uint8_t)((cfg.squelch % 9u) + 1u);
        else         cfg.squelch = (uint8_t)(cfg.squelch > 1u
                                             ? cfg.squelch - 1u : 9u);
        break;
    case M_BACKLIGHT:
        cfg.backlight_idx = (uint8_t)((cfg.backlight_idx + BACKLIGHT_CHOICES
                                       + dir) % BACKLIGHT_CHOICES);
        break;
    default: return 0;
    }
    apply_settings();
    return 1;
}

static void item_activate(void)
{
    if (bot_sel == BOT_LOCK) {
        if (!keylock) {
            /* Lock, then leave. Staying in the LOCK list showed a menu whose
             * every entry was refused, with the radio itself off screen --
             * the one thing you would want to still be able to see. */
            keylock  = 1;
            expanded = 0;
            bot_sel  = BOT_MENU;
            item_sel = 0;
        }
        repaint();
        return;
    }

    if (bot_sel == BOT_TEXT) return;   /* the knob and arrows set sizes */

    if (bot_sel == BOT_MENU && item_sel == M_TEXTSIZE) {
        bot_sel  = BOT_TEXT;
        item_sel = 0;
        repaint();
        return;
    }

    if (bot_sel == BOT_MENU && item_sel == M_CHANNELS) {
        bot_sel  = BOT_CHANS;
        item_sel = 0;
        repaint();
        return;
    }

    if (bot_sel == BOT_CHANS) {
        if (!item_sel) { item_adjust(+1); return; }
        {
            const uint16_t c = chans_row_ch(item_sel);
            if (c) {
                /* Straight into the radio menu on that channel: it is the
                 * channel editor, and having a second one would be two places
                 * to fix every time a field changes.
                 *
                 * Remember where we came from. Finishing an edit dropped you
                 * on the main screen, so working through a list of channels
                 * meant walking back into the menu for every one of them. */
                const uint8_t was = item_sel;
                chans_return = 1;
                cur_ch  = c;
                op_mode = MODE_MEM;
                tune_current();
                radio_menu_open();
                item_sel = was;        /* restored on the way back */
                chans_row = was;
            }
        }
        return;
    }

    if (bot_sel == BOT_MENU && item_sel == M_ZONES) {
        bot_sel  = BOT_ZONES;
        item_sel = 0;
        repaint();
        return;
    }

    if (bot_sel == BOT_ZONES) {
        if (item_sel == FLASH_ZONE_MAX) {
            /* (NEW): the first slot with no name. A zone exists by having a
             * name, so adding one is naming an empty slot. */
            char nm[FLASH_ZONE_NAME_SIZE + 1];
            for (uint8_t k = 0; k < FLASH_ZONE_MAX; k++) {
                zone_name(k, nm);
                if (!nm[0]) { zone_edit_open(k); return; }
            }
            return;                      /* all ten in use */
        }
        if (item_sel == FLASH_ZONE_MAX + 1u) {
            zone_edit_open(0xFF);        /* 0xFF means the unassigned list */
            return;
        }
        zone_edit_open(item_sel);
        return;
    }

    if (bot_sel == BOT_RADIO) {
        /* OK on the name starts typing into it; everything else is set with
         * the knob or the arrows, and committing is the bottom bar. */
        if (item_sel == R_NAME) {
            radio_naming = 1;
            mt_key = 0xFF;
        }
        draw_list_row(item_sel, list_first());
        return;
    }

    if (bot_sel == BOT_SCAN) {
        switch (item_sel) {
        case SC_TYPE:
            break;

        default:
            /* OK does not change values. The knob and the arrows do, and
             * having a third control that only steps one way meant a value
             * could be nudged past what you wanted with no way back on the
             * key you were already holding. */
            break;
        }
        draw_topbar();
        draw_list();
        return;
    }

    item_adjust(+1);
    draw_topbar();
    draw_list();
}

void rung7_init(void)
{
    bot_sel = 0; expanded = 0; item_sel = 0;

    splash_show_with_delay(1000);

    channel_init();
    vfo_load_all();
    backlight_init((uint32_t)backlight_secs[cfg.backlight_idx] * 1000u);
    rxgate_init();

    repaint();
    dbg_puts("[RUNG7] ready\n");
}

/*
 * Direct entry from the number keys.
 *
 * In memory a channel number, in VFO a frequency in MHz. Digits accumulate and
 * apply when the field is full or when OK is pressed, and an idle timeout
 * abandons a half typed number rather than leaving the radio in a state you did
 * not ask for.
 *
 * The keypad map is the measured one in keypad.h: the constants are named for a
 * phone-style layout this radio does not have, so KEY_1 is 0, KEY_4 is 4, and
 * the digits are not contiguous.
 */
static int8_t key_to_digit(uint8_t key)
{
    switch (key) {
    case KEY_1: return 1;  case KEY_2: return 2;  case KEY_3: return 3;
    case KEY_4: return 4;  case KEY_5: return 5;  case KEY_6: return 6;
    case KEY_7: return 7;  case KEY_8: return 8;  case KEY_9: return 9;
    case KEY_0: return 0;
    default:    return -1;
    }
}

static uint8_t entry_width(void)
{
    if (entry_target == ENT_RADIO)
        return (op_mode == MODE_MEM) ? 3u : 6u;
    return (scan_mode == SCAN_MEM) ? 3u : 6u;
}

/*
 * The field as it currently reads, with untyped positions showing zero.
 *
 * Six digits for a frequency and the period put in for you, so 462.650 is
 * typed as six keys and nothing else. The previous form grew a number as you
 * typed, which meant the kHz digits could not be entered at all.
 */
/*
 * A channel number fills from the right, a frequency from the left.
 *
 * They are different kinds of number. "1" then OK means channel 1, the way it
 * does on every radio and every phone -- filling left to right made it 100.
 * A frequency is positional: the first digit you press is hundreds of MHz and
 * has to stay there.
 */
static void entry_text(char *out)
{
    const uint8_t w = entry_width();
    uint8_t i = 0;

    if (w == 3u) {
        i = str_put(out, 0, "CH ");
        /* Right justified: typed digits sit at the end, leading zeros ahead. */
        for (uint8_t k = 0; k < 3u; k++) {
            const uint8_t from_end = (uint8_t)(3u - k);
            out[i++] = (from_end <= entry_pos)
                       ? (char)('0' + entry_dig[3u - from_end])
                       : '0';
        }
    } else {
        for (uint8_t k = 0; k < 6u; k++) {
            out[i++] = (char)('0' + entry_dig[k]);
            if (k == 2u) out[i++] = '.';
        }
    }
    out[i] = 0;
}

static void entry_reset(void)
{
    for (uint8_t k = 0; k < 6u; k++) entry_dig[k] = 0;
    entry_pos = 0; entry_on = 0; entry_bad = 0; entry_timer = 0;
}

static uint32_t entry_number(void)
{
    uint32_t v = 0;
    for (uint8_t k = 0; k < entry_width(); k++) v = v * 10u + entry_dig[k];
    return v;
}

static void entry_redraw(void)
{
    if (entry_target == ENT_RADIO) draw_radio_row(vfo_idx);
    else                           draw_list();
}

/* Rejected: show the field in red for a moment and start over, rather than
 * silently keeping a number the radio will not accept. */
static void entry_reject(void)
{
    entry_bad = (uint8_t)(700u / TICK_DISPLAY_MS);
    entry_redraw();
}

static void entry_commit(void)
{
    const uint8_t  w = entry_width();
    const uint32_t v = entry_number();

    if (!entry_on) return;

    if (entry_target == ENT_RADIO) {
        if (w == 3u) {
            /* In range AND programmed. Sending the radio to an empty slot is
             * not a channel change, it is a silent radio with a number on it. */
            if (v < 1u || v > CHANNEL_COUNT) { entry_reject(); return; }
            if (ch_is_free((uint16_t)v))     { entry_reject(); return; }
            cur_ch = (uint16_t)v;
        } else {
            /* Six digits are MHz then kHz: 462650 is 462.650 MHz. */
            uint32_t hz = v * 1000ul;
            if (hz < VFO_MIN_HZ || hz > VFO_MAX_HZ) { entry_reject(); return; }
            vfo_hz[vfo_idx] = hz;
        }
        entry_reset();
        tune_current();
        repaint();
        return;
    }

    {
        const uint8_t end = (entry_target == ENT_SC_END);
        if (w == 3u) {
            channel_t ch;
            /* In range, but also programmed: a scan cannot stop on an empty
             * slot, so naming one is not a range the radio can honour. */
            if (v < 1u || v > CHANNEL_COUNT) { entry_reject(); return; }
            if (channel_load((uint16_t)(v - 1u), &ch) != 0 || !ch.rx_freq_hz) {
                entry_reject();
                return;
            }
            if (end) scan_ch_to = (uint16_t)v; else scan_ch_from = (uint16_t)v;
        } else {
            uint32_t hz = v * 1000ul;
            if (hz < VFO_MIN_HZ || hz > VFO_MAX_HZ) { entry_reject(); return; }
            if (end) scan_hz_to = hz; else scan_hz_from = hz;
        }
    }
    entry_reset();
    draw_list();
}

static void entry_digit(int8_t d)
{
    if (entry_bad) return;                 /* the red flash owns the field */

    if (!entry_on) {
        for (uint8_t k = 0; k < 6u; k++) entry_dig[k] = 0;
        entry_pos = 0;
        entry_on  = 1;
    }

    if (entry_width() == 3u) {
        /* Shift left and drop the new digit in at the end. */
        entry_dig[0] = entry_dig[1];
        entry_dig[1] = entry_dig[2];
        entry_dig[2] = (uint8_t)d;
        if (entry_pos < 3u) entry_pos++;
        entry_timer = 0;
        entry_redraw();
        return;
    }

    entry_dig[entry_pos++] = (uint8_t)d;
    entry_timer = 0;

    if (entry_pos >= entry_width()) entry_commit();
    else                            entry_redraw();
}

/*
 * The channel this radio would be written to.
 *
 * If the frequency is already stored somewhere, that slot: writing a second
 * copy of a channel you already have is never what "save" meant. Otherwise the
 * first empty slot, so the default answer is one you can accept without
 * hunting for a free number.
 */
static uint16_t save_target(uint32_t hz, uint8_t *is_update)
{
    uint16_t m = exact_channel(hz);
    if (m) { if (is_update) *is_update = 1; return m; }
    if (is_update) *is_update = 0;

    channel_t ch;
    for (uint16_t n = 1; n <= CHANNEL_COUNT; n++)
        if (channel_load((uint16_t)(n - 1), &ch) != 0 || !ch.rx_freq_hz)
            return n;
    return 1;
}

static void radio_menu_open(void)
{
    uint32_t hz = vfo_hz[vfo_idx];
    channel_t ch;

    if (op_mode == MODE_MEM && channel_load((uint16_t)(cur_ch - 1), &ch) == 0)
        hz = ch.rx_freq_hz;

    radio_changed   = 0;
    radio_focus_bot = 0;
    radio_btn       = 0;
    radio_naming    = 0;
    mt_key          = 0xFF;

    /*
     * What the buttons will offer.
     *
     * A channel exists if we are on one, or if the VFO matches one on every
     * setting -- which is why that match had to become exact. Editing a VFO
     * that is really a stored channel should update the channel, not offer to
     * save a duplicate of it.
     */
    {
        uint16_t m = (op_mode == MODE_MEM) ? cur_ch : exact_channel(hz);
        channel_t c;

        radio_is_update = (m != 0u);
        save_ch = m ? m : save_target(hz, 0);

        save_len = 0;
        save_name[0] = 0;
        if (m && channel_load((uint16_t)(m - 1u), &c) == 0)
            while (save_len < CHANNEL_NAME_LEN && c.name[save_len]) {
                save_name[save_len] = c.name[save_len];
                save_len++;
            }
        save_name[save_len] = 0;
        save_cursor = save_len ? (uint8_t)(save_len - 1u) : 0u;
        save_zone   = zone_of(save_ch);
    }

    bot_sel  = BOT_RADIO;
    expanded = 1;
    item_sel = 0;
    repaint();
}

static void radio_menu_close(void)
{
    radio_changed   = 0;
    radio_naming    = 0;
    radio_focus_bot = 0;

    /* Back to the channel list if that is where this was opened from. */
    if (chans_return) {
        chans_return = 0;
        del_arm      = 0;
        bot_sel      = BOT_CHANS;
        expanded     = 1;
        item_sel     = chans_row;
        tune_current();
        repaint();
        return;
    }
    bot_sel       = BOT_MENU;
    expanded      = 0;
    item_sel      = 0;
    tune_current();
    repaint();
}

/* ---- naming a channel -----------------------------------------------------
 *
 * Multi-tap, the way a phone keypad worked before predictive text.
 *
 * Press 2 for A, again for B, again for C. A different key settles the current
 * character and starts the next; so does a pause. That is the whole mechanism,
 * and it is the one anyone who has typed a name into a radio already knows.
 *
 * Not true T9 with a dictionary: a dictionary is the wrong tool for channel
 * names, which are call signs, repeater names and abbreviations rather than
 * words, and a predictor trained on English would fight every one of them.
 */

static const char *const mt_chars[10] = {
    "0",            /* 0 -- space is the star key, as it is on a phone */
    "-./&'1",       /* 1 -- the punctuation key, since it has no letters */
    "ABC2", "DEF3", "GHI4", "JKL5", "MNO6", "PQRS7", "TUV8", "WXYZ9",
};

#define MT_SETTLE_MS 900u


/* ---- the save screen ---- */

enum { SF_CHAN = 0, SF_NAME, SF_ZONE, SF_BUTTONS, SF_COUNT };

static uint8_t  save_open;
static uint8_t  save_field;
static uint8_t  save_btn;           /* 0 = SAVE, 1 = CANCEL */
static uint8_t  save_is_update;
static uint8_t  save_num[3];        /* digits typed into the channel field */
static uint8_t  save_num_len;

static uint8_t  zone_editing;       /* the zone name editor owns the screen */
static uint8_t  zone_edit_idx;

static uint8_t  save_confirm;       /* the overwrite question is up */
static uint16_t save_confirm_ch;
static uint8_t  save_confirm_btn;   /* 0 = overwrite, 1 = cancel */

static void draw_save_screen(void);

static uint8_t ch_is_free(uint16_t n)
{
    channel_t ch;
    return (channel_load((uint16_t)(n - 1u), &ch) != 0 || !ch.rx_freq_hz);
}

/*
 * The next slot with nothing in it.
 *
 * The knob only ever lands on free channels, so turning it cannot overwrite
 * anything. Typing a number can, and that is the path the confirmation exists
 * for: deliberate enough to be worth asking about, accidental enough to be
 * worth asking about.
 */
static uint16_t next_free_ch(uint16_t from, int8_t dir)
{
    uint16_t n = from;

    for (uint16_t tries = 0; tries < CHANNEL_COUNT; tries++) {
        if (dir > 0) n = (uint16_t)((n >= CHANNEL_COUNT) ? 1u : n + 1u);
        else         n = (uint16_t)((n <= 1u) ? CHANNEL_COUNT : n - 1u);
        if (ch_is_free(n)) return n;
    }
    return from;
}

static void mt_settle(void)
{
    if (mt_key == 0xFFu)
        return;
    mt_key = 0xFF;
    if (save_cursor + 1u < CHANNEL_NAME_LEN) save_cursor++;
    if (save_cursor >= save_len) save_len = (uint8_t)(save_cursor + 1u);
}

static void mt_press(uint8_t d)
{
    const char *set = mt_chars[d];
    uint8_t n = 0; while (set[n]) n++;

    if (mt_key == d && mt_timer) {
        mt_idx = (uint8_t)((mt_idx + 1u) % n);
    } else {
        mt_settle();
        mt_key = d;
        mt_idx = 0;
    }

    char c = set[mt_idx];
    if (mt_lower && c >= 'A' && c <= 'Z') c = (char)(c + 32);

    save_name[save_cursor] = c;
    if (save_cursor >= save_len) save_len = (uint8_t)(save_cursor + 1u);
    save_name[save_len] = 0;
    mt_timer = (uint16_t)(MT_SETTLE_MS / TICK_DISPLAY_MS);
}

/* Put a character in without cycling: the star key's space, and anything else
 * that is one key one character. */
static void mt_put(char c)
{
    mt_settle();
    save_name[save_cursor] = c;
    if (save_cursor >= save_len) save_len = (uint8_t)(save_cursor + 1u);
    save_name[save_len] = 0;
    mt_key = 0xFF;
    if (save_cursor + 1u < CHANNEL_NAME_LEN) save_cursor++;
    if (save_cursor >= save_len) save_len = (uint8_t)(save_cursor + 1u);
    save_name[save_len] = 0;
}

/*
 * Backspace.
 *
 * There was no way to remove a character at all, which made a typo mean
 * starting the name again. Deletes the one before the cursor, or the one under
 * it when the cursor is already at the start.
 */
static void mt_delete(void)
{
    mt_key = 0xFF;
    mt_timer = 0;

    if (!save_len)
        return;

    uint8_t at = save_cursor;
    if (at && at >= save_len) at = (uint8_t)(save_len - 1u);
    else if (at) at--;

    for (uint8_t k = at; k + 1u < save_len; k++)
        save_name[k] = save_name[k + 1u];

    save_len--;
    save_name[save_len] = 0;
    if (save_cursor > at) save_cursor = at;
    if (save_cursor > save_len) save_cursor = save_len;
}

/*
 * Open the editor on a channel that already exists, from somewhere that knows
 * which one. Used by the zone editor, which is a list of channels and whose
 * whole purpose is getting into one of them.
 */
static void save_screen_open_for(uint16_t ch_num)
{
    channel_t ch;

    save_ch        = ch_num;
    save_is_update = 1;

    save_len = 0;
    save_name[0] = 0;
    if (channel_load((uint16_t)(ch_num - 1u), &ch) == 0)
        while (save_len < CHANNEL_NAME_LEN && ch.name[save_len]) {
            save_name[save_len] = ch.name[save_len];
            save_len++;
        }
    save_name[save_len] = 0;

    save_zone    = zone_of(ch_num);
    save_cursor  = save_len ? (uint8_t)(save_len - 1u) : 0u;
    save_field   = SF_ZONE;            /* the reason you came here */
    save_btn     = 0;
    save_num_len = 0;
    save_confirm = 0;
    mt_key       = 0xFF;
    save_open    = 1;
    draw_save_screen();
}

static void radio_commit(uint16_t to_ch)
{
    channel_t ch;
    uint32_t  hz = vfo_hz[vfo_idx];

    if (op_mode == MODE_MEM && channel_load((uint16_t)(cur_ch - 1), &ch) == 0)
        hz = ch.rx_freq_hz;

    if (channel_load((uint16_t)(to_ch - 1u), &ch) != 0) {
        /* Build a record rather than zeroing one: zero is a valid CTCSS index,
         * so a blanked record would silently carry tone 0. */
        ch.tx_power     = 0;
        ch.modulation   = 0;
        ch.ctcss_tx_idx = 0xFF;
        ch.ctcss_rx_idx = 0xFF;
        ch.dcs_tx_idx   = 0xFF;
        ch.dcs_rx_idx   = 0xFF;
        ch.scrambler    = 0;
        ch.scan_add     = 1;
        ch.squelch      = cfg.squelch;
    }

    ch.rx_freq_hz = hz;
    ch.tx_freq_hz = hz;
    ch.bandwidth  = wide_v[vfo_idx];
    ch.ctcss_rx_idx = tone_idx ? (uint8_t)(tone_idx - 1u) : 0xFF;
    ch.ctcss_tx_idx = ch.ctcss_rx_idx;

    for (uint8_t k = 0; k <= CHANNEL_NAME_LEN; k++)
        ch.name[k] = (k < save_len) ? save_name[k] : 0;

    channel_save((uint16_t)(to_ch - 1u), &ch);
    exact_channel(0);                  /* the match cache is now stale */

    if (save_zone != zone_of(to_ch))
        zone_set(to_ch, save_zone);

    cur_ch  = to_ch;
    op_mode = MODE_MEM;
}

/*
 * Copy this channel to a free slot under a distinct name.
 *
 * The number in brackets is not decoration: two channels with the same name in
 * a list of 990 are indistinguishable, and a copy exists precisely so you can
 * vary one of them. Counts up until it finds a suffix nothing else is using.
 */
static void radio_copy(void)
{
    channel_t ch;
    const uint16_t dest = ch_is_free(save_ch) ? save_ch
                                              : next_free_ch(save_ch, +1);
    uint8_t base = save_len;
    char    orig[CHANNEL_NAME_LEN + 1];

    for (uint8_t k = 0; k <= save_len; k++) orig[k] = save_name[k];

    for (uint8_t n = 2; n < 100u; n++) {
        char num[8];
        uint8_t i = base;

        /* Trim the name so the suffix always fits, rather than losing it. */
        while (i > 0 && (uint8_t)(i + 4u) > CHANNEL_NAME_LEN) i--;

        u32_str(n, num);
        save_name[i++] = ' ';
        save_name[i++] = '(';
        for (uint8_t k = 0; num[k] && i < CHANNEL_NAME_LEN; k++)
            save_name[i++] = num[k];
        if (i < CHANNEL_NAME_LEN) save_name[i++] = ')';
        save_name[i] = 0;
        save_len = i;

        /* Is that name already taken? */
        uint8_t taken = 0;
        for (uint16_t c = 1; c <= CHANNEL_COUNT && !taken; c++) {
            if (channel_load((uint16_t)(c - 1u), &ch) != 0) continue;
            uint8_t same = 1;
            for (uint8_t k = 0; k < CHANNEL_NAME_LEN; k++) {
                const char a = (k < save_len) ? save_name[k] : 0;
                const char b = ch.name[k];
                if (a != b) { same = 0; break; }
            }
            taken = same;
        }
        if (!taken)
            break;

        for (uint8_t k = 0; k <= base; k++) save_name[k] = orig[k];
        save_len = base;
    }

    save_ch = dest;
    radio_is_update = 1;
    radio_commit(dest);
}

static void draw_confirm(void)
{
    char buf[40], num[12];
    uint8_t i;
    const uint16_t y = (uint16_t)(LCD_HEIGHT / 2u - 60u);

    lcd_fill_rect(10, y, (uint16_t)(LCD_WIDTH - 20), 130, BG);
    lcd_fill_rect(10, y, (uint16_t)(LCD_WIDTH - 20), 2, C_TEXT);
    lcd_fill_rect(10, (uint16_t)(y + 128), (uint16_t)(LCD_WIDTH - 20), 2, C_TEXT);
    lcd_fill_rect(10, y, 2, 130, C_TEXT);
    lcd_fill_rect((uint16_t)(LCD_WIDTH - 12), y, 2, 130, C_TEXT);

    i = str_put(buf, 0, "CH ");
    u32_str(save_confirm_ch, num);
    i = str_put(buf, i, num);
    i = str_put(buf, i, " is already");
    buf[i] = 0;
    th_draw(4, 20, (uint16_t)(y + 14), buf, C_TEXT, BG);
    th_draw(4, 20, (uint16_t)(y + 36), "set. Overwrite it?", C_TEXT, BG);

    static const char *btn[2] = { "OVERWRITE", "CANCEL" };
    for (uint8_t k = 0; k < 2u; k++) {
        const uint8_t  sel = (k == save_confirm_btn);
        const uint16_t by  = (uint16_t)(y + 66 + k * 28);
        lcd_fill_rect(18, by, (uint16_t)(LCD_WIDTH - 36), 26,
                      sel ? C_SEL_BG : BG);
        th_draw(4, 26, (uint16_t)(by + 4), btn[k],
                sel ? C_SEL_FG : C_TEXT, sel ? C_SEL_BG : BG);
    }
}

/*
 * The screen itself.
 *
 * Two fields and two buttons, because that is the whole of the decision: which
 * slot, what to call it, and whether you meant it.
 *
 * Drawn in pieces. Repainting the screen on every keystroke is the same
 * flicker the menus had, and typing a name is where you notice it most --
 * twelve characters is twelve full repaints.
 */
#define SAVE_SZ    6                       /* 13 x 24 */
#define SAVE_Y0    46u
#define SAVE_NX    80u

static uint16_t save_line_h(void) { return (uint16_t)(th_h(SAVE_SZ) + 6u); }
static uint16_t save_pitch(void)  { return (uint16_t)(th_h(SAVE_SZ) + 14u); }

static void draw_save_chan(void)
{
    char buf[24], num[12];
    uint8_t i = 0;
    const uint8_t  sel = (save_field == SF_CHAN);
    const uint16_t bg  = sel ? C_SEL_BG : BG;

    lcd_fill_rect(0, SAVE_Y0, LCD_WIDTH, save_line_h(), bg);
    th_draw(SAVE_SZ, X_M, (uint16_t)(SAVE_Y0 + 3), "CH",
            sel ? C_SEL_FG : C_TEXT, bg);

    if (save_num_len) {
        for (uint8_t k = 0; k < save_num_len; k++)
            buf[i++] = (char)('0' + save_num[k]);
        buf[i++] = '_';
    } else {
        u32_str(save_ch, num);
        i = str_put(buf, i, num);
    }
    buf[i] = 0;
    th_draw(SAVE_SZ, SAVE_NX, (uint16_t)(SAVE_Y0 + 3), buf,
            sel ? TH_VALUE_INV : TH_VALUE, bg);

    if (!save_num_len && !ch_is_free(save_ch))
        th_draw(2, 170, (uint16_t)(SAVE_Y0 + 8), "in use",
                sel ? C_SEL_FG : C_DIM, bg);
}

static void draw_save_name(void)
{
    const uint16_t y   = (uint16_t)(SAVE_Y0 + save_pitch());
    const uint8_t  sel = (save_field == SF_NAME);
    const uint16_t bg  = sel ? C_SEL_BG : BG;
    const uint8_t  cw  = th_w(SAVE_SZ);

    lcd_fill_rect(0, y, LCD_WIDTH, save_line_h(), bg);
    th_draw(SAVE_SZ, X_M, (uint16_t)(y + 3), "NAME",
            sel ? C_SEL_FG : C_TEXT, bg);

    for (uint8_t k = 0; k < CHANNEL_NAME_LEN; k++) {
        char one[2] = { (k < save_len && save_name[k]) ? save_name[k] : ' ', 0 };
        const uint8_t  cur  = sel && (k == save_cursor);
        const uint16_t cbg  = cur ? C_SEL_FG : bg;
        const uint16_t cfgc = cur ? C_SEL_BG : (sel ? TH_VALUE_INV : TH_VALUE);

        if ((uint16_t)(SAVE_NX + (k + 1u) * cw) > LCD_WIDTH)
            break;
        th_draw(SAVE_SZ, (uint16_t)(SAVE_NX + k * cw), (uint16_t)(y + 3),
                one, cfgc, cbg);
    }
}

static void draw_save_zone(void)
{
    char buf[FLASH_ZONE_NAME_SIZE + 4];
    const uint16_t y   = (uint16_t)(SAVE_Y0 + 2u * save_pitch());
    const uint8_t  sel = (save_field == SF_ZONE);
    const uint16_t bg  = sel ? C_SEL_BG : BG;

    lcd_fill_rect(0, y, LCD_WIDTH, save_line_h(), bg);
    th_draw(SAVE_SZ, X_M, (uint16_t)(y + 3), "ZONE",
            sel ? C_SEL_FG : C_TEXT, bg);

    if (save_zone) zone_name((uint8_t)(save_zone - 1u), buf);
    else           str_put(buf, 0, "none");
    if (!buf[0])   str_put(buf, 0, "- empty -");

    th_draw(SAVE_SZ, SAVE_NX, (uint16_t)(y + 3), buf,
            sel ? TH_VALUE_INV : TH_VALUE, bg);
}

static void draw_save_buttons(void)
{
    static const char *btn[2] = { "SAVE", "CANCEL" };
    const uint16_t cell = (uint16_t)(LCD_WIDTH / 2u);

    for (uint8_t k = 0; k < 2u; k++) {
        const uint8_t  sel = (save_field == SF_BUTTONS) && (k == save_btn);
        const uint16_t x   = (uint16_t)(k * cell);
        const uint16_t tw  = th_text_w(SAVE_SZ, btn[k]);

        lcd_fill_rect(x, Y_BOTTOM, cell, BOTTOM_H, sel ? C_SEL_BG : BG);
        th_draw(SAVE_SZ, (uint16_t)(x + (cell - tw) / 2u),
                (uint16_t)(Y_BOTTOM + 3), btn[k],
                sel ? C_SEL_FG : C_TEXT, sel ? C_SEL_BG : BG);
    }
}

static void draw_save_screen(void)
{
    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);

    lcd_fill_rect(0, 0, LCD_WIDTH, 32, C_HDR_BG);
    th_draw(SAVE_SZ, X_M, 4,
            save_is_update ? "UPDATE CHANNEL" : "SAVE CHANNEL",
            C_TEXT, C_HDR_BG);

    draw_save_chan();
    draw_save_name();
    draw_save_zone();

    /* What the keypad does here, because multi-tap is only obvious once you
     * already know that is what it is. */
    th_draw(2, X_M, (uint16_t)(SAVE_Y0 + 3u * save_pitch() + 4u),
            "Keys type, again cycles. * space", C_DIM, BG);
    th_draw(2, X_M, (uint16_t)(SAVE_Y0 + 3u * save_pitch() + 22u),
            "# case, V/M delete, arrows move", C_DIM, BG);

    draw_save_buttons();

    if (save_confirm)
        draw_confirm();
}

/* The three fields that can hold the highlight, refreshed together when the
 * highlight moves and individually when only their own content changes. */
static void draw_save_fields(void)
{
    draw_save_chan();
    draw_save_name();
    draw_save_zone();
    draw_save_buttons();
}

/* ---- the zone editor ----------------------------------------------------
 *
 * A delete button, the name, and the channels in the zone.
 *
 * The channel list is the point of it. A zone is a grouping and nothing else,
 * so the only things you can do to one are rename it, remove it, or change
 * what is in it -- and the last of those is done by opening a channel from
 * here and changing its zone, which is why OK on a channel goes to the channel
 * editor and comes back here rather than to wherever you started.
 *
 * zone_edit_idx of 0xFF is the unassigned list: no name, no delete, just the
 * channels that are not in any zone.
 */

#define ZE_DELETE  0
#define ZE_NAME    1
#define ZE_FIRST   2            /* first channel row */

static uint8_t  ze_sel;
static uint8_t  ze_naming;      /* the name row is being typed into */
static uint16_t ze_chans[64];   /* what fits on a screen, with room to scroll */
static uint8_t  ze_count;
static uint8_t  ze_first;       /* scroll offset into ze_chans */
static uint8_t  ze_return;      /* the channel editor should come back here */

static void draw_zone_edit(void);

static uint8_t ze_is_unassigned(void)
{
    return (zone_edit_idx == 0xFFu);
}

static void ze_collect(void)
{
    const uint8_t want = ze_is_unassigned() ? 0u : (uint8_t)(zone_edit_idx + 1u);

    zone_map_load();
    ze_count = 0;

    for (uint16_t c = 0; c < CHANNEL_COUNT && ze_count < 64u; c++) {
        if (zone_map[c] != want)
            continue;
        /* An empty slot is not a channel, whatever the map says about it. */
        if (ch_is_free((uint16_t)(c + 1u)))
            continue;
        ze_chans[ze_count++] = (uint16_t)(c + 1u);
    }
}

static uint8_t ze_rows(void)
{
    return (uint8_t)(ZE_FIRST + ze_count);
}

/* How many channel rows fit under the two fixed ones. */
static uint8_t ze_visible(void)
{
    const uint16_t top = (uint16_t)(SAVE_Y0 + 2u * save_pitch());
    const uint16_t h   = (uint16_t)(Y_BOTTOM - top);
    const uint16_t ln  = (uint16_t)(th_h(SAVE_SZ) + 4u);
    return (uint8_t)(ln ? (h / ln) : 1u);
}

static void ze_commit_name(void)
{
    if (ze_is_unassigned())
        return;

    while (save_len && (save_name[save_len - 1u] == ' ' ||
                        !save_name[save_len - 1u]))
        save_len--;
    save_name[save_len] = 0;
    zone_name_set(zone_edit_idx, save_name);
}

static void draw_zone_edit(void)
{
    char buf[40], num[12];
    uint8_t i;
    const uint8_t  cw = th_w(SAVE_SZ);
    const uint16_t ln = (uint16_t)(th_h(SAVE_SZ) + 4u);

    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
    lcd_fill_rect(0, 0, LCD_WIDTH, 32, C_HDR_BG);

    if (ze_is_unassigned()) {
        str_put(buf, 0, "UNASSIGNED");
    } else {
        i = str_put(buf, 0, "ZONE ");
        u32_str((uint32_t)(zone_edit_idx + 1u), num);
        i = str_put(buf, i, num);
        buf[i] = 0;
    }
    th_draw(SAVE_SZ, X_M, 4, buf, C_TEXT, C_HDR_BG);

    /* Delete, at the top where a destructive thing is visible rather than
     * buried under a list you have to scroll past. */
    {
        const uint8_t  sel = (ze_sel == ZE_DELETE) && !ze_is_unassigned();
        const uint16_t bg  = sel ? C_SEL_BG : BG;
        lcd_fill_rect(0, SAVE_Y0, LCD_WIDTH, (uint16_t)(th_h(SAVE_SZ) + 6u), bg);
        if (!ze_is_unassigned())
            th_draw(SAVE_SZ, X_M, (uint16_t)(SAVE_Y0 + 3), "DELETE ZONE",
                    sel ? C_BATT_LOW : C_BATT_LOW, bg);
    }

    /* Name. */
    {
        const uint16_t y   = (uint16_t)(SAVE_Y0 + save_pitch());
        const uint8_t  sel = (ze_sel == ZE_NAME) && !ze_is_unassigned();
        const uint16_t bg  = sel ? C_SEL_BG : BG;

        lcd_fill_rect(0, y, LCD_WIDTH, (uint16_t)(th_h(SAVE_SZ) + 6u), bg);
        if (!ze_is_unassigned()) {
            th_draw(SAVE_SZ, X_M, (uint16_t)(y + 3), "NAME",
                    sel ? C_SEL_FG : C_TEXT, bg);

            for (uint8_t k = 0; k < FLASH_ZONE_NAME_SIZE; k++) {
                char one[2] = { (k < save_len && save_name[k]) ? save_name[k]
                                                              : ' ', 0 };
                const uint8_t cur = ze_naming && (k == save_cursor);
                if ((uint16_t)(SAVE_NX + (k + 1u) * cw) > LCD_WIDTH)
                    break;
                th_draw(SAVE_SZ, (uint16_t)(SAVE_NX + k * cw),
                        (uint16_t)(y + 3), one,
                        cur ? bg : (sel ? TH_VALUE_INV : TH_VALUE),
                        cur ? (sel ? C_SEL_FG : C_TEXT) : bg);
            }
        }
    }

    /* The channels in it. */
    {
        const uint16_t top = (uint16_t)(SAVE_Y0 + 2u * save_pitch());
        const uint8_t  vis = ze_visible();
        channel_t ch;

        if (!ze_count) {
            th_draw(2, X_M, (uint16_t)(top + 4), "no channels", C_DIM, BG);
        }

        for (uint8_t r = 0; r < vis && (uint8_t)(ze_first + r) < ze_count; r++) {
            const uint8_t  k   = (uint8_t)(ze_first + r);
            const uint8_t  sel = (ze_sel == (uint8_t)(ZE_FIRST + k));
            const uint16_t y   = (uint16_t)(top + r * ln);
            const uint16_t bg  = sel ? C_SEL_BG : BG;

            lcd_fill_rect(0, y, LCD_WIDTH, ln, bg);

            i = 0;
            u32_str(ze_chans[k], num);
            i = str_put(buf, i, num);
            i = str_put(buf, i, "  ");
            if (channel_load((uint16_t)(ze_chans[k] - 1u), &ch) == 0)
                for (uint8_t c = 0; ch.name[c] && i < (uint8_t)(sizeof buf - 2); c++)
                    buf[i++] = ch.name[c];
            buf[i] = 0;

            th_draw(SAVE_SZ, X_M, (uint16_t)(y + 2), buf,
                    sel ? C_SEL_FG : C_TEXT, bg);
        }
    }
}

static void zone_edit_open(uint8_t idx)
{
    char cur[FLASH_ZONE_NAME_SIZE + 1];

    zone_edit_idx = idx;

    if (!ze_is_unassigned()) {
        zone_name(idx, cur);
        save_len = 0;
        while (save_len < FLASH_ZONE_NAME_SIZE && cur[save_len]) {
            save_name[save_len] = cur[save_len];
            save_len++;
        }
        save_name[save_len] = 0;
        save_cursor = save_len ? (uint8_t)(save_len - 1u) : 0u;
    }

    ze_collect();
    ze_sel    = ze_is_unassigned() ? ZE_FIRST : ZE_NAME;
    ze_first  = 0;
    ze_naming = 0;
    mt_key    = 0xFF;
    zone_editing = 1;
    save_open    = 1;               /* the same event routing serves both */
    draw_zone_edit();
}

static void ze_scroll_to(uint8_t sel)
{
    const uint8_t vis = ze_visible();

    if (sel < ZE_FIRST)
        return;
    {
        const uint8_t k = (uint8_t)(sel - ZE_FIRST);
        if (k < ze_first)                 ze_first = k;
        else if (k >= (uint8_t)(ze_first + vis))
            ze_first = (uint8_t)(k - vis + 1u);
    }
}

static uint8_t zone_edit_key(uint8_t key)
{
    /* Typing goes to the name only while the name row has the highlight. */
    if (ze_naming) {
        switch (key) {
        case KEY_STAR:   mt_put(' ');   break;
        case KEY_HASH:   mt_lower = (uint8_t)(!mt_lower); break;
        case KEY_D_BAND: mt_delete(); break;

        case KEY_C4R2:
        case KEY_C4R3: {
            const int8_t d = (key == KEY_C4R3) ? 1 : -1;
            mt_settle();
            if (d > 0) {
                if (save_cursor + 1u < FLASH_ZONE_NAME_SIZE &&
                    save_cursor + 1u <= save_len)
                    save_cursor++;
            } else if (save_cursor) {
                save_cursor--;
            }
            break;
        }

        case KEY_C4R0:
        case KEY_C4R1:
        case KEY_C_MENU:
            /* Leaving the name writes it, which is what makes arrowing away
             * or pressing OK both mean "that is the name now". */
            mt_settle();
            ze_commit_name();
            ze_naming = 0;
            if (key == KEY_C4R1) ze_sel = ZE_FIRST;
            break;

        case KEY_B_SCAN:
            ze_naming = 0;
            break;

        default: {
            const int8_t d = key_to_digit(key);
            if (d >= 0) mt_press((uint8_t)d);
            break;
        }
        }
        draw_zone_edit();
        return 1;
    }

    switch (key) {
    case KEY_C4R0:
        if (ze_sel) ze_sel--;
        if (ze_is_unassigned() && ze_sel < ZE_FIRST) ze_sel = ZE_FIRST;
        ze_scroll_to(ze_sel);
        break;

    case KEY_C4R1:
        if (ze_sel + 1u < ze_rows()) ze_sel++;
        ze_scroll_to(ze_sel);
        break;

    case KEY_C_MENU:
        if (ze_sel == ZE_DELETE && !ze_is_unassigned()) {
            zone_delete(zone_edit_idx);
            zone_editing = 0;
            save_open    = 0;
            repaint();
            return 1;
        }
        if (ze_sel == ZE_NAME && !ze_is_unassigned()) {
            ze_naming = 1;
            mt_key = 0xFF;
            break;
        }
        if (ze_sel >= ZE_FIRST) {
            const uint8_t k = (uint8_t)(ze_sel - ZE_FIRST);
            if (k < ze_count) {
                /* Into the channel editor, and back here when it is done. */
                ze_return = 1;
                zone_editing = 0;
                save_screen_open_for(ze_chans[k]);
                return 1;
            }
        }
        break;

    case KEY_B_SCAN:
        zone_editing = 0;
        save_open    = 0;
        repaint();
        return 1;

    default:
        break;
    }
    draw_zone_edit();
    return 1;
}

/* Returns non-zero if the event was consumed. *//* Returns non-zero if the event was consumed. */
static uint8_t save_screen_key(uint8_t key)
{
    if (save_confirm) {
        switch (key) {
        case KEY_C4R0: case KEY_C4R1:
            save_confirm_btn = (uint8_t)(!save_confirm_btn);
            draw_confirm();
            break;
        case KEY_C_MENU:
            if (save_confirm_btn == 0) save_ch = save_confirm_ch;
            save_confirm = 0;
            save_num_len = 0;
            draw_save_screen();
            break;
        case KEY_B_SCAN:
            save_confirm = 0;
            save_num_len = 0;
            draw_save_screen();
            break;
        default: break;
        }
        return 1;
    }

    switch (key) {
    case KEY_C4R0:                                   /* up */
        if (save_field) save_field--;
        else            save_field = SF_BUTTONS;
        mt_settle();
        save_num_len = 0;
        draw_save_fields();
        return 1;

    case KEY_C4R1:                                   /* down */
        save_field = (uint8_t)((save_field + 1u) % SF_COUNT);
        mt_settle();
        save_num_len = 0;
        draw_save_fields();
        return 1;

    case KEY_C4R2:                                   /* left */
    case KEY_C4R3: {
        const int8_t d = (key == KEY_C4R3) ? 1 : -1;
        if (save_field == SF_NAME) {
            /* Movement only, never insertion. Extending the name by arrowing
             * past its end put blanks in it, so a name grew invisible trailing
             * spaces just from moving the cursor around. */
            mt_settle();
            if (d > 0) {
                if (save_cursor + 1u < CHANNEL_NAME_LEN &&
                    save_cursor + 1u <= save_len)
                    save_cursor++;
            } else if (save_cursor) {
                save_cursor--;
            }
            draw_save_name();
        } else if (save_field == SF_ZONE) {
            int16_t v = (int16_t)(save_zone + d);
            if (v < 0) v = FLASH_ZONE_MAX;
            if (v > (int16_t)FLASH_ZONE_MAX) v = 0;
            save_zone = (uint8_t)v;
            draw_save_zone();
        } else if (save_field == SF_BUTTONS) {
            save_btn = (uint8_t)(!save_btn);
            draw_save_buttons();
        }
        return 1;
    }

    case KEY_C_MENU:
        if (save_field == SF_BUTTONS) {
            if (save_btn == 0) radio_commit(save_ch);
            if (ze_return) {
                /* Came from the zone editor, so go back to it rather than to
                 * the radio: the list you were working through is the thing
                 * you are still working through. */
                ze_return = 0;
                zone_edit_open(zone_edit_idx);
                return 1;
            }
            save_open = 0;
            radio_menu_close();
        } else {
            save_field = SF_BUTTONS;
            save_btn   = 0;
            mt_settle();
            draw_save_fields();
        }
        return 1;

    case KEY_B_SCAN:
        if (ze_return) {
            ze_return = 0;
            zone_edit_open(zone_edit_idx);
            return 1;
        }
        save_open = 0;
        radio_menu_close();
        return 1;

    case KEY_STAR:
        if (save_field == SF_NAME) { mt_put(' '); draw_save_name(); }
        return 1;

    case KEY_HASH:
        if (save_field == SF_NAME) { mt_lower = (uint8_t)(!mt_lower);
                                     draw_save_name(); }
        return 1;

    case KEY_D_BAND:
        if (save_field == SF_NAME) { mt_delete(); draw_save_name(); }
        return 1;

    default: {
        const int8_t d = key_to_digit(key);
        if (d < 0)
            return 1;

        if (save_field == SF_NAME) {
            mt_press((uint8_t)d);
            draw_save_name();
            return 1;
        }

        /*
         * Typing a channel number. Three digits, then it either takes or it
         * asks: the knob cannot land on an occupied slot, so this is the only
         * way to reach one and the only place the question belongs.
         */
        if (save_num_len >= 3u) save_num_len = 0;
        save_num[save_num_len++] = (uint8_t)d;

        if (save_num_len == 3u) {
            uint16_t v = (uint16_t)(save_num[0] * 100u + save_num[1] * 10u
                                    + save_num[2]);
            save_num_len = 0;
            if (v >= 1u && v <= CHANNEL_COUNT) {
                if (ch_is_free(v) || v == save_ch) {
                    save_ch = v;
                } else {
                    save_confirm     = 1;
                    save_confirm_ch  = v;
                    save_confirm_btn = 1;      /* default to not overwriting */
                }
            }
        }
        draw_save_chan();
        if (save_confirm) draw_confirm();
        return 1;
    }
    }
}

/* The knob, which means something different in each field. */
static void save_screen_knob(int32_t n)
{
    const int8_t d = (n > 0) ? 1 : -1;
    int32_t steps = (n > 0) ? n : -n;

    if (save_confirm) {
        save_confirm_btn = (uint8_t)(!save_confirm_btn);
        draw_confirm();
        return;
    }

    while (steps--) {
        if (save_field == SF_CHAN) {
            save_ch = next_free_ch(save_ch, d);
        } else if (save_field == SF_ZONE) {
            int16_t v = (int16_t)(save_zone + d);
            if (v < 0) v = FLASH_ZONE_MAX;
            if (v > (int16_t)FLASH_ZONE_MAX) v = 0;
            save_zone = (uint8_t)v;
        } else if (save_field == SF_NAME) {
            /* Cycle the character under the cursor, for the ones the keypad
             * does not reach and for small corrections. */
            char c = (save_cursor < save_len) ? save_name[save_cursor] : ' ';
            if (c < ' ' || c > 'Z') c = ' ';
            c = (char)(c + d);
            if (c < ' ') c = 'Z';
            if (c > 'Z') c = ' ';
            save_name[save_cursor] = c;
            if (save_cursor >= save_len) save_len = (uint8_t)(save_cursor + 1u);
            save_name[save_len] = 0;
            mt_key = 0xFF;
        } else {
            save_btn = (uint8_t)(!save_btn);
        }
    }

    if (save_field == SF_CHAN)      draw_save_chan();
    else if (save_field == SF_NAME) draw_save_name();
    else if (save_field == SF_ZONE) draw_save_zone();
    else                            draw_save_buttons();
}

void rung7_display(void)
{
    static uint16_t back_held;

    /*
     * Detents are summed across the frame and applied once, rather than one
     * redraw per detent.
     *
     * Drawing a row takes longer than a detent does at speed, so the queue ran
     * behind the knob: you stopped where you wanted and the display carried on
     * without you for another half second, then sat somewhere you had already
     * passed. Summing means the screen shows where the knob is now, and stops
     * the moment the knob does. It also gives a fast spin a longer reach for
     * free, which is what a fast spin is asking for.
     */
    /*
     * A signal wakes the screen.
     *
     * The backlight timeout only ever counted from the last thing the user
     * did, so a radio sitting quietly went dark and then stayed dark through
     * an entire conversation -- the one time you most want to see which radio
     * is talking and on what. Poked on the rising edge only, so a long over
     * does not hold the light on indefinitely afterwards: the timeout starts
     * again from the moment the signal arrives.
     */
    {
        static uint8_t rx_was_open;
        const uint8_t rx_open = rxgate_is_open();

        if (rx_open && !rx_was_open)
            backlight_poke();
        rx_was_open = rx_open;
    }

    int32_t knob = 0;

    event_t ev;
    while (event_poll(&ev)) {
        /*
         * The save screen owns the whole display while it is up, so events go
         * to it and nothing else runs. Letting the normal handlers see them as
         * well is how a key ends up doing two things at once.
         */
        if (save_open) {
            backlight_poke();
            if (ev.type == EVT_KEY_PRESS) {
                if (zone_editing) zone_edit_key((uint8_t)ev.param);
                else              save_screen_key((uint8_t)ev.param);
            } else if (ev.type == EVT_ENCODER_CW ||
                       ev.type == EVT_ENCODER_CCW) {
                const int8_t d = (ev.type == EVT_ENCODER_CW) ? +1 : -1;
                if (zone_editing) {
                    if (ze_naming) {
                        /* Typing: the knob picks the character under the
                         * cursor, as it does in a channel name. */
                        char c = (save_cursor < save_len)
                                 ? save_name[save_cursor] : ' ';
                        if (c < ' ' || c > 'Z') c = ' ';
                        c = (char)(c + d);
                        if (c < ' ') c = 'Z';
                        if (c > 'Z') c = ' ';
                        save_name[save_cursor] = c;
                        if (save_cursor >= save_len)
                            save_len = (uint8_t)(save_cursor + 1u);
                        save_name[save_len] = 0;
                        mt_key = 0xFF;
                    } else {
                        /* Otherwise it walks the list, same as the arrows. */
                        if (d > 0) { if (ze_sel + 1u < ze_rows()) ze_sel++; }
                        else       { if (ze_sel) ze_sel--; }
                        if (ze_is_unassigned() && ze_sel < ZE_FIRST)
                            ze_sel = ZE_FIRST;
                        ze_scroll_to(ze_sel);
                    }
                    draw_zone_edit();
                } else {
                    save_screen_knob(d);
                }
            }
            continue;
        }

        switch (ev.type) {
        case EVT_KEY_RELEASE:
            if (ev.param == KEY_B_SCAN) back_held = 0;
            break;

        case EVT_KEY_PRESS:
        case EVT_KEY_LONG_PRESS:
        case EVT_SIDEKEY_PRESS: {
            /*
             * A press on a dark screen wakes it and does nothing else.
             *
             * Reaching for a radio you cannot see and having it change channel
             * or open a menu is worse than nothing happening: you cannot know
             * what you just did. The wake is the action.
             */
            const uint8_t was_dark = !backlight_is_on();
            backlight_poke();
            if (was_dark)
                break;

            last_key = (uint8_t)ev.param;

            if (ev.param == KEY_B_SCAN && keylock) {
                /* Only start the timer, never restart it. The keypad repeats
                 * while a key is down, so setting this on every press reset
                 * the count each time and three seconds never arrived. */
                if (!back_held) back_held = 1;
                break;
            }
            if (keylock) break;

            switch (ev.param) {
            case KEY_D_BAND:
                /* Inside the scan list, V/M picks what the scan sweeps rather
                 * than what the radio is on. Same key, same question, and it
                 * saves the list a Type row that pointed at a mode you had
                 * already chosen to get there. */
                if (expanded && bot_sel == BOT_SCAN) {
                    scan_stop();
                    scan_mode = (uint8_t)(!scan_mode);
                    repaint();
                    break;
                }
                /*
                 * Inside a menu V/M does nothing. The menu you are in belongs
                 * to a radio in a particular mode, and switching that mode
                 * underneath it changes what half its rows mean without
                 * saying so.
                 */
                if (expanded)
                    break;

                if (op_mode == MODE_MEM) {
                    if (tuned_hz) vfo_hz[vfo_idx] = tuned_hz;
                    op_mode = MODE_VFO;
                } else {
                    uint16_t n = nearest_channel(vfo_hz[vfo_idx]);
                    if (n) { cur_ch = n; op_mode = MODE_MEM; }
                }
                repaint();
                break;

            case KEY_STAR:
            case KEY_HASH:
                if (expanded && bot_sel == BOT_RADIO && radio_naming) {
                    if (ev.param == KEY_STAR) mt_put(' ');
                    else                      mt_lower = (uint8_t)(!mt_lower);
                    radio_changed |= (uint8_t)(1u << R_NAME);
                    draw_list_row(R_NAME, list_first());
                }
                break;

            case KEY_A_VFO:
                if (expanded && bot_sel == BOT_RADIO) {
                    /* Delete while typing, and otherwise nothing.
                     *
                     * Switching radios from inside this menu was a mistake:
                     * every row is a working copy of THIS radio's channel, and
                     * changing which radio it belongs to underneath it means
                     * the edit you are part way through is being applied to
                     * something you are no longer looking at. MENU keeps the
                     * switch, because nothing there is a working copy. */
                    if (radio_naming) {
                        mt_delete();
                        radio_changed |= (uint8_t)(1u << R_NAME);
                        draw_list_row(R_NAME, list_first());
                    }
                    break;
                }
                vfo_idx = (uint8_t)((vfo_idx + 1u) % 3u);

                /*
                 * Works inside a menu too, and redraws only what changed. The
                 * radio block and the bar are what the letter refers to; the
                 * list under it is the same list whichever radio you are on.
                 */
                if (expanded && bot_sel != BOT_SCAN) {
                    row_compact = 1;
                    draw_radio_row(vfo_idx);
                    row_compact = 0;
                    draw_topbar();
                    draw_list();
                } else {
                    repaint();
                }
                break;

            /* Left and Right always move between MENU, SCAN and LOCK, open list
             * or not. Having to close a list to reach the next section made the
             * bar feel like three separate menus rather than one bar. */
            case KEY_C4R2:
            case KEY_C4R3: {
                /* Only the bar and the list change, so only those are redrawn.
                 * A full repaint on every navigation key flickers the whole
                 * screen for a change confined to two strips of it. */
                int8_t d = (ev.param == KEY_C4R2) ? -1 : +1;

                /* In the radio menu the bar is SAVE and CANCEL, so left and
                 * right pick between those instead of leaving the menu. */
                /*
                 * Inside a radio or text menu there is no action bar, so left
                 * and right have nothing to select between -- they change the
                 * highlighted value instead, which is what the knob does and
                 * what a hand already on the arrows expects.
                 */
                if (bot_sel == BOT_RADIO && expanded) {
                    if (radio_focus_bot) {
                        const uint8_t cnt = radio_is_update
                                            ? (uint8_t)RB_COUNT : 1u;
                        radio_btn = (uint8_t)((radio_btn + cnt + d) % cnt);
                        del_arm = 0;
                        draw_radio_buttons();
                    } else if (item_adjust(d)) {
                        draw_list_row(item_sel, list_first());
                    }
                    break;
                }

                if (bot_sel == BOT_SCAN && expanded && scan_focus_bot) {
                    scan_btn = (uint8_t)((scan_btn + SB_COUNT + d) % SB_COUNT);
                    draw_scan_buttons();
                    break;
                }

                if (bot_sel == BOT_TEXT || bot_sel == BOT_ZONES
                    || bot_sel == BOT_CHANS) {
                    if (expanded && item_adjust(d))
                        draw_list_row(item_sel, list_first());
                    break;
                }
                bot_sel  = (uint8_t)((bot_sel + BOT_COUNT + d) % BOT_COUNT);
                item_sel = 0;
                entry_reset();
                draw_bottom();
                if (expanded) draw_list();
                break;
            }

            case KEY_C4R0:
                if (entry_on) { entry_reset(); repaint(); break; }

                if (expanded && bot_sel == BOT_SCAN) {
                    /* The buttons sit above the rows, so up from the first
                     * row lands on them rather than closing the list. */
                    if (!scan_focus_bot && item_sel == 0) {
                        scan_focus_bot = 1;
                        draw_scan_buttons();
                    } else if (scan_focus_bot) {
                        scan_focus_bot = 0;
                        expanded = 0;
                        repaint();
                    } else {
                        list_move(item_sel, (uint8_t)(item_sel - 1u));
                    }
                    break;
                }

                if (expanded && bot_sel == BOT_RADIO) {
                    /*
                     * Up goes towards the buttons, because that is where they
                     * are on screen -- under the header, above the rows.
                     * Reaching them by scrolling to the bottom of the list was
                     * moving away from them to get to them.
                     */
                    if (radio_naming) {
                        radio_naming = 0; mt_settle();
                        draw_list_row(item_sel, list_first());
                    } else if (radio_focus_bot) {
                        radio_menu_close();
                    } else if (item_sel) {
                        list_move(item_sel, (uint8_t)(item_sel - 1u));
                    } else {
                        radio_focus_bot = 1; radio_btn = 0; del_arm = 0;
                        draw_radio_buttons();
                        draw_list_row(item_sel, list_first());
                    }
                    break;
                }

                if (expanded) {
                    if (item_sel == 0) {
                        if (bot_sel == BOT_RADIO)     radio_menu_close();
                        else if (bot_sel == BOT_TEXT || bot_sel == BOT_ZONES
                                 || bot_sel == BOT_CHANS) {
                            /* Back out to the menu it was opened from rather
                             * than closing the list entirely. */
                            const uint8_t back =
                                (bot_sel == BOT_ZONES) ? M_ZONES
                                : (bot_sel == BOT_CHANS) ? M_CHANNELS
                                : M_TEXTSIZE;
                            bot_sel = BOT_MENU; item_sel = back;
                            repaint();
                        }
                        else { expanded = 0; repaint(); }
                    }
                    else { list_move(item_sel, (uint8_t)(item_sel - 1u)); }
                }
                break;

            case KEY_C4R1:
                if (entry_on) { entry_reset(); repaint(); break; }

                if (expanded && bot_sel == BOT_SCAN && scan_focus_bot) {
                    scan_focus_bot = 0;
                    item_sel = 0;
                    draw_scan_buttons();
                    draw_list();
                    break;
                }

                if (expanded && bot_sel == BOT_RADIO) {
                    if (radio_naming) {
                        radio_naming = 0; mt_settle();
                        draw_list_row(item_sel, list_first());
                    } else if (radio_focus_bot) {
                        /* Down off the buttons lands on the first row. */
                        radio_focus_bot = 0; del_arm = 0;
                        draw_radio_buttons();
                        draw_list_row(item_sel, list_first());
                    } else if (item_sel + 1u < list_count()) {
                        list_move(item_sel, (uint8_t)(item_sel + 1u));
                    }
                    break;
                }

                if (!expanded) {
                    /* repaint, not draw_list: opening a list also hides the
                     * other two radios, which draw_list alone cannot do. */
                    expanded = 1; item_sel = 0;
                    scan_focus_bot = (bot_sel == BOT_SCAN);
                    scan_btn = SB_SCAN;
                    repaint();
                }
                else if (item_sel + 1u < list_count())
                    list_move(item_sel, (uint8_t)(item_sel + 1u));
                break;

            case KEY_C_MENU:
                if (entry_on) {
                    entry_commit();
                } else if (expanded && bot_sel == BOT_SCAN && scan_focus_bot) {
                    if (scan_btn == SB_SCAN) {
                        if (scan_active) scan_stop(); else scan_start();
                        draw_scan_buttons();
                        draw_scan_status(1);
                    } else if (found_hz && scan_btn == SB_LOAD) {
                        /* Straight onto the radio you are on. */
                        vfo_hz[vfo_idx] = found_hz;
                        op_mode = MODE_VFO;
                        scan_stop();
                        expanded = 0;
                        bot_sel  = BOT_MENU;
                        tune_current();
                        repaint();
                    } else if (found_hz && scan_btn == SB_SAVE) {
                        /* Into the channel editor with the find already in it,
                         * which is the only thing "save" could sensibly mean. */
                        vfo_hz[vfo_idx] = found_hz;
                        op_mode = MODE_VFO;
                        scan_stop();
                        tune_current();
                        radio_menu_open();
                    }
                } else if (expanded && bot_sel == BOT_RADIO &&
                           radio_focus_bot) {
                    if (radio_btn == RB_SAVE) {
                        radio_commit(save_ch);
                        radio_menu_close();
                    } else if (radio_btn == RB_COPY) {
                        radio_copy();
                        radio_menu_close();
                    } else if (del_arm) {
                        channel_delete((uint16_t)(save_ch - 1u));
                        zone_set(save_ch, 0);
                        exact_channel(0);
                        del_arm = 0;
                        radio_menu_close();
                    } else {
                        /* First press asks. The label becomes the question. */
                        del_arm = 1;
                        draw_radio_buttons();
                    }
                } else if (expanded) {
                    item_activate();
                } else {
                    /* Nothing open: OK is the radio you are on. */
                    radio_menu_open();
                }
                break;

            case KEY_B_SCAN:
                if (entry_on)                  { entry_reset(); repaint(); }
                else if (bot_sel == BOT_RADIO) { radio_menu_close(); }
                else if (bot_sel == BOT_TEXT)  { bot_sel = BOT_MENU;
                                                 item_sel = M_TEXTSIZE;
                                                 repaint(); }
                else if (bot_sel == BOT_ZONES) { bot_sel = BOT_MENU;
                                                 item_sel = M_ZONES;
                                                 repaint(); }
                else if (bot_sel == BOT_CHANS) { bot_sel = BOT_MENU;
                                                 item_sel = M_CHANNELS;
                                                 repaint(); }
                else if (expanded)             { expanded = 0; repaint(); }
                break;

            default: {
                int8_t d = key_to_digit((uint8_t)ev.param);
                if (d < 0) break;

                if (expanded && bot_sel == BOT_RADIO && radio_naming) {
                    mt_press((uint8_t)d);
                    radio_changed |= (uint8_t)(1u << R_NAME);
                    draw_list_row(R_NAME, list_first());
                } else if (!expanded) {
                    entry_target = ENT_RADIO;
                    entry_digit(d);
                } else if (bot_sel == BOT_SCAN &&
                           (item_sel == SC_START || item_sel == SC_END)) {
                    /* Typing into the highlighted range line, so a range can be
                     * entered outright instead of clicked to. */
                    entry_target = (item_sel == SC_START) ? ENT_SC_START
                                                          : ENT_SC_END;
                    entry_digit(d);
                }
                break;
            }
            }
            break;
        }

        case EVT_ENCODER_CW:
        case EVT_ENCODER_CCW: {
            const uint8_t was_dark = !backlight_is_on();
            backlight_poke();
            if (was_dark) break;          /* the turn that wakes it is not a turn */
            if (keylock) break;
            knob += (ev.type == EVT_ENCODER_CW) ? +1 : -1;
            break;
        }

        default:
            backlight_poke();
            break;
        }
    }

    if (knob) {
        const int8_t  d = (knob > 0) ? (int8_t)+1 : (int8_t)-1;
        const int32_t n = (knob > 0) ? knob : -knob;

        /*
         * In the channel list the knob is a scrollbar, not a value selector.
         * There is nothing on a row to adjust -- the row IS the value -- and
         * a 990 entry list needs a control you can spin.
         */
        if (expanded && bot_sel == BOT_CHANS) {
            const uint8_t rows = list_count();
            int32_t v = (int32_t)item_sel + knob;
            if (v < 0) v = 0;
            if (v >= (int32_t)rows) v = rows - 1;
            if ((uint8_t)v != item_sel) {
                const uint8_t from = item_sel;
                list_move(from, (uint8_t)v);
            }
        } else if (expanded) {
            /* With a list open the knob is a value selector, not a tuning
             * control. Leaving it tied to the radio meant every setting needed
             * OK and could only ever go one way round.
             *
             * Stepped n times but drawn once: a value list has no arithmetic
             * shortcut because most of its items wrap through a table. */
            uint8_t changed = 0;
            for (int32_t k = 0; k < n; k++) changed |= item_adjust(d);

            /* One row changed, so one row is redrawn. Repainting the list for
             * a single character is what the flicker was. */
            if (changed) draw_list_row(item_sel, list_first());
        } else {
            tune_step_n(knob);
            draw_topbar();
            draw_radio_row(vfo_idx);
        }
    }

    if (save_open) {
        /* A pause settles the character being cycled, which is what lets two
         * letters from the same key be typed one after the other. */
        if (mt_timer && --mt_timer == 0u) {
            mt_settle();
            if (zone_editing) draw_zone_edit();
            else              draw_save_name();
        }
        return;
    }

    if (entry_bad) {
        if (--entry_bad == 0u) { entry_reset(); repaint(); }
    } else if (entry_on && ++entry_timer >= (5000u / TICK_DISPLAY_MS)) {
        /* Timed out half typed: discard rather than apply something the user
         * did not finish asking for. */
        entry_reset();
        repaint();
    }

    if (back_held && ++back_held >= (3000u / TICK_DISPLAY_MS)) {
        keylock = 0; back_held = 0;
        repaint();
    }

    scan_poll();

    /*
     * A running scan updates the line that moved, and only when it moved.
     *
     * This used to redraw the whole list six times a second whether anything
     * had changed or not. That is a lot of pixels, it flashed, and a key press
     * landed behind a repaint that was already under way -- which is why
     * pressing OK to stop a scan felt like it had been ignored for a moment.
     *
     * The rest of the block is redrawn only when the scan's state changes,
     * not its position.
     */
    if (expanded && bot_sel == BOT_SCAN) {
        static uint16_t last_pos;
        static uint8_t  last_state;

        const uint16_t pos = (scan_mode == SCAN_MEM)
                             ? scan_cur_ch
                             : (uint16_t)(scan_cur_hz / 1000ul);
        const uint8_t state = (uint8_t)((scan_active ? 1u : 0u)
                              | (scan_found ? 2u : 0u)
                              | (tone_scan_active ? 4u : 0u)
                              | (uint8_t)(found_tone ? 8u : 0u));

        if (state != last_state) {
            last_state = state;
            last_pos   = pos;
            draw_scan_status(1);
            draw_scan_buttons();
        } else if (pos != last_pos && (scan_active || tone_scan_active)) {
            last_pos = pos;
            draw_scan_status(0);
        }
    }

    /*
     * The bar is live in a menu too.
     *
     * It was only refreshed on the main screen, so opening a menu froze it at
     * whatever it happened to be -- on a radio you can still hear and still
     * work from inside that menu, which makes a dead signal meter actively
     * misleading.
     */
    if (!expanded) {
        draw_vbar((uint16_t)(Y_ROW(vfo_idx) - row_pad() + BORDER_W),
                  (uint16_t)(ROW_H - 2u * BORDER_W), rxgate_rssi());
    } else if (bot_sel != BOT_SCAN) {
        draw_vbar((uint16_t)(Y_ROW(0) - row_pad() + BORDER_W),
                  (uint16_t)(ROW_H - 2u * BORDER_W), rxgate_rssi());
    }

    draw_battery();
    backlight_tick(TICK_DISPLAY_MS);
}
