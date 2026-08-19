/*
 * cps.h - CPS (Customer Programming Software) protocol handler
 *
 * V0.27 firmware addresses:
 *   UART4 init:       fw 0x08022762 (115200 baud, PC10/PC11)
 *   CPS state struct: RAM 0x2000A3B4
 *   CPS mode flag:    offset 0x4A in state struct (0xA5 = CPS active)
 *   Model string:     fw 0x080003E0 "RT-950      " (12 chars)
 *
 * Protocol: 0xA5-framed packets, CRC-CCITT, 128-byte data blocks.
 * Commands: R(ead), W(rite), T(readEnd), X(writeEnd), E(rase).
 *
 * See also: docs/cps-uart.md for full protocol specification.
 */

#ifndef APP_CPS_H
#define APP_CPS_H

#include <stdint.h>

#include "at32f403a.h"

/* Which port the current session is using. UART4 for a cable session, USART1
 * when the host connected over Bluetooth. */
USART_TypeDef *cps_active_port(void);

/* CPS protocol state */
typedef enum {
    /* The real sequence, recovered from the vendor's CPS software:
     *
     *   host "PROGRAMBT9000U"  ->  radio ACK 0x06
     *   host 'F'               ->  radio 16 byte identity
     *   host 'M'               ->  radio 12 byte model
     *   host 25 byte SEND pkt  ->  radio ACK 0x06, session key derived
     *   then framed commands
     *
     * Each reply is raw, not framed. Our earlier implementation counted
     * handshake bytes and answered with a framed model, which is why no session
     * ever got past the first step over either transport. */
    CPS_STATE_IDLE       = 0,   /* accumulating the handshake string */
    CPS_STATE_WANT_F     = 1,   /* handshake done, expecting 'F' */
    CPS_STATE_WANT_M     = 2,   /* identity sent, expecting 'M' */
    CPS_STATE_WANT_KEY   = 3,   /* model sent, expecting the SEND packet */
    CPS_STATE_TRANSFER   = 4,
    CPS_STATE_DONE       = 5,
} cps_state_t;

/* CPS command bytes */
#define CPS_CMD_READ        0x52  /* 'R' - CPS requests read */
#define CPS_CMD_TERMINATE   0x45  /* 'E' - end of write session */
#define CPS_CMD_WRITE       0x57  /* 'W' - CPS sends data */
#define CPS_CMD_READ_END    0x54  /* 'T' - read session complete */
#define CPS_CMD_WRITE_END   0x58  /* 'X' - write session complete */
/* NOTE: there is no erase command. 0x45 is the session terminator, and this
 * constant used to duplicate it, so an erase could never have been dispatched
 * even if the host sent one. The host does not: the radio erases each 4 KB
 * sector itself, the first time a write touches it. */

/* Frame constants */
#define CPS_FRAME_HEADER    0xA5
#define CPS_FRAME_PAD       0xFF
#define CPS_PACKET_SIZE     128   /* data bytes per transfer packet */
#define CPS_ERASE_BLOCK     256   /* erase granularity */

/* Handshake threshold - enter programming mode after 5 bytes */
#define CPS_HANDSHAKE_COUNT 5

/*
 * cps_init - Reset CPS state machine to idle.
 */
void cps_init(void);

/*
 * cps_poll - Call from main loop or UART4 ISR.
 * Processes incoming bytes, drives the state machine.
 * Returns non-zero while CPS session is active (radio should mute RF).
 */
int cps_poll(void);

/*
 * cps_is_active - Returns non-zero if CPS session is in progress.
 * Radio should suppress normal operation (mute RF, hold display).
 */
int cps_is_active(void);

/*
 * cps_crc_ccitt - CRC-CCITT calculation (polynomial 0x1021, init 0).
 */
uint16_t cps_crc_ccitt(const uint8_t *data, uint16_t offset, uint16_t length);

#endif /* APP_CPS_H */
