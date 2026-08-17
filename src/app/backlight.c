/*
 * backlight.c - Display and keypad illumination with an inactivity timeout.
 *
 * WHAT DRIVES WHAT
 *
 * Two pins carry the illumination, and both are switched together here:
 *
 *   PC6  primary backlight enable
 *   PB3  the OEM toggles this alongside PC6
 *
 * lcd_backlight_on() and _off() already drive both, so this module is a timer
 * on top of them rather than a second GPIO driver -- one place that owns those
 * pins, not two disagreeing about their state.
 *
 * PB3 is described in the pinmap as a "secondary backlight driver enable",
 * which is an inference from watching the OEM toggle it with PC6, not a
 * measurement. It may well be the keypad illumination on its own rail; the
 * split has never been confirmed on hardware. That ambiguity does not affect
 * this feature -- blanking for power saving wants both off and both on
 * together either way -- but it does mean the two cannot yet be dimmed
 * independently. Confirming it needs one build that drives PC6 and PB3
 * separately and someone looking at the radio.
 *
 * WHY A TICK COUNTER RATHER THAN A CLOCK
 *
 * There is no global millisecond counter in this firmware. The scheduler calls
 * tasks at a known period, so the caller passes its own interval in and the
 * arithmetic stays correct if that period is ever changed -- which counting
 * bare ticks would not.
 */

#include "app/backlight.h"

#include "drivers/lcd.h"
#include "drivers/gpio.h"
#include "rt950_pinmap.h"

/*
 * Standby heartbeat.
 *
 * Blanking the panel makes a working radio look like a dead one -- there is
 * nothing else on the front of it that says "powered". The green LED takes
 * over that job for exactly as long as the screen cannot do it.
 *
 * It pulses only while blanked, and briefly. Running it while the screen is
 * lit would tell the user nothing they cannot already see, and a 3% duty cycle
 * keeps the indicator from undoing the power saving it is advertising.
 *
 * A blink rather than a breathe: this is driven from the display task at 33 ms,
 * so the finest brightness ramp available is about 30 steps per second, and
 * fading an LED at that rate looks like a fault rather than a breath. Breathing
 * needs software PWM on a faster task -- PC14 is not on a timer output, so it
 * cannot be done in hardware.
 */
#define HEARTBEAT_PERIOD_MS   2000u
#define HEARTBEAT_ON_MS         66u    /* two display ticks, so it is not
                                        * rounded away by the 33 ms tick */

static uint32_t timeout_ms;      /* 0 = never blank */
static uint32_t hb_ms;           /* phase within the heartbeat period */
static uint32_t idle_ms;         /* time since the last poke */
static uint8_t  lit;

/* The green LED is active HIGH: power.c clears it to turn it off, and
 * lcd_init() leaves it clear so that whatever decides to signal with it owns
 * it. That is this module, while the panel is dark. */
static void led_on(void)  { gpio_set_pin(LED_GREEN_PORT, LED_GREEN_PIN); }
static void led_off(void) { gpio_clear_pin(LED_GREEN_PORT, LED_GREEN_PIN); }

void backlight_init(uint32_t t_ms)
{
    timeout_ms = t_ms;
    idle_ms    = 0;
    hb_ms      = 0;
    lit        = 1;
    lcd_backlight_on();
    led_off();
}

void backlight_poke(void)
{
    idle_ms = 0;

    /* Only touch the pins on a real transition. A poke arrives on every key
     * and every encoder detent, and re-driving the GPIO on each one would put
     * needless traffic on a pin that is already in the right state. */
    if (!lit) {
        lit = 1;
        lcd_backlight_on();
        led_off();          /* the screen is the indicator again */
    }
}

void backlight_tick(uint32_t elapsed_ms)
{
    if (lit) {
        if (timeout_ms == BACKLIGHT_ALWAYS_ON)
            return;

        /* Saturate rather than wrap. At 33 ms a tick this cannot realistically
         * be reached, but a counter that silently wraps past its own limit
         * turns a blanking timeout into a light that stays on forever, and that
         * failure would look like the feature simply not working. */
        if (idle_ms > (0xFFFFFFFFul - elapsed_ms))
            idle_ms = 0xFFFFFFFFul;
        else
            idle_ms += elapsed_ms;

        if (idle_ms >= timeout_ms) {
            lit   = 0;
            hb_ms = 0;
            lcd_backlight_off();
        }
        return;
    }

    /* Blanked: run the standby heartbeat. */
    hb_ms += elapsed_ms;
    if (hb_ms >= HEARTBEAT_PERIOD_MS)
        hb_ms = 0;

    if (hb_ms < HEARTBEAT_ON_MS)
        led_on();
    else
        led_off();
}

void backlight_set_timeout(uint32_t t_ms)
{
    timeout_ms = t_ms;
    idle_ms    = 0;

    /* Switching to always-on while blanked should light it now, not wait for
     * the next input. */
    if (t_ms == BACKLIGHT_ALWAYS_ON && !lit) {
        lit = 1;
        lcd_backlight_on();
        led_off();
    }
}

uint8_t backlight_is_on(void)
{
    return lit;
}
