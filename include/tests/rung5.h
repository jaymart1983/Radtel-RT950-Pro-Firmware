/*
 * rung5.h - Receiver bring-up. See rung5.c. RECEIVE ONLY: this rung never
 * calls bk4829_enable_tx() and never reads PTT.
 *
 * Built with: make rung5
 */

#ifndef TESTS_RUNG5_H
#define TESTS_RUNG5_H

/* Bring up the receiver and audio path, tune to channel 1. */
void rung5_init(void);

/* Scheduler task: encoder retunes, RSSI/squelch repaint on change. */
void rung5_display(void);

#endif /* TESTS_RUNG5_H */
