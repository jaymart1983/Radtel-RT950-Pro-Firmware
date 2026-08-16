/*
 * rung4.h - VFO and settings bring-up. See rung4.c for what this rung proves.
 *
 * Built with: make rung4
 */

#ifndef TESTS_RUNG4_H
#define TESTS_RUNG4_H

/* Read the VFO records and settings block, dump raw bytes, show both decodes. */
void rung4_init(void);

/* Scheduler task: static readout, drains events only. */
void rung4_display(void);

#endif /* TESTS_RUNG4_H */
