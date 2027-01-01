/*
 * test_standalone.c — Standalone test for the overlay window
 *
 * Compile with -DOVERLAY_STANDALONE_TEST via CMake option OVERLAY_BUILD_STANDALONE.
 * This creates the overlay window with fake speaking users, no Mumble needed.
 */

#ifdef OVERLAY_STANDALONE_TEST

#include "overlay_window.h"
#include "render_thread.h"
#include "monotonic_clock.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <windows.h>

/* ---- Fake speaker data for testing ---- */
static const char *fake_names[] = {
    "Alice", "Bob", "Charlie", "Diana", "Eve",
    "Frank", "Grace", "Henry"
};
#define FAKE_COUNT (sizeof(fake_names) / sizeof(fake_names[0]))

/* Fixed datasets for visual checks. States mirror Mumble_TalkingState:
 * 0 idle, 1 talking, 2 whispering, 3 shouting, 4 locally muted talking. */
struct fake_user_row {
    const char *name;
    int state;
};

/* 14 rows with the default "Visible speakers" limit of 8: eight pinned rows,
 * then the --- More --- separator, then six scrollable rows. */
static const fake_user_row g_fake_more_users[] = {
    { "Alice",   1 }, { "Bob",     2 }, { "Charlie", 3 }, { "Dave",   4 },
    { "Eve",     1 }, { "Frank",   2 }, { "Grace",   3 }, { "Henry",  4 },
    { "\xe5\xb0\x8f\xe6\x98\x8e", 1 }, /* 小明 */
    { "\xe5\xb0\x8f\xe7\xba\xa2", 2 }, /* 小红 */
    { "Ivy",     0 }, { "Jack",    0 }, { "Kate",    0 }, { "Leo",    0 }
};

/* Eight rows: one for each active status plus faded idle users, no More line. */
static const fake_user_row g_fake_example_users[] = {
    { "Alice",   1 }, { "Bob",     2 }, { "Carol",   3 }, { "Dave",   4 },
    { "Eve",     0 }, { "Frank",   0 },
    { "\xe5\xb0\x8f\xe6\x98\x8e", 0 }, { "\xe5\xb0\x8f\xe7\xba\xa2", 0 }
};

/* Scripted roster for exercising sticky rows, debounce and inspection holds.
 * Rows stay in this first-seen order; speech states follow real elapsed time. */
static const char *g_fake_roster_names[] = {
    "Alice", "Bob", "Carol", "Dave", "Eve", "Frank",
    "Grace", "Henry", "Irene", "Jack", "Kate", "Leo"
};
#define FAKE_ROSTER_COUNT ((int)(sizeof(g_fake_roster_names) / sizeof(g_fake_roster_names[0])))

enum fake_scenario {
    FAKE_SCENARIO_ROTATING = 0,
    FAKE_SCENARIO_MORE,
    FAKE_SCENARIO_EXAMPLE,
    FAKE_SCENARIO_ROSTER
};
static fake_scenario g_fake_scenario = FAKE_SCENARIO_ROTATING;

/* Optional runtime harness controls (environment variables, test-only):
 *   OVERLAY_TEST_RUN_MS      stop gracefully after this many milliseconds
 *   OVERLAY_TEST_WAKE_MS     simulate a Mumble callback wake-up at this interval
 *   OVERLAY_TEST_DEADLINE_MS arm one next-deadline wake after this delay
 *   OVERLAY_TEST_SCENARIO    rotating (default), more, example, or roster
 *   OVERLAY_TEST_ALPHA       override window background opacity (0.0-1.0)
 *   OVERLAY_TEST_REBUILD_MS  rebuild fonts/style after this delay (harness hook)
 *   OVERLAY_TEST_SCALE       new user scale for the rebuild check
 *   OVERLAY_TEST_TRACE       print poll/wake timestamps
 * The harness prints how many polls and callback wake-ups occurred on exit. */
static volatile LONG g_fake_poll_count = 0;
static volatile LONG g_fake_wake_count = 0;
static volatile LONG g_fake_worker_stop = 0;
static bool          g_fake_deadline_parsed = false;
static uint64_t      g_fake_deadline_until_ms = 0;

static DWORD WINAPI fake_callback_waker(void *arg) {
    DWORD interval_ms = (DWORD)(uintptr_t)arg;
    while (InterlockedCompareExchange(&g_fake_worker_stop, 0, 0) == 0) {
        Sleep(interval_ms);
        if (InterlockedCompareExchange(&g_fake_worker_stop, 0, 0) != 0) break;
        InterlockedIncrement(&g_fake_wake_count);
        char trace_value[8];
        if (GetEnvironmentVariableA("OVERLAY_TEST_TRACE", trace_value, sizeof(trace_value)) > 0)
            printf("[fake wake]  t=%llu\n", (unsigned long long)monotonic_now_ms());
        overlay_window_request_redraw();
    }
    return 0;
}

/*
 * Poll callback — returns a rotating set of fake speakers
 */
static int fake_poll_speakers(void *userdata,
                               uint32_t *user_ids,
                               char (*names)[128],
                               int *states,
                               uint64_t *activity_ms,
                               int max_count,
                               uint64_t *next_deadline_ms) {
    (void)userdata;
    InterlockedIncrement(&g_fake_poll_count);
    char trace_value[8];
    if (GetEnvironmentVariableA("OVERLAY_TEST_TRACE", trace_value, sizeof(trace_value)) > 0)
        printf("[fake poll]  t=%llu\n", (unsigned long long)monotonic_now_ms());
    if (next_deadline_ms != NULL) *next_deadline_ms = 0;
    uint64_t now_ms = monotonic_now_ms();
    if (!g_fake_deadline_parsed) {
        g_fake_deadline_parsed = true;
        char value[32];
        DWORD n = GetEnvironmentVariableA("OVERLAY_TEST_DEADLINE_MS", value, sizeof(value));
        if (n > 0 && n < sizeof(value)) {
            int delay_ms = atoi(value);
            if (delay_ms > 0) g_fake_deadline_until_ms = now_ms + (uint64_t)delay_ms;
        }
    }
    /* Like the real registry: keep reporting the same absolute deadline on
     * every poll while the row is visible, then stop once it has expired. */
    if (g_fake_deadline_until_ms != 0 && next_deadline_ms != NULL) {
        if (now_ms <= g_fake_deadline_until_ms) {
            *next_deadline_ms = g_fake_deadline_until_ms;
        } else {
            g_fake_deadline_until_ms = 0;
        }
    }
    static int tick = 0;
    tick++;

    if (g_fake_scenario == FAKE_SCENARIO_ROSTER) {
        static uint64_t roster_start_ms = 0;
        if (roster_start_ms == 0) roster_start_ms = now_ms;
        uint64_t t = now_ms >= roster_start_ms ? now_ms - roster_start_ms : 0;

        auto set_row = [&](int i, bool active_state, uint64_t activity) {
            user_ids[i] = (uint32_t)(i + 1);
            snprintf(names[i], 128, "%s", g_fake_roster_names[i]);
            states[i] = active_state ? 1 : 0;
            if (activity_ms != NULL) activity_ms[i] = activity;
        };

        /* Alice: visible start-order row; talks early, then again while frozen. */
        if (t >= 9600 && t < 10500) set_row(0, true, 9600);
        else if (t >= 10500) set_row(0, false, 10500);
        else if (t >= 1000 && t < 2200) set_row(0, true, 1000);
        else if (t >= 2200) set_row(0, false, 2200);
        else set_row(0, false, 0);

        /* Bob: idle through early replacements, then lights while frozen. */
        if (t >= 9600 && t < 10800) set_row(1, true, 9600);
        else if (t >= 10800) set_row(1, false, 10800);
        else set_row(1, false, 0);

        /* Carol: short early episode; Dave/Eve/Frank/Grace/Henry stay silent. */
        if (t >= 1200 && t < 1900) set_row(2, true, 1200);
        else if (t >= 1900) set_row(2, false, 1900);
        else set_row(2, false, 0);
        for (int i = 3; i <= 7; i++) set_row(i, false, 0);

        /* Irene: brief burst below 200 ms, then a sustained episode. */
        if (t >= 6500) set_row(8, true, 6500);
        else if (t >= 3500 && t < 3660) set_row(8, true, 3500);
        else if (t >= 3660) set_row(8, false, 3660);
        else set_row(8, false, 0);

        /* Jack, Kate, Leo: sustained outside speakers. */
        if (t >= 4500) set_row(9, true, 4500); else set_row(9, false, 0);
        if (t >= 9000) set_row(10, true, 9000); else set_row(10, false, 0);
        if (t >= 15000) set_row(11, true, 15000); else set_row(11, false, 0);
        return FAKE_ROSTER_COUNT < max_count ? FAKE_ROSTER_COUNT : max_count;
    }

    if (g_fake_scenario != FAKE_SCENARIO_ROTATING) {
        const fake_user_row *rows = g_fake_scenario == FAKE_SCENARIO_MORE
                                  ? g_fake_more_users : g_fake_example_users;
        int row_count = g_fake_scenario == FAKE_SCENARIO_MORE
                      ? (int)(sizeof(g_fake_more_users) / sizeof(g_fake_more_users[0]))
                      : (int)(sizeof(g_fake_example_users) / sizeof(g_fake_example_users[0]));
        int count = row_count < max_count ? row_count : max_count;
        for (int i = 0; i < count; i++) {
            user_ids[i] = (uint32_t)(100 + i);
            snprintf(names[i], 128, "%s", rows[i].name);
            states[i] = rows[i].state;
            if (activity_ms != NULL) {
                activity_ms[i] = now_ms > (uint64_t)(i + 1) * 1000ULL
                               ? now_ms - (uint64_t)(i + 1) * 1000ULL : 0;
            }
        }
        return count;
    }

    /* Simulate 0-3 speakers at a time */
    int count = (tick / 60) % 4;  /* changes every ~1s at 60fps */
    if (count > max_count) count = max_count;

    for (int i = 0; i < count; i++) {
        int idx = ((tick / 30) + i) % FAKE_COUNT;
        user_ids[i] = (uint32_t)(idx + 1);
        snprintf(names[i], 128, "%s", fake_names[idx]);
        /* Cycle through talking states */
        states[i] = ((tick / 20) + i) % 3 + 1;  /* 1,2,3 = talking,whisper,shout */
        if (activity_ms != NULL) {
            activity_ms[i] = now_ms > 5000 ? now_ms - 5000 : 1;
        }
    }
    return count;
}

/* ---- Entry point ---- */
int main(void) {
    printf("=== Mumble Speaking Users Overlay — Standalone Test ===\n");
    printf("Starting overlay window with fake data...\n");
    printf("Close the overlay window or press Ctrl+C to exit.\n\n");

    overlay_config_t cfg = overlay_config_default();
    /* Standalone: start at center-ish position */
    cfg.window_x      = 200;
    cfg.window_y      = 200;
    cfg.window_width  = 350;
    cfg.window_height = 400;

    char scenario[32];
    DWORD scenario_len = GetEnvironmentVariableA("OVERLAY_TEST_SCENARIO", scenario, sizeof(scenario));
    if (scenario_len > 0 && scenario_len < sizeof(scenario)) {
        if (_stricmp(scenario, "more") == 0) {
            g_fake_scenario = FAKE_SCENARIO_MORE;
        } else if (_stricmp(scenario, "example") == 0) {
            g_fake_scenario = FAKE_SCENARIO_EXAMPLE;
        } else if (_stricmp(scenario, "roster") == 0) {
            g_fake_scenario = FAKE_SCENARIO_ROSTER;
        } else if (_stricmp(scenario, "rotating") != 0) {
            printf("Unknown OVERLAY_TEST_SCENARIO '%s'; using rotating data.\n", scenario);
        }
    }

    char alpha_text[32];
    DWORD alpha_len = GetEnvironmentVariableA("OVERLAY_TEST_ALPHA", alpha_text, sizeof(alpha_text));
    if (alpha_len > 0 && alpha_len < sizeof(alpha_text)) {
        float alpha = (float)atof(alpha_text);
        if (alpha >= 0.0f && alpha <= 1.0f) cfg.alpha = alpha;
    }

    /* The standalone harness supplies fake server data, so mark it connected
     * to exercise the speaker list rather than the not-connected placeholder. */
    overlay_window_set_connected(true);
    int rc = render_thread_start(&cfg, fake_poll_speakers, NULL);
    if (rc != 0) {
        fprintf(stderr, "Failed to start render thread (code %d)\n", rc);
        return 1;
    }

    /* render_thread_start() returns before the new thread has finished window
     * initialisation. Wait briefly for it to enter the running state instead of
     * mistaking "not started yet" for "already closed". */
    DWORD start_tick = GetTickCount();
    while (!render_thread_is_running() && GetTickCount() - start_tick < 2000) {
        Sleep(10);
    }
    if (!render_thread_is_running()) {
        fprintf(stderr, "Render thread did not start successfully.\n");
        return 1;
    }

    HANDLE waker = NULL;
    char env_value[32];
    DWORD n = GetEnvironmentVariableA("OVERLAY_TEST_WAKE_MS", env_value, sizeof(env_value));
    if (n > 0 && n < sizeof(env_value)) {
        int interval_ms = atoi(env_value);
        if (interval_ms > 0) {
            waker = CreateThread(NULL, 0, fake_callback_waker,
                                 (void *)(uintptr_t)interval_ms, 0, NULL);
        }
    }

    n = GetEnvironmentVariableA("OVERLAY_TEST_RUN_MS", env_value, sizeof(env_value));
    if (n > 0 && n < sizeof(env_value)) {
        int run_ms = atoi(env_value);
        if (run_ms > 0) {
            Sleep((DWORD)run_ms);
            render_thread_stop();
        }
    }

    /* Default: wait until render thread exits (user closes window). */
    while (render_thread_is_running()) {
        Sleep(100);
    }

    if (waker != NULL) {
        InterlockedExchange(&g_fake_worker_stop, 1);
        WaitForSingleObject(waker, 2000);
        CloseHandle(waker);
    }

    printf("Overlay window closed. Goodbye! (polls=%ld callback_wakeups=%ld)\n",
           (long)InterlockedCompareExchange(&g_fake_poll_count, 0, 0),
           (long)InterlockedCompareExchange(&g_fake_wake_count, 0, 0));
    return 0;
}

#endif /* OVERLAY_STANDALONE_TEST */
