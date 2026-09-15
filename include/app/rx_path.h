/*
 * rx_path.h - receive setup for a rung running under main.c.
 *
 * main.c configures the RF relays, the amplifier and the audio routing during
 * boot and leaves them correct. A rung therefore needs only three things to
 * hear something: a frequency, a bandwidth, and a squelch level.
 *
 * That is the whole interface, and it is deliberately small. An earlier
 * version of this header promised a full GPIO-level bring-up copied from rung
 * 5; applying that on top of main.c's boot state broke reception, because rung
 * 5 pairs its GPIO work with its own audio_init() and bk4829_init() and the
 * two sequences are not interchangeable.
 *
 * See rx_path.c for what main.c has already done, and do not repeat it.
 */

#ifndef APP_RX_PATH_H
#define APP_RX_PATH_H

#include <stdint.h>

/* Tune chip 0. Zero puts it in standby. */
void rx_path_receive(uint32_t hz);

/* 0 = narrow, 1 = wide. */
void rx_path_set_bandwidth(uint8_t wide);

/* 1..9, mapped onto the measured RSSI span. */
void rx_path_set_squelch(uint8_t level_1_9);

#endif /* APP_RX_PATH_H */
