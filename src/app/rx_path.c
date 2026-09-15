/*
 * rx_path.c - putting the radio into receive on a frequency.
 *
 * WHAT THIS IS, AFTER GETTING IT WRONG
 *
 * The first version of this file copied rung 5's static rx_audio_path(), on
 * the reasoning that rung 5 is the rung that proved reception. That was wrong
 * and made a working radio deaf, for a reason worth recording.
 *
 * Rung 5 establishes its own audio and RF state because it runs its own
 * audio_init() and bk4829_init(). The current firmware does not: main.c
 * configures the RF relays, the amplifier rail and the audio routing during
 * boot, before any rung starts, and leaves them correct. Rung 7 receives
 * while doing nothing more than tuning, setting bandwidth and setting the
 * squelch level -- it never touches a GPIO.
 *
 * So there are two complete, self-consistent bring-up sequences in this tree,
 * and mixing them produces neither. Applying rung 5's GPIO state on top of
 * main.c's boot state overrode settings that were already right -- including
 * PB8 HIGH, which rung 5's own comment says is wrong and which its code sets
 * anyway.
 *
 * This file is the second sequence: what a rung running under main.c needs,
 * which is the one every current build uses.
 *
 * WHAT MAIN.C HAS ALREADY DONE BY THE TIME A RUNG STARTS
 *
 *   PC12 HIGH   audio routed from the radio, not the DAC beep path
 *   PE4         amplifier rail on
 *   PB8 LOW     amp enable left low, as the OEM leaves it outside beeps
 *   RF relays   set for receive
 *   chip 0      AF configured for receive, chip 1 taken off the audio bus
 *
 * Do not repeat any of it. If reception is wrong, the fault is in main.c's
 * boot sequence and belongs there, where one fix serves every build.
 */

#include "app/rx_path.h"

#include "app/rxgate.h"
#include "drivers/bk4829.h"
#include "drivers/gpio.h"
#include "at32f403a.h"

/* Above this the radio uses its UHF front end. GMRS at 462 MHz is UHF. */
#define UHF_THRESHOLD_HZ  300000000UL

/*
 * Select the RF receive path for a band.
 *
 * MEASURED, not assumed: with these left alone the chip sits correctly in RX,
 * tuned to the right frequency, with the right bandwidth and AF routing -- and
 * register 0x67 reads 0x0000. Not a noise floor, zero. Nothing is reaching the
 * front end because every receive relay and the LNA are off.
 *
 * Only rung 5 ever set them, which is why rung 5 is the only build that has
 * reliably heard anything. Everything else inherited whatever state boot left,
 * and that state has the receive path open.
 *
 * Deliberately narrow: this touches the RF relays and nothing else. PE7 and
 * PB8 are left exactly as main.c set them, because the previous attempt at
 * this changed those too and could not tell which half mattered.
 */
static void rf_relays_rx(uint32_t hz)
{
    /* These may still be in their reset state, which is floating input.
     * Setting a pin that is not an output only engages a weak pull-up, which
     * is not enough to drive a relay -- the same trap PB8 had. */
    gpio_config_pin(GPIOE, GPIO_PIN_12, GPIO_MODE_OUT_2MHZ, GPIO_CNF_PP);
    gpio_config_pin(GPIOE, GPIO_PIN_13, GPIO_MODE_OUT_2MHZ, GPIO_CNF_PP);
    gpio_config_pin(GPIOE, GPIO_PIN_14, GPIO_MODE_OUT_2MHZ, GPIO_CNF_PP);
    gpio_config_pin(GPIOB, GPIO_PIN_0,  GPIO_MODE_OUT_2MHZ, GPIO_CNF_PP);
    gpio_config_pin(GPIOB, GPIO_PIN_1,  GPIO_MODE_OUT_2MHZ, GPIO_CNF_PP);

    gpio_clear_pin(GPIOB, GPIO_PIN_1);              /* V3T_EN  off */
    gpio_clear_pin(GPIOE, GPIO_PIN_14);             /* SW3T_EN off */

    if (hz >= UHF_THRESHOLD_HZ) {
        gpio_clear_pin(GPIOE, GPIO_PIN_12);         /* U3R off     */
        gpio_set_pin(GPIOE, GPIO_PIN_13);           /* U6R on, UHF */
    } else {
        gpio_set_pin(GPIOE, GPIO_PIN_12);           /* U3R on, VHF */
        gpio_clear_pin(GPIOE, GPIO_PIN_13);         /* U6R off     */
    }

    gpio_set_pin(GPIOB, GPIO_PIN_0);                /* V3R_EN, LNA */
}

void rx_path_receive(uint32_t hz)
{
    if (!hz) {
        bk4829_standby(BK4829_CHIP0);
        return;
    }

    bk4829_set_frequency(BK4829_CHIP0, hz);

    /* After tuning: the band decides the relay, so a retune across the
     * VHF/UHF boundary has to revisit it. */
    rf_relays_rx(hz);
}

void rx_path_set_bandwidth(uint8_t wide)
{
    bk4829_set_bandwidth(BK4829_CHIP0, wide);
}

void rx_path_set_squelch(uint8_t level_1_9)
{
    /*
     * The measured span, from rung 7. The noise floor sits at 76-82 and a real
     * signal at 196-226, so even level 1 must clear the interference seen at
     * 157-168 or the radio will not sit still.
     */
    if (level_1_9 < 1u) level_1_9 = 1u;
    if (level_1_9 > 9u) level_1_9 = 9u;
    rxgate_set_open_level((uint16_t)(165u + (uint16_t)level_1_9 * 5u));
}
