/*
 * rung6.h - Operating screen and settings menu, the sixth rung.
 *
 * The first rung that is a radio rather than a test: a status screen you can
 * read at a glance and a menu that changes settings which take effect
 * immediately.
 *
 * Deliberately does NOT pull in the legacy application layer. display.c,
 * menu.c and their dependencies have never executed on hardware, and switching
 * them on produced a garbled, flickering screen twice. Everything here is built
 * on what the ladder has actually proven: font.c, the channel store, the
 * BK4829 receive path, rxgate, backlight and the battery ADC.
 */

#ifndef TESTS_RUNG6_H
#define TESTS_RUNG6_H

void rung6_init(void);
void rung6_display(void);

#endif /* TESTS_RUNG6_H */
