/*
 * monotonic_clock.c — Shared millisecond clock for speech timestamps and timers.
 */

#include "monotonic_clock.h"

#include <windows.h>

uint64_t monotonic_now_ms(void) {
    LARGE_INTEGER frequency;
    LARGE_INTEGER counter;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    /* QPC counts from boot, so counter * 1000 fits comfortably in uint64_t. */
    return (uint64_t)((counter.QuadPart * 1000ULL) / (uint64_t)frequency.QuadPart);
}
