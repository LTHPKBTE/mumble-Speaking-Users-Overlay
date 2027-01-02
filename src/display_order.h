/*
 * display_order.h — Sticky visible-speaker roster
 *
 * The registry supplies every candidate in stable first-seen order on each
 * poll. This renderer-side state machine decides which candidates occupy the
 * fixed top rows ("Visible speakers") and which appear below "More".
 *
 * Default mode:
 *   - Visible occupants never change position while they remain candidates.
 *     Speech only updates their active flag and recency metadata.
 *   - An active outsider becomes eligible after DISPLAY_ORDER_DEBOUNCE_MS of
 *     continuous observation. Eligible outsiders take a free row, or replace
 *     the least-recently-spoken visible row in place.
 *   - An active occupant replaced while still talking is not eligible again
 *     until that speech episode ends. This prevents two active outsiders from
 *     evicting each other repeatedly.
 *   - Rows that disappear from the candidate list are removed immediately;
 *     passive overflow candidates fill vacancies in stable order.
 *   - While frozen, membership and order stay fixed (apart from removals);
 *     states and debounce timers keep updating.
 *
 * Fixed mode:
 *   - The complete candidate list is returned in stable order and pinned
 *     count is min(visible_capacity, candidate_count). No timers are used.
 *
 * The module has no clock of its own. Callers pass monotonic milliseconds, so
 * every rule is deterministic and testable without sleeping or opening a window.
 */

#ifndef DISPLAY_ORDER_H
#define DISPLAY_ORDER_H

#include <stdbool.h>
#include <stdint.h>

#define DISPLAY_ORDER_CAPACITY 1024
#define DISPLAY_ORDER_MAX_VISIBLE 64
#define DISPLAY_ORDER_DEBOUNCE_MS 200ULL

typedef struct display_candidate {
    uint32_t id;
    bool     active;       /* currently talking / whispering / shouting / muted talking */
    uint64_t activity_ms;  /* active: current speech start; passive: last stop; 0 = never spoke */
} display_candidate_t;

typedef struct display_slot {
    uint32_t id;
    bool     active;
    uint64_t activity_ms;
} display_slot_t;

typedef struct display_pending {
    uint32_t id;
    uint64_t activity_ms;  /* speech episode this observation belongs to */
    uint64_t since_ms;     /* first poll that saw this episode while outside */
} display_pending_t;

typedef struct display_order {
    /* Result of the latest update. Rows [0, visible_count) are pinned above
     * "More"; rows [visible_count, count) are overflow in candidate order. */
    uint32_t ids[DISPLAY_ORDER_CAPACITY];
    int      count;
    int      visible_count;

    bool     initialized;  /* initial roster has been seeded for this session */
    bool     fixed_mode;   /* previous update ran in fixed-order mode */
    int      capacity;     /* visible capacity used for the seeded roster */

    display_slot_t    visible[DISPLAY_ORDER_MAX_VISIBLE];
    int               visible_len;
    display_pending_t pending[DISPLAY_ORDER_CAPACITY];
    int               pending_count;
    display_pending_t blocked[DISPLAY_ORDER_CAPACITY]; /* active evictees, per episode */
    int               blocked_count;
} display_order_t;

/* Forget all rows, timers, blocked episodes and mode history. */
void display_order_reset(display_order_t *order);

/*
 * Feed the candidate snapshot and return the number of rows written to
 * order->ids[0..count). Candidates must be unique and in stable first-seen
 * order. visible_capacity is clamped to 1..DISPLAY_ORDER_MAX_VISIBLE.
 *
 * A capacity change, or returning from fixed mode, starts a fresh roster.
 */
int display_order_update(display_order_t *order,
                         const display_candidate_t *candidates, int candidate_count,
                         int visible_capacity, uint64_t now_ms,
                         bool fixed_order, bool frozen);

/*
 * Report the earliest monotonic time at which a pending outside speaker can
 * become eligible. Returns false in fixed mode, while frozen, or when no
 * outsider is being timed.
 */
bool display_order_next_deadline(const display_order_t *order, bool frozen,
                                 uint64_t *deadline_ms);

#endif /* DISPLAY_ORDER_H */
