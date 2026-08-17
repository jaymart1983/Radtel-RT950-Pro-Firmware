/*
 * scheduler.h - Cooperative task scheduler for the RT-950 Pro
 *
 * Table-driven cooperative multitasking. Each module registers a poll
 * function with an interval. The scheduler dispatches tasks in
 * registration order when their interval elapses.
 *
 * No preemption, no per-task stacks, no RTOS overhead.
 * IWDG is fed automatically every iteration.
 *
 * Usage:
 *   sched_register("keypad", keypad_poll, 20);   // 50 Hz
 *   sched_register("encoder", encoder_poll, 5);   // 200 Hz
 *   sched_register("display", display_update, 33); // ~30 fps
 *   sched_run();  // never returns
 */

#ifndef KERNEL_SCHEDULER_H
#define KERNEL_SCHEDULER_H

#include <stdint.h>

#define SCHED_MAX_TASKS  24

/* Periodic task intervals (ms) - used by sched_register in app_init */
#define TICK_KEYPAD_MS      20      /* 50 Hz keypad scan */
/* Encoder poll interval.
 *
 * Was 5 ms. A quadrature step has to be SAMPLED while its intermediate state
 * is present, and on this knob that window is short: at 5 ms the decoder kept
 * seeing two-bit jumps like 00 -> 11, which the Gray table rejects as
 * impossible, so motion was lost. The rejected-transition counter made that
 * visible rather than leaving it as "the knob feels sluggish".
 *
 * 1 ms costs almost nothing -- the task is two GPIO reads and a table lookup --
 * and gives five times the chance of catching each state. Nyquist is the
 * argument here: sampling has to be faster than the thing being observed, and
 * a fast flick of a detented knob is quicker than 5 ms per state. */
#define TICK_ENCODER_MS     1       /* 1 kHz encoder poll */
#define TICK_BATTERY_MS     1000    /* 1 Hz battery check */
#define TICK_GPS_MS         100     /* 10 Hz GPS parse */
#define TICK_DISPLAY_MS     33      /* ~30 fps display refresh */
#define TICK_DUALWATCH_MS   200     /* 5 Hz dual-watch RSSI check */
#define TICK_POWER_BTN_MS   20      /* 50 Hz power button monitor */
#define TICK_BUTTONS_MS     20      /* 50 Hz PTT + side button monitor */
#define TICK_AUDIO_MS       5       /* 200 Hz audio tone management */
#define TICK_CPS_MS         50      /* 20 Hz CPS programming poll */
#define TICK_UI_MS          10      /* 100 Hz UI event dispatch */


/* Register a periodic task. Returns 0 on success, -1 if table full.
 * name: human-readable label (for debug output, not copied - must be static)
 * poll_fn: function called when interval elapses (must not block)
 * interval_ms: minimum period between calls (0 = every iteration) */
int sched_register(const char *name, void (*poll_fn)(void),
                   uint16_t interval_ms);

/* Enable or disable a task by name. Disabled tasks are skipped.
 * Returns 0 on success, -1 if not found. */
int sched_enable(const char *name, uint8_t enabled);

/* Main scheduler loop. Feeds IWDG, asserts power latch, dispatches
 * tasks, prints heartbeat. Never returns. */
void sched_run(void);

#endif /* KERNEL_SCHEDULER_H */
