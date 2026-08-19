/*
 * debug_uart.h - Compile-time debug output over UART4 (CH341 USB serial)
 *
 * Enable with -DDEBUG_UART at build time (make DEBUG=1).
 * When disabled, all debug calls compile to nothing.
 *
 * Uses polled TX only (no interrupts, no DMA) so it can run before
 * the interrupt system is fully initialized. Output goes to the same
 * PC10/PC11 UART4 that the CPS programming interface uses.
 *
 * Baud: 115200 (matches CPS and upload tool).
 */

#ifndef DEBUG_UART_H
#define DEBUG_UART_H

#ifdef DEBUG_UART

/* Silence UART4 debug output while CPS owns that wire. The Bluetooth mirror is
 * unaffected. */
void dbg_uart_suppress(uint8_t on);

void dbg_init(void);
void dbg_puts(const char *s);
void dbg_hex8(unsigned char v);
void dbg_hex32(unsigned long v);
void dbg_newline(void);

/* Decimal output. dbg_reg() prints hex, which is right for register dumps and
 * wrong for counters -- anything a human compares against "how many times did I
 * turn the knob" should be decimal. */
void dbg_dec_u32(unsigned long v);
void dbg_dec_i32(long v);

/* Convenience: print label + hex32 + newline */
void dbg_reg(const char *label, unsigned long val);

#else

#define dbg_init()          ((void)0)
#define dbg_puts(s)         ((void)0)
#define dbg_hex8(v)         ((void)0)
#define dbg_hex32(v)        ((void)0)
#define dbg_newline()       ((void)0)
#define dbg_dec_u32(v)      ((void)0)
#define dbg_dec_i32(v)      ((void)0)
#define dbg_reg(l, v)       ((void)0)
#define dbg_uart_suppress(on) ((void)0)

#endif /* DEBUG_UART */
#endif /* DEBUG_UART_H */
