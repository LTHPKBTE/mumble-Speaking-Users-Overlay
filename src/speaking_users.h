/*
 * speaking_users.h — Thread-safe known-user and speaking-history registry
 *
 * Mumble callbacks on the main thread write user state. The render thread polls
 * a read-only, sorted view. Display timeouts only affect that view; they never
 * remove a user record. Records are removed when the user leaves or the
 * connection is cleared.
 */

#ifndef SPEAKING_USERS_H
#define SPEAKING_USERS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

/* Talking state mirrors Mumble_TalkingState from the API. */
typedef enum {
    SU_PASSIVE          = 0,
    SU_TALKING          = 1,
    SU_WHISPERING       = 2,
    SU_SHOUTING         = 3,
    SU_TALKING_MUTED    = 4
} su_talking_state_t;

/* A single known user. */
typedef struct speaking_user {
    uint32_t   user_id;
    char       name[128];
    int32_t    channel_id;        /* -1 = unknown */
    su_talking_state_t state;
    bool       ever_spoke;
    uint64_t   speech_started_ms; /* start of the current/most recent speech episode */
    uint64_t   last_spoke_ms;     /* time the most recent speech episode ended */
    uint64_t   join_seq;          /* stable tie-breaker */
    struct speaking_user *next;
} speaking_user_t;

/* Visibility policy for speaking_users_get_visible(). */
typedef enum {
    SU_MODE_ALL = 0,          /* every known, named user */
    SU_MODE_ACTIVE_ONLY = 1,  /* users in a non-passive talking state */
    SU_MODE_RECENT = 2        /* active users + recently stopped speakers */
} su_visible_mode_t;

/* Initialise the registry. Must be called before any other function. */
void speaking_users_init(void);

/* Destroy the registry and free all records. */
void speaking_users_destroy(void);

/* Remove every record (used on disconnect so no state leaks into a reconnect). */
void speaking_users_clear(void);

/*
 * Update a user, creating a record if necessary.
 * `name` may be NULL/empty when temporarily unavailable; a non-empty name
 * refreshes an existing record. `now_ms` is a monotonic millisecond timestamp.
 *
 * Speech history only changes on real state transitions:
 *   active -> active   keeps the episode start time
 *   passive -> active  starts a new episode
 *   active -> passive  records when the episode ended
 */
void speaking_users_upsert(uint32_t user_id, const char *name, su_talking_state_t state,
                           uint64_t now_ms);

/*
 * Update a user's channel without affecting speech history or visibility.
 * Creates a hidden, unnamed placeholder if the user has not been announced yet.
 */
void speaking_users_set_user_channel(uint32_t user_id, int32_t channel_id);

/* Remove a user entirely (disconnect, kick, user model removal). */
void speaking_users_remove(uint32_t user_id);

/*
 * Read-only snapshot in stable first-seen (join_seq) order. Never creates,
 * removes or mutates records. Only named records visible in `mode` are
 * returned. Speech state and timestamps are reported for the caller's
 * ordering policy but never reorder this snapshot.
 * TALKING_MUTED is active for visibility and timeout purposes.
 *
 * `max_count` is the capacity of out_array; returns the number written.
 */
int speaking_users_get_visible(speaking_user_t *out_array, int max_count,
                               su_visible_mode_t mode, uint64_t now_ms,
                               int idle_timeout_seconds);

/*
 * Given the rows returned by a recent-mode poll, return the earliest absolute
 * monotonic millisecond at which a currently visible stopped speaker expires.
 * Active speakers and never-spoken users never expire. Returns 0 if no row has
 * an upcoming expiry. Used by the event-driven renderer to sleep exactly until
 * the next row must disappear.
 */
uint64_t speaking_users_next_recent_expiry(const speaking_user_t *visible_rows,
                                           int count, uint64_t now_ms,
                                           int idle_timeout_seconds);

#endif /* SPEAKING_USERS_H */
