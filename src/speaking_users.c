/*
 * speaking_users.c — Thread-safe known-user and speaking-history registry.
 *
 * Mumble callbacks (main thread) mutate the linked list under an exclusive
 * SRW lock. Render-thread queries take the same lock briefly and only copy
 * sorted snapshots; they never free or reorder stored records.
 */

#include "speaking_users.h"

#include <stdlib.h>
#include <string.h>

/* ---- Synchronisation ---- */
static SRWLOCK g_lock;
#define LOCK_INIT()   InitializeSRWLock(&g_lock)
#define LOCK_ACQ()    AcquireSRWLockExclusive(&g_lock)
#define LOCK_REL()    ReleaseSRWLockExclusive(&g_lock)

/* ---- Internal state ---- */
static speaking_user_t *g_head = NULL;
static uint64_t g_next_join_seq = 1;

static bool is_active_state(su_talking_state_t state) {
    return state != SU_PASSIVE;
}

static void free_all_locked(void) {
    speaking_user_t *cur = g_head;
    while (cur != NULL) {
        speaking_user_t *next = cur->next;
        free(cur);
        cur = next;
    }
    g_head = NULL;
}

/* ---- Public API ---- */

void speaking_users_init(void) {
    LOCK_INIT();
    g_head = NULL;
    g_next_join_seq = 1;
}

void speaking_users_destroy(void) {
    LOCK_ACQ();
    free_all_locked();
    LOCK_REL();
}

void speaking_users_clear(void) {
    LOCK_ACQ();
    free_all_locked();
    g_next_join_seq = 1;
    LOCK_REL();
}

void speaking_users_upsert(uint32_t user_id, const char *name, su_talking_state_t state,
                           uint64_t now_ms) {
    LOCK_ACQ();
    speaking_user_t *cur = g_head;
    while (cur != NULL) {
        if (cur->user_id == user_id) {
            if (name != NULL && name[0] != '\0') {
                strncpy(cur->name, name, sizeof(cur->name) - 1);
                cur->name[sizeof(cur->name) - 1] = '\0';
            }

            if (state != cur->state) {
                bool was_active = is_active_state(cur->state);
                bool now_active = is_active_state(state);
                if (!was_active && now_active) {
                    cur->ever_spoke = true;
                    cur->speech_started_ms = now_ms;
                } else if (was_active && !now_active) {
                    cur->last_spoke_ms = now_ms;
                }
                cur->state = state;
            }
            LOCK_REL();
            return;
        }
        cur = cur->next;
    }

    speaking_user_t *new_user = (speaking_user_t *)calloc(1, sizeof(speaking_user_t));
    if (new_user == NULL) {
        LOCK_REL();
        return;
    }
    new_user->user_id    = user_id;
    new_user->channel_id = -1;
    new_user->state      = state;
    new_user->join_seq   = g_next_join_seq++;
    if (name != NULL) {
        strncpy(new_user->name, name, sizeof(new_user->name) - 1);
        new_user->name[sizeof(new_user->name) - 1] = '\0';
    }
    if (is_active_state(state)) {
        /* A talking callback may arrive before user-added information. */
        new_user->ever_spoke = true;
        new_user->speech_started_ms = now_ms;
    }
    new_user->next = g_head;
    g_head = new_user;
    LOCK_REL();
}

void speaking_users_set_user_channel(uint32_t user_id, int32_t channel_id) {
    LOCK_ACQ();
    speaking_user_t *cur = g_head;
    while (cur != NULL) {
        if (cur->user_id == user_id) {
            cur->channel_id = channel_id;
            LOCK_REL();
            return;
        }
        cur = cur->next;
    }

    /* Channel events can precede user-added. Keep the placeholder hidden
     * (empty name) and without any speech history until the name is known. */
    speaking_user_t *new_user = (speaking_user_t *)calloc(1, sizeof(speaking_user_t));
    if (new_user == NULL) {
        LOCK_REL();
        return;
    }
    new_user->user_id    = user_id;
    new_user->channel_id = channel_id;
    new_user->state      = SU_PASSIVE;
    new_user->join_seq   = g_next_join_seq++;
    new_user->next       = g_head;
    g_head               = new_user;
    LOCK_REL();
}

void speaking_users_remove(uint32_t user_id) {
    LOCK_ACQ();
    speaking_user_t *prev = NULL;
    speaking_user_t *cur = g_head;
    while (cur != NULL) {
        if (cur->user_id == user_id) {
            if (prev != NULL) {
                prev->next = cur->next;
            } else {
                g_head = cur->next;
            }
            free(cur);
            LOCK_REL();
            return;
        }
        prev = cur;
        cur = cur->next;
    }
    LOCK_REL();
}

static bool is_visible(const speaking_user_t *u, su_visible_mode_t mode,
                       uint64_t now_ms, int idle_timeout_seconds) {
    if (u->name[0] == '\0') {
        return false;
    }
    if (mode == SU_MODE_ALL) {
        return true;
    }
    if (is_active_state(u->state)) {
        return true;
    }
    if (mode == SU_MODE_ACTIVE_ONLY) {
        return false;
    }

    if (!u->ever_spoke || now_ms < u->last_spoke_ms || idle_timeout_seconds < 1) {
        return false;
    }
    uint64_t timeout_ms = (uint64_t)idle_timeout_seconds * 1000ULL;
    return (now_ms - u->last_spoke_ms) <= timeout_ms;
}

/* Returns true when a should be listed before b. */
static bool comes_before(const speaking_user_t *a, const speaking_user_t *b) {
    if (a->join_seq != b->join_seq) return a->join_seq < b->join_seq;
    return a->user_id < b->user_id;
}

int speaking_users_get_visible(speaking_user_t *out_array, int max_count,
                               su_visible_mode_t mode, uint64_t now_ms,
                               int idle_timeout_seconds) {
    if (out_array == NULL || max_count <= 0) {
        return 0;
    }

    int count = 0;
    LOCK_ACQ();
    for (speaking_user_t *cur = g_head; cur != NULL; cur = cur->next) {
        if (!is_visible(cur, mode, now_ms, idle_timeout_seconds)) {
            continue;
        }

        speaking_user_t copy = *cur;
        copy.next = NULL;

        int pos = 0;
        while (pos < count && !comes_before(&copy, &out_array[pos])) {
            pos++;
        }
        if (pos >= max_count) {
            continue;
        }
        int new_count = (count < max_count) ? count + 1 : count;
        for (int j = new_count - 1; j > pos; j--) {
            out_array[j] = out_array[j - 1];
        }
        out_array[pos] = copy;
        count = new_count;
    }
    LOCK_REL();
    return count;
}

uint64_t speaking_users_next_recent_expiry(const speaking_user_t *visible_rows,
                                           int count, uint64_t now_ms,
                                           int idle_timeout_seconds) {
    if (visible_rows == NULL || count <= 0 || idle_timeout_seconds < 1) return 0;
    uint64_t timeout_ms = (uint64_t)idle_timeout_seconds * 1000ULL;
    uint64_t earliest = 0;
    for (int i = 0; i < count; i++) {
        const speaking_user_t *u = &visible_rows[i];
        if (u->name[0] == '\0' || u->state != SU_PASSIVE || !u->ever_spoke) continue;
        if (now_ms < u->last_spoke_ms) continue;
        uint64_t expiry = u->last_spoke_ms + timeout_ms;
        if (expiry < now_ms) continue; /* already hidden at this instant */
        if (earliest == 0 || expiry < earliest) earliest = expiry;
    }
    return earliest;
}
