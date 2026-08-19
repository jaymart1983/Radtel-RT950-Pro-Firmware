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
 * CPS used to name UART4 directly, in both directions, which meant programming
 * only ever worked down the cable. The firmware updater had the same problem and
 * was fixed the same way: remember which port the handshake arrived on and
 * answer on that one.
 *
 * That is all it takes, because the Bluetooth module is a transparent serial
 * bridge on USART1. Bytes written there arrive at the host as notifications, so
 * a session opened over Bluetooth completes over Bluetooth without the protocol
 * knowing the difference. It is how the OEM programs wirelessly.
 *
 * Defaults to UART4 so a cable session behaves exactly as before if nothing
 * ever sets it.
 */
static USART_TypeDef *volatile cps_port = UART4;

USART_TypeDef *cps_active_port(void)
{
    return cps_port;
}

static void cps_send_frame(uint8_t cmd, const uint8_t *payload, uint8_t len)
{
    uint8_t frame[CPS_PACKET_SIZE + 16];
    frame[0] = CPS_FRAME_HEADER;
    frame[1] = CPS_FRAME_PAD;
    frame[2] = CPS_FRAME_PAD;
    frame[3] = CPS_FRAME_PAD;
    frame[4] = cmd;
    frame[5] = len;
    if (len > 0 && payload)
        memcpy(&frame[6], payload, len);

    uint16_t crc = cps_crc_ccitt(frame, 0, 6 + len);
    frame[6 + len]     = (uint8_t)(crc >> 8);
    frame[6 + len + 1] = (uint8_t)(crc & 0xFF);

    uart_send_buf(cps_port, frame, 8 + len);
}

/* Frame RX: try to parse a complete frame from rx_buf ------------ */

static int cps_try_parse_frame(uint8_t *cmd, uint8_t *payload,
                               uint8_t *payload_len)
{
    if (rx_pos < 8)
        return 0;  /* need at least header + cmd + len + crc */

    /* Scan for frame header 0xA5 */
    uint16_t start = 0;
    while (start < rx_pos && rx_buf[start] != CPS_FRAME_HEADER)
        start++;

    if (start > 0) {
        /* Discard bytes before header */
        memmove(rx_buf, &rx_buf[start], rx_pos - start);
        rx_pos -= start;
    }

    if (rx_pos < 8)
        return 0;

    uint8_t data_len = rx_buf[5];
    uint16_t frame_len = 6 + data_len + 2;

    if (rx_pos < frame_len)
        return 0;  /* incomplete frame */

    /* Validate CRC */
    uint16_t expected = cps_crc_ccitt(rx_buf, 0, 6 + data_len);
    uint16_t received = ((uint16_t)rx_buf[6 + data_len] << 8) |
                         rx_buf[7 + data_len];

    if (expected != received) {
        /* CRC mismatch - discard this frame header, try again */
        memmove(rx_buf, &rx_buf[1], rx_pos - 1);
        rx_pos--;
        return 0;
    }

    *cmd = rx_buf[4];
    *payload_len = data_len;
    if (data_len > 0)
        memcpy(payload, &rx_buf[6], data_len);

    /* Remove parsed frame from buffer */
    memmove(rx_buf, &rx_buf[frame_len], rx_pos - frame_len);
    rx_pos -= frame_len;

    return 1;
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

/* Process a received command -------------------------------------- */

static void cps_handle_command(uint8_t cmd, const uint8_t *payload,
                               uint8_t len)
{
    switch (cmd) {
    case CPS_CMD_READ: {
        /* payload: [AddrH][AddrM][AddrL][BlockLen] - 3-byte address for 2MB flash.
         * OEM programming_handler @ 0x08006A68 supports full W25Q16 range. */
        if (len < 4) break;
        uint32_t addr = ((uint32_t)payload[0] << 16) |
                        ((uint32_t)payload[1] << 8) | payload[2];
        uint8_t  block_len = payload[3];
        if (block_len > CPS_PACKET_SIZE)
            block_len = CPS_PACKET_SIZE;

        uint8_t data[CPS_PACKET_SIZE];
        spi_flash_read(addr, data, block_len);
        cps_xor(data, block_len);          /* host decrypts with the same key */
        cps_send_frame(CPS_CMD_READ, data, block_len);
        break;
    }

    case CPS_CMD_WRITE: {
        /* payload: [AddrH][AddrM][AddrL][Data...] - 3-byte address */
        if (len < 4) break;
        uint32_t addr = ((uint32_t)payload[0] << 16) |
                        ((uint32_t)payload[1] << 8) | payload[2];
        uint16_t data_len = len - 3;

        /* Decrypt in place before committing. payload is the parser's buffer,
         * not the live receive ring, so this cannot disturb bytes still to be
         * parsed. */
        uint8_t plain[CPS_PACKET_SIZE];
        if (data_len > CPS_PACKET_SIZE)
            data_len = CPS_PACKET_SIZE;
        memcpy(plain, &payload[3], data_len);
        cps_xor(plain, data_len);

        spi_flash_write_page(addr, plain, data_len);

        /* ACK: echo command with zero-length payload */
        cps_send_frame(CPS_CMD_WRITE, NULL, 0);
        break;
    }

    case CPS_CMD_ERASE: {
        /* payload: [AddrH][AddrM][AddrL] - 3-byte address */
        if (len < 3) break;
        uint32_t addr = ((uint32_t)payload[0] << 16) |
                        ((uint32_t)payload[1] << 8) | payload[2];

        spi_flash_erase_4k(addr);

        cps_send_frame(CPS_CMD_ERASE, NULL, 0);
        break;
    }

    case CPS_CMD_READ_END:
    case CPS_CMD_WRITE_END:
        /* Session complete - return to idle */
        cps_state = CPS_STATE_DONE;
        break;

    default:
        break;
    }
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
    return (cps_state == CPS_STATE_HANDSHAKE ||
            cps_state == CPS_STATE_TRANSFER);
}

int cps_poll(void)
{
    /* Drain whichever port is carrying this session.
     *
     * Both are drained while idle, because until a handshake arrives we do not
     * know which one the host will use. Once a session is running only its own
     * port is read, so a stray byte on the other cannot corrupt a transfer in
     * progress. */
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

    switch (cps_state) {
    case CPS_STATE_IDLE:
        /* Check for handshake bytes arriving on UART4 */
        if (rx_pos > 0) {
            handshake_count += rx_pos;
            rx_pos = 0;

            if (handshake_count >= CPS_HANDSHAKE_COUNT) {
                /* Enter programming mode */
                bk4829_write_reg(0, 0x51, 0x0300);  /* mute RF */
                cps_state = CPS_STATE_HANDSHAKE;
                handshake_count = 0;

                /* Send model identification response (12 bytes) */
                cps_send_frame(CPS_CMD_READ,
                               (const uint8_t *)model_string, 12);
            }
        }
        break;

    case CPS_STATE_HANDSHAKE:
        /* The key exchange arrives here, immediately after the model reply, and
         * is NOT a framed command -- it is 25 raw bytes answered with one raw
         * ACK. Handing it to the frame parser instead is what left a session
         * stalled one step past the model. */
        if (cps_try_key_exchange())
            cps_state = CPS_STATE_TRANSFER;

        /* Stay in HANDSHAKE until it arrives, so a slow host is not treated as
         * having skipped it. A host that never sends one simply never
         * progresses, rather than corrupting a transfer with a wrong key. */
        if (cps_state != CPS_STATE_TRANSFER)
            break;
        /* fall through */

    case CPS_STATE_TRANSFER: {
        uint8_t cmd, payload[CPS_PACKET_SIZE], payload_len;
        while (cps_try_parse_frame(&cmd, payload, &payload_len)) {
            cps_handle_command(cmd, payload, payload_len);
        }
        break;
    }

    case CPS_STATE_DONE:
        /* Restore normal operation - unmute RF that was muted at session start.
         * OEM CPS handler (@ 0x08006A68) restores RF on session end. */
        bk4829_write_reg(0, 0x51, 0x0000);  /* unmute RF */
        cps_state = CPS_STATE_IDLE;
        rx_pos = 0;
        return 0;
    }

    return cps_is_active();
}
