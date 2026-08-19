/*
 * update_listener.c - Soft entry into the bootloader's UART update mode
 *
 * See update_listener.h for the design and for what is unverified.
 */

#include "app/update_listener.h"

#ifndef NO_UPDATE_LISTENER

#include "at32f403a.h"
#include "debug_uart.h"
#include "drivers/lcd.h"
#include "app/updater.h"

/* Host handshake, byte for byte as firmware_upload.py sends it. */
/*
 * Distinct from the CPS handshake, deliberately.
 *
 * This used to be "PROGRAMBT9000U", which is also what CPS uses to open a
 * programming session. Once CPS was implemented properly both subsystems
 * answered the same string, so the radio sent two ACKs and every CPS reply
 * after that was shifted by one byte. It looked like a broken key exchange and
 * was really two listeners talking over each other.
 *
 * CPS keeps the standard string, because the vendor's software and any future
 * CHIRP driver use it and we do not get to change that. The soft update trigger
 * is ours alone, so it takes a suffix no other tool sends.
 */
static const char HANDSHAKE[] = "PROGRAMBT9000U-FWUP";
static const char UPDATE[]    = "UPDATE";

#define HANDSHAKE_LEN  (sizeof(HANDSHAKE) - 1)
#define UPDATE_LEN     (sizeof(UPDATE) - 1)

#define ACK_BYTE       0x06

/* Bootloader occupies 0x08000000-0x08002FFF. Word 0 is its initial SP,
 * word 1 its reset vector. */
#define BOOTLOADER_BASE 0x08000000UL

/* The two pins the bootloader samples to decide whether to enter update mode.
 * Both active low. PE5 is the top side button, PA12 the bottom one -- the pair
 * you hold while powering on. */
#define UPD_PIN_E5      (1UL << 5)
#define UPD_PIN_A12     (1UL << 12)

/* NVIC: UART4 is IRQ52. */
#define UART4_IRQn      52

/* Which UART the handshake arrived on.
 *
 * The listener was wired to UART4 only, because that is the wire. The BLE
 * module is a transparent serial bridge on USART1, so a handshake can equally
 * arrive from a phone or laptop over Bluetooth -- and then every reply, and
 * the entire block transfer, has to go back the same way. Recording the source
 * is what lets the updater answer on whichever link asked.
 *
 * Defaults to UART4 so the wire keeps working unchanged if nothing ever
 * arrives over Bluetooth. */
static USART_TypeDef *volatile trigger_uart = UART4;

USART_TypeDef *update_listener_source(void)
{
    return trigger_uart;
}

static volatile uint8_t hs_matched;   /* bytes of HANDSHAKE matched so far */
static volatile uint8_t up_matched;   /* bytes of UPDATE matched so far */
static volatile uint8_t stage;        /* 0 = want handshake, 1 = want UPDATE */
static volatile uint8_t triggered;

/* Diagnostics. Distinguishes three very different failures that all present
 * identically as "the handshake did not work":
 *   rx_count == 0          -> nothing is being received at all (RX path dead)
 *   rx_count > 0, stage 0  -> bytes arrive but never match the handshake
 *   stage == 1             -> handshake matched, UPDATE did not follow
 */
static volatile uint32_t rx_count;
static volatile uint8_t  last_byte;

/* First bytes received, captured verbatim. rx_count proved the RX path works
 * (exactly 14 bytes arrive for a 14-byte handshake) while the matcher never
 * matched, so the transport is fine and the DATA is wrong. Nothing short of
 * the raw bytes will say why. */
#define RX_CAP 16
static volatile uint8_t  rx_cap[RX_CAP];
static volatile uint8_t  rx_cap_n;

uint8_t update_listener_cap_count(void) { return rx_cap_n; }

/* Read HANDSHAKE[] through the SAME symbol the matcher uses. Printing the
 * string literal from another translation unit proves nothing about this
 * array -- and 'P' matching while 'R' does not says this array is not what
 * the source appears to say. */
uint8_t update_listener_hs_byte(uint8_t i)
{
    return (i < HANDSHAKE_LEN) ? (uint8_t)HANDSHAKE[i] : 0;
}
uint8_t update_listener_hs_len(void) { return (uint8_t)HANDSHAKE_LEN; }
uint8_t update_listener_cap_byte(uint8_t i)
{
    return (i < RX_CAP) ? rx_cap[i] : 0;
}

uint32_t update_listener_rx_count(void) { return rx_count; }
uint8_t  update_listener_last_byte(void) { return last_byte; }
uint8_t  update_listener_stage(void)     { return stage; }
uint8_t  update_listener_matched(void)   { return hs_matched; }

uint8_t update_listener_triggered(void) { return triggered; }

/* Blocking single-byte TX. Used only to ACK, where a couple of character times
 * of spinning inside the ISR is harmless and far simpler than wiring up TX
 * interrupts for two bytes. */
static void listener_putc_blocking(uint8_t c)
{
    while (!(trigger_uart->SR & USART_SR_TXE))
        ;
    trigger_uart->DR = c;
    while (!(trigger_uart->SR & USART_SR_TC))
        ;
}

void update_listener_init(void)
{
    hs_matched = up_matched = stage = triggered = 0;

    /* UART4 and GPIOC clocks. dbg_init() may already have done this; both are
     * set-only so doing it twice is harmless, and this must not depend on the
     * debug build being selected. */
    CRM->APB1EN |= CRM_APB1EN_UART4EN;
    CRM->APB2EN |= CRM_APB2EN_IOPCEN;

    /* PC11 = UART4_RX, floating input. CRH bits [15:12] = 0x4 (cnf 01, mode 00).
     * PC10 (TX) is deliberately not touched -- the debug UART owns it, and
     * TX-only debug output and RX-only listening coexist on the same
     * peripheral without interfering. */
    {
        volatile uint32_t *crh = &GPIOC->CRH;
        uint32_t v = *crh;
        v &= ~(0xFUL << 12);
        v |=  (0x4UL << 12);
        *crh = v;
    }

    /* 115200 at APB1 = 60 MHz. Set unconditionally: in a non-debug build
     * nothing else has configured this UART yet. */
    UART4->BRR = 521;

    /* Clear any stale receive state BEFORE enabling the interrupt.
     *
     * The bootloader has just finished an upload over this same UART, so the
     * overrun flag is very likely set and a byte may be sitting in DR. Enabling
     * RXNEIE on top of that immediately storms the ISR. Reading SR then DR
     * clears ORE/FE/NE/PE and empties the register. */
    (void)UART4->SR;
    (void)UART4->DR;

    /* Keep whatever TX configuration is already present (the debug UART sets
     * TE|UE) and add RX plus the RX-not-empty interrupt. uart_cps_init() may
     * later overwrite CR1 wholesale, but it sets the same RX bits, so the
     * listener keeps working either way. */
    UART4->CR1 |= USART_CR1_RE | USART_CR1_RXNEIE | USART_CR1_UE;

    /* Drop any interrupt that went pending while we were setting up, then
     * enable. ICPR/ISER are one bit per IRQ and ignore zero writes, so neither
     * disturbs other interrupts. */
    *(volatile uint32_t *)(0xE000E280UL + (UART4_IRQn / 32) * 4UL)
        = (1UL << (UART4_IRQn % 32));
    *(volatile uint32_t *)(0xE000E100UL + (UART4_IRQn / 32) * 4UL)
        = (1UL << (UART4_IRQn % 32));

    dbg_puts("[UPD] update listener armed (UART4 RX)\n");
}

void update_listener_enter_bootloader(void)
{
    dbg_puts("[UPD] entering in-app updater\n");

    /* Red: handing over. Drawn before anything else so a hang still leaves a
     * visible marker of how far we got. */
    lcd_fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, 0xF800);

    /* Straight into the RAM-resident updater. No bootloader, no side-button
     * spoofing, no jumping into someone else's reset vector -- all of which
     * were attempts to reach a bootloader that has no soft entry and that
     * Radtel's own firmware never reaches either. */
    updater_run();
}

void update_listener_feed_from(uint8_t c, USART_TypeDef *src)
{
    trigger_uart = src;
    update_listener_feed(c);
}

void update_listener_feed(uint8_t c)
{
    rx_count++;
    last_byte = c;
    if (rx_cap_n < RX_CAP) rx_cap[rx_cap_n++] = c;

    if (stage == 0) {
        /* Match PROGRAMBT9000U. On a mismatch, retry the current byte as the
         * first character rather than dropping it outright, so a partial match
         * immediately followed by a real handshake still lands. */
        if (c == (uint8_t)HANDSHAKE[hs_matched]) {
            if (++hs_matched == HANDSHAKE_LEN) {
                hs_matched = 0;
                stage = 1;
                listener_putc_blocking(ACK_BYTE);
            }
        } else {
            hs_matched = (c == (uint8_t)HANDSHAKE[0]) ? 1 : 0;
        }
        return;
    }

    /* stage 1: match UPDATE */
    if (c == (uint8_t)UPDATE[up_matched]) {
        if (++up_matched == UPDATE_LEN) {
            up_matched = 0;
            triggered = 1;
            listener_putc_blocking(ACK_BYTE);
            update_listener_enter_bootloader();   /* does not return */
        }
    } else {
        up_matched = (c == (uint8_t)UPDATE[0]) ? 1 : 0;
        /* A stray byte after the handshake should not strand us waiting for an
         * UPDATE that never comes -- fall back to listening for a fresh
         * handshake as well. */
        if (c == (uint8_t)HANDSHAKE[0]) {
            stage = 0;
            hs_matched = 1;
        }
    }
}

#endif /* NO_UPDATE_LISTENER */
