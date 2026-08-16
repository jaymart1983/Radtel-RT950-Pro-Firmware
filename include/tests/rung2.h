/*
 * rung2.h - Display bring-up build. See rung2.c for what this rung proves.
 *
 * Built with: make rung2
 */

#ifndef TESTS_RUNG2_H
#define TESTS_RUNG2_H

/* Paint the static layout, benchmark redraw cost, reset field state. */
void rung2_init(void);

/* Scheduler task: drain events, repaint only the fields that changed. */
void rung2_display(void);

#endif /* TESTS_RUNG2_H */
