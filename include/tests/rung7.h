/*
 * rung7.h - VFO and memory operation with a two level menu.
 *
 * Adds to rung 6: V/M switches between memory channels and VFO, ABC cycles the
 * three VFOs, and the menu gains a per channel level and a system level.
 *
 * Still built only on what the ladder has proven. The VFO frequencies come from
 * the wear levelled store through the same wl_read and vfo_freq_decode path
 * rung 4 verified against three frequencies set by hand, not from the untested
 * vfo.c state machine.
 */

#ifndef TESTS_RUNG7_H
#define TESTS_RUNG7_H

void rung7_init(void);
void rung7_display(void);

#endif /* TESTS_RUNG7_H */
