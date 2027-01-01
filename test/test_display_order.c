/*
 * Deterministic tests for the sticky visible-speaker roster.
 * Time is supplied explicitly; no window, Mumble instance or sleeping is needed.
 */

#include "display_order.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void format_ids(const uint32_t *ids, int count, char *buf, size_t size) {
    buf[0] = '\0';
    for (int i = 0; i < count; i++) {
        char item[24];
        snprintf(item, sizeof(item), "%s%u", i == 0 ? "" : ",", (unsigned)ids[i]);
        strncat(buf, item, size - strlen(buf) - 1);
    }
}

#define CHECK_IDS(order, expected_literal) do { \
    char _buf[512]; \
    format_ids((order).ids, (order).count, _buf, sizeof(_buf)); \
    if (strcmp(_buf, (expected_literal)) != 0) { \
        fprintf(stderr, "FAIL %s:%d: order was [%s], expected [%s]\n", \
                __FILE__, __LINE__, _buf, (expected_literal)); \
        g_failures++; \
    } \
} while (0)

static display_order_t g_order;

static display_candidate_t passive(uint32_t id, uint64_t last_spoke_ms) {
    display_candidate_t c;
    c.id = id;
    c.active = false;
    c.activity_ms = last_spoke_ms;
    return c;
}

static display_candidate_t active(uint32_t id, uint64_t speech_started_ms) {
    display_candidate_t c;
    c.id = id;
    c.active = true;
    c.activity_ms = speech_started_ms;
    return c;
}

static int feed(const display_candidate_t *candidates, int count, int capacity,
                uint64_t now_ms, bool fixed = false, bool frozen = false) {
    int n = display_order_update(&g_order, candidates, count, capacity, now_ms, fixed, frozen);
    CHECK(n == g_order.count);
    CHECK(g_order.count <= DISPLAY_ORDER_CAPACITY);
    CHECK(g_order.visible_count >= 0);
    CHECK(g_order.visible_count <= DISPLAY_ORDER_MAX_VISIBLE);
    CHECK(g_order.visible_count <= g_order.count);
    return n;
}

static void check_slot(int index, uint32_t id, bool is_active, uint64_t activity_ms) {
    CHECK(index >= 0 && index < g_order.visible_len);
    if (index < 0 || index >= g_order.visible_len) return;
    CHECK(g_order.visible[index].id == id);
    CHECK(g_order.visible[index].active == is_active);
    CHECK(g_order.visible[index].activity_ms == activity_ms);
}

static void test_initial_roster_keeps_positions_and_updates_states(void) {
    display_order_reset(&g_order);
    display_candidate_t rows[] = {
        passive(1, 0), passive(2, 150), passive(3, 250), passive(4, 350)
    };
    feed(rows, 4, 3, 1000);
    CHECK_IDS(g_order, "1,2,3,4");
    CHECK(g_order.visible_count == 3);
    check_slot(0, 1, false, 0);
    check_slot(1, 2, false, 150);
    check_slot(2, 3, false, 250);

    /* A visible row lighting up never moves it or changes anyone else's row. */
    rows[0] = active(1, 1900);
    rows[2] = active(3, 1950);
    feed(rows, 4, 3, 2000);
    CHECK_IDS(g_order, "1,2,3,4");
    CHECK(g_order.visible_count == 3);
    check_slot(0, 1, true, 1900);
    check_slot(1, 2, false, 150);
    check_slot(2, 3, true, 1950);

    /* Stopping again still keeps the row and records when the episode ended. */
    rows[0] = passive(1, 2500);
    rows[2] = passive(3, 2600);
    feed(rows, 4, 3, 2700);
    CHECK_IDS(g_order, "1,2,3,4");
    check_slot(0, 1, false, 2500);
    check_slot(2, 3, false, 2600);
    uint64_t deadline = 42;
    CHECK(!display_order_next_deadline(&g_order, false, &deadline));
}

static void test_outside_speaker_debounces_then_evicts_least_recent_passive(void) {
    display_order_reset(&g_order);
    display_candidate_t rows[] = {
        passive(1, 500), passive(2, 1000), passive(3, 1500), active(4, 9000)
    };
    feed(rows, 4, 3, 5000);
    CHECK_IDS(g_order, "1,2,3,4");
    CHECK(g_order.visible_count == 3);
    uint64_t deadline = 0;
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 5200);

    feed(rows, 4, 3, 5199);
    CHECK_IDS(g_order, "1,2,3,4");
    CHECK(g_order.visible_count == 3);
    CHECK(g_order.pending_count == 1);

    /* Threshold reached: row 1 has gone longest without speaking. */
    feed(rows, 4, 3, 5200);
    CHECK_IDS(g_order, "4,2,3,1");
    CHECK(g_order.visible_count == 3);
    CHECK(g_order.pending_count == 0);
    CHECK(!display_order_next_deadline(&g_order, false, &deadline));
    check_slot(0, 4, true, 9000);
    check_slot(1, 2, false, 1000);
    check_slot(2, 3, false, 1500);
}

static void test_brief_or_restarted_speech_needs_fresh_debounce(void) {
    display_order_reset(&g_order);
    display_candidate_t rows[] = {
        passive(1, 100), passive(2, 200), active(3, 5000)
    };
    uint64_t deadline = 0;
    feed(rows, 3, 2, 1000);
    CHECK_IDS(g_order, "1,2,3");
    CHECK(g_order.visible_count == 2);
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 1200);

    /* Stopping before the threshold cancels the pending entry. */
    rows[2] = passive(3, 1100);
    feed(rows, 3, 2, 1100);
    CHECK_IDS(g_order, "1,2,3");
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.pending_count == 0);
    CHECK(!display_order_next_deadline(&g_order, false, &deadline));

    rows[2] = active(3, 1150);
    feed(rows, 3, 2, 1200);
    CHECK(g_order.pending_count == 1);
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 1400);

    /* Stopping and restarting gets a new episode token and starts over. */
    rows[2] = passive(3, 1290);
    feed(rows, 3, 2, 1300);
    rows[2] = active(3, 1340);
    feed(rows, 3, 2, 1350);
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 1550);
    feed(rows, 3, 2, 1549);
    CHECK_IDS(g_order, "1,2,3");
    CHECK(g_order.visible_count == 2);

    feed(rows, 3, 2, 1550);
    CHECK_IDS(g_order, "3,2,1");
    CHECK(g_order.visible_count == 2);
    check_slot(0, 3, true, 1340);
    check_slot(1, 2, false, 200);
}

static void test_new_episode_token_detected_without_polling_passive(void) {
    display_order_reset(&g_order);
    display_candidate_t rows[] = { passive(1, 100), passive(2, 200), active(3, 5000) };
    uint64_t deadline = 0;
    feed(rows, 3, 2, 1000);
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 1200);

    /* The registry saw a stop and restart between polls: new start time. */
    rows[2] = active(3, 5100);
    feed(rows, 3, 2, 1100);
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 1300);
    feed(rows, 3, 2, 1299);
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.pending_count == 1);
    feed(rows, 3, 2, 1300);
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.pending_count == 0);
    CHECK_IDS(g_order, "3,2,1");
}

static void test_victim_prefers_idle_and_breaks_ties_at_bottom(void) {
    display_order_reset(&g_order);
    /* Active row 1 is protected even though it started long before row 2/3
     * last stopped. Rows 2 and 3 tie: the lower one makes room. */
    display_candidate_t rows[] = {
        active(1, 100), passive(2, 900), passive(3, 900), active(4, 8000)
    };
    feed(rows, 4, 3, 1000);
    CHECK(g_order.pending_count == 1);
    feed(rows, 4, 3, 1200);
    CHECK_IDS(g_order, "1,2,4,3");
    CHECK(g_order.visible_count == 3);
    check_slot(0, 1, true, 100);
    check_slot(1, 2, false, 900);
    check_slot(2, 4, true, 8000);

    /* A user who never spoke is older than any past speaker. */
    display_order_reset(&g_order);
    display_candidate_t second[] = {
        passive(1, 500), passive(2, 0), passive(3, 800), active(4, 9000)
    };
    feed(second, 4, 3, 1000);
    feed(second, 4, 3, 1200);
    CHECK_IDS(g_order, "1,4,3,2");
    CHECK(g_order.visible_count == 3);
    check_slot(0, 1, false, 500);
    check_slot(1, 4, true, 9000);
    check_slot(2, 3, false, 800);
}

static void test_all_active_evicts_longest_talking_and_blocks_immediate_reentry(void) {
    display_order_reset(&g_order);
    display_candidate_t rows[] = {
        active(1, 1000), active(2, 2000), active(3, 3000)
    };
    feed(rows, 3, 2, 1000);
    CHECK_IDS(g_order, "1,2,3");
    CHECK(g_order.visible_count == 2);
    feed(rows, 3, 2, 1200);
    CHECK_IDS(g_order, "3,2,1");
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.blocked_count == 1);
    CHECK(g_order.blocked[0].id == 1);
    CHECK(g_order.blocked[0].activity_ms == 1000);

    /* Row 1 keeps talking outside: no new timer and no oscillation. */
    uint64_t deadline = 99;
    feed(rows, 3, 2, 5000);
    CHECK_IDS(g_order, "3,2,1");
    CHECK(g_order.pending_count == 0);
    CHECK(!display_order_next_deadline(&g_order, false, &deadline));

    /* A new outsider still enters and evicts the next longest speaker. */
    display_candidate_t four[] = {
        active(1, 1000), active(2, 2000), active(3, 3000), active(4, 6000)
    };
    feed(four, 4, 2, 5000);
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 5200);
    feed(four, 4, 2, 5200);
    CHECK_IDS(g_order, "3,4,1,2");
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.blocked_count == 2);

    /* Once row 1's episode ends it is no longer blocked. A later episode
     * must again be sustained for 200 ms before it can replace anyone. */
    four[0] = passive(1, 6000);
    feed(four, 4, 2, 6000);
    CHECK_IDS(g_order, "3,4,1,2");
    CHECK(g_order.blocked_count == 1);
    CHECK(g_order.blocked[0].id == 2);
    CHECK(g_order.pending_count == 0);

    four[0] = active(1, 6900);
    feed(four, 4, 2, 7000);
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 7200);
    CHECK_IDS(g_order, "3,4,1,2");
    feed(four, 4, 2, 7199);
    CHECK_IDS(g_order, "3,4,1,2");
    feed(four, 4, 2, 7200);
    CHECK_IDS(g_order, "1,4,2,3");
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.blocked_count == 2);
    check_slot(0, 1, true, 6900);
    check_slot(1, 4, true, 6000);
}

static void test_batch_of_outsiders_does_not_evict_its_own_newcomers(void) {
    display_order_reset(&g_order);
    display_candidate_t rows[] = {
        active(1, 100), active(2, 5000), active(3, 100), active(4, 200)
    };
    uint64_t deadline = 0;
    feed(rows, 4, 2, 1000);
    CHECK_IDS(g_order, "1,2,3,4");
    CHECK(g_order.visible_count == 2);
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 1200);

    /* Both outsiders mature together. Row 3 has an old speech start time,
     * but as a newcomer it must not be picked ahead of the original row 2. */
    feed(rows, 4, 2, 1200);
    CHECK_IDS(g_order, "3,4,1,2");
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.pending_count == 0);
    CHECK(!display_order_next_deadline(&g_order, false, &deadline));
    check_slot(0, 3, true, 100);
    check_slot(1, 4, true, 200);
    CHECK(g_order.blocked_count == 2);
}

static void test_active_outsider_waits_for_debounce_even_with_empty_row(void) {
    display_order_reset(&g_order);
    display_candidate_t rows[] = {
        passive(1, 100), passive(2, 200), active(3, 300), active(4, 400)
    };
    feed(rows, 4, 3, 0);
    CHECK_IDS(g_order, "1,2,3,4");
    CHECK(g_order.visible_count == 3);

    /* Row 3 disappeared. Active row 4 keeps the vacancy until its debounce. */
    display_candidate_t without3[] = {
        passive(1, 100), passive(2, 200), active(4, 400)
    };
    feed(without3, 3, 3, 100);
    CHECK_IDS(g_order, "1,2,4");
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.pending_count == 1);
    uint64_t deadline = 0;
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 200);
    feed(without3, 3, 3, 199);
    CHECK(g_order.visible_count == 2);
    feed(without3, 3, 3, 200);
    CHECK_IDS(g_order, "1,2,4");
    CHECK(g_order.visible_count == 3);
    CHECK(g_order.pending_count == 0);

    /* A passive overflow user fills a vacancy immediately, at the bottom. */
    display_order_reset(&g_order);
    display_candidate_t idle_rows[] = {
        passive(1, 100), passive(2, 200), passive(3, 300), passive(4, 400)
    };
    feed(idle_rows, 4, 3, 1000);
    CHECK_IDS(g_order, "1,2,3,4");
    display_candidate_t idle_without3[] = {
        passive(1, 100), passive(2, 200), passive(4, 400)
    };
    feed(idle_without3, 3, 3, 1100);
    CHECK_IDS(g_order, "1,2,4");
    CHECK(g_order.visible_count == 3);
    check_slot(0, 1, false, 100);
    check_slot(1, 2, false, 200);
    check_slot(2, 4, false, 400);
}

static void test_frozen_keeps_membership_while_states_and_timers_advance(void) {
    display_order_reset(&g_order);
    display_candidate_t rows[] = { passive(1, 100), passive(2, 200), active(3, 300) };
    uint64_t deadline = 0;
    feed(rows, 3, 2, 1000);
    CHECK_IDS(g_order, "1,2,3");
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 1200);

    /* Pointer inspected the window: row 1 lights up in place, no admission. */
    rows[0] = active(1, 1050);
    feed(rows, 3, 2, 1100, false, true);
    CHECK_IDS(g_order, "1,2,3");
    CHECK(g_order.visible_count == 2);
    check_slot(0, 1, true, 1050);
    check_slot(1, 2, false, 200);
    CHECK(g_order.pending_count == 1);
    CHECK(!display_order_next_deadline(&g_order, true, &deadline));

    /* Debounce elapsed while frozen: still no replacement and no deadline. */
    feed(rows, 3, 2, 1500, false, true);
    CHECK_IDS(g_order, "1,2,3");
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.pending_count == 1);
    CHECK(!display_order_next_deadline(&g_order, true, &deadline));

    /* Unfreezing admits the continuously speaking outsider; idle row 2 goes. */
    feed(rows, 3, 2, 1600);
    CHECK_IDS(g_order, "1,3,2");
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.pending_count == 0);
    check_slot(0, 1, true, 1050);
    check_slot(1, 3, true, 300);
}

static void test_frozen_removes_departed_rows_but_defers_passive_fill(void) {
    display_order_reset(&g_order);
    display_candidate_t rows[] = {
        passive(1, 100), passive(2, 200), passive(3, 300), passive(4, 400)
    };
    feed(rows, 4, 3, 1000);
    CHECK_IDS(g_order, "1,2,3,4");
    display_candidate_t without2[] = {
        passive(1, 100), passive(3, 300), passive(4, 400)
    };
    feed(without2, 3, 3, 1100, false, true);
    CHECK_IDS(g_order, "1,3,4");
    CHECK(g_order.visible_count == 2);
    check_slot(0, 1, false, 100);
    check_slot(1, 3, false, 300);

    feed(without2, 3, 3, 1200);
    CHECK_IDS(g_order, "1,3,4");
    CHECK(g_order.visible_count == 3);
    check_slot(2, 4, false, 400);
}

static void test_fixed_mode_keeps_stable_order_and_uses_no_timers(void) {
    display_order_reset(&g_order);
    display_candidate_t rows[] = { passive(1, 100), active(2, 200), passive(3, 300) };
    feed(rows, 3, 2, 1000, true);
    CHECK_IDS(g_order, "1,2,3");
    CHECK(g_order.visible_count == 2);
    uint64_t deadline = 0;
    CHECK(g_order.pending_count == 0);
    CHECK(!display_order_next_deadline(&g_order, false, &deadline));

    rows[0] = active(1, 4000);
    rows[1] = passive(2, 4100);
    rows[2] = active(3, 4200);
    feed(rows, 3, 2, 5000, true);
    CHECK_IDS(g_order, "1,2,3");
    CHECK(g_order.visible_count == 2);

    /* New users are appended to the stable order; nobody is replaced. */
    display_candidate_t four[] = {
        active(1, 4000), passive(2, 4100), active(3, 4200), active(4, 5000)
    };
    feed(four, 4, 2, 5100, true);
    CHECK_IDS(g_order, "1,2,3,4");
    CHECK(g_order.visible_count == 2);
    CHECK(!display_order_next_deadline(&g_order, false, &deadline));
    feed(four, 4, 2, 6000, true);
    CHECK_IDS(g_order, "1,2,3,4");
    CHECK(g_order.visible_count == 2);

    /* Switching back to default starts a fresh roster and fresh debounce. */
    feed(four, 4, 2, 6100);
    CHECK_IDS(g_order, "1,2,3,4");
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.pending_count == 2); /* rows 3 and 4 are active outsiders */
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 6300);
    check_slot(0, 1, true, 4000);
    check_slot(1, 2, false, 4100);

    /* Fewer candidates than seats: all are pinned, nothing pending. */
    display_order_reset(&g_order);
    display_candidate_t one[] = { active(9, 100) };
    feed(one, 1, 5, 100, true);
    CHECK_IDS(g_order, "9");
    CHECK(g_order.visible_count == 1);
    CHECK(!display_order_next_deadline(&g_order, false, &deadline));
}

static void test_capacity_change_reseeds_and_empty_session_keeps_debounce(void) {
    display_order_reset(&g_order);
    display_candidate_t rows[] = {
        passive(1, 100), passive(2, 200), passive(3, 300), passive(4, 400)
    };
    feed(rows, 4, 3, 0);
    CHECK_IDS(g_order, "1,2,3,4");
    CHECK(g_order.visible_count == 3);

    /* Shrinking keeps the earliest first-seen rows. */
    feed(rows, 4, 2, 100);
    CHECK_IDS(g_order, "1,2,3,4");
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.visible_len == 2);
    CHECK(g_order.capacity == 2);

    /* Growing starts a fresh roster and fills the extra rows immediately. */
    feed(rows, 4, 4, 200);
    CHECK_IDS(g_order, "1,2,3,4");
    CHECK(g_order.visible_count == 4);
    CHECK(g_order.visible_len == 4);
    CHECK(g_order.capacity == 4);

    /* An empty poll clears rows but does not count as a fresh session. */
    feed(NULL, 0, 4, 300);
    CHECK(g_order.count == 0);
    CHECK(g_order.visible_count == 0);
    CHECK(g_order.initialized);

    display_candidate_t late[] = { active(9, 900) };
    uint64_t deadline = 0;
    feed(late, 1, 4, 400);
    CHECK_IDS(g_order, "9");
    CHECK(g_order.visible_count == 0); /* pending below the admission gate */
    CHECK(g_order.pending_count == 1);
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 600);
    feed(late, 1, 4, 599);
    CHECK(g_order.visible_count == 0);
    feed(late, 1, 4, 600);
    CHECK_IDS(g_order, "9");
    CHECK(g_order.visible_count == 1);
    CHECK(g_order.pending_count == 0);

    /* An explicit reset (disconnect, mode change) seeds immediately. */
    display_order_reset(&g_order);
    display_candidate_t fresh[] = { active(10, 700) };
    feed(fresh, 1, 4, 700);
    CHECK_IDS(g_order, "10");
    CHECK(g_order.visible_count == 1);
    CHECK(g_order.pending_count == 0);
    CHECK(!display_order_next_deadline(&g_order, false, &deadline));
}

static void test_capacity_bounds_and_backward_clock(void) {
    display_order_reset(&g_order);
    display_candidate_t rows[] = { passive(1, 100), active(2, 200) };
    feed(rows, 2, 0, 1000); /* clamped to one visible row */
    CHECK_IDS(g_order, "1,2");
    CHECK(g_order.visible_count == 1);
    CHECK(g_order.capacity == 1);

    display_order_reset(&g_order);
    feed(rows, 2, 999, 1000); /* clamped to the maximum roster size */
    CHECK_IDS(g_order, "1,2");
    CHECK(g_order.visible_count == 2);
    CHECK(g_order.capacity == DISPLAY_ORDER_MAX_VISIBLE);

    /* If the monotonic timestamp regresses, timing restarts at the new value. */
    display_order_reset(&g_order);
    display_candidate_t three[] = { passive(1, 100), active(2, 5000) };
    uint64_t deadline = 0;
    feed(three, 2, 1, 1000);
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 1200);
    feed(three, 2, 1, 900);
    CHECK(display_order_next_deadline(&g_order, false, &deadline));
    CHECK(deadline == 1100);
    feed(three, 2, 1, 1100);
    CHECK_IDS(g_order, "2,1");
    CHECK(g_order.visible_count == 1);

    CHECK(display_order_update(NULL, rows, 2, 1, 0, false, false) == 0);
    CHECK(!display_order_next_deadline(NULL, false, &deadline));
}

int main(void) {
    test_initial_roster_keeps_positions_and_updates_states();
    test_outside_speaker_debounces_then_evicts_least_recent_passive();
    test_brief_or_restarted_speech_needs_fresh_debounce();
    test_new_episode_token_detected_without_polling_passive();
    test_victim_prefers_idle_and_breaks_ties_at_bottom();
    test_all_active_evicts_longest_talking_and_blocks_immediate_reentry();
    test_batch_of_outsiders_does_not_evict_its_own_newcomers();
    test_active_outsider_waits_for_debounce_even_with_empty_row();
    test_frozen_keeps_membership_while_states_and_timers_advance();
    test_frozen_removes_departed_rows_but_defers_passive_fill();
    test_fixed_mode_keeps_stable_order_and_uses_no_timers();
    test_capacity_change_reseeds_and_empty_session_keeps_debounce();
    test_capacity_bounds_and_backward_clock();

    if (g_failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("display_order_test: all checks passed\n");
    return 0;
}
