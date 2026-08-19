/*
 * rxgate.h - Squelch decision and speaker gating.
 *
 * This is the receive behaviour worked out and verified on hardware during the
 * rung 5 bring-up. It lived inside that test file, which meant the real
 * firmware did not have it: the drivers were fixed but the application still
 * held the speaker permanently open and evaluated squelch in two places that
 * disagreed. Moving it here is what makes those findings part of the radio
 * rather than part of a test.
 *
 * ONE DECISION, ONE OWNER
 *
 * rxgate_poll() is the only thing in the firmware that touches the speaker
 * mute, and rxgate_is_open() is the only squelch answer anything should
 * display. Every audio fault in this project so far came from two pieces of
 * code deciding the same thing separately: the display disagreeing with the
 * gate, and a diagnostic overwriting the AF path after init.
 *
 * USAGE
 *   rxgate_init();                                  // at startup
 *   sched_register("rxgate", rxgate_poll, TICK_AUDIO_MS);
 *   if (rxgate_is_open()) ...                       // for display only
 */

#ifndef APP_RXGATE_H
#define APP_RXGATE_H

#include <stdint.h>

/* Reset state and mute the speaker. Call before the scheduler starts. */
void rxgate_init(void);

/*
 * Decide squelch and drive the mute. Register at TICK_AUDIO_MS.
 *
 * Must run far faster than the display rate: at 33 ms up to a full frame of
 * unmuted noise escapes when the far end unkeys, which is plainly audible.
 */
void rxgate_poll(void);

/* The current squelch state. Display only: do not re-derive it. */
uint8_t rxgate_is_open(void);

/* Last RSSI sampled by the gate, for display. */
uint16_t rxgate_rssi(void);

/*
 * Set the RSSI a signal must reach before the audio opens.
 *
 * This is the squelch level. Measured on this radio the noise floor sits at
 * 76-82, interference and birdies at 157-168, and a real transmitter at
 * 196-226, so anything below about 170 will not sit still on a quiet channel.
 */
void rxgate_set_open_level(uint16_t rssi);

#endif /* APP_RXGATE_H */
