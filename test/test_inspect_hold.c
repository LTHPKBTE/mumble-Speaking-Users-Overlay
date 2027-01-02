/*
 * Deterministic tests for the click/scroll inspection hold.
 * No window, pointer or real-time sleep is involved.
 */

#include "inspect_hold.h"

#include <stdio.h>

static int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static inspect_hold_t g_hold;

static void test_hover_alone_does_not_arm_hold(void) {
    inspect_hold_reset(&g_hold);
    uint64_t deadline = 7;
    CHECK(!inspect_hold_active(&g_hold));
    CHECK(!inspect_hold_next_deadline(&g_hold, &deadline));

    inspect_hold_update(&g_hold, false, true, false, 100);
    CHECK(!inspect_hold_active(&g_hold));
    inspect_hold_update(&g_hold, false, true, false, 200);
    CHECK(!inspect_hold_active(&g_hold));
    CHECK(!inspect_hold_next_deadline(&g_hold, &deadline));
}

static void test_click_or_scroll_inside_arms_until_leaving_is_confirmed(void) {
    inspect_hold_reset(&g_hold);
    uint64_t deadline = 0;
    inspect_hold_update(&g_hold, false, true, true, 100); /* click or wheel */
    CHECK(inspect_hold_active(&g_hold));
    CHECK(!inspect_hold_next_deadline(&g_hold, &deadline));

    /* Pointer stays inside: hold continues even without further input. */
    inspect_hold_update(&g_hold, false, true, false, 500);
    CHECK(inspect_hold_active(&g_hold));
    inspect_hold_update(&g_hold, false, true, true, 900); /* another scroll */
    CHECK(inspect_hold_active(&g_hold));

    /* Pointer leaves: release is pending, not yet confirmed. */
    inspect_hold_update(&g_hold, false, false, false, 1000);
    CHECK(inspect_hold_active(&g_hold));
    CHECK(g_hold.leave_pending);
    CHECK(inspect_hold_next_deadline(&g_hold, &deadline));
    CHECK(deadline == 1000 + INSPECT_HOLD_LEAVE_DEBOUNCE_MS);

    /* Still outside before the debounce boundary. */
    inspect_hold_update(&g_hold, false, false, false, 1399);
    CHECK(inspect_hold_active(&g_hold));
    CHECK(inspect_hold_next_deadline(&g_hold, &deadline));
    CHECK(deadline == 1000 + INSPECT_HOLD_LEAVE_DEBOUNCE_MS);

    /* Confirmed leave at the boundary releases the hold. */
    inspect_hold_update(&g_hold, false, false, false, 1400);
    CHECK(!inspect_hold_active(&g_hold));
    CHECK(!inspect_hold_next_deadline(&g_hold, &deadline));

    /* Returning later without clicking does not re-arm. */
    inspect_hold_update(&g_hold, false, true, false, 1500);
    CHECK(!inspect_hold_active(&g_hold));
}

static void test_returning_during_debounce_keeps_hold(void) {
    inspect_hold_reset(&g_hold);
    inspect_hold_update(&g_hold, false, true, true, 100);
    uint64_t deadline = 0;

    inspect_hold_update(&g_hold, false, false, false, 1000);
    CHECK(inspect_hold_active(&g_hold));
    CHECK(inspect_hold_next_deadline(&g_hold, &deadline));
    CHECK(deadline == 1400);

    /* Brief overshoot then back inside: still inspecting. */
    inspect_hold_update(&g_hold, false, false, false, 1250);
    inspect_hold_update(&g_hold, false, true, false, 1300);
    CHECK(inspect_hold_active(&g_hold));
    CHECK(!g_hold.leave_pending);
    CHECK(!inspect_hold_next_deadline(&g_hold, &deadline));

    /* Past the old deadline the hold is still active because pointer is in. */
    inspect_hold_update(&g_hold, false, true, false, 2000);
    CHECK(inspect_hold_active(&g_hold));

    /* A later leave starts a new full debounce interval. */
    inspect_hold_update(&g_hold, false, false, false, 2500);
    CHECK(inspect_hold_active(&g_hold));
    CHECK(inspect_hold_next_deadline(&g_hold, &deadline));
    CHECK(deadline == 2900);
    inspect_hold_update(&g_hold, false, false, false, 2899);
    CHECK(inspect_hold_active(&g_hold));
    inspect_hold_update(&g_hold, false, false, false, 2900);
    CHECK(!inspect_hold_active(&g_hold));
    CHECK(!inspect_hold_next_deadline(&g_hold, &deadline));
}

static void test_interaction_outside_or_while_leaving_never_arms(void) {
    inspect_hold_reset(&g_hold);
    inspect_hold_update(&g_hold, false, false, true, 100);
    CHECK(!inspect_hold_active(&g_hold));

    /* Outside input is ignored; only an interaction inside the window arms. */
    inspect_hold_update(&g_hold, false, true, false, 200);
    CHECK(!inspect_hold_active(&g_hold));
    inspect_hold_update(&g_hold, false, true, true, 300);
    CHECK(inspect_hold_active(&g_hold));
    inspect_hold_update(&g_hold, false, false, true, 400);
    CHECK(inspect_hold_active(&g_hold));
    CHECK(g_hold.leave_pending);
}

static void test_passthrough_never_checks_or_keeps_hold(void) {
    inspect_hold_reset(&g_hold);
    uint64_t deadline = 0;

    /* Any pointer/input flags are ignored while passthrough is enabled. */
    inspect_hold_update(&g_hold, true, true, true, 100);
    CHECK(!inspect_hold_active(&g_hold));
    inspect_hold_update(&g_hold, true, true, true, 200);
    CHECK(!inspect_hold_active(&g_hold));
    CHECK(!inspect_hold_next_deadline(&g_hold, &deadline));

    /* Switching to passthrough immediately drops an active hold and timer. */
    inspect_hold_reset(&g_hold);
    inspect_hold_update(&g_hold, false, true, true, 300);
    inspect_hold_update(&g_hold, false, false, false, 400);
    CHECK(inspect_hold_active(&g_hold));
    CHECK(inspect_hold_next_deadline(&g_hold, &deadline));
    inspect_hold_update(&g_hold, true, false, false, 500);
    CHECK(!inspect_hold_active(&g_hold));
    CHECK(!g_hold.leave_pending);
    CHECK(!inspect_hold_next_deadline(&g_hold, &deadline));

    /* After returning to clickable mode only a new inside interaction arms. */
    inspect_hold_update(&g_hold, false, true, false, 600);
    CHECK(!inspect_hold_active(&g_hold));
    inspect_hold_update(&g_hold, false, true, true, 700);
    CHECK(inspect_hold_active(&g_hold));
}

static void test_clock_regression_restarts_leave_confirmation(void) {
    inspect_hold_reset(&g_hold);
    inspect_hold_update(&g_hold, false, true, true, 100);
    inspect_hold_update(&g_hold, false, false, false, 1000);
    inspect_hold_update(&g_hold, false, false, false, 900);
    uint64_t deadline = 0;
    CHECK(inspect_hold_active(&g_hold));
    CHECK(inspect_hold_next_deadline(&g_hold, &deadline));
    CHECK(deadline == 900 + INSPECT_HOLD_LEAVE_DEBOUNCE_MS);
}

int main(void) {
    test_hover_alone_does_not_arm_hold();
    test_click_or_scroll_inside_arms_until_leaving_is_confirmed();
    test_returning_during_debounce_keeps_hold();
    test_interaction_outside_or_while_leaving_never_arms();
    test_passthrough_never_checks_or_keeps_hold();
    test_clock_regression_restarts_leave_confirmation();

    /* Null-safety for exported helpers. */
    inspect_hold_reset(NULL);
    inspect_hold_update(NULL, false, true, true, 1);
    CHECK(!inspect_hold_active(NULL));
    CHECK(!inspect_hold_next_deadline(NULL, NULL));

    if (g_failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("inspect_hold_test: all checks passed\n");
    return 0;
}
