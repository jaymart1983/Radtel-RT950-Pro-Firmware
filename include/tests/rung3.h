/*
 * rung3.h - Channel store bring-up. See rung3.c for what this rung proves.
 *
 * Built with: make rung3
 */

#ifndef TESTS_RUNG3_H
#define TESTS_RUNG3_H

/* Paint the static layout and report how many channels decode as valid. */
void rung3_init(void);

/* Scheduler task: walk the channel table with the encoder, repaint on change. */
void rung3_display(void);

#endif /* TESTS_RUNG3_H */
