/*
 * rxgate.c - Squelch decision and speaker gating.
 *
 * Every threshold here is measured on this radio over the Bluetooth console,
 * not chosen by feel:
 *
 *     noise floor              76 - 82
 *     interference / birdies  157 - 168
 *     a real transmitter      196 - 226
 *
 * THE SQUELCH USES THREE SIGNALS, NOT ONE
 *
 * Each was added because a single rule fixed one symptom and caused another.
 * The tail on unkey and the cut-outs mid-speech traded places three times
 * before it was clear they are different questions:
 *
 *   level     is this sample strong enough to be a signal at all
 *   duration  has it held long enough to be speech rather than a burst
 *   depth     is this drop a dip in modulation or the carrier ending
 *
 * Opening needs level and duration. Closing distinguishes by depth: a shallow
 * drop waits out a debounce so speech is not chopped, while a collapse to the
 * noise floor closes at once so the noise tail is not heard.
 */

#include "app/rxgate.h"

#include "drivers/bk4829.h"
#include "app/audio.h"

/* Which chip feeds the speaker. Only chip 0 is tuned; chip 1 is held off the
 * audio bus because an untuned demodulator sharing it mixes in a second
 * signal. */
#define RXGATE_CHIP     BK4829_CHIP0

#define RXGATE_TICK_MS      5u      /* must match the registered task rate */

#define RXGATE_OPEN_RSSI  180u      /* default; see rxgate_set_open_level() */
#define RXGATE_OPEN_MS     30u      /* long enough to reject a burst */
#define RXGATE_CLOSE_RSSI 150u      /* below the dips inside real speech */
#define RXGATE_CLOSE_MS   200u
#define RXGATE_DEAD_RSSI  130u      /* a collapse, not a dip: close at once */

/*
 * Startup silence.
 *
 * A timer alone is not enough. If the carrier bit reads set while the receiver
 * is still coming up, the first thing the gate does when a timer expires is
 * unmute into the noise floor. So the gate also refuses to unmute until it has
 * seen squelch read CLOSED at least once: the chip has to prove it can tell
 * there is no signal before its opinion that there is one is worth acting on.
 */
#define RXGATE_STARTUP_MS 1500u

static uint16_t open_level = RXGATE_OPEN_RSSI;
static uint16_t startup_hold;
static uint8_t  seen_closed;
static uint8_t  sql_open;
static uint16_t last_rssi;

void rxgate_init(void)
{
    startup_hold = RXGATE_STARTUP_MS / RXGATE_TICK_MS;
    seen_closed  = 0;
    sql_open     = 0;
    last_rssi    = 0;
    audio_speaker_mute();
}

void rxgate_poll(void)
{
    uint16_t rssi = bk4829_read_rssi(RXGATE_CHIP);
    uint8_t  bits = bk4829_is_squelch_open(RXGATE_CHIP) ? 1u : 0u;

    last_rssi = rssi;

    if (startup_hold) {
        startup_hold--;
        audio_speaker_mute();
        return;
    }

    if (!bits)
        seen_closed = 1;

    if (!seen_closed) {
        audio_speaker_mute();
        return;
    }

    static uint8_t open_run, close_run;

    if (!sql_open) {
        if (bits && rssi >= open_level) {
            if (++open_run >= (RXGATE_OPEN_MS / RXGATE_TICK_MS)) {
                sql_open = 1;
                open_run = 0;
            }
        } else {
            open_run = 0;
        }
    } else if (rssi < RXGATE_DEAD_RSSI) {
        sql_open  = 0;          /* carrier gone, not dipping */
        close_run = 0;
    } else if (rssi < RXGATE_CLOSE_RSSI) {
        if (++close_run >= (RXGATE_CLOSE_MS / RXGATE_TICK_MS)) {
            sql_open  = 0;
            close_run = 0;
        }
    } else {
        close_run = 0;
    }

    if (sql_open)
        audio_speaker_unmute();
    else
        audio_speaker_mute();
}

uint8_t rxgate_is_open(void)
{
    return sql_open;
}

uint16_t rxgate_rssi(void)
{
    return last_rssi;
}

void rxgate_set_open_level(uint16_t rssi)
{
    open_level = rssi;
}
