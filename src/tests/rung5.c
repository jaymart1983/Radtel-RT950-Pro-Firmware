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
#include "kernel/scheduler.h"
#include "app/font.h"
#include "app/channel.h"
#include "app/audio.h"
#include "app/backlight.h"
#include "app/power.h"
#include "app/bluetooth.h"
#include "drivers/uart.h"
#include "at32f403a.h"
#include "drivers/gpio.h"
#include "rt950_pinmap.h"
#include "debug_uart.h"

#include <stdint.h>

/*
 * STATIC HUNT
 *
 * Chasing the missing voice directly has cost several flashes and produced
 * ambiguous answers. The static is the easier question: it is present or it is
 * not, and one change per flash gives an unambiguous result.
 *
 * STATIC_TEST selects which configuration is built:
 *
 *   0  normal receive (the build we have been testing)
 *   1  receiver fully OFF -- both chips in standby with AF registers zeroed,
 *      amplifier and routing untouched. Static here means the noise is NOT
 *      coming from the BK4829 at all, and the amplifier input or the DAC path
 *      is the source. Silence means the receiver is the source, which is what
 *      demodulated noise should be.
 *   2  as 1, but the amplifier is also disabled -- confirms the amp is what
 *      makes any remaining noise audible.
 *   3  receiver on, but audio switched to the DAC path (PC12 low) instead of
 *      the radio. Static here would mean the switch is not doing what the
 *      comments claim.
 */
#define STATIC_TEST 0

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
/* How long the audio stays open after squelch drops. Long enough to ride out
 * the fades seen on this radio, short enough that the hiss tail after a real
 * transmission is not objectionable. */
#define SQL_HANG_MS 250u        /* was 500: audible now the level is correct */

/* Below this RSSI the carrier is treated as gone rather than fading, and the
 * hang is abandoned. Matches the driver's own squelch close level. */
#define SQL_TAIL_RSSI 152u

/*
 * Squelch level: how strong a signal has to be before the audio opens.
 *
 * The status bits alone are not a squelch. Logged on a quiet channel they were
 * behaving correctly -- 0x202 on every open, 0x280 or 0x282 on every close --
 * but opening on signals reading 157 to 168 RSSI against a noise floor of 76 to
 * 82. That is real RF, not a flapping bit: interference, intermod or a birdie.
 * Correct detection of something you do not want to hear is still a squelch that
 * will not sit still.
 *
 * Measured on this radio:
 *
 *     noise floor           76 - 82
 *     unwanted openings    157 - 168
 *     wanted transmitter   196 - 226
 *
 * 180 sits in the gap. The hang time covers the dips a real signal makes below
 * it, which is the job hang exists for, so this only has to be right about
 * whether a transmission is present at all rather than about every sample.
 *
 * This is a fixed level because the radio's own squelch setting is not wired up
 * yet. The OEM stores one per channel and it should drive this instead.
 */
#define SQL_OPEN_RSSI 180u

/* How long the open condition must hold before the audio opens. Interference
 * here is momentary; speech is not. */
#define SQL_OPEN_MS 30u

/*
 * Closing threshold, and why it is well below the opening one.
 *
 * RSSI is not steady during a transmission -- it moves with the modulation. A
 * single threshold means those dips fall back through it and the audio cuts out
 * mid-sentence while somebody is still talking, which is exactly what happened
 * with 180 alone.
 *
 * So opening and closing use different levels. It takes a strong, sustained
 * signal to open, and then a genuine collapse to close. 150 is above the 76-82
 * noise floor and well below the dips a real signal makes.
 */
#define SQL_CLOSE_RSSI 150u
#define SQL_CLOSE_MS   200u

/*
 * Collapse level: close at once, without waiting out the debounce.
 *
 * The 200 ms close debounce above stops speech being cut off by modulation
 * dips, but applied to a real unkey it holds the audio open into the noise
 * floor for the same 200 ms, which is audible as a burst of static every time
 * the far end stops talking.
 *
 * The two cases differ in depth, not only in duration. A dip inside speech
 * falls to something like 150-170. An unkey collapses to the 76-82 noise floor.
 * So a shallow drop still waits out the debounce, and a drop this deep is taken
 * as the carrier having genuinely gone and closes immediately.
 *
 * 130 rather than 110. At 110 a faint tail was still audible, because the
 * carrier has to decay through the whole span between the two before this
 * triggers and the samples in between are noise played at full volume. Moving
 * it up shortens that span. It stays well clear of the 76-82 floor, and above
 * it only the shallow-dip path applies, which is protected by the debounce.
 */
#define SQL_DEAD_RSSI 130u

#define Y_BATT      196
#define Y_BATT_BAR  (Y_BATT + 26)
#define BATT_BAR_W  140
#define BATT_BAR_H  14

/*
 * Battery scaling.
 *
 * The ADC channel is settled: channel 1, not 0, established by scanning every
 * channel on a running radio. Channel 0 read 55 mV, which is not a battery by
 * any scaling.
 *
 * The range comes from the OEM's own thresholds, carried in power.c: 0x86, 0x8C,
 * 0x92, 0x98, 0x9E, 0xA4, then 0xBB. The first six are evenly spaced six counts
 * apart and the seventh sits well clear of them, which reads as a working range
 * of 0x86 to 0xA4 with 0xBB being the level seen on charge rather than a full
 * pack. Against the inherited voltage formula that range is 6.46 V to 7.90 V,
 * which is a sensible resting span for a 2S lithium pack, and 0xBB works out at
 * 9.01 V, which is above what such a pack reaches off charge.
 *
 * An earlier version anchored full to 153 counts, taken from a pack recorded
 * only as "charged". That was evidently part charged: it put a four hour old
 * pack at 97 percent when the OEM range puts the same reading at 60. Anchoring
 * to a single unlabelled sample was the mistake; the OEM's own range is the
 * better authority and is what was asked for.
 *
 * The volts figure is still not calibrated against a meter, so it is shown
 * marked approximate. The raw count is shown next to it precisely so that one
 * meter reading can finish the job.
 *
 * Deliberately NOT using power_get_battery_level(): it returns one of eight
 * coarse steps, and a percentage and a bar are what tell you when to charge.
 */
#define BATT_RAW_EMPTY  0x86u       /* OEM lowest threshold, about 6.46 V */
#define BATT_RAW_FULL   0xA4u       /* OEM highest working threshold, about 7.90 V */
#define BATT_RAW_CHARGE 0xBBu       /* OEM outlier, about 9.01 V: on charge */

/* Which BK4829 the receive path uses. Both chips answer their ID register, but
 * only chip 0 is driven here -- one variable at a time. */
#define RX_CHIP     BK4829_CHIP0

static uint16_t cur_ch;          /* 1-based, as displayed */
static uint16_t drawn_ch;
static uint32_t tuned_hz;
static uint8_t  drawn_sql;
static uint16_t drawn_rssi;

/* Ticks of forced silence after startup, counted down by rung5_audio_gate(). */
static uint16_t audio_startup_hold;

/* The single squelch state, decided in rung5_audio_gate() and displayed by
 * rung5_display(). Two independent evaluations disagreed visibly. */
static uint8_t sql_open;
#define AUDIO_STARTUP_MUTE_MS 1500u

/*
 * Live AF gain, driven by the knob.
 *
 * The receive audio is clear but needs the volume near maximum, and register
 * 0x48's gain fields are already at their limit, so raising them is not
 * available as a fix. Everything tried so far has been a guess at which pin or
 * which bit is responsible, and pin tests have been expensive and inconclusive.
 *
 * This asks the question directly instead. The knob writes the 6-bit AF gain
 * field of 0x48 across its whole range while the radio is receiving:
 *
 *   If the level changes across the sweep, the chip's AF gain is in circuit and
 *   maximum simply is not loud enough, which points downstream at the amplifier
 *   stage or its gain setting.
 *
 *   If the level does not change at all, the chip's AF gain is NOT in circuit,
 *   and everything we have been doing to 0x48 has been irrelevant. That would
 *   localise the fault to the routing between the chip and the speaker and rule
 *   out a whole class of register work.
 *
 * Either answer is worth more than another single pin flash, because each one
 * eliminates half the remaining search space.
 */
static uint8_t af_gain = 63;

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

/*
 * Put the whole signal chain into receive.
 *
 * This is written out explicitly rather than calling audio_power_on(), because
 * that plays the boot chime and the chime path does the opposite of what a
 * receiver needs. audio_path_enable() idles every RF relay, drops BOTH BK4829s
 * to standby, zeroes their AF output registers, and pulls PC12 low to route the
 * DAC into the amplifier. The speaker is then wired to the tone generator, not
 * the radio -- which is exactly the failure seen here: audible static that is
 * amplifier noise, and no reception of a real transmission.
 *
 * The band selection also matters and was wrong. rf_relays_rx() in audio.c is
 * commented "simplified - VHF default" and enables only PE12 (U3R) and PB0
 * (V3R). GMRS is UHF at 462 MHz, and PE13 (U6R) -- the other receive enable --
 * is never asserted. Both receive enables are asserted here; sorting out which
 * belongs to which band is a separate job from proving the path works at all.
 *
 * Note the polarity: the pinmap comments call U3R/U6R active LOW, but
 * rf_relays_idle() drives them LOW and rf_relays_rx() drives them HIGH, so in
 * practice they are active HIGH. Following the working code over the comment.
 */
static void rx_audio_path(void)
{
    /* This mirrors audio_path_disable() in audio.c, which is the OEM's
     * return-to-RX sequence, with one addition. Improvising it produced two
     * regressions worth recording.
     *
     * PE7 (U3T_EN) was set HIGH, on main.c's comment that HIGH means
     * "RX/speaker mode". That killed reception outright -- RSSI stopped
     * responding and squelch stayed closed. With PE7 LOW, as rf_relays_rx()
     * has it, RSSI tracks a real signal and squelch toggles. audio.c is right
     * and main.c's comment is not, at least for this path.
     *
     * PB8 (AMP_EN) was set HIGH. The OEM leaves it LOW on return to RX and
     * raises it only for beeps, so PE4 is doing the real amplifier work here.
     *
     * The addition is PE13 (U6R_EN). rf_relays_rx() is commented "simplified -
     * VHF default" and asserts only PE12 and PB0; GMRS is UHF at 462 MHz.
     * Enabling PE13 is what moved RSSI from the 0x37-0x3B floor to 0x73-0x7B.
     */

    /* 1: amplifier enable ON.
     *
     * This was LOW, on a reading of the OEM that has it raised only for beeps,
     * with PE4 assumed to be doing the real work. That reading is now doubted.
     *
     * With the filter bandwidth fixed the audio is clear but very quiet: the
     * volume control has to be near maximum to hear speech. That is a large
     * deficit, more than can be explained by a gain register that is already at
     * its maximum, and it is the shape of a missing amplifier stage rather than
     * a low setting.
     *
     * The vendor's own RT-900 enables its speaker with a single GPIO driven
     * high, which is at least the same idea even though the pin differs.
     *
     * This was tried once before and reverted, but that test ran while the
     * receiver had unrelated faults, so its result carried no information. One
     * variable this flash: nothing else changed. */
    gpio_set_pin(AMP_EN_PORT, AMP_EN_PIN);          /* PB8 HIGH */

    /* 2: audio switch.
     *
     * Driven HIGH, and the polarity is NOT settled. This code calls HIGH the
     * radio path; the CHANGELOG records from binary analysis that the OEM sets
     * HIGH for the beep. Driving it LOW was tried as a one variable test on the
     * theory that receive audio was coming through the wrong branch, and it made
     * no audible difference at all -- neither louder nor silent.
     *
     * That result is worth keeping: whatever this switch does, it is not where
     * the missing audio level is going, and a test that changes nothing in
     * either direction says the branch is not in circuit the way either comment
     * assumes. Left HIGH because that is the state the rest of the receive path
     * was validated against. */
    gpio_set_pin(BEEP_SW_PORT, BEEP_SW_PIN);        /* PC12 HIGH */

    /* 3+4: AF registers and receiver, on BOTH chips.
     *
     * This radio has two BK4829s and rung 5 drove only chip 0. Chip 0 reports
     * RSSI that tracks a real transmitter and squelch that opens on the
     * carrier, yet no modulation is audible -- which is what you would expect
     * if the chip seeing the RF is not the chip feeding the speaker.
     *
     * Two receive enables exist (PE12 U3R, PE13 U6R), which suggests one chip
     * per band, and GMRS is UHF. The OEM's own return-to-RX sequence in
     * audio.c configures BOTH chips, which is a hint I ignored when writing
     * this. Doing the same here, and logging both RSSIs so the hardware can say
     * which chip is actually on the UHF path. */
#if STATIC_TEST == 1 || STATIC_TEST == 2
    /* Receiver fully off, both chips, AF outputs zeroed. */
    bk4829_standby(BK4829_CHIP0);
    bk4829_standby(BK4829_CHIP1);
    bk4829_write_reg(BK4829_CHIP0, 0x47, 0x0000);
    bk4829_write_reg(BK4829_CHIP0, 0x48, 0x0000);
    bk4829_write_reg(BK4829_CHIP1, 0x47, 0x0000);
    bk4829_write_reg(BK4829_CHIP1, 0x48, 0x0000);
#else
    /* Chip 0 receives. Chip 1 is silenced OFF the shared analog bus.
     *
     * Both chips feed the same audio bus, and audio.c records the finding that
     * matters here: "BK4829 AF output loads the analog bus even in standby
     * unless R47/R48 are explicitly zeroed". Chip 1 is not on the antenna --
     * measured RSSI 0x3B-0x4E against chip 0's 0x71-0x94 -- so whatever it
     * contributes is its own noise.
     *
     * Enabling AF on both, which the previous build did, therefore mixed chip
     * 1's noise into chip 0's recovered audio on the way to the speaker. That
     * fits the symptom exactly: constant static, a tick on carrier onset
     * getting through, and no voice.
     *
     * So: chip 1 to standby AND its AF registers zeroed, because standby alone
     * is documented as insufficient. */
    bk4829_standby(BK4829_CHIP1);
    bk4829_write_reg(BK4829_CHIP1, 0x47, 0x0000);
    bk4829_write_reg(BK4829_CHIP1, 0x48, 0x0000);

    bk4829_set_af_rx(BK4829_CHIP0);
    bk4829_enable_rx(BK4829_CHIP0);
#endif

    /* 5: relays to RX. TX side first so nothing is ever enabled both ways. */
    gpio_clear_pin(GPIOE, GPIO_PIN_7);              /* U3T_EN  */
    gpio_clear_pin(GPIOB, GPIO_PIN_1);              /* V3T_EN  */
    gpio_clear_pin(GPIOE, GPIO_PIN_14);             /* SW3T_EN */
    /* Only ONE receive chain, selected by band.
     *
     * Both were asserted while proving the path worked, with a note that
     * sorting out which belonged to which band could wait. It cannot: running
     * two receive chains and their LNAs continuously draws current the radio
     * does not need and warms the case, which is what prompted this.
     *
     * Split by band at 300 MHz. If UHF reception dies with PE12 released then
     * PE12 is the UHF chain and this mapping is backwards -- an easy test, and
     * far better than leaving both on and calling it done. */
    if (tuned_hz >= 300000000UL) {
        gpio_clear_pin(GPIOE, GPIO_PIN_12);         /* U3R off */
        gpio_set_pin(GPIOE, GPIO_PIN_13);           /* U6R on  - UHF */
    } else {
        gpio_set_pin(GPIOE, GPIO_PIN_12);           /* U3R on  - VHF */
        gpio_clear_pin(GPIOE, GPIO_PIN_13);         /* U6R off */
    }
    gpio_set_pin(GPIOB, GPIO_PIN_0);                /* V3R_EN  - LNA */

    /* 6: amplifier rail up and speaker unmuted. */
#if STATIC_TEST == 2
    gpio_clear_pin(PA_ENABLE_PORT, PA_ENABLE_PIN);  /* amp rail OFF */
    audio_speaker_mute();
#else
    gpio_set_pin(PA_ENABLE_PORT, PA_ENABLE_PIN);    /* PE4 */
    /* Deliberately does NOT unmute. rung5_audio_gate() is the only thing that
     * touches the mute, so that there is exactly one owner of the speaker. */
#endif

#if STATIC_TEST == 3
    gpio_clear_pin(BEEP_SW_PORT, BEEP_SW_PIN);      /* PC12 LOW = DAC path */
#endif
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

    /* Tune BOTH chips to the same frequency -- see rx_audio_path(). Whichever
     * one owns the UHF path will then be on the right channel. */
    bk4829_standby(BK4829_CHIP0);
    bk4829_standby(BK4829_CHIP1);

#if STATIC_TEST == 0 || STATIC_TEST == 3
    /* Only chip 0 is tuned; chip 1 stays down and off the audio bus. */
    bk4829_set_frequency(BK4829_CHIP0, tuned_hz);

    /* Apply the channel's wide/narrow flag. It has been read from flash and
     * displayed since rung 3 while never reaching the chip, so every channel
     * was received through whatever filter the reset default selected. */
    bk4829_set_bandwidth(BK4829_CHIP0, ch.bandwidth);

#endif
    /*
     * Audio filter and AGC block, restored.
     *
     * Skipping it was a one variable test to see whether the reverberation
     * artefact lived here. It did not: the artefact was unchanged with this
     * block absent, so it is eliminated as the cause and the block goes back.
     *
     * Its values still do not match Radtel's driver, and four of the registers
     * it writes the vendor never touches at all. That remains an open question,
     * but it is not this one, and removing configuration that is not implicated
     * only adds an untested difference from the OEM.
     */

    for (volatile uint32_t d = 0; d < 400000UL; d++)
        ;

    /* Re-assert the routing: enable_rx touches the chip's AF registers, and the
     * relays must not be left wherever a previous state put them. */
    rx_audio_path();

    dbg_puts("[RUNG5] tuned ch=");
    dbg_dec_u32(cur_ch);
    dbg_puts(" hz=");
    dbg_dec_u32(tuned_hz);
    dbg_puts(" name='");
    for (uint8_t k = 0; k < CHANNEL_NAME_LEN && ch.name[k]; k++) {
        char c[2]; c[0] = ch.name[k]; c[1] = 0; dbg_puts(c); (void)c;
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

    audio_startup_hold = AUDIO_STARTUP_MUTE_MS / TICK_AUDIO_MS;

    /* Illumination on, blanking after the inactivity timeout. lcd_init() has
     * already configured PC6/PB3, so this only takes over their timing. */
    backlight_init(BACKLIGHT_TIMEOUT_DEFAULT);

    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, BG);
#if STATIC_TEST == 0
    /* Titled for the Bluetooth flash so the screen itself proves which path
     * delivered the image. A transfer that reports success only shows the
     * bytes moved; this shows they were also written and booted. */
    font_draw_string(FONT_LARGE, X_MARGIN, Y_TITLE, "RUNG5 TAIL2", C_TITLE, BG);
#elif STATIC_TEST == 1
    font_draw_string(FONT_LARGE, X_MARGIN, Y_TITLE, "TEST1 RXOFF", C_TITLE, BG);
#elif STATIC_TEST == 2
    font_draw_string(FONT_LARGE, X_MARGIN, Y_TITLE, "TEST2 AMPOFF", C_TITLE, BG);
#else
    font_draw_string(FONT_LARGE, X_MARGIN, Y_TITLE, "TEST3 DACPATH", C_TITLE, BG);
#endif
    font_draw_string(FONT_MEDIUM, X_MARGIN, Y_NOTE,
                     "receive only - never transmits", C_INFO, BG);

    bk4829_init(RX_CHIP);
    audio_init();
    rx_audio_path();

    dbg_puts("[RUNG5] receiver bring-up, RX only\n");
    dbg_puts("[RUNG5] chip id reg = ");
    dbg_hex32(bk4829_read_reg(RX_CHIP, 0x00));
    dbg_newline();

    tune_current();
    drawn_ch = cur_ch;

    /*
     * Interrogate the BLE module over its AT interface.
     *
     * Flashing over Bluetooth is blocked on the host side -- macOS kills any
     * process touching CoreBluetooth without Bluetooth permission -- but the
     * module hangs off USART1 and answers AT commands from here, no Mac
     * involvement required. Asking it who it is settles several things that
     * would otherwise be guesses when scanning finally works: whether the
     * module is alive at all, what name it advertises, and what address to
     * connect to.
     *
     * Failures are printed rather than skipped. "No response to AT" is itself
     * a result -- it would mean the module is absent or at a different baud,
     * and that is worth knowing before blaming the host.
     */
    bt_init();

    {
        static const char *const queries[] = {
            "AT",           /* alive?                        */
            "AT+NAME?",     /* advertised name -- for scanning */
            "AT+LADDR?",    /* local address -- to connect to  */
            "AT+ADDR?",     /* some modules spell it this way  */
            "AT+VERSION?",  /* module type                     */
            "AT+BAUD?",     /* bridge baud, should be 115200   */
        };

        for (uint8_t i = 0; i < sizeof(queries) / sizeof(queries[0]); i++) {
            char resp[64];
            bt_at_result_t rc = bt_at_command(queries[i], resp, sizeof(resp));

            dbg_puts("[BT] ");
            dbg_puts(queries[i]);
            dbg_puts(" -> ");
            if (rc == BT_AT_OK || resp[0]) {
                for (uint8_t k = 0; k < sizeof(resp) && resp[k]; k++) {
                    char c[2];
                    c[0] = (resp[k] >= 32 && resp[k] < 127) ? resp[k] : '.';
                    c[1] = 0;
                    (void)c;
                    dbg_puts(c);
                }
            } else {
                dbg_puts("(no response)");
            }
            dbg_newline();
        }
    }
}

/*
 * rung5_audio_gate - squelch gating, run far more often than the display.
 *
 * This used to live in the 33 ms display task, which is too slow for the job.
 * When the far end unkeys, the noise floor rushes back within a millisecond or
 * two, and up to 33 ms of unmuted full-volume hiss got through before the mute
 * landed. That is the burst of static heard on release, and it is at its worst
 * exactly when the volume is turned up, which is where this radio has to be run
 * at the moment.
 *
 * Running at the audio task rate cuts that window by about six times.
 *
 * The hang logic is unchanged: hold the audio open briefly so a momentary fade
 * does not chop speech, but abandon the hang the instant RSSI shows the carrier
 * has genuinely ended rather than dipped.
 */
void rung5_audio_gate(void)
{
    static uint16_t sql_hang;

    /*
     * Never unmute until squelch has been observed CLOSED at least once.
     *
     * The startup mute is a timer, and a timer cannot tell whether the receiver
     * has settled. If the carrier bit happens to read set while the chip is
     * still coming up, the first thing the gate does when the timer expires is
     * unmute into the noise floor, which is the loud burst at power on.
     *
     * Waiting for a closed reading is a statement about the receiver rather than
     * about elapsed time: the chip has to have reached a state where it can tell
     * there is no signal before its opinion that there IS one is worth acting
     * on.
     */
    static uint8_t seen_closed;

    /* Hold the speaker shut for the first moment after startup.
     *
     * Powering up produced a loud burst of noise for a few seconds, which is
     * unpleasant at any volume and genuinely bad on a radio that currently has
     * to be run near maximum. The receiver, its AGC and the squelch all need a
     * moment to settle, and until they have, whatever the squelch bit says is
     * not trustworthy.
     *
     * This is also why the mute now has exactly one owner. rx_audio_path() and
     * the retune path both used to unmute unconditionally, so the speaker was
     * opened during bring-up before squelch had any say in it. */
    if (audio_startup_hold) {
        audio_startup_hold--;
        /* Mute only. The amplifier is powered once in hw_init, behind this
         * mute, and left alone: cycling its power here produced a turn-on
         * transient of its own, heard as a burst shortly after startup. */
        audio_speaker_mute();
        return;
    }

    uint16_t rssi = bk4829_read_rssi(RX_CHIP);
    uint8_t  bits = bk4829_is_squelch_open(RX_CHIP) ? 1u : 0u;

    /*
     * One squelch decision, with hysteresis, owned here.
     *
     * Opening takes a strong signal held for a while. Closing takes a collapse
     * held for a while. Using one threshold for both cut speech off every time
     * the modulation dipped, and using no debounce let momentary interference
     * through.
     *
     * This is also the ONLY squelch state in this rung now. The display used to
     * evaluate its own, unfiltered, so the screen said open while the gate kept
     * the speaker shut -- two different answers to the same question, which is
     * what "SQL open but no audio" was.
     */
    static uint8_t open_run, close_run;

    if (!sql_open) {
        if (bits && rssi >= SQL_OPEN_RSSI) {
            if (++open_run >= (SQL_OPEN_MS / TICK_AUDIO_MS)) {
                sql_open = 1;
                open_run = 0;
            }
        } else {
            open_run = 0;
        }
    } else if (rssi < SQL_DEAD_RSSI) {
        /* Collapsed to the noise floor: the carrier is gone, not dipping. */
        sql_open  = 0;
        close_run = 0;
    } else {
        if (rssi < SQL_CLOSE_RSSI) {
            if (++close_run >= (SQL_CLOSE_MS / TICK_AUDIO_MS)) {
                sql_open  = 0;
                close_run = 0;
            }
        } else {
            close_run = 0;
        }
    }

    uint8_t sql = sql_open;

    /* Log the gate's OWN samples at a transition. The display prints a
     * separate RSSI read 33 ms apart, which does not correspond to the value
     * that actually caused the change, and reading those two together produced
     * a confident wrong diagnosis of inverted squelch. */
    static uint8_t last_sql = 0xFF;
    if (sql != last_sql) {
        last_sql = sql;
        dbg_puts("[GATE] ");
        dbg_puts(sql ? "open " : "shut ");
        dbg_puts("rssi=");
        dbg_dec_u32(rssi);
        dbg_puts(" st=");
        dbg_hex32(bk4829_read_reg(RX_CHIP, 0x0C));
        dbg_newline();
    }

    if (!sql)
        seen_closed = 1;

    if (!seen_closed) {
        audio_speaker_mute();
        return;
    }

    if (sql)
        sql_hang = SQL_HANG_MS / TICK_AUDIO_MS;
    else if (rssi < SQL_TAIL_RSSI)
        sql_hang = 0;                  /* carrier gone, not fading: close now */
    else if (sql_hang)
        sql_hang--;

    /* Light the panel while a signal is present.
     *
     * Poked continuously rather than only on the opening edge, so the screen
     * stays lit for the whole of a transmission rather than blanking part way
     * through a long one. The inactivity timeout then runs from the end of the
     * traffic, so it sleeps ten seconds after the channel goes quiet.
     *
     * This is a deliberate reversal: receive was previously excluded as a wake
     * source to stop a busy channel pinning the backlight on. Asked for
     * explicitly, and on a radio that is being watched rather than carried it is
     * the more useful behaviour. */
    if (sql)
        backlight_poke();

    if (sql || sql_hang)
        audio_speaker_unmute();
    else
        audio_speaker_mute();
}

/*
 * Battery readout: percentage, approximate voltage, and a bar.
 *
 * Updated about once a second rather than every frame. The reading jitters by a
 * count or two, and at 30 fps that renders as a number that will not sit still,
 * which is harder to read than a slightly stale one.
 */
static void battery_draw(void)
{
    static uint16_t ticks;
    static uint8_t  drawn_pct = 0xFF;

    if (ticks && --ticks)
        return;
    ticks = 1000u / TICK_DISPLAY_MS;        /* about 1 s */

    uint8_t  raw = power_read_battery_raw();
    uint16_t mv  = power_get_battery_mv();

    uint8_t pct;
    if (raw >= BATT_RAW_FULL)
        pct = 100;
    else if (raw <= BATT_RAW_EMPTY)
        pct = 0;
    else
        pct = (uint8_t)(((uint32_t)(raw - BATT_RAW_EMPTY) * 100u)
                        / (BATT_RAW_FULL - BATT_RAW_EMPTY));

    /* Redraw only on change. The bar is a filled rectangle over the parallel
     * bus and repainting it every second for no reason is wasted bandwidth. */
    if (pct == drawn_pct)
        return;
    drawn_pct = pct;

    char buf[40], num[16];
    uint8_t i = str_put(buf, 0, "BATT ");
    u32_str(pct, num);
    i = str_put(buf, i, num);
    i = str_put(buf, i, "%  ");
    u32_str(mv / 1000u, num);
    i = str_put(buf, i, num);
    buf[i++] = '.';
    u32_str((mv % 1000u) / 100u, num);
    i = str_put(buf, i, num);
    i = str_put(buf, i, "V ");
    /* Raw count, so a meter reading can be matched to a number. */
    u32_str(raw, num);
    i = str_put(buf, i, "r");
    i = str_put(buf, i, num);
    if (raw >= BATT_RAW_CHARGE)
        i = str_put(buf, i, " CHG");
    pad_to(buf, i, 24);
    font_draw_string(FONT_MEDIUM, X_MARGIN, Y_BATT, buf, C_INFO, BG);

    /* Colour by how urgent charging is, not by taste: green while there is
     * plenty, amber when it is worth thinking about, red when it is not. */
    uint16_t col = (pct > 50) ? C_OPEN : ((pct > 20) ? 0xFFE0 : C_SHUT);

    uint16_t fill = (uint16_t)(((uint32_t)BATT_BAR_W * pct) / 100u);
    if (fill)
        lcd_fill_rect(X_MARGIN, Y_BATT_BAR, fill, BATT_BAR_H, col);
    if (fill < BATT_BAR_W)
        lcd_fill_rect(X_MARGIN + fill, Y_BATT_BAR,
                      (uint16_t)(BATT_BAR_W - fill), BATT_BAR_H, 0x2104);
}

void rung5_display(void)
{
    event_t ev;
    while (event_poll(&ev)) {
        /* Any user input relights the panel and restarts the timer.
         *
         * Deliberately driven off the event type rather than only the cases
         * handled below: a key this rung ignores is still someone touching the
         * radio, and a backlight that stays dark while keys are being pressed
         * reads as a broken radio rather than a power-saving one.
         *
         * Receive activity is NOT a wake source. Lighting up on every signal
         * would leave the panel lit continuously on a busy channel, which is
         * the state this exists to avoid. */
        switch (ev.type) {
        case EVT_KEY_PRESS:
        case EVT_KEY_RELEASE:
        case EVT_KEY_LONG_PRESS:
        case EVT_ENCODER_CW:
        case EVT_ENCODER_CCW:
        case EVT_PTT_PRESS:
        case EVT_PTT_RELEASE:
        case EVT_SIDEKEY_PRESS:
        case EVT_SIDEKEY_RELEASE:
        case EVT_POWER_BUTTON:
            backlight_poke();
            break;
        default:
            break;
        }

        switch (ev.type) {
        /* Knob drives AF gain in this build, not channel. Channel selection is
         * already proven; the open question is the audio level. */
        case EVT_ENCODER_CW:
            if (af_gain < 63) af_gain++;
            bk4829_write_reg(RX_CHIP, 0x48,
                             0x8000u | ((uint16_t)af_gain << 4) | 15u);
            break;
        case EVT_ENCODER_CCW:
            if (af_gain > 0) af_gain--;
            bk4829_write_reg(RX_CHIP, 0x48,
                             0x8000u | ((uint16_t)af_gain << 4) | 15u);
            break;
        default:
            break;
        }
    }

    backlight_tick(TICK_DISPLAY_MS);
    battery_draw();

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
            /* Both chips side by side: RSSI (0x67) and the noise/status word
             * (0x0C). The chip on the UHF path is the one whose RSSI moves when
             * a UHF transmitter keys nearby. */
            /* Bytes seen on the Bluetooth UART.
             *
             * The BLE handshake is being written to the module's ffe1
             * characteristic and the radio is not acknowledging. That has two
             * very different causes -- the module is not forwarding to USART1
             * at all, or it is and the reply is not getting back -- and this
             * counter separates them. If it stays at zero while a BLE client
             * writes, nothing is reaching the CPU and the fault is in the
             * module or its baud rate, not in our listener. */
            /* Drain and print whatever arrived on the Bluetooth UART.
             *
             * The count alone said 14 bytes written over BLE arrive as 45,
             * which is a baud mismatch, but not which baud. The actual bytes
             * settle it: at 3x too fast each real byte smears into about three,
             * and the bit pattern shows the ratio directly. Guessing rates one
             * rebuild at a time would be slower and less certain. */
            /*
             * The bit-period measurement that used to live here has been
             * removed now that it has answered its question: the module's UART
             * is 9600 baud (12477 cycles at 120 MHz = 104 us per bit).
             *
             * It had to go, because leaving it in broke the link it was built
             * to diagnose. Measuring means taking USART1 off the pin to read
             * PA10 as a plain input, and it ran every two display ticks for
             * 300 ms at a time -- so the Bluetooth UART was dead roughly 80% of
             * the time. A flash could only start if its handshake happened to
             * land in a gap between measurements, which is precisely the
             * "first attempt fails, retry works" behaviour seen over BLE. The
             * transfer itself was unaffected only because updater_run() takes
             * over the UART and never returns here.
             *
             * If the rate ever needs re-measuring, do it once behind an
             * explicit trigger, not continuously in the display loop.
             *
             * That trigger is below: send 'm' down the serial port and the
             * radio takes one 300 ms sample. Serial is the right side to
             * trigger from precisely because the thing being measured is the
             * Bluetooth side -- the measurement cannot disturb the traffic
             * that is prompting it, and it only happens when asked.
             */
            if (uart_cps_rx_available()) {
                int16_t cmd = uart_cps_rx_read();
                if (cmd == 'm') {
                    volatile uint32_t *demcr    = (volatile uint32_t *)0xE000EDFCUL;
                    volatile uint32_t *dwt_ctrl = (volatile uint32_t *)0xE0001000UL;
                    volatile uint32_t *cyccnt   = (volatile uint32_t *)0xE0001004UL;

                    *demcr    |= (1UL << 24);      /* TRCENA    */
                    *dwt_ctrl |= (1UL << 0);       /* CYCCNTENA */

                    USART1->CR1 = 0;               /* release the pin */
                    gpio_config_pin(BT_RX_PORT, BT_RX_PIN,
                                    GPIO_MODE_INPUT, GPIO_CNF_FLOATING);

                    /* Histogram the intervals rather than keeping the smallest.
                     *
                     * Taking the minimum is what a bit-period measurement
                     * wants in principle, but it is only as good as the
                     * cleanest edge on the line, and a single glitch defines
                     * the answer. In practice it returned 12164, 497925, 17120
                     * and 23037 baud on four consecutive samples of the same
                     * steady 0x55 stream -- the 497925 came from one 241-cycle
                     * interval, roughly 2 us, which is no bit period at any
                     * rate this module supports.
                     *
                     * A distribution cannot be captured by one outlier. With
                     * 0x55 every bit is an edge, so the real bit period is
                     * whichever bucket holds the bulk of the intervals, and
                     * glitches show up as a handful in the fast buckets where
                     * they can be seen and disregarded rather than silently
                     * becoming the result.
                     *
                     * Buckets are powers of two in CPU cycles, which separates
                     * every rate of interest at 120 MHz:
                     *   115200 -> 1042 cyc    57600 -> 2083 cyc
                     *    38400 -> 3125 cyc    19200 -> 6250 cyc
                     *     9600 -> 12500 cyc
                     */
                    uint32_t bucket[10] = {0};
                    /* Sum per bucket too, so the peak can be averaged into an
                     * exact bit period. The bucket index alone spans a wide
                     * range -- [1024,2048) cycles covers both 115200 and
                     * 76800 -- and picking between them by eye is guessing. */
                    uint32_t bsum[10] = {0};
                    uint32_t shortest = 0xFFFFFFFFUL;
                    uint32_t edges = 0;
                    uint8_t  prev = gpio_read_pin(BT_RX_PORT, BT_RX_PIN);
                    uint32_t last = *cyccnt;
                    uint32_t start = last;

                    /* 300 ms: long enough that a BLE write lands inside it. */
                    while ((*cyccnt - start) < 36000000UL) {
                        uint8_t now = gpio_read_pin(BT_RX_PORT, BT_RX_PIN);
                        if (now != prev) {
                            uint32_t t = *cyccnt;
                            uint32_t d = t - last;
                            if (d > 40UL && d < shortest)
                                shortest = d;      /* ignore sampling jitter */

                            uint8_t b = 0;
                            uint32_t lim = 256UL;
                            while (b < 9 && d >= lim) { lim <<= 1; b++; }
                            bucket[b]++;
                            bsum[b] += d;

                            last = t;
                            prev = now;
                            edges++;
                        }
                    }

                    /* Restore the UART before reporting, so the window where
                     * Bluetooth is deaf is the sample itself and nothing more. */
                    gpio_config_pin(BT_RX_PORT, BT_RX_PIN,
                                    GPIO_MODE_INPUT, GPIO_CNF_FLOATING);
                    USART1->CR1 = USART_CR1_TE | USART_CR1_RE |
                                  USART_CR1_RXNEIE | USART_CR1_UE;

                    dbg_puts("[RUNG5] measure: edges=");
                    dbg_dec_u32(edges);
                    if (edges > 8 && shortest != 0xFFFFFFFFUL) {
                        dbg_puts(" shortest=");
                        dbg_dec_u32(shortest);

                        /* The dominant bucket is the bit period; report the
                         * baud implied by its midpoint. */
                        uint8_t top = 0;
                        for (uint8_t b = 1; b < 10; b++)
                            if (bucket[b] > bucket[top]) top = b;
                        /* Bucket b holds [256<<(b-1), 256<<b); bucket 0 holds
                         * [0,256). An earlier version printed 256<<b as the
                         * LOWER bound, which reported a real 9600 link as 4882
                         * baud -- the measurement was right and the label was
                         * wrong, which is the more dangerous of the two. */
                        uint32_t lo = top ? (256UL << (top - 1)) : 0UL;
                        uint32_t hi = (256UL << top) - 1UL;
                        uint32_t avg = bucket[top] ? bsum[top] / bucket[top] : 1UL;
                        (void)avg; (void)lo; (void)hi;

                        dbg_puts(" peak=");
                        dbg_dec_u32(lo);
                        dbg_puts("-");
                        dbg_dec_u32(hi);
                        dbg_puts(" cyc avg=");
                        dbg_dec_u32(avg);
                        dbg_puts(" -> baud ");
                        dbg_dec_u32(120000000UL / avg);

                        /* Print the whole distribution too. The peak alone is
                         * a conclusion; the histogram is the evidence for it,
                         * and shows at a glance whether the traffic was clean
                         * or the sample was mostly idle. */
                        dbg_puts("  hist:");
                        for (uint8_t b = 0; b < 10; b++) {
                            dbg_puts(" ");
                            dbg_dec_u32(bucket[b]);
                        }
                    } else {
                        /* Report the miss rather than printing nothing. A
                         * silent no-op is indistinguishable from a hung radio,
                         * and that ambiguity has cost time before. */
                        dbg_puts(" (no traffic during the sample window)");
                    }
                    dbg_newline();
                }
            }

            {
                uint16_t n = uart_bt_rx_available();
                if (n) {
                    dbg_puts("[RUNG5] btraw:");
                    for (uint16_t k = 0; k < n && k < 48; k++) {
                        int16_t c = uart_bt_rx_read(); (void)c; (void)c;
                        if (c < 0) break;
                        dbg_puts(" ");
                        dbg_hex8((uint8_t)c);
                    }
                    dbg_newline();
                    uart_bt_rx_flush();
                }
            }

            /* Read the AF registers back from the chip rather than trusting what
         * we believe we wrote. The knob reportedly raises the volume even
         * though it starts at maximum, which can only mean the register does
         * not hold what this code thinks it does. Reading settles it. */
        dbg_puts("[AF] want=");
        dbg_dec_u32(af_gain);
        dbg_puts(" r48=");
        dbg_hex32(bk4829_read_reg(RX_CHIP, 0x48));
        dbg_puts(" r47=");
        dbg_hex32(bk4829_read_reg(RX_CHIP, 0x47));
        dbg_puts(" r43=");
        dbg_hex32(bk4829_read_reg(RX_CHIP, 0x43));
        dbg_newline();

        dbg_puts("[RUNG5] chip0 rssi=");
            dbg_hex32(bk4829_read_reg(BK4829_CHIP0, 0x67));
            dbg_puts(" st=");
            dbg_hex32(bk4829_read_reg(BK4829_CHIP0, 0x0C));
            dbg_puts("   chip1 rssi=");
            dbg_hex32(bk4829_read_reg(BK4829_CHIP1, 0x67));
            dbg_puts(" st=");
            dbg_hex32(bk4829_read_reg(BK4829_CHIP1, 0x0C));
            dbg_newline();
        }
    }

    /* RSSI and squelch, repainted only on change so a steady signal generates
     * no LCD traffic -- the panel costs ~7 ms per line of large text. */
    /* Smooth the reading and hold the peak.
     *
     * Raw RSSI updates far faster than anyone can read -- it was bouncing
     * through 55-58 several times a second. A simple exponential average makes
     * the number legible, and a decaying peak means a short transmission still
     * leaves a visible mark instead of flickering past between repaints. */
    static uint16_t rssi_avg;
    static uint16_t rssi_peak;
    uint16_t rssi_raw = bk4829_read_rssi(RX_CHIP);

    rssi_avg = rssi_avg ? (uint16_t)((rssi_avg * 7u + rssi_raw) / 8u) : rssi_raw;
    if (rssi_raw > rssi_peak)
        rssi_peak = rssi_raw;
    else if (rssi_peak > rssi_avg)
        rssi_peak--;                       /* slow decay back to the floor */

    uint16_t rssi = rssi_avg;

    /* Squelch comes from the chip. It only started reporting once the RF front
     * end was enabled -- before that it read closed because nothing was
     * reaching the receiver, not because the bit was faulty. */
    /* The chip's own squelch bit, which works now that the front end is on. */
    uint8_t  sql  = sql_open;      /* the gate's decision, not a second opinion */

    if (rssi != drawn_rssi) {
        char buf[32], num[12];
        uint8_t i = str_put(buf, 0, "RSSI ");
        u32_str(rssi, num);
        i = str_put(buf, i, num);
        i = str_put(buf, i, " pk ");
        u32_str(rssi_peak, num);
        i = str_put(buf, i, num);
        /* Register 0x43 is the filter bandwidth on the BK4819, whose AF gain
         * register matches this chip's exactly. Our init sequence never writes
         * it, so this shows whatever the reset default is. Read only: shown to
         * find out what is there before anything writes to it. */
        i = str_put(buf, i, " af");
        u32_str(af_gain, num);
        i = str_put(buf, i, num);
        i = str_put(buf, i, " bw");
        u32_str(bk4829_read_reg(RX_CHIP, 0x43), num);
        i = str_put(buf, i, num);
        pad_to(buf, i, 24);
        font_draw_string(FONT_MEDIUM, X_MARGIN, Y_RSSI, buf, C_INFO, BG);
        drawn_rssi = rssi;
    }

    /*
     * Squelch hang, then mute.
     *
     * The gate used to be evaluated raw, every display tick: open the speaker
     * when the bit is set, mute it when it clears. The chip's squelch bit
     * genuinely flickers on a real signal -- reported from the radio as squelch
     * dropping and reopening several times while the far end stayed keyed, and
     * as a tick that did not line up with the displayed state -- so that gate
     * was driving a hardware mute on and off many times a second in the middle
     * of speech.
     *
     * Chopped audio is what "weird reverberation" sounds like, and it also
     * accounts for the ticking: PE1 is a hard mute, so every transition is a
     * step in the signal.
     *
     * Every real radio holds the audio open for a short time after squelch
     * drops, for exactly this reason. Level hysteresis alone cannot fix it
     * because the dips are in time, not amplitude: the carrier really does fade
     * for a moment, and the correct response is to wait rather than to slam the
     * gate.
     *
     * Opening stays instant. Only the close is delayed, so no speech is lost at
     * the start of a transmission.
     */

    /*
     * Mute the speaker while squelch is closed.
     *
     * TEST1 settled where the static comes from: with both chips in standby and
     * their AF registers zeroed, the speaker went silent. So the hiss is
     * genuine demodulated noise out of chip 0, and the audio path from chip to
     * speaker was correct the whole time.
     *
     * An FM receiver with no carrier hisses; real radios are quiet because
     * squelch gates the audio. This rung never did that -- it held the speaker
     * open permanently -- so the static was a missing feature rather than a
     * fault, and several flashes went into hunting it as one.
     *
     * Gating here also helps the open question: with the noise muted, whatever
     * arrives during a transmission is far easier to hear.
     */
    if (sql != drawn_sql) {
        char buf[32];
        pad_to(buf, str_put(buf, 0, sql ? "SQL OPEN" : "SQL closed"), 20);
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
