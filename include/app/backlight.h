/*
 * backlight.h - Display and keypad illumination with an inactivity timeout.
 *
 * The radio spends most of its life sitting on a desk doing nothing, and the
 * backlight is the largest continuous current draw that serves no purpose in
 * that state. This turns it off after a period with no user input and brings
 * it straight back on the moment anything is touched.
 *
 * While blanked, the green LED pulses briefly every two seconds so a powered
 * radio is still distinguishable from a dead one -- with the panel dark there
 * is nothing else on the front of the radio that says it is on.
 *
 * USAGE
 *
 *   backlight_init(BACKLIGHT_TIMEOUT_DEFAULT);   // on, timer running
 *   backlight_poke();                            // any user input
 *   backlight_tick(TICK_DISPLAY_MS);             // once per display tick
 *
 * The tick interval is passed in rather than assumed, so the timeout stays
 * honest if the scheduler rate changes.
 */

#ifndef APP_BACKLIGHT_H
#define APP_BACKLIGHT_H

#include <stdint.h>

/* Timeouts in milliseconds. 0 means never blank. */
#define BACKLIGHT_TIMEOUT_DEFAULT   10000u
#define BACKLIGHT_ALWAYS_ON         0u

/*
 * Initialise. Turns the illumination on and starts the inactivity timer.
 * Safe to call after lcd_init(), which configures the pins.
 */
void backlight_init(uint32_t timeout_ms);

/*
 * Register user activity: turn on if off, and restart the timer.
 * Cheap enough to call on every input event.
 */
void backlight_poke(void);

/*
 * Advance the inactivity timer by elapsed_ms and blank if it expires.
 * Call from a periodic task.
 */
void backlight_tick(uint32_t elapsed_ms);

/* Change the timeout at runtime. BACKLIGHT_ALWAYS_ON disables blanking and
 * lights it immediately. */
void backlight_set_timeout(uint32_t timeout_ms);

/* Non-zero if currently lit. */
uint8_t backlight_is_on(void);

#endif /* APP_BACKLIGHT_H */
