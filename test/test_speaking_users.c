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
    char _buf[2048]; \
    names((out), (count), _buf, sizeof(_buf)); \
    if (strcmp(_buf, (expected)) != 0) { \
        fprintf(stderr, "FAIL %s:%d: order was [%s], expected [%s]\n", \
                __FILE__, __LINE__, _buf, (expected)); \
        g_failures++; \
    } \
} while (0)

static int get(speaking_user_t *out, int cap, su_visible_mode_t mode, uint64_t now, int timeout) {
    return speaking_users_get_visible(out, cap, mode, now, timeout);
}

static void test_snapshot_is_stable_first_seen_order(void) {
    speaking_users_init();
    speaking_user_t out[16];

    speaking_users_upsert(30, "Carol", SU_PASSIVE, 1000);
    speaking_users_upsert(10, "Alice", SU_PASSIVE, 1001);
    speaking_users_upsert(20, "Bob", SU_PASSIVE, 1002);
    int n = get(out, 16, SU_MODE_ALL, 1002, 5);
    CHECK(n == 3);
    CHECK_ORDER(out, n, "Carol,Alice,Bob");

    /* Active speech, active ordering, and most-recent-stop never move rows. */
    speaking_users_upsert(10, "Alice", SU_TALKING, 2000);
    speaking_users_upsert(20, "Bob", SU_TALKING, 3000);
    n = get(out, 16, SU_MODE_ALL, 3000, 5);
    CHECK_ORDER(out, n, "Carol,Alice,Bob");
    n = get(out, 16, SU_MODE_ACTIVE_ONLY, 3000, 5);
    CHECK_ORDER(out, n, "Alice,Bob");

    /* Changing between active states is still the same speech episode. */
    speaking_users_upsert(10, "Alice", SU_WHISPERING, 3500);
    speaking_users_upsert(10, "Alice", SU_SHOUTING, 3600);
    n = get(out, 16, SU_MODE_ALL, 3600, 5);
    CHECK_ORDER(out, n, "Carol,Alice,Bob");
    CHECK(out[1].state == SU_SHOUTING);
    CHECK(out[1].speech_started_ms == 2000);

    speaking_users_upsert(10, "Alice", SU_PASSIVE, 4000);
    n = get(out, 16, SU_MODE_ALL, 4000, 5);
    CHECK_ORDER(out, n, "Carol,Alice,Bob");
    CHECK(out[1].state == SU_PASSIVE);
    CHECK(out[1].last_spoke_ms == 4000);
    CHECK(out[1].speech_started_ms == 2000);

    /* A new episode records a new start and never reorders the snapshot. */
    speaking_users_upsert(10, "Alice", SU_TALKING, 6000);
    n = get(out, 16, SU_MODE_ALL, 6000, 5);
    CHECK_ORDER(out, n, "Carol,Alice,Bob");
    CHECK(out[1].speech_started_ms == 6000);

    speaking_users_upsert(20, "Bob", SU_PASSIVE, 7000);
    speaking_users_upsert(10, "Alice", SU_PASSIVE, 8000);
    n = get(out, 16, SU_MODE_ALL, 8000, 5);
    CHECK_ORDER(out, n, "Carol,Alice,Bob");
    CHECK(!out[0].ever_spoke);
    CHECK(out[0].last_spoke_ms == 0);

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
    CHECK_ORDER(out, n, "Alice,Bob"); /* snapshot order is first-seen, not recency */
    CHECK(out[1].last_spoke_ms == 2000000);
    CHECK(out[1].speech_started_ms == 2000);

    /* Silent channel change must not resurrect or extend recent visibility. */
    speaking_users_set_user_channel(2, 42);
    n = get(out, 16, SU_MODE_RECENT, 2005001, 5);
    CHECK(n == 0);
    n = get(out, 16, SU_MODE_ACTIVE_ONLY, 2005001, 5);
    CHECK(n == 0);
    n = get(out, 16, SU_MODE_ALL, 2005001, 5);
    CHECK(n == 2);
    CHECK(out[0].user_id == 1);
    CHECK(out[1].channel_id == 42);
    CHECK(!out[0].ever_spoke);

    /* Shorter timeout can hide an otherwise recent speaker. */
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
    CHECK(out[0].speech_started_ms == 1000);
    n = get(out, 16, SU_MODE_RECENT, 100000, 5);
    CHECK_ORDER(out, n, "Carol");
    /* While still active it must not age out. */
    n = get(out, 16, SU_MODE_RECENT, 999999999ULL, 5);
    CHECK_ORDER(out, n, "Carol");

    speaking_users_upsert(3, "Carol", SU_PASSIVE, 1000000);
    n = get(out, 16, SU_MODE_RECENT, 1005000, 5);
    CHECK_ORDER(out, n, "Carol");
    CHECK(out[0].last_spoke_ms == 1000000);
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

    /* Renames refresh cached names without changing first-seen position. */
    speaking_users_upsert(8, "Eve", SU_PASSIVE, 1002);
    speaking_users_upsert(7, "Dave Renamed", SU_PASSIVE, 1003);
    n = get(out, 16, SU_MODE_ALL, 1003, 5);
    CHECK_ORDER(out, n, "Dave Renamed,Eve");
    CHECK(out[0].join_seq == 1);

    /* A talking callback can create a record before user-added info arrives. */
    speaking_users_upsert(9, "Frank", SU_TALKING, 2000);
    speaking_users_upsert(9, "Frank", SU_PASSIVE, 3000);
    n = get(out, 16, SU_MODE_RECENT, 8000, 5);
    CHECK_ORDER(out, n, "Frank"); /* age exactly 5 s */
    n = get(out, 16, SU_MODE_RECENT, 8001, 5);
    CHECK(n == 0);
    /* A later talk transition refreshes the name if the user was renamed. */
    speaking_users_upsert(9, NULL, SU_TALKING, 9000);
    speaking_users_upsert(9, "Frank2", SU_PASSIVE, 9500);
    n = get(out, 16, SU_MODE_ALL, 9500, 5);
    CHECK_ORDER(out, n, "Dave Renamed,Eve,Frank2");
    CHECK(out[2].speech_started_ms == 9000);
    CHECK(out[2].last_spoke_ms == 9500);

    speaking_users_destroy();
}

static void test_remove_and_clear_are_real_deletion(void) {
    speaking_users_init();
    speaking_user_t out[16];

    speaking_users_upsert(1, "Alice", SU_TALKING, 1000);
    speaking_users_upsert(2, "Bob", SU_PASSIVE, 1001);
    speaking_users_remove(1);
    int n = get(out, 16, SU_MODE_ALL, 1001, 5);
    CHECK_ORDER(out, n, "Bob");

    /* Disconnect clears records; reusing the same id must not inherit a name or history. */
    speaking_users_clear();
    n = get(out, 16, SU_MODE_ALL, 1100, 5);
    CHECK(n == 0);
    speaking_users_upsert(2, "NewUser", SU_PASSIVE, 2000);
    n = get(out, 16, SU_MODE_ALL, 2000, 5);
    CHECK_ORDER(out, n, "NewUser");
    CHECK(out[0].join_seq == 1);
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

    for (uint32_t id = 65; id >= 1; id--) {
        speaking_users_upsert(id, NULL, SU_TALKING, 2000 + (65 - id));
    }
    n = get(out, 65, SU_MODE_ACTIVE_ONLY, 3000, 5);
    CHECK(n == 65);
    CHECK(strcmp(out[0].name, "U01") == 0);
    CHECK(strcmp(out[64].name, "U65") == 0);
    CHECK(out[0].speech_started_ms == 2064);
    CHECK(out[64].speech_started_ms == 2000);
    n = get(out, 65, SU_MODE_RECENT, 3000, 5);
    CHECK_ORDER(out, 65, "U01,U02,U03,U04,U05,U06,U07,U08,U09,U10,U11,U12,U13,U14,U15,U16,U17,U18,U19,U20,U21,U22,U23,U24,U25,U26,U27,U28,U29,U30,U31,U32,U33,U34,U35,U36,U37,U38,U39,U40,U41,U42,U43,U44,U45,U46,U47,U48,U49,U50,U51,U52,U53,U54,U55,U56,U57,U58,U59,U60,U61,U62,U63,U64,U65");

    /* Capacity limits the returned view only; the first-seen rows are kept. */
    n = get(out, 8, SU_MODE_ACTIVE_ONLY, 3000, 5);
    CHECK(n == 8);
    CHECK_ORDER(out, n, "U01,U02,U03,U04,U05,U06,U07,U08");

    speaking_users_destroy();
}

static void test_same_timestamp_keeps_first_seen_order(void) {
    speaking_users_init();
    speaking_user_t out[8];

    speaking_users_upsert(30, "Third", SU_PASSIVE, 100);
    speaking_users_upsert(10, "First", SU_PASSIVE, 100);
    speaking_users_upsert(20, "Second", SU_PASSIVE, 100);
    speaking_users_upsert(30, "Third", SU_TALKING, 500);
    speaking_users_upsert(10, "First", SU_TALKING, 500);
    speaking_users_upsert(20, "Second", SU_TALKING, 500);
    int n = get(out, 8, SU_MODE_ACTIVE_ONLY, 500, 5);
    CHECK_ORDER(out, n, "Third,First,Second");
    CHECK(out[0].speech_started_ms == 500);
    for (int i = 0; i < 3; i++) {
        n = get(out, 8, SU_MODE_ACTIVE_ONLY, 500, 5);
        CHECK_ORDER(out, n, "Third,First,Second");
    }

    speaking_users_destroy();
}

static void test_recent_expiry_deadline_is_earliest_visible_stop(void) {
    speaking_users_init();
    speaking_user_t out[16];

    /* Active users and never-spoken users never contribute a timeout. */
    speaking_users_upsert(1, "Active", SU_TALKING, 1000);
    speaking_users_upsert(2, "Silent", SU_PASSIVE, 1000);
    speaking_users_upsert(3, "Stopped", SU_PASSIVE, 1000);
    int n = get(out, 16, SU_MODE_RECENT, 1000, 5);
    CHECK(n == 1);
    CHECK(speaking_users_next_recent_expiry(out, n, 1000, 5) == 0);

    /* Two stopped speakers: the earlier expiry wins regardless of list position. */
    speaking_users_upsert(4, "StoppedEarlier", SU_TALKING, 2000);
    speaking_users_upsert(4, "StoppedEarlier", SU_PASSIVE, 2100);
    speaking_users_upsert(3, "Stopped", SU_TALKING, 3000);
    speaking_users_upsert(3, "Stopped", SU_PASSIVE, 3500);
    n = get(out, 16, SU_MODE_RECENT, 3500, 5);
    CHECK(n == 3);
    CHECK(out[0].user_id == 1);
    CHECK(out[1].user_id == 3);
    CHECK(out[2].user_id == 4);
    uint64_t deadline = speaking_users_next_recent_expiry(out, n, 3500, 5);
    CHECK(deadline == 7100); /* StoppedEarlier: 2100 + 5000 */

    /* Inclusive boundary is still visible and reports the same deadline. */
    deadline = speaking_users_next_recent_expiry(out, n, 7100, 5);
    CHECK(deadline == 7100);
    /* One millisecond later it is already hidden, leaving only users 1 and 3. */
    n = get(out, 16, SU_MODE_RECENT, 7101, 5);
    CHECK(n == 2);
    CHECK(out[0].user_id == 1);
    CHECK(out[1].user_id == 3);
    deadline = speaking_users_next_recent_expiry(out, n, 7101, 5);
    CHECK(deadline == 8500); /* Stopped: 3500 + 5000 */

    /* Invalid inputs and a timeout below one second report no deadline. */
    CHECK(speaking_users_next_recent_expiry(NULL, n, 7101, 5) == 0);
    CHECK(speaking_users_next_recent_expiry(out, 0, 7101, 5) == 0);
    CHECK(speaking_users_next_recent_expiry(out, n, 7101, 0) == 0);

    speaking_users_destroy();
}

int main(void) {
    test_snapshot_is_stable_first_seen_order();
    test_recent_visibility_is_read_only();
    test_muted_talking_is_active();
    test_names_channels_and_placeholders();
    test_remove_and_clear_are_real_deletion();
    test_capacity_and_sixty_five_users();
    test_same_timestamp_keeps_first_seen_order();
    test_recent_expiry_deadline_is_earliest_visible_stop();

    if (g_failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("speaking_users_test: all checks passed\n");
    return 0;
}
