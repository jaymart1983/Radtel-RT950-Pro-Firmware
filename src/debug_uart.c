/*
 * debug_uart.c - Polled UART4 debug output for boot diagnostics
 *
 * Compiled only when DEBUG_UART is defined (make DEBUG=1).
 * Uses bare register writes with no dependencies on other drivers
 * so it can be called as early as SystemInit.
 */

#ifdef DEBUG_UART

#include "at32f403a.h"
#include "rt950_pinmap.h"

/*
 * Mirror debug output onto the Bluetooth UART as well as the cable.
 *
 * Once firmware could be flashed over Bluetooth the serial cable came off the
 * radio, and with it went every bit of runtime visibility. Diagnosis fell back
 * to flashing one change at a time and asking the operator what they heard,
 * which is slow and throws away most of what the firmware already knows.
 *
 * The module is a transparent serial bridge, so anything written to USART1
 * arrives at the host as a BLE notification. Sending the debug stream there too
 * restores the console without a cable.
 *
 * Transmit only. The updater listens on USART1's receive side for its
 * handshake, and that is untouched, so flashing over Bluetooth still works
 * while the console is running.
 *
 * Guarded rather than blindly spinning on TXE: if USART1 is not enabled, or
 * nothing is connected to drain it, a polled write would block the whole
 * firmware waiting for a transmit buffer that never empties. A bounded spin
 * means an absent Bluetooth link costs a little time, not a hang.
 */
static void dbg_putc_bt(char c)
{
    if (!(USART1->CR1 & USART_CR1_UE))
        return;                                  /* not initialised yet */

    uint32_t guard = 200000u;
    while (!(USART1->SR & USART_SR_TXE)) {
        if (--guard == 0u)
            return;                              /* nothing draining it */
    }
    USART1->DR = (uint8_t)c;
}

/*
 * Debug output and CPS share UART4, so the debug stream has to stand aside
 * while a programming session is running.
 *
 * They collided in exactly the way you would expect and it was not obvious:
 * CPS replies were interleaved with "[RUNG7]" lines, and the host read the '['
 * of a log message where it expected a command byte. It looked like a protocol
 * mismatch rather than two writers on one wire.
 *
 * Suppression covers only the cable. The Bluetooth mirror keeps running, so a
 * session over BLE can still be watched while it happens, and a session over
 * the cable simply goes quiet for its duration.
 */
static volatile uint8_t dbg_uart4_quiet;

void dbg_uart_suppress(uint8_t on)
{
    dbg_uart4_quiet = on ? 1u : 0u;
}

/* Polled TX: spin until transmit buffer empty, then write */
static void dbg_putc(char c)
{
    if (dbg_uart4_quiet) {
        /* Silent on BOTH ports, not just the cable.
         *
         * The first version kept the Bluetooth mirror running so a session
         * could be watched. That is wrong: the mirror writes to USART1, which
         * is the port a Bluetooth CPS session is using, so it corrupted exactly
         * the transfer it was meant to observe. A write failed part way through
         * with 0x5B, the '[' of a log line.
         *
         * Debug output and a programming session cannot share a wire, and the
         * session owns it. */
        return;
    }

    while (!(UART4->SR & USART_SR_TXE))
        ;
    UART4->DR = (uint8_t)c;

    dbg_putc_bt(c);
}

/* Wait for transmission to fully complete */
static void dbg_flush(void)
{
    while (!(UART4->SR & USART_SR_TC))
        ;
}

void dbg_init(void)
{
    /* Enable UART4 + GPIOC clocks */
    CRM->APB1EN |= CRM_APB1EN_UART4EN;
    CRM->APB2EN |= CRM_APB2EN_IOPCEN;

    /* PC10 = AF push-pull (UART4_TX), 2 MHz */
    volatile uint32_t *crh = &CPS_TX_PORT->CRH;
    uint32_t val = *crh;
    /* PC10: CRH bits [11:8] - mode=0b10 (2MHz), cnf=0b10 (AF_PP) */
    val &= ~(0xFUL << 8);
    val |=  (0xAUL << 8);   /* 0xA = cnf:10 mode:10 */
    *crh = val;

    /* PC11 = floating input (UART4_RX) */
    /* CRH bits [15:12] - mode=0b00 (input), cnf=0b01 (floating) */
    val = *crh;
    val &= ~(0xFUL << 12);
    val |=  (0x4UL << 12);  /* 0x4 = cnf:01 mode:00 */
    *crh = val;

    /* Clear framing config left over from the bootloader, which has just been
     * using this UART for the firmware upload. Leaving CR2/CR3 alone produced
     * consistently corrupted bytes that looked like a baud error. */
    UART4->CR2 = 0;
    UART4->CR3 = 0;

    /* 115200 baud: APB1 = 60 MHz, BRR = 60000000/115200 = 521 */
    UART4->BRR = 521;
    /* Enable UART, TX only (no RX, no interrupts) */
    UART4->CR1 = USART_CR1_TE | USART_CR1_UE;

    dbg_flush();
}

void dbg_puts(const char *s)
{
    while (*s) {
        if (*s == '\n')
            dbg_putc('\r');
        dbg_putc(*s++);
    }
}

void dbg_hex8(unsigned char v)
{
    /* Arithmetic hex conversion - avoids .rodata lookup table which
     * gets corrupted by BTF encryption on larger builds. */
    unsigned char hi = v >> 4;
    unsigned char lo = v & 0xF;
    dbg_putc(hi < 10 ? '0' + hi : 'A' - 10 + hi);
    dbg_putc(lo < 10 ? '0' + lo : 'A' - 10 + lo);
}

void dbg_hex32(unsigned long v)
{
    dbg_hex8((unsigned char)(v >> 24));
    dbg_hex8((unsigned char)(v >> 16));
    dbg_hex8((unsigned char)(v >> 8));
    dbg_hex8((unsigned char)(v));
}

void dbg_newline(void)
{
    dbg_putc('\r');
    dbg_putc('\n');
}

void dbg_reg(const char *label, unsigned long val)
{
    dbg_puts(label);
    dbg_hex32(val);
    dbg_newline();
}


/* ========================================================================
 *  dbg_dec_u32 / dbg_dec_i32 - decimal output.
 *
 *  Counters read back by a person belong in decimal; dbg_reg()'s hex is for
 *  register dumps. Ten digits covers the full 32-bit range, plus a sign.
 * ======================================================================== */

void dbg_dec_u32(unsigned long v)
{
    char tmp[11];
    unsigned char n = 0;

    if (v == 0) {
        dbg_puts("0");
        return;
    }
    while (v && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10UL));
        v /= 10UL;
    }

    char out[12];
    unsigned char i = 0;
    while (n)
        out[i++] = tmp[--n];
    out[i] = '\0';
    dbg_puts(out);
}

void dbg_dec_i32(long v)
{
    if (v < 0) {
        dbg_puts("-");
        dbg_dec_u32((unsigned long)(-v));
    } else {
        dbg_dec_u32((unsigned long)v);
    }
}

#endif /* DEBUG_UART */
