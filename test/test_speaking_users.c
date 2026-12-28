/*
 * Deterministic unit tests for the speaking-user registry.
 * Time is supplied explicitly; no window, Mumble instance or sleeping is needed.
 */

#include "speaking_users.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static const char *names(speaking_user_t *out, int count, char *buf, size_t size) {
    buf[0] = '\0';
    for (int i = 0; i < count; i++) {
        strncat(buf, out[i].name, size - strlen(buf) - 1);
        if (i + 1 < count) strncat(buf, ",", size - strlen(buf) - 1);
    }
    return buf;
}

#define CHECK_ORDER(out, count, expected) do { \
    char _buf[256]; \
    names((out), (count), _buf, sizeof(_buf)); \
    if (strcmp(_buf, (expected)) != 0) { \
        fprintf(stderr, "FAIL %s:%d: order was [%s], expected [%s]\n", __FILE__, __LINE__, _buf, (expected)); \
        g_failures++; \
    } \
} while (0)

static int get(speaking_user_t *out, int cap, su_visible_mode_t mode, uint64_t now, int timeout) {
    return speaking_users_get_visible(out, cap, mode, now, timeout);
}

static void test_order_by_speech_not_join(void) {
    speaking_users_init();
    speaking_user_t out[16];

    speaking_users_upsert(1, "Alice", SU_PASSIVE, 1000);
    speaking_users_upsert(2, "Bob", SU_PASSIVE, 1000);
    int n = get(out, 16, SU_MODE_ALL, 1000, 5);
    CHECK(n == 2);
    CHECK_ORDER(out, n, "Alice,Bob");

    /* Bob joined later and starts speaking later: he must be first. */
    speaking_users_upsert(1, "Alice", SU_TALKING, 2000);
    n = get(out, 16, SU_MODE_ALL, 2000, 5);
    CHECK_ORDER(out, n, "Alice,Bob");
    speaking_users_upsert(2, "Bob", SU_TALKING, 3000);
    n = get(out, 16, SU_MODE_ALL, 3000, 5);
    CHECK_ORDER(out, n, "Bob,Alice");
    n = get(out, 16, SU_MODE_ACTIVE_ONLY, 3000, 5);
    CHECK_ORDER(out, n, "Bob,Alice");

    /* Changing between active states is still the same speech episode. */
    speaking_users_upsert(2, "Bob", SU_SHOUTING, 3500);
    speaking_users_upsert(2, "Bob", SU_TALKING, 3700);
    n = get(out, 16, SU_MODE_ALL, 3700, 5);
    CHECK_ORDER(out, n, "Bob,Alice");

    /* Stopping removes from active-only immediately; active stays above idle in all. */
    speaking_users_upsert(1, "Alice", SU_PASSIVE, 4000);
    n = get(out, 16, SU_MODE_ALL, 4000, 5);
    CHECK_ORDER(out, n, "Bob,Alice");
    n = get(out, 16, SU_MODE_ACTIVE_ONLY, 4000, 5);
    CHECK_ORDER(out, n, "Bob");

    /* Among idle speakers, the one who stopped most recently is first. */
    speaking_users_upsert(2, "Bob", SU_PASSIVE, 5000);
    n = get(out, 16, SU_MODE_ALL, 5000, 5);
    CHECK_ORDER(out, n, "Bob,Alice");

    /* Speaking again starts a new episode and moves above everyone idle. */
    speaking_users_upsert(1, "Alice", SU_TALKING, 6000);
    n = get(out, 16, SU_MODE_ALL, 6000, 5);
    CHECK_ORDER(out, n, "Alice,Bob");
    n = get(out, 16, SU_MODE_RECENT, 6000, 5);
    CHECK_ORDER(out, n, "Alice,Bob");

    speaking_users_destroy();
}

static void test_recent_visibility_is_read_only(void) {
    speaking_users_init();
    speaking_user_t out[16];

    speaking_users_upsert(1, "Alice", SU_PASSIVE, 1000); /* never spoke */
    speaking_users_upsert(2, "Bob", SU_PASSIVE, 1000);
    int n = get(out, 16, SU_MODE_RECENT, 1000, 5);
    CHECK(n == 0); /* joining alone is not "recently speaking" */
    n = get(out, 16, SU_MODE_ACTIVE_ONLY, 1000, 5);
    CHECK(n == 0);

    speaking_users_upsert(2, "Bob", SU_TALKING, 2000);
    n = get(out, 16, SU_MODE_RECENT, 2000, 5);
    CHECK_ORDER(out, n, "Bob");
    /* Active users never expire, even long past the idle timeout. */
    n = get(out, 16, SU_MODE_RECENT, 1000000, 5);
    CHECK_ORDER(out, n, "Bob");

    speaking_users_upsert(2, "Bob", SU_PASSIVE, 2000000);
    /* Duplicate passive updates must not extend the fade timer. */
    speaking_users_upsert(2, "Bob", SU_PASSIVE, 2003000);
    n = get(out, 16, SU_MODE_RECENT, 2005000, 5);
    CHECK_ORDER(out, n, "Bob"); /* age exactly 5 s: still visible */
    n = get(out, 16, SU_MODE_RECENT, 2005001, 5);
    CHECK(n == 0); /* hidden, but not deleted */
    n = get(out, 16, SU_MODE_ACTIVE_ONLY, 2005001, 5);
    CHECK(n == 0);
    n = get(out, 16, SU_MODE_ALL, 2005001, 5);
    CHECK_ORDER(out, n, "Bob,Alice"); /* history survived; ex-speakers rank above never-spoken */

    /* Silent channel change must not resurrect or extend recent visibility. */
    speaking_users_set_user_channel(2, 42);
    n = get(out, 16, SU_MODE_RECENT, 2005001, 5);
    CHECK(n == 0);
    n = get(out, 16, SU_MODE_ACTIVE_ONLY, 2005001, 5);
    CHECK(n == 0);
    n = get(out, 16, SU_MODE_ALL, 2005001, 5);
    CHECK(n == 2);
    CHECK(out[0].user_id == 2);
    CHECK(out[0].channel_id == 42);
    CHECK(out[0].last_spoke_ms == 2000000);
    CHECK(out[0].speech_started_ms == 2000);
    CHECK(!out[1].ever_spoke);

    /* Superseded timeout value is a parameter only; shorter timeout can hide. */
    speaking_users_upsert(2, "Bob", SU_TALKING, 3000000);
    speaking_users_upsert(2, "Bob", SU_PASSIVE, 3001000);
    n = get(out, 16, SU_MODE_RECENT, 3002000, 1);
    CHECK_ORDER(out, n, "Bob"); /* age 1 s, timeout 1 s */
    n = get(out, 16, SU_MODE_RECENT, 3002001, 1);
    CHECK(n == 0);
    n = get(out, 16, SU_MODE_ALL, 3002001, 1);
    CHECK(n == 2);

    speaking_users_destroy();
}

static void test_muted_talking_is_active(void) {
    speaking_users_init();
    speaking_user_t out[16];

    speaking_users_upsert(3, "Carol", SU_PASSIVE, 100);
    speaking_users_upsert(3, "Carol", SU_TALKING_MUTED, 1000);
    int n = get(out, 16, SU_MODE_ACTIVE_ONLY, 100000, 5);
    CHECK(n == 1);
    CHECK_ORDER(out, n, "Carol");
    CHECK(out[0].state == SU_TALKING_MUTED);
    n = get(out, 16, SU_MODE_RECENT, 100000, 5);
    CHECK_ORDER(out, n, "Carol");
    /* While still active it must not age out. */
    n = get(out, 16, SU_MODE_RECENT, 999999999ULL, 5);
    CHECK_ORDER(out, n, "Carol");

    speaking_users_upsert(3, "Carol", SU_PASSIVE, 1000000);
    n = get(out, 16, SU_MODE_RECENT, 1005000, 5);
    CHECK_ORDER(out, n, "Carol");
    n = get(out, 16, SU_MODE_RECENT, 1005001, 5);
    CHECK(n == 0);

    speaking_users_destroy();
}

static void test_names_channels_and_placeholders(void) {
    speaking_users_init();
    speaking_user_t out[16];

    /* Upstream emits channelEntered before userAdded for a joining user. */
    speaking_users_set_user_channel(7, 10);
    int n = get(out, 16, SU_MODE_ALL, 1000, 5);
    CHECK(n == 0); /* unnamed placeholder is never rendered */
    n = get(out, 16, SU_MODE_RECENT, 1000, 5);
    CHECK(n == 0);

    speaking_users_upsert(7, "Dave", SU_PASSIVE, 1001);
    n = get(out, 16, SU_MODE_ALL, 1001, 5);
    CHECK(n == 1);
    CHECK_ORDER(out, n, "Dave");
    CHECK(out[0].channel_id == 10);
    CHECK(!out[0].ever_spoke);
    n = get(out, 16, SU_MODE_RECENT, 1001, 5);
    CHECK(n == 0);
    n = get(out, 16, SU_MODE_ACTIVE_ONLY, 1001, 5);
    CHECK(n == 0);

    /* Renames refresh cached names, including while passive/idle. */
    speaking_users_upsert(7, "Dave Renamed", SU_PASSIVE, 1002);
    n = get(out, 16, SU_MODE_ALL, 1002, 5);
    CHECK_ORDER(out, n, "Dave Renamed");
    CHECK(out[0].join_seq == 1);

    /* A talking callback can create a record before user-added info arrives. */
    speaking_users_upsert(8, "Eve", SU_TALKING, 2000);
    speaking_users_upsert(8, "Eve", SU_PASSIVE, 3000);
    n = get(out, 16, SU_MODE_RECENT, 8000, 5);
    CHECK_ORDER(out, n, "Eve"); /* age exactly 5 s */
    n = get(out, 16, SU_MODE_RECENT, 8001, 5);
    CHECK(n == 0);
    /* A later talk transition refreshes name if the user was renamed. */
    speaking_users_upsert(8, NULL, SU_TALKING, 9000);
    speaking_users_upsert(8, "Eve2", SU_PASSIVE, 9500);
    n = get(out, 16, SU_MODE_ALL, 9500, 5);
    CHECK_ORDER(out, n, "Eve2,Dave Renamed");

    speaking_users_destroy();
}

static void test_remove_and_clear_are_real_deletion(void) {
    speaking_users_init();
    speaking_user_t out[16];

    speaking_users_upsert(1, "Alice", SU_TALKING, 1000);
    speaking_users_upsert(2, "Bob", SU_PASSIVE, 1000);
    speaking_users_remove(1);
    int n = get(out, 16, SU_MODE_ALL, 1000, 5);
    CHECK_ORDER(out, n, "Bob");

    /* Disconnect clears records; reusing the same id must not inherit a name or history. */
    speaking_users_clear();
    n = get(out, 16, SU_MODE_ALL, 1100, 5);
    CHECK(n == 0);
    speaking_users_upsert(2, "NewUser", SU_PASSIVE, 2000);
    n = get(out, 16, SU_MODE_ALL, 2000, 5);
    CHECK_ORDER(out, n, "NewUser");
    CHECK(!out[0].ever_spoke);
    CHECK(out[0].last_spoke_ms == 0);
    n = get(out, 16, SU_MODE_RECENT, 2000, 5);
    CHECK(n == 0);
    n = get(out, 16, SU_MODE_ACTIVE_ONLY, 2000, 5);
    CHECK(n == 0);

    speaking_users_destroy();
}

static void test_capacity_and_sixty_five_users(void) {
    speaking_users_init();
    speaking_user_t out[65];
    char name[32];

    for (uint32_t id = 1; id <= 65; id++) {
        snprintf(name, sizeof(name), "U%02u", id);
        speaking_users_upsert(id, name, SU_PASSIVE, 1000);
    }
    int n = get(out, 65, SU_MODE_ALL, 1000, 5);
    CHECK(n == 65);
    CHECK(strcmp(out[0].name, "U01") == 0);
    CHECK(strcmp(out[64].name, "U65") == 0);

    n = get(out, 65, SU_MODE_ACTIVE_ONLY, 1000, 5);
    CHECK(n == 0);
    n = get(out, 65, SU_MODE_RECENT, 1000, 5);
    CHECK(n == 0);

    for (uint32_t id = 1; id <= 65; id++) {
        speaking_users_upsert(id, NULL, SU_TALKING, 2000 + id);
    }
    n = get(out, 65, SU_MODE_ACTIVE_ONLY, 2000, 5);
    CHECK(n == 65);
    CHECK(strcmp(out[0].name, "U65") == 0); /* latest speech start first */
    CHECK(strcmp(out[64].name, "U01") == 0);
    n = get(out, 65, SU_MODE_RECENT, 2000, 5);
    CHECK(n == 65);
    CHECK(strcmp(out[0].name, "U65") == 0);

    /* Capacity limits the returned view only; best-ranked users are kept. */
    n = get(out, 8, SU_MODE_ACTIVE_ONLY, 2000, 5);
    CHECK(n == 8);
    CHECK_ORDER(out, n, "U65,U64,U63,U62,U61,U60,U59,U58");

    speaking_users_destroy();
}

static void test_stable_ties(void) {
    speaking_users_init();
    speaking_user_t out[8];
    /* Same callback timestamp for multiple talkers: newer join order breaks tie deterministically. */
    speaking_users_upsert(10, "First", SU_PASSIVE, 100);
    speaking_users_upsert(20, "Second", SU_PASSIVE, 100);
    speaking_users_upsert(30, "Third", SU_PASSIVE, 100);
    speaking_users_upsert(10, "First", SU_TALKING, 500);
    speaking_users_upsert(20, "Second", SU_TALKING, 500);
    speaking_users_upsert(30, "Third", SU_TALKING, 500);
    int n = get(out, 8, SU_MODE_ACTIVE_ONLY, 500, 5);
    CHECK_ORDER(out, n, "First,Second,Third"); /* join_seq ascending */
    for (int i = 0; i < 3; i++) {
        n = get(out, 8, SU_MODE_ACTIVE_ONLY, 500, 5);
        CHECK_ORDER(out, n, "First,Second,Third");
    }
    speaking_users_destroy();
}

int main(void) {
    test_order_by_speech_not_join();
    test_recent_visibility_is_read_only();
    test_muted_talking_is_active();
    test_names_channels_and_placeholders();
    test_remove_and_clear_are_real_deletion();
    test_capacity_and_sixty_five_users();
    test_stable_ties();

    if (g_failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("speaking_users_test: all checks passed\n");
    return 0;
}
