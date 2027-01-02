/*
 * display_order.c — Sticky visible-speaker roster with LRU replacement.
 */

#include "display_order.h"

#include <limits.h>

static void reset_runtime(display_order_t *order) {
    order->count = 0;
    order->visible_count = 0;
    order->initialized = false;
    order->fixed_mode = false;
    order->capacity = 0;
    order->visible_len = 0;
    order->pending_count = 0;
    order->blocked_count = 0;
}

void display_order_reset(display_order_t *order) {
    if (order == NULL) return;
    reset_runtime(order);
}

static int find_candidate(const display_candidate_t *candidates, int count, uint32_t id) {
    for (int i = 0; i < count; i++) {
        if (candidates[i].id == id) return i;
    }
    return -1;
}

static int find_slot(const display_order_t *order, uint32_t id) {
    for (int i = 0; i < order->visible_len; i++) {
        if (order->visible[i].id == id) return i;
    }
    return -1;
}

static int find_pending(const display_order_t *order, uint32_t id) {
    for (int i = 0; i < order->pending_count; i++) {
        if (order->pending[i].id == id) return i;
    }
    return -1;
}

static bool is_blocked(const display_order_t *order, uint32_t id, uint64_t activity_ms) {
    for (int i = 0; i < order->blocked_count; i++) {
        if (order->blocked[i].id == id && order->blocked[i].activity_ms == activity_ms) {
            return true;
        }
    }
    return false;
}

static void add_blocked(display_order_t *order, uint32_t id, uint64_t activity_ms) {
    if (is_blocked(order, id, activity_ms)) return;
    if (order->blocked_count >= DISPLAY_ORDER_CAPACITY) return;
    display_pending_t *entry = &order->blocked[order->blocked_count++];
    entry->id = id;
    entry->activity_ms = activity_ms;
    entry->since_ms = 0;
}

static bool debounce_elapsed(uint64_t now_ms, uint64_t since_ms) {
    return now_ms >= since_ms
        && (now_ms - since_ms) >= DISPLAY_ORDER_DEBOUNCE_MS;
}

/* True when `candidate` should replace `incumbent` as the eviction victim.
 * Passive rows are evicted before active ones. Within a group, the smallest
 * activity timestamp is the least recent; equal timestamps go to the lower
 * row because the caller walks top to bottom. */
static bool is_better_victim(const display_slot_t *candidate, const display_slot_t *incumbent) {
    if (candidate->active != incumbent->active) return !candidate->active;
    if (candidate->activity_ms != incumbent->activity_ms) {
        return candidate->activity_ms < incumbent->activity_ms;
    }
    return true;
}

static void append_id(display_order_t *order, uint32_t id) {
    if (order->count >= DISPLAY_ORDER_CAPACITY) return;
    order->ids[order->count++] = id;
}

int display_order_update(display_order_t *order,
                         const display_candidate_t *candidates, int candidate_count,
                         int visible_capacity, uint64_t now_ms,
                         bool fixed_order, bool frozen) {
    if (order == NULL) return 0;
    if (candidate_count > DISPLAY_ORDER_CAPACITY) candidate_count = DISPLAY_ORDER_CAPACITY;

    if (candidates == NULL || candidate_count <= 0) {
        if (order->fixed_mode != fixed_order) {
            reset_runtime(order);
        } else {
            order->count = 0;
            order->visible_count = 0;
            order->visible_len = 0;
            order->pending_count = 0;
            order->blocked_count = 0;
        }
        order->fixed_mode = fixed_order;
        if (fixed_order) order->initialized = false;
        return 0;
    }

    int capacity = visible_capacity;
    if (capacity < 1) capacity = 1;
    if (capacity > DISPLAY_ORDER_MAX_VISIBLE) capacity = DISPLAY_ORDER_MAX_VISIBLE;

    if (fixed_order) {
        if (!order->fixed_mode) reset_runtime(order);
        order->fixed_mode = true;
        order->capacity = capacity;
        order->initialized = true;
        order->count = 0;
        order->pending_count = 0;
        order->blocked_count = 0;
        for (int i = 0; i < candidate_count; i++) {
            append_id(order, candidates[i].id);
        }
        order->visible_count = order->count < capacity ? order->count : capacity;
        return order->count;
    }

    if (order->fixed_mode || !order->initialized || order->capacity != capacity) {
        reset_runtime(order);
    }
    order->fixed_mode = false;
    order->capacity = capacity;

    /* Surviving occupants keep their relative positions and rows. */
    int kept = 0;
    for (int i = 0; i < order->visible_len; i++) {
        int ci = find_candidate(candidates, candidate_count, order->visible[i].id);
        if (ci < 0) continue; /* left, filtered out, or expired from view */
        display_slot_t slot = order->visible[i];
        slot.active = candidates[ci].active;
        slot.activity_ms = candidates[ci].activity_ms;
        order->visible[kept++] = slot;
    }
    order->visible_len = kept;

    /* An evicted speaker stays ineligible until this speech episode ends. */
    int bw = 0;
    for (int i = 0; i < order->blocked_count; i++) {
        display_pending_t entry = order->blocked[i];
        int ci = find_candidate(candidates, candidate_count, entry.id);
        if (ci < 0) continue;
        if (!candidates[ci].active) continue;
        if (candidates[ci].activity_ms != entry.activity_ms) continue;
        order->blocked[bw++] = entry;
    }
    order->blocked_count = bw;

    /* Drop timers whose speaker stopped, vanished, became visible, or began a
     * new speech episode between polls. */
    int pw = 0;
    for (int i = 0; i < order->pending_count; i++) {
        display_pending_t entry = order->pending[i];
        int ci = find_candidate(candidates, candidate_count, entry.id);
        if (ci < 0 || !candidates[ci].active) continue;
        if (candidates[ci].activity_ms != entry.activity_ms) continue;
        if (find_slot(order, entry.id) >= 0) continue;
        if (is_blocked(order, entry.id, entry.activity_ms)) continue;
        order->pending[pw++] = entry;
    }
    order->pending_count = pw;

    if (!order->initialized) {
        /* First snapshot of a session fills the visible rows immediately. */
        for (int i = 0; i < candidate_count && order->visible_len < capacity; i++) {
            display_slot_t *slot = &order->visible[order->visible_len++];
            slot->id = candidates[i].id;
            slot->active = candidates[i].active;
            slot->activity_ms = candidates[i].activity_ms;
        }
        order->initialized = true;
    }

    /* Known non-speaking users may take an empty row without displacing
     * anyone. Active outsiders always pass through the debounce below. */
    if (!frozen && order->visible_len < capacity) {
        for (int i = 0; i < candidate_count && order->visible_len < capacity; i++) {
            if (candidates[i].active) continue;
            if (find_slot(order, candidates[i].id) >= 0) continue;
            display_slot_t *slot = &order->visible[order->visible_len++];
            slot->id = candidates[i].id;
            slot->active = false;
            slot->activity_ms = candidates[i].activity_ms;
        }
    }

    /* Start or continue timing each active outsider's current episode. */
    for (int i = 0; i < candidate_count; i++) {
        const display_candidate_t *candidate = &candidates[i];
        if (!candidate->active) continue;
        if (find_slot(order, candidate->id) >= 0) continue;
        if (is_blocked(order, candidate->id, candidate->activity_ms)) continue;
        int pi = find_pending(order, candidate->id);
        if (pi >= 0) {
            if (order->pending[pi].since_ms > now_ms) {
                order->pending[pi].since_ms = now_ms; /* clock moved backwards */
            }
            continue;
        }
        if (order->pending_count >= DISPLAY_ORDER_CAPACITY) continue;
        display_pending_t *entry = &order->pending[order->pending_count++];
        entry->id = candidate->id;
        entry->activity_ms = candidate->activity_ms;
        entry->since_ms = now_ms;
    }

    if (!frozen) {
        bool fresh[DISPLAY_ORDER_MAX_VISIBLE];
        for (int i = 0; i < DISPLAY_ORDER_MAX_VISIBLE; i++) fresh[i] = false;

        for (;;) {
            int chosen = -1;
            int chosen_candidate = -1;
            for (int pi = 0; pi < order->pending_count; pi++) {
                const display_pending_t *entry = &order->pending[pi];
                if (!debounce_elapsed(now_ms, entry->since_ms)) continue;
                int ci = find_candidate(candidates, candidate_count, entry->id);
                if (ci < 0 || !candidates[ci].active) continue;
                if (candidates[ci].activity_ms != entry->activity_ms) continue;
                if (chosen < 0
                    || entry->since_ms < order->pending[chosen].since_ms
                    || (entry->since_ms == order->pending[chosen].since_ms
                        && ci < chosen_candidate)) {
                    chosen = pi;
                    chosen_candidate = ci;
                }
            }
            if (chosen < 0) break;

            display_pending_t admitted = order->pending[chosen];
            order->pending[chosen] = order->pending[--order->pending_count];

            display_slot_t entrant;
            entrant.id = admitted.id;
            entrant.active = true;
            entrant.activity_ms = admitted.activity_ms;

            if (order->visible_len < capacity) {
                order->visible[order->visible_len] = entrant;
                fresh[order->visible_len] = true;
                order->visible_len++;
                continue;
            }

            /* Prefer victims that were already visible at the start of this
             * update, so a batch of newcomers cannot evict one another. */
            int victim = -1;
            for (int pass = 0; pass < 2 && victim < 0; pass++) {
                for (int i = 0; i < order->visible_len; i++) {
                    if ((fresh[i] ? 1 : 0) != pass) continue;
                    if (victim < 0 || is_better_victim(&order->visible[i], &order->visible[victim])) {
                        victim = i;
                    }
                }
            }
            if (victim < 0) continue;

            display_slot_t outgoing = order->visible[victim];
            if (outgoing.active) {
                add_blocked(order, outgoing.id, outgoing.activity_ms);
            }
            order->visible[victim] = entrant;
            fresh[victim] = true;
        }
    }

    order->count = 0;
    for (int i = 0; i < order->visible_len; i++) {
        append_id(order, order->visible[i].id);
    }
    order->visible_count = order->visible_len;
    for (int i = 0; i < candidate_count; i++) {
        if (find_slot(order, candidates[i].id) >= 0) continue;
        append_id(order, candidates[i].id);
    }
    return order->count;
}

bool display_order_next_deadline(const display_order_t *order, bool frozen,
                                 uint64_t *deadline_ms) {
    if (order == NULL || order->fixed_mode || frozen || order->pending_count <= 0) {
        return false;
    }
    bool found = false;
    uint64_t earliest = 0;
    for (int i = 0; i < order->pending_count; i++) {
        uint64_t since = order->pending[i].since_ms;
        if (since > UINT64_MAX - DISPLAY_ORDER_DEBOUNCE_MS) continue;
        uint64_t deadline = since + DISPLAY_ORDER_DEBOUNCE_MS;
        if (!found || deadline < earliest) {
            earliest = deadline;
            found = true;
        }
    }
    if (found && deadline_ms != NULL) *deadline_ms = earliest;
    return found;
}
