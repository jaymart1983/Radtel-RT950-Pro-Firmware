/*
 * adc.c - ADC driver for AT32F403A on the RT-950 Pro
 *
 * Uses ADC2 for single-shot conversions, matching V0.27 OEM firmware:
 *   ADC_Read_PA1 @ fw 0x08013820 - audio level, channel 1, 8-bit result
 *   ADC_Read_PA0 @ fw 0x0801385C - battery voltage, channel 0, 8-bit result
 *   ADC_Init     @ fw 0x080227AC - prescaler /6, cal, SW trigger enable
 *
 * CAUTION: the first two attributions are backwards with respect to this
 * radio. Measurement says battery is channel 1 and the AF envelope is channel
 * 0. The OEM naming is kept above only so those addresses stay findable; the
 * evidence is on adc_read_battery() and adc_read_audio_level() below.
 *
 * Both OEM read functions follow the same pattern:
 *   1. adc_regular_channel_set(ADC2, ch, seq=1, sample_time=7)  [239.5 cycles]
 *   2. adc_ordinary_software_trigger_enable(ADC2, TRUE)
 *   3. Poll CCE flag (end of conversion)
 *   4. Clear CCE flag
 *   5. Read ODT register, extract bits [11:4] via UBFX -> 8-bit result
 */

#include "drivers/adc.h"
#include "drivers/gpio.h"

/* Spin bound for the end-of-conversion poll. A 239.5-cycle conversion at
 * 10 MHz is ~24 us; this is far longer and only trips on a wedged ADC. */
#define ADC_EOC_TIMEOUT     100000UL

/* ========================================================================
 *  adc_init - Enable ADC2 clock, configure pins, power on, calibrate.
 *
 *  OEM ADC_Init @ fw 0x080227AC:
 *    1. CRM CFGR ADCPRE = /6 -> ADC clock = APB2 60 MHz / 6 = 10 MHz
 *    2. APB2EN |= 0x600 (enables both ADC1 + ADC2 clocks)
 *    3. adc_init(ADC2, default config)
 *    4. adc_regular_channel_set(ADC2, ch=1, seq=2, smp=7)
 *    5. adc_enable(ADC2, TRUE)  [CR2 |= ADON]
 *    6. Reset calibration (CR2 |= RSTCAL, wait)
 *    7. Start calibration (CR2 |= CAL, wait)
 *    8. adc_ordinary_software_trigger_enable(ADC2, TRUE)
 * ======================================================================== */

void adc_init(void)
{
    /* Set ADC prescaler to PCLK2/6 (60 MHz / 6 = 10 MHz)
     * OEM: CRM_CFGR &= 0xEFFF3FFF; CRM_CFGR |= 0x8000 @ fw 0x080227B4 */
    CRM->CFGR = (CRM->CFGR & ~CRM_CFGR_ADCPRE_MASK) | CRM_CFGR_ADCPRE_DIV6;

    /* Enable ADC1 + ADC2 peripheral clocks (OEM enables both @ fw 0x080227BC) */
    CRM->APB2EN |= CRM_APB2EN_ADC1EN | CRM_APB2EN_ADC2EN;

    /* Configure PA0, PA1, PA2 as analog input (GPIOA clock already enabled).
     * PA2 = ADC12_CH2 (RSSI) - OEM adc2_convert_read reads PA2 first. */
    gpio_config_pin(GPIOA, GPIO_PIN_0, GPIO_MODE_INPUT, GPIO_CNF_ANALOG);
    gpio_config_pin(GPIOA, GPIO_PIN_1, GPIO_MODE_INPUT, GPIO_CNF_ANALOG);
    gpio_config_pin(GPIOA, GPIO_PIN_2, GPIO_MODE_INPUT, GPIO_CNF_ANALOG);

    /* Configure ADC2: single conversion, right-aligned, SW trigger */
    ADC2->CR1 = 0;
    ADC2->CR2 = ADC_CR2_ADON | ADC_CR2_EXTTRIG | ADC_CR2_EXTSEL_SWSTART;

    /* Brief stabilization delay (per datasheet: tSTAB ~ 1 us) */
    for (volatile uint32_t i = 0; i < 72; i++) {
        /* ~1 us at 120 MHz with loop overhead */
    }

    /* Reset calibration (OEM: CR2 |= 8 @ fw 0x08022800).
     * Bounded like every other hardware wait in this layer. These run before
     * the scheduler starts, so hanging here means a radio that never boots at
     * all -- worse to debug than a bad reading, not better. */
    {
        uint32_t spins = 0;
        ADC2->CR2 |= ADC_CR2_RSTCAL;
        while ((ADC2->CR2 & ADC_CR2_RSTCAL) && ++spins <= ADC_EOC_TIMEOUT)
            ;
    }

    /* Start calibration (OEM: CR2 |= 4 @ fw 0x08022810) */
    {
        uint32_t spins = 0;
        ADC2->CR2 |= ADC_CR2_CAL;
        while ((ADC2->CR2 & ADC_CR2_CAL) && ++spins <= ADC_EOC_TIMEOUT)
            ;
    }
}

/* ========================================================================
 *  adc_read_channel - Single-shot conversion on the given channel.
 *
 *  OEM uses sample time = 7 (239.5 cycles, the maximum) for both channels.
 *  Verified from ADC_Read_PA1 @ fw 0x08013820: movs r3, 7 (SMP arg)
 *  and ADC_Read_PA0 @ fw 0x0801385C: movs r3, 7
 *
 *  Returns 12-bit right-aligned result (0-4095).
 * ======================================================================== */

uint16_t adc_read_channel(uint8_t channel)
{
    /* Set sample time for channel (239.5 cycles, matching OEM) */
    if (channel < 10) {
        /* SMPR2 covers channels 0-9, 3 bits each */
        uint32_t shift = (uint32_t)channel * 3;
        uint32_t reg = ADC2->SMPR2;
        reg &= ~(7UL << shift);
        reg |= ((uint32_t)ADC_SMP_239_5 << shift);
        ADC2->SMPR2 = reg;
    } else {
        /* SMPR1 covers channels 10-17, 3 bits each */
        uint32_t shift = ((uint32_t)channel - 10) * 3;
        uint32_t reg = ADC2->SMPR1;
        reg &= ~(7UL << shift);
        reg |= ((uint32_t)ADC_SMP_239_5 << shift);
        ADC2->SMPR1 = reg;
    }

    /* Set regular sequence: 1 conversion, channel in SQR3[4:0] */
    ADC2->SQR1 = 0;                        /* L[23:20] = 0 -> 1 conversion */
    ADC2->SQR3 = (uint32_t)channel & 0x1F; /* SQ1[4:0] = channel */

    /* Clear EOC flag */
    ADC2->SR = 0;

    /* Start conversion via SWSTART */
    ADC2->CR2 |= ADC_CR2_SWSTART;

    /* Wait for end of conversion, bounded.
     *
     * This runs from scheduler tasks (battery and audio level), so an ADC that
     * never signals EOC -- wrong channel, clock disabled, peripheral wedged --
     * would take the whole radio down rather than spoiling one reading. A
     * conversion at 239.5 cycles on a 10 MHz ADC clock is about 24 us, so this
     * bound is several orders of magnitude longer than any real conversion.
     *
     * Returning 0 on timeout is indistinguishable from a genuine zero reading.
     * That is acceptable here because every caller treats the result as a level
     * rather than a control input, and a stuck-at-zero level is visible. */
    uint32_t spins = 0;
    while (!(ADC2->SR & ADC_SR_EOC)) {
        if (++spins > ADC_EOC_TIMEOUT)
            return 0;
    }

    /* Read and return 12-bit result */
    return (uint16_t)(ADC2->DR & 0x0FFF);
}

/* ========================================================================
 *  adc_read_battery - Read battery voltage on PA1 (channel 1).
 *
 *  8-bit result (UBFX bits[11:4]), the same scaling the OEM uses in
 *  ADC_Read_PA0 @ fw 0x0801385C -- but on the channel the hardware actually
 *  has the battery on, which is not the one that name suggests.
 * ======================================================================== */

uint8_t adc_read_battery(void)
{
    /* Channel 1 (PA1), not channel 0.
     *
     * Measured by scanning every ADC channel on a running radio with a charged
     * pack fitted:
     *
     *   ch0 =   69   (55 mV)    <- what this used to read
     *   ch1 = 2461 (1983 mV)    <- battery, via its divider
     *   ch2 = 1233  (993 mV)
     *   ch4 = 2019 (1627 mV)
     *   rest ~0
     *
     * 1983 mV through a roughly 4:1 divider is about 7.9 V, which is right for
     * a charged 2S Li-ion pack. 55 mV is not a battery by any scaling.
     *
     * The pinmap contradicts itself here -- one comment names PA1 as
     * "ADC2_CH1 (battery voltage)", another says ADC_Read_PA0 is the battery
     * sense. The measurement agrees with the first.
     *
     * NOTE: the >> 4 scaling is inherited and NOT calibrated against a known
     * pack voltage. It gives a stable relative reading; converting it to volts
     * needs a real measurement against a meter. */
    return (uint8_t)(adc_read_channel(1) >> 4);
}

/* ========================================================================
 *  adc_read_audio_level - AF envelope level on channel 0 (PA0).
 *
 *  Confirmed by driving the speaker and watching every channel. Playing a
 *  1 kHz tone and stepping the volume gives:
 *
 *      volume     0%   25%   50%   75%  100%
 *      ch0         1    14    48    93   143
 *      ch4 swing  36   812  1610  2418  3231
 *
 *  ch4 is PA4, which is the DAC output pin -- it swings because it *is* the
 *  tone, so it measures what we transmit, not what we hear. It looked like the
 *  obvious answer and is not.
 *
 *  ch0 rises monotonically with loudness and drops back to 1 in silence, and
 *  its min/max spread across 64 samples is only 2-3 counts. That is far too
 *  steady for a microphone listening to a room; it is a rectified envelope
 *  tapped off the AF line, which is also what VOX wants. It agrees with the
 *  pinmap's PA0 = ADC2_CH0 "VOX DETECT".
 *
 *  So both OEM attributions in this file's header comment are swapped with
 *  respect to the hardware: battery is ch1, audio is ch0.
 *
 *  The >> 4 keeps the inherited 8-bit interface, but note that the envelope
 *  only spans about 0..145 of 4095, so this returns roughly 0..9. That is too
 *  coarse to set a VOX threshold against -- use adc_read_audio_level_raw().
 * ======================================================================== */

uint8_t adc_read_audio_level(void)
{
    return (uint8_t)(adc_read_channel(0) >> 4);
}

/* ========================================================================
 *  adc_read_audio_level_raw - the same envelope, undivided.
 *
 *  Full 12-bit reading. Measured range on this radio is about 1 (silent) to
 *  145 (own tone at full volume), so anything building VOX or a level meter
 *  should work from this rather than from the 8-bit form above.
 * ======================================================================== */

uint16_t adc_read_audio_level_raw(void)
{
    return adc_read_channel(0);
}

/* ========================================================================
 *  adc_read_rssi - Read RSSI on PA2 (channel 2).
 *
 *  OEM adc2_convert_read @ fw 0x080227AC reads PA2 as first ADC sample
 *  after init. Used for signal strength indication.
 *  Returns 8-bit value (12-bit >> 4), same scaling as other OEM ADC reads.
 * ======================================================================== */

uint8_t adc_read_rssi(void)
{
    return (uint8_t)(adc_read_channel(2) >> 4);
}
