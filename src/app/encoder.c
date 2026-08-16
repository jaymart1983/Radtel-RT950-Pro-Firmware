/*
 * encoder.c - Rotary encoder driver for the RT-950 Pro
 *
 * Quadrature decoding on PB4 (channel A) / PB5 (channel B).
 * Uses a 4-state Gray-code table for reliable direction detection
 * with built-in debounce, matching the OEM firmware approach
 * (V0.27 @ fw 0x0800D710) which uses a state variable + debounce counter.
 *
 * The encoder produces one detent per full quadrature cycle (4 edges).
 * We track all 4 transitions and emit +1/-1 only on a valid complete
 * step, which inherently filters noise.
 */

#include "app/encoder.h"
#include "drivers/gpio.h"
#include "rt950_pinmap.h"
#include "cortex_m4.h"

/*
 * Quadrature state machine.
 *
 * 2-bit state = (B << 1) | A, sampled from PB5:PB4.
 * The Gray-code sequence for CW rotation is: 00 -> 01 -> 11 -> 10 -> 00
 * For CCW: 00 -> 10 -> 11 -> 01 -> 00
 *
 * We use a lookup table indexed by (prev_state << 2 | new_state) to
 * get direction: +1 CW, -1 CCW, 0 invalid/no-change.
 */
static const int8_t quad_table[16] = {
    /* prev\new  00   01   10   11  */
    /* 00 */      0,  +1,  -1,   0,
    /* 01 */     -1,   0,   0,  +1,
    /* 10 */     +1,   0,   0,  -1,
    /* 11 */      0,  -1,  +1,   0
};

/* There is deliberately no debounce counter.
 *
 * The original one was counted in POLLS, so its meaning depended entirely on
 * the caller's rate: in HW_TEST, encoder_poll() ran in a tight loop and "2
 * consecutive reads" was microseconds; registered as a 5 ms scheduler task the
 * same constant silently became 10 ms -- longer than the quadrature
 * intermediate state -- and a subsystem marked verified stopped working with
 * no code change at all.
 *
 * It is gone rather than retuned. The Gray-code table is the real filter: an
 * illegal transition cannot fabricate motion, only a rejection. A counter on
 * top filtered real motion harder than it filtered noise. If hysteresis is
 * ever genuinely needed, express it in milliseconds against a tick -- never in
 * polls. */

static uint8_t prev_state;          /* last accepted 2-bit Gray state */
/* Quadrature steps per mechanical detent.
 *
 * Measured on the RT-950 Pro: turning the knob one click produces TWO state
 * transitions, not four. Emitting a detent every 4 steps therefore reported one
 * detent per two clicks -- confirmed on hardware, where ten clicks gave five
 * detents while the raw A/B levels alternated cleanly once per click.
 *
 * This is a half-step encoder. Full-quadrature parts give four transitions per
 * detent and would need 4 here, so it is a named constant rather than a magic
 * number: it is a property of the part, not of the algorithm. */
#define ENC_STEPS_PER_DETENT    2

static int8_t  accum;              /* accumulated quadrature steps */

/* Diagnostics.
 *
 * When the knob "does nothing", there are two very different causes: the pins
 * are not changing at all (wrong pin, wrong mode, hardware), or they are
 * changing and the decode is rejecting them (timing, debounce, table). Those
 * need opposite fixes, and no amount of staring at a detent count tells you
 * which one you have. These counters do.
 *
 * enc_raw_edges counts every observed change of the raw 2-bit state, before
 * debounce or decoding rejects anything. */
static uint32_t enc_raw_edges;

/* Split further: transitions the table accepted, versus ones it rejected as
 * impossible. A high reject count against a low accept count means steps are
 * being missed rather than the table or the wiring being wrong. */
static uint32_t enc_decoded;
static uint32_t enc_rejected;

/* Detents decoded in the ISR and not yet handed to the caller. Signed:
 * positive is CW. encoder_poll() drains one per call, so a fast flick between
 * two polls reports as several steps instead of collapsing into one. */
static volatile int8_t detent_pending;

/* Read encoder pins and return 2-bit state: bit0 = A (PB4), bit1 = B (PB5) */
static inline uint8_t read_encoder(void)
{
    uint8_t a = gpio_read_pin(ENC_A_PORT, ENC_A_PIN);
    uint8_t b = gpio_read_pin(ENC_B_PORT, ENC_B_PIN);
    return (uint8_t)((b << 1) | a);
}

void encoder_init(void)
{
    gpio_enable_clock(ENC_A_PORT);
    /* PB4 and PB5 as floating input */
    gpio_config_pin(ENC_A_PORT, ENC_A_PIN, GPIO_MODE_INPUT, GPIO_CNF_FLOATING);
    gpio_config_pin(ENC_B_PORT, ENC_B_PIN, GPIO_MODE_INPUT, GPIO_CNF_FLOATING);

    prev_state     = read_encoder();
    accum          = 0;
    detent_pending = 0;
    enc_raw_edges  = 0;
    enc_decoded    = 0;
    enc_rejected   = 0;

    /* Route EXTI lines 4 and 5 to port B, triggering on both edges.
     *
     * EXTICR[1] covers lines 4-7 at four bits each (0=PA, 1=PB, 2=PC, 3=PD,
     * 4=PE). Line 4 is bits [3:0], line 5 is bits [7:4]. Only those two fields
     * are touched -- lines 6 and 7 share this register.
     *
     * Both edges matter: quadrature carries direction in the ORDER of the two
     * channels' transitions, so ignoring one polarity discards half the
     * information and leaves direction ambiguous. */
    CRM->APB2EN |= (1UL << 0);              /* IOMUX (AFIO) clock */

    AFIO->EXTICR[1] = (AFIO->EXTICR[1] & ~0x00FFUL) | 0x0011UL;

    *(volatile uint32_t *)(EXTI_BASE + 0x08UL) |= (3UL << 4);   /* RTSR 4,5 */
    *(volatile uint32_t *)(EXTI_BASE + 0x0CUL) |= (3UL << 4);   /* FTSR 4,5 */
    *(volatile uint32_t *)(EXTI_BASE + 0x14UL)  = (3UL << 4);   /* clear PR  */
    *(volatile uint32_t *)(EXTI_BASE + 0x00UL) |= (3UL << 4);   /* IMR  4,5  */

    /* Below the UARTs (priority 1) so a spun knob cannot delay received bytes,
     * while still pre-empting the scheduler's task loop. */
    NVIC_SetPriority(EXTI4_IRQn, 2);
    NVIC_SetPriority(EXTI9_5_IRQn, 2);
    NVIC_EnableIRQ(EXTI4_IRQn);
    NVIC_EnableIRQ(EXTI9_5_IRQn);
}

uint32_t encoder_diag_decoded(void)
{
    return enc_decoded;
}

uint32_t encoder_diag_rejected(void)
{
    return enc_rejected;
}

uint8_t encoder_diag_state(void)
{
    return read_encoder();
}

uint32_t encoder_diag_edges(void)
{
    return enc_raw_edges;
}

/*
 * encoder_step - decode one pin change. Called from the EXTI handlers.
 *
 * WHY THIS IS AN INTERRUPT AND NOT A POLL
 *
 * The knob rests at states two apart and crosses the intermediate state only
 * in transit -- and that intermediate is the ONLY thing carrying direction,
 * because 00 -> 11 looks identical whichever way you turn.
 *
 * Measured on this radio while polling at 1 kHz: 120 raw edges produced 52
 * valid transitions against 68 rejected ones, over roughly 94 notches. The
 * intermediate state was being caught about 28% of the time. It is routinely
 * shorter than a millisecond, so raising the poll rate only moves the miss
 * rate around; it never fixes it.
 *
 * An edge-triggered interrupt does not care how brief the state is. The
 * hardware latches the change, so capture stops depending on when we look.
 */
static void encoder_step(void)
{
    uint8_t raw = read_encoder();

    if (raw == prev_state)
        return;

    enc_raw_edges++;

    uint8_t idx = (uint8_t)((prev_state << 2) | raw);
    int8_t  dir = quad_table[idx];

    /* Resynchronise regardless of validity. After a missed intermediate the
     * endpoints are two apart and unreadable, and the only useful thing to do
     * is accept the new position and carry on from it. */
    prev_state = raw;

    if (dir == 0) {
        enc_rejected++;
        return;
    }

    enc_decoded++;

    accum += dir;
    if (accum >= ENC_STEPS_PER_DETENT) {
        accum = 0;
        if (detent_pending < 127)
            detent_pending++;
    } else if (accum <= -ENC_STEPS_PER_DETENT) {
        accum = 0;
        if (detent_pending > -127)
            detent_pending--;
    }
}

/* PB4 is EXTI line 4, which has its own vector. */
void EXTI4_IRQHandler(void)
{
    if (*(volatile uint32_t *)(EXTI_BASE + 0x14UL) & (1UL << 4)) {
        *(volatile uint32_t *)(EXTI_BASE + 0x14UL) = (1UL << 4);   /* clear PR */
        encoder_step();
    }
}

/* PB5 shares the EXTI9_5 vector with lines 6-9. Only line 5 is unmasked here,
 * but the pending bit is still tested so this coexists with any future user of
 * the neighbouring lines. */
void EXTI9_5_IRQHandler(void)
{
    if (*(volatile uint32_t *)(EXTI_BASE + 0x14UL) & (1UL << 5)) {
        *(volatile uint32_t *)(EXTI_BASE + 0x14UL) = (1UL << 5);   /* clear PR */
        encoder_step();
    }
}

/*
 * encoder_poll - hand one decoded detent to the caller.
 *
 * Does no decoding any more; that happens in the ISR. This drains what the
 * interrupt captured, so the task's tick rate now affects only how quickly
 * detents are reported, never whether they are seen at all.
 */
int8_t encoder_poll(void)
{
    if (detent_pending > 0) {
        detent_pending--;
        return +1;
    }
    if (detent_pending < 0) {
        detent_pending++;
        return -1;
    }
    return 0;
}
