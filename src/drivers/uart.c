/*
 * uart.c - Interrupt-driven UART driver for the RT-950 Pro
 *
 * V0.27 firmware UART configuration (all use identical SDK pattern):
 *   USART1 (BT)  @ fw 0x08007536 - 115200 baud, PA9/PA10, 0x40013800
 *   USART3 (GPS) @ fw 0x08013B62 - 9600 baud, PB10/PB11, 0x40004800
 *   UART4  (CPS) @ fw 0x08022762 - 115200 baud, PC10/PC11, 0x40004C00
 *   USART2 - unused in OEM firmware
 *
 * OEM SDK (shared by all 3 UARTs):
 *   USART_Init     @ fw 0x0802240C  (BRR with rounding algorithm)
 *   USART_Enable   @ fw 0x08022308  (CR1 bit 13: UEN)
 *   USART_IntEnable@ fw 0x080223D4  (0x525 = CR1 bit 5: RDBFIEN)
 *
 * BRR values (SDK rounds: temp=(clk*25)/(4*baud), BRR=(m<<4)|frac):
 *   USART1/UART4: 521 (0x0209) for 115200 @ APB2/APB1 60 MHz
 *   USART3:      6250 (0x186A) for 9600 @ APB1 60 MHz
 *
 * OEM UART ISR note: all USART/UART vector entries alias into CRC-16
 *   function body @ fw 0x08024E52 (ISR handler @ fw 0x08025294 is
 *   unreachable). OEM uses polled I/O. Our implementation upgrades to
 *   RXNE interrupts with 256-byte ring buffers, all at NVIC priority 1.
 *
 * OEM USART1 ring buffer @ 0x2000AF70: 140 bytes at +0x10,
 *   write index at +0x04, timeout at +0x06 (reset to 2000 per byte).
 *
 * See also: docs/cps-uart.md, docs/bluetooth.md
 */

#include "drivers/uart.h"
#include "app/update_listener.h"
#include "drivers/gpio.h"
#include "rt950_pinmap.h"
#include "cortex_m4.h"

/* The ring buffers index with & (SIZE - 1) rather than a modulo, which is
 * silently wrong for any size that is not a power of two -- reads and writes
 * would wrap to the wrong slots instead of failing visibly. Check it here. */
_Static_assert((UART_BT_BUF_SIZE  & (UART_BT_BUF_SIZE  - 1)) == 0,
               "UART_BT_BUF_SIZE must be a power of two");
_Static_assert((UART_CPS_BUF_SIZE & (UART_CPS_BUF_SIZE - 1)) == 0,
               "UART_CPS_BUF_SIZE must be a power of two");

/* Spin bound for the blocking transmit paths. One character at 115200 baud is
 * ~87 us; this is far longer and only trips on an unclocked UART. */
#define UART_TX_TIMEOUT     1000000UL

/* BT ring buffer (USART1) */
static volatile uint8_t  bt_rx_buf[UART_BT_BUF_SIZE];
static volatile uint16_t bt_rx_head;
static volatile uint16_t bt_rx_tail;

/* CPS ring buffer (UART4) */
static volatile uint8_t  cps_rx_buf[UART_CPS_BUF_SIZE];
static volatile uint16_t cps_rx_head;
static volatile uint16_t cps_rx_tail;

/* USART1 ISR - Bluetooth RX */

void USART1_IRQHandler(void)
{
    /* Same flag handling as UART4 below -- see the long comment there for why
     * the error flags must be included and why the byte must still be kept.
     * This handler tested RXNE alone until an overrun on UART4 showed what
     * that costs; the reasoning was never specific to UART4. */
    uint32_t sr = USART1->SR;

    if (sr & (USART_SR_RXNE | USART_SR_ORE | USART_SR_FE |
              USART_SR_NE | USART_SR_PE)) {
        uint8_t ch = (uint8_t)(USART1->DR & 0xFF);

        /* The BLE module is a transparent serial bridge, so an update
         * handshake can arrive over Bluetooth exactly as it does over the
         * wire. Feed the listener from here too, recording the source so the
         * reply and the whole transfer go back over Bluetooth. */
        update_listener_feed_from(ch, USART1);

        uint16_t next = (bt_rx_head + 1) & (UART_BT_BUF_SIZE - 1);
        if (next != bt_rx_tail) {
            bt_rx_buf[bt_rx_head] = ch;
            bt_rx_head = next;
        }
    }
}

/* UART4 ISR - CPS/Accessory RX */

void UART4_IRQHandler(void)
{
    uint32_t sr = UART4->SR;

    /* Reading SR (above) then DR clears RXNE and every error flag at once.
     *
     * Both halves of this matter. Testing ONLY RXNE means an overrun leaves ORE
     * set with DR untouched, so the interrupt re-fires forever and starves
     * everything else until the watchdog resets -- easy to hit, because the
     * bootloader drives this UART hard during an upload and hands over with ORE
     * already set.
     *
     * But DISCARDING the byte on an error is just as wrong, and was the bug
     * that made the update handshake never respond: with the radio transmitting
     * continuously and nothing draining RX, ORE is set much of the time, so
     * every genuine received byte was thrown away by the error path before it
     * reached the listener. An overrun means an EARLIER byte was lost -- the one
     * in DR right now is still good, so process it. */
    if (sr & (USART_SR_RXNE | USART_SR_ORE | USART_SR_FE |
              USART_SR_NE | USART_SR_PE)) {
        uint8_t ch = (uint8_t)(UART4->DR & 0xFF);

        /* Watch for the host's "enter update mode" handshake before buffering.
         * This has to happen here, in the ISR, rather than anywhere that
         * depends on the scheduler or on CPS draining the ring buffer -- the
         * entire point is to be able to reflash a radio whose firmware is
         * broken. */
        update_listener_feed_from(ch, UART4);

        uint16_t next = (cps_rx_head + 1) & (UART_CPS_BUF_SIZE - 1);
        if (next != cps_rx_tail) {
            cps_rx_buf[cps_rx_head] = ch;
            cps_rx_head = next;
        }
    }
}

/* uart_gps_init - USART3 at 9600 baud on PB10 (TX) / PB11 (RX)
 *
 * OEM V0.27 references:
 *   usart3_init      @ 0x08013B20 (130 bytes)
 *   BRR = 6250       @ 0x08013B86 (9600 baud from 60 MHz APB1)
 *   PB10 AF_PP       @ 0x08013B44 (gpio_af_config)
 *   PB11 IPU         @ 0x08013B44 (gpio_af_config)
 *   USART3 base      : 0x40004800
 *
 * ISR handler is USART3_IRQHandler in gps.c.
 * NOTE: OEM uses polled I/O (ISR vectors alias into CRC-16 code).
 * Our interrupt-driven approach is an upgrade.
 */

void uart_gps_init(void)
{
    CRM->APB1EN |= CRM_APB1EN_USART3EN;
    CRM->APB2EN |= CRM_APB2EN_IOPBEN;

    gpio_config_pin(GPS_TX_PORT, GPS_TX_PIN, GPIO_MODE_OUT_2MHZ, GPIO_CNF_AF_PP);
    gpio_config_pin(GPS_RX_PORT, GPS_RX_PIN, GPIO_MODE_INPUT, GPIO_CNF_FLOATING);

    USART3->CR2 = 0;   /* see uart_acc_init: framing must not be inherited */
    USART3->CR3 = 0;

    USART3->BRR = 6250;
    USART3->CR1 = USART_CR1_TE | USART_CR1_RE | USART_CR1_RXNEIE | USART_CR1_UE;

    NVIC_SetPriority(USART3_IRQn, 1);
    NVIC_EnableIRQ(USART3_IRQn);
}

/* uart_bt_init - USART1 at 115200 baud on PA9 (TX) / PA10 (RX)
 * V0.27 fw 0x08007536: OEM BT USART1 init */

void uart_bt_init(void)
{
    bt_rx_head = 0;
    bt_rx_tail = 0;

    CRM->APB2EN |= CRM_APB2EN_USART1EN;

    gpio_config_pin(BT_TX_PORT, BT_TX_PIN, GPIO_MODE_OUT_2MHZ, GPIO_CNF_AF_PP);
    gpio_config_pin(BT_RX_PORT, BT_RX_PIN, GPIO_MODE_INPUT, GPIO_CNF_FLOATING);

    USART1->CR2 = 0;   /* see uart_acc_init: framing must not be inherited */
    USART1->CR3 = 0;

    /* 115200. The module's rate is selectable and the documented mapping is
     * wrong: byte 4 of the authentication serial written to ff31 chooses it,
     * and selector 2 -- not the documented 6 -- is the one that gives 115200.
     * Selectors 0, 5 and 8 give 9600; 1, 3, 4 and 7 forward nothing at all.
     *
     * The rate was measured, not assumed. USART1 comes off PA10, the pin is
     * read as a plain input, and edge intervals are timed with the cycle
     * counter while the host streams 0x55 -- alternating bits, so every bit is
     * an edge. Selector 2 averages 1053 cycles against 1042 theoretical, 1.1%
     * out. (rung5.c holds the measurement, behind an explicit serial trigger.)
     *
     * BRR = 60 MHz / 115200 = 520.8, so 521.
     *
     * This takes a 27 KB image from 37 s to 8 s.
     *
     * A NOTE ON A WRONG TURN, because it nearly cost this speedup: 115200 was
     * first measured as four times SLOWER than 9600 and written off. That
     * comparison changed the chunk size and the host pacing at the same time as
     * the baud, and the 32-byte chunk was the real culprit -- it exceeds the
     * 20-byte BLE payload. Held at the same chunk and pacing, 115200 came in at
     * 35 s against 9600's 37 s, and dropping the pacing then took it to 8 s.
     * One variable at a time; three moved at once and the blame landed on the
     * one under study.
     *
     * THIS MUST MATCH THE HOST. The radio cannot detect or negotiate the
     * module's rate, so if a client authenticates with a selector that sets a
     * different rate, this UART is wrong and nothing decodes. The BLE tools
     * under tools/ use selector 2 to match. */
    USART1->BRR = 521;
    USART1->CR1 = USART_CR1_TE | USART_CR1_RE | USART_CR1_RXNEIE | USART_CR1_UE;

    NVIC_SetPriority(USART1_IRQn, 1);  /* OEM: preempt=1 */
    NVIC_EnableIRQ(USART1_IRQn);
}

/* uart_acc_init - UART4 at 115200 baud on PC10 (TX) / PC11 (RX)
 * V0.27 fw 0x08022762: OEM CPS UART4 init */

void uart_acc_init(void)
{
    cps_rx_head = 0;
    cps_rx_tail = 0;

    CRM->APB1EN |= CRM_APB1EN_UART4EN;
    CRM->APB2EN |= CRM_APB2EN_IOPCEN;

    gpio_config_pin(CPS_TX_PORT, CPS_TX_PIN, GPIO_MODE_OUT_2MHZ, GPIO_CNF_AF_PP);
    gpio_config_pin(CPS_RX_PORT, CPS_RX_PIN, GPIO_MODE_INPUT, GPIO_CNF_FLOATING);

    /* Reset CR2/CR3 before configuring.
     *
     * These were never written anywhere in this codebase, so a peripheral kept
     * whatever stop-bit, clock and flow-control settings the previous owner
     * left behind. UART4 is where that actually bit: the bootloader drives it
     * hard during a firmware upload and hands straight over to the
     * application, so its framing was still in force. The result was
     * consistent per-byte corruption -- "tick #" always arrived as the same
     * wrong six bytes while digits and CRLF came through clean, which reads
     * like a baud error and is not one.
     *
     * The other two UARTs now do the same. Nothing is known to hand them over
     * mid-configuration, but relying on that is relying on an assumption we
     * have not tested, and this costs two register writes. */
    UART4->CR2 = 0;    /* 1 stop bit, no clock output, no LIN */
    UART4->CR3 = 0;    /* no flow control, no DMA, no smartcard/IrDA */

    UART4->BRR = 521;
    UART4->CR1 = USART_CR1_TE | USART_CR1_RE | USART_CR1_RXNEIE | USART_CR1_UE;

    NVIC_SetPriority(UART4_IRQn, 1);   /* OEM: preempt=1 */
    NVIC_EnableIRQ(UART4_IRQn);
}

/* Blocking transmit */

/* Both transmit paths are bounded. A UART whose clock is off never sets TXE,
 * and these are called from scheduler tasks -- CPS replies and Bluetooth --
 * so an unbounded spin turns one misconfigured peripheral into a dead radio.
 * A dropped debug or reply byte is the better failure. */
void uart_send_byte(USART_TypeDef *uart, uint8_t data)
{
    uint32_t spins = 0;
    while (!(uart->SR & USART_SR_TXE)) {
        if (++spins > UART_TX_TIMEOUT)
            return;
    }
    uart->DR = data;
}

void uart_send_buf(USART_TypeDef *uart, const uint8_t *buf, uint16_t len)
{
    for (uint16_t i = 0; i < len; i++)
        uart_send_byte(uart, buf[i]);

    uint32_t spins = 0;
    while (!(uart->SR & USART_SR_TC)) {
        if (++spins > UART_TX_TIMEOUT)
            return;
    }
}

/* BT ring buffer API */

uint16_t uart_bt_rx_available(void)
{
    return (bt_rx_head - bt_rx_tail) & (UART_BT_BUF_SIZE - 1);
}

int16_t uart_bt_rx_read(void)
{
    if (bt_rx_head == bt_rx_tail)
        return -1;
    uint8_t ch = bt_rx_buf[bt_rx_tail];
    bt_rx_tail = (bt_rx_tail + 1) & (UART_BT_BUF_SIZE - 1);
    return ch;
}

uint16_t uart_bt_rx_read_buf(uint8_t *buf, uint16_t len)
{
    uint16_t count = 0;
    while (count < len && bt_rx_head != bt_rx_tail) {
        buf[count++] = bt_rx_buf[bt_rx_tail];
        bt_rx_tail = (bt_rx_tail + 1) & (UART_BT_BUF_SIZE - 1);
    }
    return count;
}

void uart_bt_rx_flush(void)
{
    bt_rx_tail = bt_rx_head;
}

/* CPS ring buffer API */

uint16_t uart_cps_rx_available(void)
{
    return (cps_rx_head - cps_rx_tail) & (UART_CPS_BUF_SIZE - 1);
}

int16_t uart_cps_rx_read(void)
{
    if (cps_rx_head == cps_rx_tail)
        return -1;
    uint8_t ch = cps_rx_buf[cps_rx_tail];
    cps_rx_tail = (cps_rx_tail + 1) & (UART_CPS_BUF_SIZE - 1);
    return ch;
}

uint16_t uart_cps_rx_read_buf(uint8_t *buf, uint16_t len)
{
    uint16_t count = 0;
    while (count < len && cps_rx_head != cps_rx_tail) {
        buf[count++] = cps_rx_buf[cps_rx_tail];
        cps_rx_tail = (cps_rx_tail + 1) & (UART_CPS_BUF_SIZE - 1);
    }
    return count;
}

void uart_cps_rx_flush(void)
{
    cps_rx_tail = cps_rx_head;
}

/* Legacy polling API */

uint8_t uart_recv_byte(USART_TypeDef *uart)
{
    while (!(uart->SR & USART_SR_RXNE))
        ;
    return (uint8_t)(uart->DR & 0xFF);
}

uint8_t uart_data_available(USART_TypeDef *uart)
{
    return (uart->SR & USART_SR_RXNE) ? 1 : 0;
}
