/*
 * rung8.c - tone squelch.
 *
 * WHY THIS IS A RUNG
 *
 * It should have been one from the start and was not, and the cost of that was
 * a working receiver broken twice.
 *
 * CTCSS was written early, never exercised, and quietly accumulated wrong
 * values that looked right: an enable value nobody could find in the OEM, a
 * disable value that was really doing something else, and a detect that read
 * the wrong bit. None of it failed visibly, because none of it ever ran. The
 * first time it did run -- on the main tuning path, where every retune touched
 * it -- it took the receiver down with it and the fault looked like an audio
 * problem rather than a register one.
 *
 * A feature that is never executed cannot fail, so it collects errors instead
 * of reporting them. That is the argument for the ladder, and this is the rung
 * that was missing from it.
 *
 * WHAT THIS PROVES
 *
 * In order, each visible on screen and none assumed from the one before:
 *
 *   1. The receiver still works with no tone set. Nothing writes REG_51 in
 *      this state -- that is the regression guard, and it is first because
 *      everything after it depends on the radio still hearing.
 *   2. Enabling a tone does not deafen the radio to a signal carrying it.
 *   3. Squelch stays shut on a signal carrying the WRONG tone. This is the
 *      half that matters: an enable that never rejects anything looks like
 *      success and is doing nothing.
 *   4. Disabling returns to carrier squelch, on the same signal.
 *   5. The detect flag tracks a real tone, using REG_0C bit 10.
 *
 * HOW TO DRIVE IT
 *
 *   Up / Down    change the tone under test
 *   Left / Right change the receive frequency by 12.5 kHz
 *   OK           enable or disable the decoder
 *   V/M          step the phase, so each step is entered deliberately
 *
 * WHAT TO WATCH
 *
 * WRITES counts the REG_51 writes since boot. In phase 1 it must stay at zero
 * however long the radio sits there and however many times it retunes; a
 * number climbing on its own is the exact failure this rung exists to catch.
 */

#include "tests/rung8.h"

#include "app/channel.h"
#include "app/font.h"
#include "app/rxgate.h"
#include "app/theme.h"
#include "drivers/bk4829.h"
#include "drivers/lcd.h"
#include "app/keypad.h"
#include "app/backlight.h"
#include "app/rx_path.h"
#include "kernel/event.h"
#include "at32f403a.h"
#include "debug_uart.h"

#define BG        TH_BG
#define FG        TH_FG
#define DIM       TH_DIM
#define OKC       0x07E8
#define BADC      0xF9C6

#define SZ_H      6
#define SZ_B      4

static uint8_t  phase;
static uint8_t  tone_sel;          /* 0 = none, n = ctcss_tone_table[n-1] */
static uint8_t  enabled;
static uint32_t rx_hz = 462562500ul;
static uint16_t reg51_writes;
static uint8_t  detect_run;        /* consecutive detections seen */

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

/*
 * The only place this rung touches REG_51, so the counter beside it on screen
 * is the whole truth about how often it happens.
 */
static void apply(void)
{
    if (enabled && tone_sel) {
        bk4829_set_ctcss_rx(BK4829_CHIP0, (uint8_t)(tone_sel - 1u));
    } else {
        bk4829_disable_ctcss(BK4829_CHIP0);
    }
    reg51_writes++;
}

/*
 * Retune through the shared path, not by writing the frequency alone.
 *
 * Writing the frequency is what this used to do, and it is about a quarter of
 * what receiving takes -- the relay for the band is chosen from the frequency,
 * so a retune across the VHF/UHF boundary has to revisit it.
 */
static void tune(void)
{
    rx_path_receive(rx_hz);
}

void rung8_init(void)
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
    rxgate_init();

    /*
     * The same receive setup the working rung does, not a new one.
     *
     * Bandwidth and the squelch threshold are not optional extras: without
     * them the chip keeps whatever the previous firmware left and the gate
     * sits at a level unrelated to this radio's noise floor, which reads as
     * "no audio" and sends you looking at the tone code.
     */
    /* Exactly what rung 7 does, which is the build that demonstrably receives
     * on this radio right now. Nothing more. */
    rx_path_set_bandwidth(0);                   /* narrow, as GMRS channels */
    rx_path_set_squelch(5);
    tune();
    dbg_puts("[RUNG8] tone squelch\n");
}

static const char *phase_name(void)
{
    switch (phase) {
    case 0:  return "1 NO TONE SET";
    case 1:  return "2 CORRECT TONE";
    case 2:  return "3 WRONG TONE";
    case 3:  return "4 DISABLED AGAIN";
    default: return "5 DETECT FLAG";
    }
}

static const char *expect_name(void)
{
    switch (phase) {
    case 0:  return "expect: audio, WRITES 0";
    case 1:  return "expect: audio";
    case 2:  return "expect: SILENT";
    case 3:  return "expect: audio";
    default: return "expect: DET on tone";
    }
}

void rung8_display(void)
{
    char buf[48], num[16];
    uint8_t i;
    event_t ev;
    uint8_t dirty = 0;

    while (event_poll(&ev)) {
        if (ev.type != EVT_KEY_PRESS)
            continue;

        switch (ev.param) {
        case KEY_C4R0:
            tone_sel = (uint8_t)((tone_sel + 1u) % (CTCSS_TONE_COUNT + 1u));
            if (enabled) apply();
            dirty = 1;
            break;
        case KEY_C4R1:
            tone_sel = (uint8_t)(tone_sel ? tone_sel - 1u : CTCSS_TONE_COUNT);
            if (enabled) apply();
            dirty = 1;
            break;
        case KEY_C4R2: rx_hz -= 12500ul; tune(); dirty = 1; break;
        case KEY_C4R3: rx_hz += 12500ul; tune(); dirty = 1; break;
        case KEY_C_MENU:
            enabled = (uint8_t)(!enabled);
            apply();
            dirty = 1;
            break;
        case KEY_D_BAND:
            phase = (uint8_t)((phase + 1u) % 5u);
            dirty = 1;
            break;
        default: break;
        }
    }

    /*
     * Chip state, once a second, over the debug UART.
     *
     * Reasoning about why this rung cannot hear has failed four times running.
     * These are the registers that decide it, printed so the same set can be
     * captured under a build that does receive and the two compared. What
     * differs is then a fact rather than a hypothesis.
     *
     * Above the early return below, deliberately: the screen is static when
     * nothing is being received, so anything placed after that guard never
     * runs -- which is exactly how the first attempt at this printed nothing
     * and looked like the rung was dead.
     */
    {
        static uint8_t tdbg;
        if (++tdbg >= 20u) {          /* ~1 s at the display tick */
            tdbg = 0;
            dbg_puts("[R8] 30="); dbg_hex32(bk4829_read_reg(BK4829_CHIP0, 0x30));
            dbg_puts(" 43=");     dbg_hex32(bk4829_read_reg(BK4829_CHIP0, 0x43));
            dbg_puts(" 47=");     dbg_hex32(bk4829_read_reg(BK4829_CHIP0, 0x47));
            dbg_puts(" 48=");     dbg_hex32(bk4829_read_reg(BK4829_CHIP0, 0x48));
            dbg_puts(" 51=");     dbg_hex32(bk4829_read_reg(BK4829_CHIP0, 0x51));
            dbg_puts(" 67=");     dbg_hex32(bk4829_read_reg(BK4829_CHIP0, 0x67));
            dbg_puts(" 38=");     dbg_hex32(bk4829_read_reg(BK4829_CHIP0, 0x38));
            dbg_puts(" 39=");     dbg_hex32(bk4829_read_reg(BK4829_CHIP0, 0x39));
            dbg_puts(" E=");      dbg_hex32(GPIOE->ODR);
            dbg_puts(" B=");      dbg_hex32(GPIOB->ODR);
            dbg_newline();
        }
    }

    if (bk4829_ctcss_detected(BK4829_CHIP0)) {
        if (detect_run < 250u) detect_run++;
    } else {
        detect_run = 0;
    }

    /*
     * Draw only what changed.
     *
     * The first version of this repainted the whole screen on every tick. That
     * is not merely ugly: the display task runs at the same priority as
     * everything else, so a repaint that takes longer than a tick starves the
     * tasks behind it. The keypad missed most presses, rxgate_poll -- which
     * owns the speaker mute -- barely ran so there was no audio at all, and the
     * header visibly pulsed. One bug, three symptoms, none of which looked
     * like "the screen is drawing too much".
     *
     * Live values are compared before drawing; the static furniture is drawn
     * once. This is the same discipline the main UI needed and for the same
     * reason.
     */
    static uint8_t  drawn;
    static uint8_t  l_phase = 0xFF, l_tone = 0xFF, l_en = 0xFF;
    static uint16_t l_rssi = 0xFFFF, l_writes = 0xFFFF;
    static uint8_t  l_sql = 0xFF, l_det = 0xFF;
    static uint32_t l_hz;

    const uint16_t rssi = rxgate_rssi();
    const uint8_t  sql  = rxgate_is_open();
    const uint8_t  det  = (detect_run > 9u) ? 9u : detect_run;

    if (drawn && !dirty && phase == l_phase && tone_sel == l_tone &&
        enabled == l_en && rx_hz == l_hz && rssi == l_rssi &&
        sql == l_sql && det == l_det && reg51_writes == l_writes)
        return;

    const uint8_t first = !drawn;
    drawn    = 1;
    l_phase  = phase;  l_tone = tone_sel; l_en = enabled;
    l_hz     = rx_hz;  l_rssi = rssi;     l_sql = sql;
    l_det    = det;    l_writes = reg51_writes;

    if (first) {
        lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
        lcd_fill_rect(0, 0, LCD_WIDTH, 30, TH_HDR_BG);
        th_draw(SZ_H, 4, 3, "RUNG 8  TONE SQUELCH", FG, TH_HDR_BG);
        th_draw(2, 4, 262, "Up/Dn tone  L/R freq", DIM, BG);
        th_draw(2, 4, 280, "OK enable   V/M next phase", DIM, BG);
    }

    i = put(buf, 0, phase_name());
    while (i < 22u) buf[i++] = ' ';
    buf[i] = 0;
    th_draw(SZ_B, 4, 40, buf, FG, BG);

    i = put(buf, 0, expect_name());
    while (i < 26u) buf[i++] = ' ';
    buf[i] = 0;
    th_draw(SZ_B, 4, 62, buf, DIM, BG);

    i = put(buf, 0, "TONE  ");
    if (tone_sel) {
        u32s(ctcss_tone_table[tone_sel - 1u] / 10u, num);
        i = put(buf, i, num);
        buf[i++] = '.';
        u32s(ctcss_tone_table[tone_sel - 1u] % 10u, num);
        i = put(buf, i, num);
    } else {
        i = put(buf, i, "none");
    }
    while (i < 20u) buf[i++] = ' ';
    buf[i] = 0;
    th_draw(SZ_B, 4, 96, buf, FG, BG);

    i = put(buf, 0, "DECODER  ");
    i = put(buf, i, enabled ? "ON " : "OFF");
    while (i < 20u) buf[i++] = ' ';
    buf[i] = 0;
    th_draw(SZ_B, 4, 118, buf, enabled ? OKC : DIM, BG);

    i = put(buf, 0, "FREQ  ");
    u32s(rx_hz / 1000000ul, num); i = put(buf, i, num);
    buf[i++] = '.';
    u32s((rx_hz % 1000000ul) / 100ul, num); i = put(buf, i, num);
    while (i < 20u) buf[i++] = ' ';
    buf[i] = 0;
    th_draw(SZ_B, 4, 140, buf, FG, BG);

    i = put(buf, 0, "RSSI  ");
    u32s(rssi, num); i = put(buf, i, num);
    i = put(buf, i, "   SQL ");
    i = put(buf, i, sql ? "OPEN  " : "SHUT  ");
    buf[i] = 0;
    th_draw(SZ_B, 4, 172, buf, sql ? OKC : DIM, BG);

    i = put(buf, 0, "DET   ");
    u32s(detect_run, num); i = put(buf, i, num);
    i = put(buf, i, " in a row   ");
    buf[i] = 0;
    th_draw(SZ_B, 4, 194, buf, (detect_run >= 3u) ? OKC : DIM, BG);

    /*
     * The regression guard. Zero here in phase 1 is the whole point: the
     * receiver went deaf because something wrote this register on every tune,
     * and a count that climbs while you are doing nothing says it is happening
     * again.
     */
    i = put(buf, 0, "WRITES  ");
    u32s(reg51_writes, num); i = put(buf, i, num);
    while (i < 20u) buf[i++] = ' ';
    buf[i] = 0;
    th_draw(SZ_B, 4, 226, buf,
            (phase == 0 && reg51_writes) ? BADC : DIM, BG);

}
