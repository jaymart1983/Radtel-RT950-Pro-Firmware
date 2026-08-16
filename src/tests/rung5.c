/*
 * rung5.c - Receiver bring-up: the fifth rung of the test ladder.
 *
 * WHAT THIS RUNG PROVES
 *
 * Rungs 1-4 established that the scheduler dispatches, the display can be
 * driven from events, and the channel and VFO stores both decode correctly
 * against known values. Everything so far has been digital: nothing has put a
 * frequency into the radio.
 *
 * This rung tunes the BK4829 to a real channel from the (now verified) channel
 * table, opens the receive path, and reports RSSI and squelch. If it works you
 * can hear the radio.
 *
 * RECEIVE ONLY -- THIS RUNG NEVER TRANSMITS
 *
 * bk4829_enable_tx() and bk4829_set_tx_power() are deliberately not called
 * anywhere in this file, and the PTT inputs are not read. Transmitting has
 * consequences a display bug does not: it is legally regulated, it can damage
 * a PA driven into a bad load, and on a radio whose calibration data we have
 * not validated there is no reason to believe the power setting means what we
 * think it means. TX gets its own rung, deliberately entered, after the
 * receive path is known good.
 *
 * The one TX-adjacent call here is bk4829_standby() during teardown, which
 * shuts the chip down rather than keying it.
 *
 * WHAT TO WATCH
 *
 * RSSI should sit at a noise floor and rise when a signal appears. Squelch
 * should be closed on noise and open on a signal. If RSSI reads a constant
 * value regardless of frequency, the chip is not really tuned and everything
 * downstream of that is meaningless -- which is why the raw register values
 * are shown rather than a friendly bar.
 */

#include "tests/rung5.h"

#include "drivers/lcd.h"
#include "drivers/bk4829.h"
#include "kernel/event.h"
#include "app/font.h"
#include "app/channel.h"
#include "app/audio.h"
#include "debug_uart.h"

#include <stdint.h>

/* Palette */
#define BG          0x0000
#define C_TITLE     0xFFE0
#define C_NAME      0xFFFF
#define C_FREQ      0x07FF
#define C_OPEN      0x07E0      /* green: squelch open  */
#define C_SHUT      0xF800      /* red:   squelch closed */
#define C_INFO      0x07FF

#define X_MARGIN    4
#define Y_TITLE     4
#define Y_NAME      36
#define Y_FREQ      68
#define Y_RSSI      104
#define Y_SQL       126
#define Y_NOTE      160

/* Which BK4829 the receive path uses. Both chips answer their ID register, but
 * only chip 0 is driven here -- one variable at a time. */
#define RX_CHIP     BK4829_CHIP0

static uint16_t cur_ch;          /* 1-based, as displayed */
static uint16_t drawn_ch;
static uint32_t tuned_hz;
static uint8_t  drawn_sql;
static uint16_t drawn_rssi;

/* ---- formatting ---- */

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

static uint8_t str_put(char *dst, uint8_t i, const char *src)
{
    while (*src) dst[i++] = *src++;
    return i;
}

static uint8_t pad_to(char *dst, uint8_t i, uint8_t w)
{
    while (i < w) dst[i++] = ' ';
    dst[i] = '\0';
    return i;
}

static void freq_str(uint32_t hz, char *out)
{
    uint32_t mhz = hz / 1000000UL;
    uint32_t frac = (hz % 1000000UL) / 10UL;
    char a[12], b[12];
    u32_str(mhz, a); u32_str(frac, b);
    uint8_t i = str_put(out, 0, a);
    out[i++] = '.';
    uint8_t bl = 0; while (b[bl]) bl++;
    for (uint8_t k = bl; k < 5; k++) out[i++] = '0';
    i = str_put(out, i, b);
    out[i] = '\0';
}

/* ---- tuning ---- */

/*
 * Tune to the currently selected channel.
 *
 * Frequency comes from the channel table, which rung 3 verified against known
 * GMRS assignments -- so if the radio ends up on the wrong frequency, the fault
 * is in the tuning path and not in the data feeding it. That separation is the
 * point of doing this rung after rung 3 rather than alongside it.
 */
static void tune_current(void)
{
    channel_t ch;
    char buf[40], num[16];

    /* channel_load is zero-based; cur_ch is what the user sees. */
    if (channel_load((uint16_t)(cur_ch - 1), &ch) != 0) {
        tuned_hz = 0;
        pad_to(buf, str_put(buf, 0, "EMPTY"), 13);
        font_draw_string(FONT_LARGE, X_MARGIN, Y_NAME, buf, C_SHUT, BG);
        pad_to(buf, 0, 13);
        font_draw_string_prop(FONT_LARGE, X_MARGIN, Y_FREQ, buf, C_FREQ, BG);
        bk4829_standby(RX_CHIP);
        return;
    }

    tuned_hz = ch.rx_freq_hz;

    uint8_t i = 0;
    for (uint8_t k = 0; k < CHANNEL_NAME_LEN && ch.name[k]; k++) buf[i++] = ch.name[k];
    pad_to(buf, i, 13);
    font_draw_string(FONT_LARGE, X_MARGIN, Y_NAME, buf, C_NAME, BG);

    freq_str(tuned_hz, num);
    i = str_put(buf, 0, num);
    pad_to(buf, i, 14);
    font_draw_string_prop(FONT_LARGE, X_MARGIN, Y_FREQ, buf, C_FREQ, BG);

    /* Mute the speaker across the whole retune.
     *
     * Dropping the receiver to standby and bringing it back up produces a loud
     * pop on every knob click -- audible and unpleasant. Sequencing the chip
     * carefully is not enough, because the transient is the AF stage seeing the
     * demodulator stop and restart, not the tuning itself. Muting at PE1 (the
     * same line the OEM uses on TX transitions) takes the speaker out of
     * circuit while that happens.
     *
     * The settle delay is deliberate: unmuting the instant RX comes back just
     * moves the pop later. */
    audio_speaker_mute();

    bk4829_standby(RX_CHIP);
    bk4829_set_frequency(RX_CHIP, tuned_hz);
    bk4829_audio_filter_config(RX_CHIP);
    bk4829_set_af_rx(RX_CHIP);
    bk4829_enable_rx(RX_CHIP);

    for (volatile uint32_t d = 0; d < 400000UL; d++)
        ;
    audio_speaker_unmute();

    dbg_puts("[RUNG5] tuned ch=");
    dbg_dec_u32(cur_ch);
    dbg_puts(" hz=");
    dbg_dec_u32(tuned_hz);
    dbg_puts(" name='");
    for (uint8_t k = 0; k < CHANNEL_NAME_LEN && ch.name[k]; k++) {
        char c[2]; c[0] = ch.name[k]; c[1] = 0; dbg_puts(c);
    }
    dbg_puts("'\n");
}

void rung5_init(void)
{
    cur_ch    = 1;
    drawn_ch  = 0;
    tuned_hz  = 0;
    drawn_sql = 0xFF;
    drawn_rssi = 0xFFFF;

    channel_init();

    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
    font_draw_string(FONT_LARGE, X_MARGIN, Y_TITLE, "RUNG5 RX", C_TITLE, BG);
    font_draw_string(FONT_MEDIUM, X_MARGIN, Y_NOTE,
                     "receive only - never transmits", C_INFO, BG);

    /* Bring up the receiver and the audio path. audio_power_on() enables the
     * amplifier rail and unmutes the speaker; without it the chip can be
     * perfectly tuned and the radio still silent, which would look like a
     * tuning failure. */
    bk4829_init(RX_CHIP);
    audio_init();
    audio_power_on();

    dbg_puts("[RUNG5] receiver bring-up, RX only\n");
    dbg_puts("[RUNG5] chip id reg = ");
    dbg_hex32(bk4829_read_reg(RX_CHIP, 0x00));
    dbg_newline();

    tune_current();
    drawn_ch = cur_ch;
}

void rung5_display(void)
{
    event_t ev;
    while (event_poll(&ev)) {
        switch (ev.type) {
        case EVT_ENCODER_CW:
            if (cur_ch < CHANNEL_COUNT) cur_ch++;
            break;
        case EVT_ENCODER_CCW:
            if (cur_ch > 1) cur_ch--;
            break;
        default:
            break;
        }
    }

    if (cur_ch != drawn_ch) {
        tune_current();
        drawn_ch = cur_ch;
    }

    /* Which register actually holds RSSI?
     *
     * bk4829_read_rssi() returns register 0x0C, and that reads a constant
     * 0x0080 on this radio regardless of frequency or noise -- one bit set,
     * which is a status flag rather than a level. is_squelch_open() reads bit 1
     * of the same register, so at most one of those two uses can be right.
     *
     * On the closely related BK4819, 0x0C is interrupt status and RSSI lives in
     * 0x67. Rather than swap one guess for another, log the candidates and let
     * the values decide: with the receiver sitting on open noise, the RSSI
     * register is the one that MOVES. A register that never changes is not a
     * signal level whatever the datasheet is thought to say. */
    {
        static uint16_t rticks;
        if (++rticks >= 30) {           /* ~1 s */
            rticks = 0;
            static const uint8_t cand[] = { 0x0C, 0x1B, 0x63, 0x65, 0x66, 0x67, 0x68 };
            dbg_puts("[RUNG5] regs");
            for (uint8_t k = 0; k < sizeof(cand); k++) {
                dbg_puts(" ");
                dbg_hex8(cand[k]);
                dbg_puts("=");
                dbg_hex32(bk4829_read_reg(RX_CHIP, cand[k]));
            }
            dbg_newline();
        }
    }

    /* RSSI and squelch, repainted only on change so a steady signal generates
     * no LCD traffic -- the panel costs ~7 ms per line of large text. */
    uint16_t rssi = bk4829_read_rssi(RX_CHIP);

    /* Two squelch readings side by side: the chip's own bit, and a software
     * threshold over RSSI. The hardware bit is stuck closed (reg 0x0C never
     * changes), so showing both makes it obvious which one is tracking reality
     * when a signal finally appears. The threshold is set just above the
     * measured noise floor of 0x37-0x3B. */
    uint8_t  sql  = (rssi > 0x45u) ? 1u : 0u;
    uint8_t  hwsq = bk4829_is_squelch_open(RX_CHIP) ? 1u : 0u;
    (void)hwsq;

    if (rssi != drawn_rssi) {
        char buf[32], num[12];
        uint8_t i = str_put(buf, 0, "RSSI ");
        u32_str(rssi, num);
        i = str_put(buf, i, num);
        pad_to(buf, i, 20);
        font_draw_string(FONT_MEDIUM, X_MARGIN, Y_RSSI, buf, C_INFO, BG);
        drawn_rssi = rssi;
    }

    if (sql != drawn_sql) {
        char buf[32];
        pad_to(buf, str_put(buf, 0, sql ? "SIGNAL (rssi>0x45)" : "noise only"), 20);
        font_draw_string(FONT_MEDIUM, X_MARGIN, Y_SQL, buf,
                         sql ? C_OPEN : C_SHUT, BG);

        dbg_puts("[RUNG5] squelch ");
        dbg_puts(sql ? "OPEN" : "closed");
        dbg_puts("  rssi=");
        dbg_dec_u32(rssi);
        dbg_newline();

        drawn_sql = sql;
    }
}
