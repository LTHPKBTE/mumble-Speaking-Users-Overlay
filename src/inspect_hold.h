/*
 * inspect_hold.h — Keep the speaker order steady while the user inspects it
 *
 * A click or wheel scroll inside the clickable overlay starts a hold. The
 * hold lasts while the pointer is inside the window. After the pointer leaves,
 * it is confirmed only once INSPECT_HOLD_LEAVE_DEBOUNCE_MS has elapsed without
 * the pointer returning. Mouse passthrough always clears the hold and never
 * arms it.
 *
 * The state machine takes explicit timestamps and has no window dependency.
 */

#ifndef INSPECT_HOLD_H
#define INSPECT_HOLD_H

#include <stdbool.h>
#include <stdint.h>

#define INSPECT_HOLD_LEAVE_DEBOUNCE_MS 400ULL

typedef struct inspect_hold {
    bool     active;
    bool     leave_pending;
    uint64_t leave_since_ms;
} inspect_hold_t;

void inspect_hold_reset(inspect_hold_t *hold);

/*
 * Advance one frame.
 *   passthrough          true while mouse passthrough is enabled
 *   pointer_inside       pointer is over the clickable main window
 *   interaction_inside   a click or wheel scroll occurred in that window this frame
 *   now_ms               monotonic milliseconds
 */
void inspect_hold_update(inspect_hold_t *hold, bool passthrough,
                         bool pointer_inside, bool interaction_inside,
                         uint64_t now_ms);

bool inspect_hold_active(const inspect_hold_t *hold);

/*
 * While a pointer has left and confirmation is pending, return true and write
 * the absolute monotonic confirmation time. False otherwise.
 */
bool inspect_hold_next_deadline(const inspect_hold_t *hold, uint64_t *deadline_ms);

#endif /* INSPECT_HOLD_H */
