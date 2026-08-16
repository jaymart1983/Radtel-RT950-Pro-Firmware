/*
 * rung1.h - Scheduler bring-up build. See rung1.c for why this rung exists.
 *
 * Built with: make rung1 RUNG1=1 DEBUG=1
 */

#ifndef TESTS_RUNG1_H
#define TESTS_RUNG1_H

/* Clear the screen and reset the observed counters. Called from app_init. */
void rung1_init(void);

/* Scheduler task: drains the event queue and repaints. Registered in place of
 * the full firmware's display and UI tasks. */
void rung1_display(void);

#endif /* TESTS_RUNG1_H */
