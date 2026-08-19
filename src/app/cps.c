/*
 * cps.c - CPS programming protocol handler for RT-950 Pro
 *
 * V0.27 firmware CPS-related addresses:
 *   UART4 init:         fw 0x08022762  (115200 baud, PC10/PC11)
 *   CPS state struct:   RAM 0x2000A3B4
 *   Model string:       fw 0x080003E0  "RT-950      " (12 chars)
 *   Model string (dup):  fw 0x08000BE0  same
 *   CPS mode check:     fw 0x0800C10E  cmp r0, 0xA5 (mode flag at offset 0x4A)
 *
 * Frame: [0xA5][0xFF][0xFF][0xFF][Cmd][Len][Data...][CRC_H][CRC_L]
 * CRC: CRC-CCITT polynomial 0x1021, initial value 0x0000.
 *
 * NOTE: The only CRC polynomial found in the V0.27 binary is 0x8408
 * (reflected CRC-CCITT, init 0xFFFF) at fw 0x08024E52. This function
 * appears to be for APRS AX.25 FCS, not CPS framing. The CPS protocol
 * CRC implementation needs further verification against the PC CPS
 * software to confirm which variant is used.
 */

#include "app/cps.h"
#include "debug_uart.h"
#include "drivers/uart.h"
#include "drivers/spi.h"
#include "drivers/bk4829.h"
#include "drivers/flash_crc.h"
#include "at32f403a.h"

#include <string.h>

/* Model identification -------------------------------------------- */
/* V0.27 fw 0x080003E0: "RT-950" + 6 spaces = 12 printable chars */

/* Exactly 12 bytes on the wire, space-padded and deliberately NOT
 * NUL-terminated: the CPS reads a fixed-width field, not a C string. GCC 15
 * added -Wunterminated-string-initialization, which flags this by default;
 * nonstring records that the missing terminator is intentional. The value is
 * only ever passed to a sized write. */
static const char model_string[12] __attribute__((nonstring)) = "RT-950      ";

/* State ----------------------------------------------------------- */

static cps_state_t cps_state;
static uint8_t     handshake_count;
static uint8_t     rx_buf[CPS_PACKET_SIZE + 16];  /* frame buffer */

static uint16_t    rx_pos;

/* CRC-CCITT ------------------------------------------------------- */

uint16_t cps_crc_ccitt(const uint8_t *data, uint16_t offset, uint16_t length)
{
    return crc16_ccitt(data + offset, length);
}

/* Frame TX helper ------------------------------------------------- */



/*
 * Which port this session is using.
 *
 * CPS named UART4 directly, so programming only worked down the cable. The
 * firmware updater had the same problem and was fixed the same way: remember
 * which port the handshake arrived on and answer on that one. The Bluetooth
 * module is a transparent serial bridge on USART1, so a session opened over
 * Bluetooth completes over Bluetooth without the protocol knowing.
 */
static USART_TypeDef *volatile cps_port = UART4;

USART_TypeDef *cps_active_port(void)
{
    return cps_port;
}

/* ---- session encryption -----------------------------------------------
 *
 * After the model exchange the host sends a 25 byte packet and expects a single
 * ACK byte back, then everything carrying flash contents is XORed with a key
 * chosen during that exchange. Without this, a session stops one step after the
 * model reply, which is exactly where ours stopped.
 *
 * The packet is "SEND", a selector byte, then 20 bytes of padding. The selector
 * does not carry the key; it indexes into the padding, and the byte found there
 * indexes a fixed 20 entry table. So the key is effectively random per session
 * and both ends derive it from the same packet rather than transmitting it.
 *
 * The table and the derivation are the OEM's, recovered from its CPS software.
 * They are reproduced rather than invented because the point is to speak the
 * protocol the vendor's tools and CHIRP already know.
 */
static const uint8_t xor_key_table[20][4] = {
    { 'B','H','T',' ' }, { 'C','O',' ','7' }, { 'A',' ','E','S' },
    { ' ','E','I','Y' }, { 'M',' ','P','Q' }, { 'X','N',' ','Y' },
    { 'R','V','B',' ' }, { ' ','H','Q','P' }, { 'W',' ','R','C' },
    { 'M','S',' ','N' }, { ' ','S','A','T' }, { 'K',' ','D','H' },
    { 'Z','O',' ','R' }, { 'C',' ','S','L' }, { '6','R','B',' ' },
    { ' ','J','C','G' }, { 'P','N',' ','V' }, { 'J',' ','P','K' },
    { 'E','K',' ','L' }, { 'I',' ','L','Z' },
};

/*
 * 16 byte identity, sent in reply to 'F'.
 *
 * The host records it and does not validate it, so the contents are not load
 * bearing for our tools. Made the model and a version rather than padding, so
 * anything that does read it gets something meaningful.
 */
static const uint8_t cps_identity[16] = {
    'R','T','-','9','5','0','P','R','O',
    'V','0','.','1', 0, 0, 0
};

/*
 * Session inactivity timeout.
 *
 * Without one, a session that fails part way through strands the radio in
 * whatever state it reached, and every later attempt is misread: the host sends
 * a fresh handshake, the firmware is still waiting for a key packet and ignores
 * it, and the host ends up reading leftovers from the previous exchange. That
 * presented as a wrong ACK byte with no obvious cause and needed a power cycle
 * to clear.
 *
 * A programming session is continuous, so a gap this long means the host has
 * gone away. Returning to idle makes a retry work without touching the radio.
 */
#define CPS_IDLE_TIMEOUT_POLLS  40u    /* about 2 s at TICK_CPS_MS */

static uint16_t cps_quiet_polls;

static uint8_t xor_key[4];
static uint8_t xor_active;

/*
 * Symmetric, so one routine serves both directions.
 *
 * The skip rules matter and are not decoration: a byte is left alone if the key
 * byte is a space, or if the byte is 0x00, 0xFF, equal to the key byte, or its
 * complement. Applying the XOR unconditionally corrupts exactly the bytes that
 * flash images are mostly made of, and the failure would look like bad flash
 * rather than bad framing.
 */
static void cps_xor(uint8_t *data, uint16_t len)
{
    if (!xor_active)
        return;

    for (uint16_t i = 0; i < len; i++) {
        uint8_t k = xor_key[i & 3u];
        uint8_t b = data[i];

        if (k == 0x20u || b == 0x00u || b == 0xFFu ||
            b == k || b == (uint8_t)(k ^ 0xFFu))
            continue;

        data[i] = (uint8_t)(b ^ k);
    }
}

/*
 * Returns non-zero if the buffer held a complete key exchange, which the caller
 * consumes. Waits for all 25 bytes: acting on a partial packet would pick a key
 * from whatever happened to follow in memory.
 */
static int cps_try_key_exchange(void)
{
    if (rx_pos < 25u)
        return 0;
    if (rx_buf[0] != 'S' || rx_buf[1] != 'E' ||
        rx_buf[2] != 'N' || rx_buf[3] != 'D')
        return 0;

    uint8_t selector = rx_buf[4];
    uint8_t index_encry;

    if (selector & 0x20u)
        index_encry = (uint8_t)((selector - 0x20u) * 2u + 1u);
    else
        index_encry = (uint8_t)((selector - 0x10u) * 2u);
    index_encry++;

    uint8_t key_idx = rx_buf[4u + index_encry];
    if (key_idx < 20u) {
        for (uint8_t i = 0; i < 4u; i++)
            xor_key[i] = xor_key_table[key_idx][i];
        xor_active = 1;
    }

    /* Single raw ACK byte, not a framed reply: the host reads exactly one. */
    uint8_t ack = 0x06u;
    uart_send_buf(cps_port, &ack, 1);

    memmove(rx_buf, &rx_buf[25], rx_pos - 25u);
    rx_pos -= 25u;
    return 1;
}


/* Public API ------------------------------------------------------ */

void cps_init(void)
{
    cps_state       = CPS_STATE_IDLE;
    xor_active      = 0;
    handshake_count = 0;
    rx_pos          = 0;
}

int cps_is_active(void)
{
    return (cps_state != CPS_STATE_IDLE && cps_state != CPS_STATE_DONE);
}

int cps_poll(void)
{
    /* Drain whichever port is carrying this session.
     *
     * Both are drained while idle, because until a handshake arrives we do not
     * know which one the host will use. Once a session is running only its own
     * port is read, so a stray byte on the other cannot corrupt a transfer in
     * progress. */
    uint16_t rx_before = rx_pos;

    if (cps_state == CPS_STATE_IDLE || cps_port == UART4) {
        while (uart_cps_rx_available() && rx_pos < sizeof(rx_buf)) {
            int16_t ch = uart_cps_rx_read();
            if (ch >= 0) {
                if (cps_state == CPS_STATE_IDLE)
                    cps_port = UART4;
                rx_buf[rx_pos++] = (uint8_t)ch;
            }
        }
    }

    if (cps_state == CPS_STATE_IDLE || cps_port == USART1) {
        while (uart_bt_rx_available() && rx_pos < sizeof(rx_buf)) {
            int16_t ch = uart_bt_rx_read();
            if (ch >= 0) {
                if (cps_state == CPS_STATE_IDLE)
                    cps_port = USART1;
                rx_buf[rx_pos++] = (uint8_t)ch;
            }
        }
    }

    /* Track silence before the state machine, so every state benefits. */
    uint8_t got_bytes = (rx_pos != rx_before) ? 1u : 0u;

    if (got_bytes) {
        cps_quiet_polls = 0;
    } else if (cps_state != CPS_STATE_IDLE && cps_state != CPS_STATE_DONE) {
        if (++cps_quiet_polls >= CPS_IDLE_TIMEOUT_POLLS) {
            cps_quiet_polls = 0;
            cps_state  = CPS_STATE_IDLE;
            xor_active = 0;
            rx_pos     = 0;
            bk4829_write_reg(0, 0x51, 0x0000);   /* unmute: session abandoned */
            dbg_uart_suppress(0);
        }
    }

    switch (cps_state) {
    case CPS_STATE_IDLE: {
        /* Match the handshake string rather than counting bytes.
         *
         * Counting meant any 14 bytes opened a session, so ordinary traffic on
         * either port could drop the radio into programming mode. Matching also
         * lets a handshake that arrives after noise still be found, because a
         * failed match drops one byte rather than the whole buffer. */
        static const char handshake[] = "PROGRAMBT9000U";
        const uint8_t hs_len = (uint8_t)(sizeof(handshake) - 1u);

        while (rx_pos >= hs_len) {
            if (memcmp(rx_buf, handshake, hs_len) == 0) {
                memmove(rx_buf, &rx_buf[hs_len], rx_pos - hs_len);
                rx_pos -= hs_len;

                bk4829_write_reg(0, 0x51, 0x0300);   /* mute RF while programming */
                dbg_uart_suppress(1);                /* stop debug corrupting UART4 */

                uint8_t ack = 0x06u;
                uart_send_buf(cps_port, &ack, 1);
                cps_state = CPS_STATE_WANT_F;
                break;
            }
            memmove(rx_buf, &rx_buf[1], rx_pos - 1u);
            rx_pos--;
        }
        break;
    }

    case CPS_STATE_WANT_F:
        if (rx_pos >= 1u) {
            uint8_t c = rx_buf[0];
            memmove(rx_buf, &rx_buf[1], rx_pos - 1u);
            rx_pos--;
            if (c == 'F') {
                uart_send_buf(cps_port, cps_identity, sizeof(cps_identity));
                cps_state = CPS_STATE_WANT_M;
            }
        }
        break;

    case CPS_STATE_WANT_M:
        if (rx_pos >= 1u) {
            uint8_t c = rx_buf[0];
            memmove(rx_buf, &rx_buf[1], rx_pos - 1u);
            rx_pos--;
            if (c == 'M') {
                uart_send_buf(cps_port, (const uint8_t *)model_string, 12);
                cps_state = CPS_STATE_WANT_KEY;
            }
        }
        break;

    case CPS_STATE_WANT_KEY:
        if (cps_try_key_exchange())
            cps_state = CPS_STATE_TRANSFER;
        break;

    case CPS_STATE_TRANSFER: {
        /*
         * The real command layer, which is not framed.
         *
         * Our implementation invented a 0xA5 header, padding and a CRC around
         * every reply. Nothing on the host side ever expected that, so the first
         * read after a successful handshake failed on the command byte. The
         * actual protocol is bare:
         *
         *   read   in  {0x52, ah, am, al, len}
         *          out {0x52, ah, am, al, len, data[len]}
         *   write  in  {0x57, ah, am, al, len, data[len]}
         *          out {0x06}
         *   end    in  {0x45}
         *
         * The address is three bytes rather than two. Two only reaches 64 KB,
         * and this flash is 4 MB, so the splash at 0x090000 and the fonts would
         * be unaddressable. cps_flash.py sends three to match.
         */
        while (rx_pos > 0) {
            uint8_t op = rx_buf[0];

            if (op == CPS_CMD_TERMINATE) {
                memmove(rx_buf, &rx_buf[1], rx_pos - 1u);
                rx_pos--;
                cps_state = CPS_STATE_DONE;
                break;
            }

            if (op == CPS_CMD_READ) {
                if (rx_pos < 5u)
                    break;                      /* wait for the whole header */

                uint32_t addr = ((uint32_t)rx_buf[1] << 16) |
                                ((uint32_t)rx_buf[2] << 8) | rx_buf[3];
                uint8_t  len  = rx_buf[4];
                if (len > CPS_PACKET_SIZE)
                    len = CPS_PACKET_SIZE;

                uint8_t out[5 + CPS_PACKET_SIZE];
                out[0] = CPS_CMD_READ;
                out[1] = rx_buf[1];
                out[2] = rx_buf[2];
                out[3] = rx_buf[3];
                out[4] = len;
                spi_flash_read(addr, &out[5], len);
                cps_xor(&out[5], len);          /* host decrypts with the key */
                uart_send_buf(cps_port, out, (uint16_t)(5u + len));

                memmove(rx_buf, &rx_buf[5], rx_pos - 5u);
                rx_pos -= 5u;
                continue;
            }

            if (op == CPS_CMD_WRITE) {
                if (rx_pos < 5u)
                    break;
                uint8_t len = rx_buf[4];
                if (len > CPS_PACKET_SIZE)
                    len = CPS_PACKET_SIZE;
                if (rx_pos < (uint16_t)(5u + len))
                    break;                      /* payload still arriving */

                uint32_t addr = ((uint32_t)rx_buf[1] << 16) |
                                ((uint32_t)rx_buf[2] << 8) | rx_buf[3];

                /*
                 * Erase the sector the first time a write lands in it.
                 *
                 * Flash writes can only clear bits, so writing over existing
                 * data ANDs with it rather than replacing it. That is exactly
                 * what happened with the boot splash: the write reported
                 * success, the data was silently combined with the image
                 * already there, and the radio still showed the old picture.
                 *
                 * The host never sends an erase -- there is no such command --
                 * so the radio has to do it. Tracking the last sector erased
                 * means a sequential write erases each sector once, on entry,
                 * rather than repeatedly or not at all.
                 */
                static uint32_t last_erased = 0xFFFFFFFFu;
                uint32_t sector = addr & ~0xFFFu;
                if (sector != last_erased) {
                    spi_flash_erase_4k(sector);
                    last_erased = sector;
                }

                uint8_t plain[CPS_PACKET_SIZE];
                memcpy(plain, &rx_buf[5], len);
                cps_xor(plain, len);
                spi_flash_write_page(addr, plain, len);

                uint8_t ack = 0x06u;
                uart_send_buf(cps_port, &ack, 1);

                memmove(rx_buf, &rx_buf[5 + len], rx_pos - (5u + len));
                rx_pos -= (uint16_t)(5u + len);
                continue;
            }

            if (0) {   /* no erase command exists; see cps.h */
                if (rx_pos < 4u)
                    break;
                uint32_t addr = ((uint32_t)rx_buf[1] << 16) |
                                ((uint32_t)rx_buf[2] << 8) | rx_buf[3];
                spi_flash_erase_4k(addr);

                uint8_t ack = 0x06u;
                uart_send_buf(cps_port, &ack, 1);

                memmove(rx_buf, &rx_buf[4], rx_pos - 4u);
                rx_pos -= 4u;
                continue;
            }

            /* Unknown byte: drop it rather than stall forever on it. */
            memmove(rx_buf, &rx_buf[1], rx_pos - 1u);
            rx_pos--;
        }
        break;
    }

    case CPS_STATE_DONE:
        /* Restore normal operation: unmute the RF muted at session start. */
        bk4829_write_reg(0, 0x51, 0x0000);
        dbg_uart_suppress(0);
        cps_state = CPS_STATE_IDLE;
        xor_active = 0;
        rx_pos = 0;
        return 0;
    }

    return cps_is_active();
}
