/*
 * monotonic_clock.h — Shared millisecond clock for speech timestamps and timers
 */

#ifndef MONOTONIC_CLOCK_H
#define MONOTONIC_CLOCK_H

#include <stdint.h>

/*
 * Milliseconds from QueryPerformanceCounter. Unlike GetTickCount64 this is not
 * limited to the ~15.6 ms scheduler tick, so callback timestamps and the
 * renderer's wait deadlines share a fine-grained monotonic time base.
 * Thread-safe.
 */
uint64_t monotonic_now_ms(void);

#endif /* MONOTONIC_CLOCK_H */
