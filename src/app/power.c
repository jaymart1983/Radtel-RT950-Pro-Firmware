/*
 * power.c - Power management for the RT-950 Pro
 *
 * Battery: ADC2 channel 1 (PA1), 12-bit result shifted to 8-bit for
 * threshold comparison.  Voltage: mV = adc_8bit x 482 / 10.
 *
 * Seven ascending thresholds define 8 battery states.  Threshold[6] is
 * forced to 0xBB (~9.01V) per RE analysis of calibration loader.
 *
 * Auto power-off: idle counter incremented by power_poll() (~1Hz).
 *
 * Hardware power-off: PE0 is the power switch input. A sustained HIGH
 * (100ms) triggers a shutdown sequence that saves state, disables
 * peripherals, powers down BT (PB9), and releases the PA11 main power hold
 * latch (falling back to STOP mode if the rail stays up, e.g. USB power).
 *
 * Backlight: direct GPIO on LCD_BL_PORT / LCD_BL_PIN (PC6).
 */

#include "app/power.h"
#include "app/audio.h"
#include "app/settings.h"
#include "kernel/event.h"
#include "drivers/adc.h"
#include "drivers/bk4829.h"
#include "drivers/gpio.h"
#include "drivers/lcd.h"
#include "drivers/dac_audio.h"
#include "rt950_pinmap.h"
#include "cortex_m4.h"
#include "debug_uart.h"
#include <stddef.h>

/*
 * Default thresholds (ascending, 8-bit ADC scale) matching stock V0.27 /
 * RT-950 Pro 0x00F200 gauge. Overwritten at runtime by power_set_thresholds()
 * when valid calibration data is loaded from flash 0x00F200.
 */
static uint8_t batt_thresholds[7] = {
    0x81, 0x87, 0x8E, 0x93, 0x98, 0xA0, 0xBB
};

static uint16_t auto_off_minutes;
static uint32_t idle_seconds;

/* Low-battery alert: beep every 30s when battery <= BATT_LOW */
#define LOW_BATT_BEEP_INTERVAL  30   /* seconds between warning beeps */
static uint8_t  low_batt_counter;     /* seconds since last beep */
static uint8_t  low_batt_alert;       /* 1 = in low-battery state */

/* Auto keypad lock: lock after 60s of inactivity */
#define AUTO_KEYLOCK_SECONDS  60
static uint32_t keylock_idle_seconds;

/* Power button (PE0) long-press detection.
 * The power switch is a knob/switch - PE0 reads LOW when pressed.
 * We debounce at 50 Hz (called from power_button_poll) and require
 * 75 consecutive LOW reads (~1.5 seconds) for a long press. */
/* Debounce for the power switch, in 20 ms poll intervals.
 *
 * This was 75 (1.5 s), which treated the knob as though it were a button being
 * held down. It is not a button -- it is a position switch, and once it is in
 * the OFF position it stays there. All that is needed is enough time to reject
 * contact bounce while the wiper crosses, not a deliberate-intent hold. The
 * 1.5 s delay was plainly visible as a lag between turning the knob and the
 * radio dying.
 *
 * 5 intervals = 100 ms: far longer than any mechanical bounce, short enough to
 * feel immediate. */
#define PWR_BTN_LONG_PRESS_COUNT  5   /* 5 x 20ms = 100 ms */
static uint16_t pwr_btn_held_count;
static uint8_t  pwr_btn_shutdown_triggered;

/*
 * State that survives a reset, so boot can tell "switched off" from "crashed".
 *
 * The bootloader starts the independent watchdog before it jumps to us, and the
 * watchdog keeps counting in STOP mode. Nothing can feed it while the core is
 * asleep, so a switched-off radio used to be reset every few seconds, and every
 * reset ran a full boot -- power latch, display, splash, radio -- before the
 * power knob check noticed the switch was off and slept again. That loop
 * drained a full battery overnight with the switch off.
 *
 * power_off() now sets this marker, and power_boot_check() at the very top of
 * main() goes straight back to sleep when it is set and the switch still reads
 * off. A watchdog reset then costs the bootloader's time and a few milliseconds
 * of ours, not a full boot.
 */
#define PWR_OFF_MAGIC  0x0FF5EE9DUL
__attribute__((section(".noinit"))) static uint32_t pwr_off_marker;
__attribute__((section(".noinit"))) uint32_t pwr_off_wakes;

extern void delay_ms(uint32_t ms);

/* ========================================================================
 *  power_init - Set up ADC and reset auto-off state.
 *
 *  OEM boot sets PA11 HIGH (main power hold latch) and configures PE0 as
 *  input (power switch).
 * ======================================================================== */

void power_init(void)
{
    auto_off_minutes = 0;
    idle_seconds = 0;
    pwr_btn_held_count = 0;
    pwr_btn_shutdown_triggered = 0;

    /* Configure PE0 (power switch) as input with pull-up */
    gpio_config_pin(PWR_SWITCH_PORT, PWR_SWITCH_PIN,
                    GPIO_MODE_INPUT, GPIO_CNF_PULL);
    gpio_set_pin(PWR_SWITCH_PORT, PWR_SWITCH_PIN);  /* enable pull-up */

    /* Force highest threshold to 0xBB per RE analysis */
    batt_thresholds[6] = 0xBB;
}

/* ========================================================================
 *  power_read_battery_raw - 8-bit battery ADC reading.
 *
 *  OEM ADC_Read_PA0 @ 0x0801385C reads channel 0, returns UBFX(DR,4,8).
 *  adc_read_battery() matches this: 12-bit >> 4 = bits [11:4].
 * ======================================================================== */

uint8_t power_read_battery_raw(void)
{
    return adc_read_battery();
}

/* ========================================================================
 *  power_get_battery_level - Map ADC reading to battery_level_t.
 *
 *  Compares 8-bit raw value against 7 ascending thresholds.
 *  Returns BATT_CRITICAL (0) if below threshold[0], up to
 *  BATT_FULL (7) if at or above threshold[6].
 * ======================================================================== */

battery_level_t power_get_battery_level(void)
{
    uint8_t raw = power_read_battery_raw();

    for (uint8_t i = 0; i < 7; i++) {
        if (raw < batt_thresholds[i])
            return (battery_level_t)i;
    }
    return BATT_FULL;
}

/* ========================================================================
 *  power_get_battery_mv - Convert 8-bit ADC to millivolts.
 *
 *  Formula: mV = adc_8bit x 482 / 10
 *  Verified: 0xBB (187) x 482 / 10 = 9013 mV ~ 9.01V
 * ======================================================================== */

uint16_t power_get_battery_mv(void)
{
    uint8_t raw = power_read_battery_raw();
    return (uint16_t)((uint32_t)raw * 482U / 10U);
}

/* ========================================================================
 *  power_set_thresholds - Load thresholds from calibration data.
 *
 *  Accepts 7 ascending 8-bit values.  Threshold[6] is forced to 0xBB
 *  regardless of input, matching OEM calibration loader behavior.
 * ======================================================================== */

void power_set_thresholds(const uint8_t thresholds[7])
{
    for (uint8_t i = 0; i < 7; i++)
        batt_thresholds[i] = thresholds[i];

    /* OEM forces the top threshold */
    batt_thresholds[6] = 0xBB;
}

/* ========================================================================
 *  Auto power-off
 * ======================================================================== */

void power_set_auto_off(uint16_t minutes)
{
    auto_off_minutes = minutes;
    idle_seconds = 0;
}

void power_reset_idle_timer(void)
{
    idle_seconds = 0;
    keylock_idle_seconds = 0;
}

void power_poll(void)
{
    /* Log battery state every call (1Hz) */
    {
        uint8_t raw = power_read_battery_raw();
        uint16_t mv = power_get_battery_mv();
        battery_level_t level = power_get_battery_level();
        dbg_reg("[BAT] raw=", raw);
        dbg_reg("  mv=", mv);
        dbg_reg("  level=", (uint32_t)level);
        (void)raw; (void)mv; (void)level;
    }

    /* Log the AF envelope (PA0, channel 0) for VOX calibration. The 8-bit
     * form only spans about 0..9, so log the raw 12-bit value beside it --
     * that is the one a threshold can actually be set against. */
    {
        uint8_t  audio = adc_read_audio_level();
        uint16_t raw12 = adc_read_audio_level_raw();
        dbg_reg("[AUD] lvl=", audio);
        dbg_reg("  raw12=", raw12);
        (void)audio; (void)raw12;
    }

    /* Auto power-off countdown */
    if (auto_off_minutes != 0) {
        idle_seconds++;
        if (idle_seconds >= (uint32_t)auto_off_minutes * 60U)
            power_shutdown();
    }

    /* Auto keypad lock after inactivity */
    {
        const settings_t *s = settings_get();
        if (s->auto_keypad_lock && !s->keypad_lock) {
            keylock_idle_seconds++;
            if (keylock_idle_seconds >= AUTO_KEYLOCK_SECONDS)
                settings_set_u8(offsetof(settings_t, keypad_lock), 1);
        }
    }

    /* Low-battery warning: periodic beep when <= BATT_LOW */
    battery_level_t level = power_get_battery_level();
    if (level <= BATT_LOW) {
        low_batt_alert = 1;
        low_batt_counter++;
        if (low_batt_counter >= LOW_BATT_BEEP_INTERVAL) {
            low_batt_counter = 0;
            audio_beep();  /* audible warning every 30s */
        }
    } else {
        low_batt_alert = 0;
        low_batt_counter = 0;
    }
}

uint8_t power_is_low_batt_alert(void)
{
    return low_batt_alert;
}

/* ========================================================================
 *  Backlight control - PC6 + PB3 (BINARY VERIFIED @ 0x08017C40)
 * ======================================================================== */

void power_backlight_on(void)
{
    gpio_set_pin(LCD_BL_PORT, LCD_BL_PIN);
    gpio_set_pin(LCD_BL_SEC_PORT, LCD_BL_SEC_PIN);
}

void power_backlight_off(void)
{
    gpio_clear_pin(LCD_BL_PORT, LCD_BL_PIN);
    gpio_clear_pin(LCD_BL_SEC_PORT, LCD_BL_SEC_PIN);
}

void power_backlight_toggle(void)
{
    if (LCD_BL_PORT->ODR & LCD_BL_PIN) {
        gpio_clear_pin(LCD_BL_PORT, LCD_BL_PIN);
        gpio_clear_pin(LCD_BL_SEC_PORT, LCD_BL_SEC_PIN);
    } else {
        gpio_set_pin(LCD_BL_PORT, LCD_BL_PIN);
        gpio_set_pin(LCD_BL_SEC_PORT, LCD_BL_SEC_PIN);
    }
}

/* ========================================================================
 *  Breathing light - software PWM triangle wave on backlight GPIO.
 *
 *  Called at ~200 Hz.  PWM period = 20 ticks (100 Hz effective).
 *  Duty cycle ramps 0->20->0 over 400 ticks total (~2 s cycle).
 *  Only active when settings.breathing_light is enabled.
 * ======================================================================== */

#define BREATH_PWM_PERIOD  20   /* ticks per PWM cycle */
#define BREATH_RAMP_STEPS  20   /* duty steps from min to max */

static uint16_t breath_counter;  /* 0..399 */

void power_breathing_poll(void)
{
    if (!settings_get()->breathing_light) return;

    uint16_t phase = breath_counter % (BREATH_RAMP_STEPS * 2 * BREATH_PWM_PERIOD);
    uint16_t ramp_pos = phase / BREATH_PWM_PERIOD;  /* 0..39 */
    uint16_t duty;

    /* Triangle: ramp up 0->20, then down 20->0 */
    if (ramp_pos < BREATH_RAMP_STEPS)
        duty = ramp_pos;
    else
        duty = (BREATH_RAMP_STEPS * 2) - ramp_pos;

    uint16_t pwm_pos = phase % BREATH_PWM_PERIOD;
    if (pwm_pos < duty)
        gpio_set_pin(LCD_BL_PORT, LCD_BL_PIN);
    else
        gpio_clear_pin(LCD_BL_PORT, LCD_BL_PIN);

    breath_counter++;
    if (breath_counter >= BREATH_RAMP_STEPS * 2 * BREATH_PWM_PERIOD)
        breath_counter = 0;
}

/* ========================================================================
 *  power_button_poll - Monitor PE0 for power-off via rotary switch.
 *
 *  PE0 is LOW when the switch is in the ON position (grounded by switch).
 *  PE0 goes HIGH (pulled up) when the switch is turned to the OFF position.
 *  After 1.5 seconds of sustained HIGH, triggers hardware power-off.
 * ======================================================================== */

void power_button_poll(void)
{
    if (pwr_btn_shutdown_triggered)
        return;

    /* PE0 reads LOW when switch is in ON position (grounded).
     * When turned to OFF, PE0 floats HIGH via pull-up.
     * Detect HIGH = switch moved to off position. */
    uint8_t off_pos = (PWR_SWITCH_PORT->IDR & PWR_SWITCH_PIN) ? 1 : 0;

    if (off_pos) {
        pwr_btn_held_count++;
        if (pwr_btn_held_count == 1)
            dbg_puts("[PWR] switch -> OFF detected\n");
        if (pwr_btn_held_count >= PWR_BTN_LONG_PRESS_COUNT) {
            dbg_puts("[PWR] sustained OFF - powering down\n");
            pwr_btn_shutdown_triggered = 1;
            event_post(EVT_POWER_BUTTON, 1);
            power_off();
        }
    } else {
        if (pwr_btn_held_count > 0) {
            dbg_puts("[PWR] switch -> ON (cancelled)\n");
            event_post(EVT_POWER_BUTTON, 0);
        }
        pwr_btn_held_count = 0;
    }
}

/* ========================================================================
 *  power_off - Hardware power-off via PA11 main power hold release.
 *
 *  OEM POWER_SwitchPoll @ 0x0800C410: clears backlight, waits 100 ms,
 *  then clears PA11 LOW -> hardware cuts Vcc.
 *
 *  Sequence:
 *    1. Clear LCD and enter panel sleep (prevent bootloader ghosting)
 *    2. Disable interrupts (prevent further processing)
 *    3. Put both BK4829 chips in standby and mute AF outputs
 *    4. Turn off RF relays, audio amp, LEDs, and backlight
 *    5. Power down Bluetooth module (PB9 LOW)
 *    6. Release PA11 main power hold latch - hardware cuts power
 *    7. Wait for rail collapse; fall back to STOP sleep if rail stays up
 * ======================================================================== */

void power_off(void)
{
    dbg_puts("[PWR] shutdown sequence\n");

    /* Set before anything else, so a watchdog reset at any point from here on
     * finds it and sleeps instead of booting. */
    pwr_off_marker = PWR_OFF_MAGIC;

    /*
     * Leave a black panel behind.
     *
     * Traced with the backlight pin logged through boot: PC6 is LOW entering
     * lcd_init, LOW leaving it, and LOW right up until the splash lights it.
     * Our firmware never lights the panel early, so the ghost of the previous
     * screen happens BEFORE our first instruction -- while the OEM bootloader
     * runs, which is not our code and which we do not replace.
     *
     * The controller keeps its contents across the power cycle, so the only
     * lever we have is what is in it when we leave. Clearing it means the
     * bootloader has nothing to reveal.
     *
     * Deliberately black rather than the boot image: painting the splash here
     * was tried and rejected, and black is also honest -- the radio is off, and
     * a picture would suggest it is doing something.
     *
     * Before __disable_irq(), because this drives the parallel bus and should
     * not run with the system half torn down.
     */
    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, 0x0000);
    lcd_sleep();

    __disable_irq();

    /* Put both BK4829 transceivers into standby and mute their AF outputs.
     * Ensures minimum current draw if the board stays powered (e.g. USB)
     * and falls back to STOP sleep below. */
    bk4829_write_reg(BK4829_CHIP0, 0x47, 0x0000);
    bk4829_write_reg(BK4829_CHIP0, 0x48, 0x0000);
    bk4829_write_reg(BK4829_CHIP1, 0x47, 0x0000);
    bk4829_write_reg(BK4829_CHIP1, 0x48, 0x0000);
    bk4829_standby(BK4829_CHIP0);
    bk4829_standby(BK4829_CHIP1);

    /* Turn off RF and audio amp - clear amp power/enable and RX/TX relays */
    gpio_clear_pin(GPIOE, GPIO_PIN_4);   /* PA_EN / amp rail off */
    gpio_clear_pin(GPIOB, GPIO_PIN_8);   /* AMP_EN off */
    gpio_clear_pin(GPIOE, GPIO_PIN_7);   /* U3T_EN off */
    gpio_clear_pin(GPIOE, GPIO_PIN_12);  /* U3R_EN (VHF RX relay) off */
    gpio_clear_pin(GPIOE, GPIO_PIN_13);  /* U6R_EN (UHF RX relay) off */
    gpio_clear_pin(GPIOE, GPIO_PIN_14);  /* SW3T_EN off */
    gpio_clear_pin(GPIOB, GPIO_PIN_0);   /* V3R_EN (LNA) off */
    gpio_clear_pin(GPIOB, GPIO_PIN_1);   /* V3T_EN off */

    /* Mute speaker */
    gpio_set_pin(GPIOE, GPIO_PIN_1);     /* SPK_MUTE assert */

    /* Turn off LCD backlight and LEDs */
    gpio_clear_pin(LCD_BL_PORT, LCD_BL_PIN);
    gpio_clear_pin(LCD_BL_SEC_PORT, LCD_BL_SEC_PIN);
    gpio_clear_pin(GPIOC, GPIO_PIN_13);  /* red LED off */
    gpio_clear_pin(GPIOC, GPIO_PIN_14);  /* green LED off */

    /* Power down Bluetooth module (PB9) and release PA11 main power hold latch
     * so the hardware regulator cuts the main rail. */
    gpio_clear_pin(BT_PWR_EN_PORT, BT_PWR_EN_PIN);
    gpio_clear_pin(PWR_HOLD_PORT, PWR_HOLD_PIN);

    /* Give the regulator time to actually drop the rail. */
    for (volatile uint32_t i = 0; i < 3000000UL; i++)
        ;

    /* Still executing? Then the supply did NOT collapse. Wait for the switch,
     * and reset only when it returns to ON.
     *
     * Three behaviours have to be right at once, and only this gets all three:
     *
     *   - If the rail really does drop, none of the code below ever runs and
     *     the radio is genuinely off. Nothing here can cost battery.
     *   - If the rail stays up, an unconditional NVIC_SystemReset() here would
     *     boot the radio straight back up: it would never actually turn off and
     *     would drain the battery. So we do not reset unconditionally.
     *   - `for (;;) __WFI()` -- what this used to be -- hangs the CPU with
     *     interrupts disabled. The screen is dark because the backlight is off
     *     above, so the radio LOOKS off while the CPU is alive and
     *     unrecoverable. Turning the knob back on does nothing; only pulling
     *     the battery works. That is exactly the fault being fixed.
     *
     * So: sleep in WFI, wake periodically, and watch PE0. It reads LOW when the
     * switch is ON. When the user turns the knob back on, reset and boot -- the
     * bootloader then starts the application normally.
     *
     * Radtel's RT-900 resets after its power-off too (BoardFun.c
     * CheckPowerOff: POWER_OFF, DelayMs(500), NVIC_SystemReset(), commented
     * "reset the system, to avoid powering on immediately after shutdown").
     * This is the same idea, made conditional so it cannot boot-loop.
     *
     * Draw while waiting: RF, PA, backlight and LEDs are all off already, the
     * core is in WFI most of the time, and this state is only ever reached if
     * the hardware failed to cut power -- in which case something is drawing
     * current regardless. */
    power_sleep_until_on();
}

void power_reset(void)
{
    __disable_irq();
    __DSB();
    SCB->AIRCR = SCB_AIRCR_VECTKEY | SCB_AIRCR_SYSRESETREQ;
    __DSB();
    for (;;)
        __WFI();
}

/* ========================================================================
 *  power_shutdown - Backward-compatible shutdown entry point.
 *
 *  Now calls power_off() for true hardware power-off instead of
 *  SYSRESETREQ. Auto power-off timer and menu both call this.
 * ======================================================================== */

void power_shutdown(void)
{
    power_off();
}

/* ========================================================================
 *  Sleeping while switched off
 * ======================================================================== */

/*
 * The watchdog at its longest period.
 *
 * Divider 256 and reload 0xFFF on the roughly 40 kHz LSI clock is about 26
 * seconds, against the bootloader's few. It cannot be stopped once started, so
 * the most sleep can do is make it fire as rarely as possible. Only applied on
 * the way to sleep; a reset returns the bootloader's own period for normal
 * running. Register layout is the AT32 WDT: CMD, DIV, RLD, STS.
 */
static void iwdg_slowest(void)
{
    volatile uint32_t *cmd = (volatile uint32_t *)0x40003000UL;
    volatile uint32_t *div = (volatile uint32_t *)0x40003004UL;
    volatile uint32_t *rld = (volatile uint32_t *)0x40003008UL;
    volatile uint32_t *sts = (volatile uint32_t *)0x4000300CUL;

    *cmd = 0x5555UL;                                  /* unlock DIV and RLD */
    *div = 6UL;                                       /* divide by 256 */
    *rld = 0xFFFUL;                                   /* longest reload */
    for (uint32_t t = 0; t < 200000UL && (*sts & 0x3UL); t++)
        ;                                             /* bounded: wait to latch */
    *cmd = 0xAAAAUL;                                  /* reload with it */
}

/*
 * Go back to sleep at the top of boot if this reset happened while switched off.
 *
 * Gated three ways, because the failure here would be a radio that stays dark
 * when it is turned on:
 *
 *   - only if power_off() left its marker, so a cold power on never gets here
 *   - only if the switch reads off on eight consecutive samples, so a knob still
 *     settling as it is turned on boots normally
 *   - turning the knob on clears the marker before the reset that boots
 *
 * PE0 reads HIGH with the switch OFF. That polarity is the one power_button_poll
 * acts on and it is verified on hardware; the pinmap comment used to say the
 * opposite and has been corrected.
 */
void power_boot_check(void)
{
    uint8_t off = 1;

    if (pwr_off_marker != PWR_OFF_MAGIC)
        return;

    gpio_config_pin(PWR_SWITCH_PORT, PWR_SWITCH_PIN,
                    GPIO_MODE_INPUT, GPIO_CNF_PULL);
    gpio_set_pin(PWR_SWITCH_PORT, PWR_SWITCH_PIN);    /* pull-up */

    for (uint8_t k = 0; k < 8u && off; k++) {
        *(volatile uint32_t *)0x40003000UL = 0xAAAAUL;  /* feed while we look */
        for (volatile uint32_t d = 0; d < 20000UL; d++)
            ;
        if (!(PWR_SWITCH_PORT->IDR & PWR_SWITCH_PIN))
            off = 0;
    }

    if (!off) {
        pwr_off_marker = 0;                           /* switched on: boot */
        return;
    }

    pwr_off_wakes++;
    power_sleep_until_on();
}

/*
 * Everything off, then STOP until the switch comes back on.
 *
 * Shared by power_off() and power_boot_check(). The boot path arrives with no
 * peripherals initialised, so the power latch and the backlight are driven off
 * here explicitly rather than assumed off.
 */
void power_sleep_until_on(void)
{
    __disable_irq();

    /* Ensure GPIO clocks A/B/C are enabled before driving outputs low */
    CRM->APB2EN |= CRM_APB2EN_IOPAEN | CRM_APB2EN_IOPBEN | CRM_APB2EN_IOPCEN;

    gpio_config_pin(PWR_HOLD_PORT, PWR_HOLD_PIN,
                    GPIO_MODE_OUT_2MHZ, GPIO_CNF_PP);
    gpio_clear_pin(PWR_HOLD_PORT, PWR_HOLD_PIN);
    gpio_config_pin(BT_PWR_EN_PORT, BT_PWR_EN_PIN,
                    GPIO_MODE_OUT_2MHZ, GPIO_CNF_PP);
    gpio_clear_pin(BT_PWR_EN_PORT, BT_PWR_EN_PIN);
    gpio_config_pin(LCD_BL_PORT, LCD_BL_PIN, GPIO_MODE_OUT_2MHZ, GPIO_CNF_PP);
    gpio_clear_pin(LCD_BL_PORT, LCD_BL_PIN);
    gpio_config_pin(LCD_BL_SEC_PORT, LCD_BL_SEC_PIN,
                    GPIO_MODE_OUT_2MHZ, GPIO_CNF_PP);
    gpio_clear_pin(LCD_BL_SEC_PORT, LCD_BL_SEC_PIN);

    iwdg_slowest();

    /* Sleep properly: STOP mode, woken by the switch itself.
     *
     * PE0 sits on EXTI line 0, so the power switch can be an interrupt source
     * rather than something to poll. That matters: the previous version woke
     * twice a second to read a pin that had not changed, and before that it
     * spun on a volatile counter at 120 MHz. In STOP mode every clock is halted
     * -- core, PLL, HSE, all peripherals -- and the part draws microamps until
     * the pin moves. Nothing is checked periodically because nothing needs to
     * be; the hardware does the waiting.
     *
     * Set up in this order deliberately: EXTI first, while the IOMUX clock is
     * still on, then shed the rest.
     */

    /* IOMUX (AFIO) clock, needed to route EXTI0 to port E. */
    CRM->APB2EN |= (1UL << 0);

    /* EXTI0 <- PE0. EXTICR[0] bits [3:0]: 0=PA, 1=PB, 2=PC, 3=PD, 4=PE. */
    AFIO->EXTICR[0] = (AFIO->EXTICR[0] & ~0xFUL) | 0x4UL;

    /* Trigger on the falling edge: PE0 is HIGH with the switch OFF and goes LOW
     * when it is turned back ON. Unmask the line and clear anything stale. */
    /* EXTI registers: IMR +0x00, RTSR +0x08, FTSR +0x0C, PR +0x14. */
    *(volatile uint32_t *)(EXTI_BASE + 0x0CUL) |=  (1UL << 0);   /* FTSR */
    *(volatile uint32_t *)(EXTI_BASE + 0x08UL) &= ~(1UL << 0);   /* RTSR */
    *(volatile uint32_t *)(EXTI_BASE + 0x14UL)  =  (1UL << 0);   /* PR   */
    *(volatile uint32_t *)(EXTI_BASE + 0x00UL) |=  (1UL << 0);   /* IMR  */

    /* Enable EXTI0 in the NVIC so it can wake us. The handler never runs --
     * interrupts are masked -- but a pending interrupt is what ends WFI. */
    *(volatile uint32_t *)(0xE000E280UL + (EXTI0_IRQn / 32) * 4UL)
        = (1UL << (EXTI0_IRQn % 32));                     /* ICPR: clear */
    *(volatile uint32_t *)(0xE000E100UL + (EXTI0_IRQn / 32) * 4UL)
        = (1UL << (EXTI0_IRQn % 32));                     /* ISER: enable */

    /* Now drop everything else. GPIOE keeps its clock so PE0 still drives the
     * EXTI input; IOMUX keeps its routing; GPIOA/B hold PA11/PB9 low. */
    CRM->APB1EN = 0;
    CRM->APB2EN = (1UL << 0) | (1UL << 2) | (1UL << 3) | (1UL << 6);   /* IOMUX | IOPA | IOPB | IOPE */
    CRM->AHBEN  = 0;

    /* SysTick off -- a periodic tick would defeat the whole point. */
    SysTick->CTRL = 0;

    /* PWC: STOP mode with the regulator in low-power state.
     *   bit0 LPSEL  1 = regulator low-power while stopped
     *   bit1 PDDS   0 = STOP (not STANDBY -- STANDBY loses SRAM and we want a
     *                  clean reset path, not a cold boot with no state)
     * SCB->SCR bit2 SLEEPDEEP selects deep sleep for WFI. */
    CRM->APB1EN |= (1UL << 28);                           /* PWC clock */
    {
        volatile uint32_t *pwc_ctrl = (volatile uint32_t *)0x40007000UL;
        *pwc_ctrl = (*pwc_ctrl & ~(1UL << 1)) | (1UL << 0);
    }
    SCB->SCR |= (1UL << 2);                               /* SLEEPDEEP */

    for (;;) {
        __WFI();                    /* STOP: clocks halted until PE0 falls */

        /* Woken. Only the switch can have done it, so boot. Waking from STOP
         * leaves the clock tree on HSI, which the reset sorts out. */
        if (!(PWR_SWITCH_PORT->IDR & PWR_SWITCH_PIN)) {
            pwr_off_marker = 0;     /* turned on: the next boot is a real one */
            SCB->SCR &= ~(1UL << 2);
            __DSB();
            SCB->AIRCR = SCB_AIRCR_VECTKEY | SCB_AIRCR_SYSRESETREQ;
            __DSB();
        }

        /* Spurious wake: clear and go back to sleep. */
        *(volatile uint32_t *)(EXTI_BASE + 0x14UL) = (1UL << 0);
    }
}
