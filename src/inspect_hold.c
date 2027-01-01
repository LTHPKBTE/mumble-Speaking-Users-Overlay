/*
 * inspect_hold.c — Interaction hold with leave confirmation debounce.
 */

#include "inspect_hold.h"

void inspect_hold_reset(inspect_hold_t *hold) {
    if (hold == NULL) return;
    hold->active = false;
    hold->leave_pending = false;
    hold->leave_since_ms = 0;
}

void inspect_hold_update(inspect_hold_t *hold, bool passthrough,
                         bool pointer_inside, bool interaction_inside,
                         uint64_t now_ms) {
    if (hold == NULL) return;
    if (passthrough) {
        inspect_hold_reset(hold);
        return;
    }

    if (pointer_inside && interaction_inside) {
        hold->active = true;
        hold->leave_pending = false;
        hold->leave_since_ms = 0;
        return;
    }
    if (!hold->active) return;

    if (pointer_inside) {
        /* Returning during the leave debounce cancels the pending release. */
        hold->leave_pending = false;
        hold->leave_since_ms = 0;
        return;
    }

    if (!hold->leave_pending || now_ms < hold->leave_since_ms) {
        hold->leave_pending = true;
        hold->leave_since_ms = now_ms;
        return;
    }
    if (now_ms - hold->leave_since_ms >= INSPECT_HOLD_LEAVE_DEBOUNCE_MS) {
        inspect_hold_reset(hold);
    }
}

bool inspect_hold_active(const inspect_hold_t *hold) {
    return hold != NULL && hold->active;
}

bool inspect_hold_next_deadline(const inspect_hold_t *hold, uint64_t *deadline_ms) {
    if (hold == NULL || !hold->active || !hold->leave_pending) return false;
    if (hold->leave_since_ms > UINT64_MAX - INSPECT_HOLD_LEAVE_DEBOUNCE_MS) return false;
    if (deadline_ms != NULL) {
        *deadline_ms = hold->leave_since_ms + INSPECT_HOLD_LEAVE_DEBOUNCE_MS;
    }
    return true;
}
