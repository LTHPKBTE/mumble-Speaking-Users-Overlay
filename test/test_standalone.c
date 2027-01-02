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
    FAKE_SCENARIO_ROSTER,
    FAKE_SCENARIO_LIFECYCLE
};
static fake_scenario g_fake_scenario = FAKE_SCENARIO_ROTATING;
static bool g_fake_manual_mode = false;

static const char *fake_scenario_name(fake_scenario scenario) {
    switch (scenario) {
        case FAKE_SCENARIO_MORE: return "more";
        case FAKE_SCENARIO_EXAMPLE: return "example";
        case FAKE_SCENARIO_ROSTER: return "roster";
        case FAKE_SCENARIO_LIFECYCLE: return "lifecycle";
        default: return "rotating";
    }
}

/* Real-time rotating roster: all eight users stay present, four active states
 * move to the next names every tick, and each row changes state in place. */
#define FAKE_ROTATE_INTERVAL_MS 800ULL

/* Scripted natural session. Users join and leave the fake server at the listed
 * times and switch between talking (1), whispering (2), shouting (3), locally
 * muted talking (4), and idle (0). One cycle repeats every 24 seconds. */
struct fake_lifecycle_episode {
    uint64_t start_ms;
    uint64_t end_ms;
    int state;
};
struct fake_lifecycle_user {
    const char *name;
    uint64_t join_ms;
    uint64_t leave_ms; /* 0: remains until the end of the cycle */
    const fake_lifecycle_episode *episodes;
    int episode_count;
};
#define FAKE_LIFECYCLE_PERIOD_MS 24000ULL
#define FAKE_LIFECYCLE_ARR(a) a, (int)(sizeof(a) / sizeof((a)[0]))
static const fake_lifecycle_episode g_life_alice[] = {
    { 300, 1100, 1 }, { 1100, 1700, 2 }, { 1700, 2200, 3 },
    { 8200, 9400, 4 }, { 15200, 16500, 1 }
};
static const fake_lifecycle_episode g_life_bob[] = {
    { 0, 900, 2 }, { 4200, 5200, 3 }, { 11200, 12600, 1 },
    { 18800, 20000, 4 }, { 22800, 23500, 1 }
};
static const fake_lifecycle_episode g_life_carol[] = {
    { 1500, 2600, 1 }, { 7000, 7900, 2 }, { 13200, 14300, 3 }, { 21200, 22200, 1 }
};
static const fake_lifecycle_episode g_life_dave[] = {
    { 2400, 3300, 1 }, { 3300, 3900, 2 }, { 6500, 7300, 4 }, { 8300, 9000, 3 }
};
static const fake_lifecycle_episode g_life_eve[] = {
    { 3500, 4500, 1 }, { 4500, 5200, 2 }, { 10300, 12000, 3 }
};
static const fake_lifecycle_episode g_life_frank[] = {
    { 6800, 7600, 4 }, { 8800, 10100, 1 }, { 14500, 15400, 2 }, { 15400, 16000, 3 }
};
static const fake_lifecycle_episode g_life_grace[] = {
    { 9800, 11100, 1 }, { 16200, 17500, 2 }, { 18300, 19000, 3 }
};
static const fake_lifecycle_episode g_life_henry[] = {
    { 12700, 13900, 4 }, { 17800, 19000, 1 }, { 22300, 23200, 2 }
};
static const fake_lifecycle_episode g_life_xiaoming[] = {
    { 14500, 15700, 1 }, { 15700, 16400, 3 }, { 20000, 21500, 2 }
};
static const fake_lifecycle_episode g_life_xiaohong[] = {
    { 17500, 18600, 2 }, { 20700, 21500, 4 }, { 23500, 23900, 1 }
};
static const fake_lifecycle_user g_fake_lifecycle_users[] = {
    { "Alice", 0, 0, FAKE_LIFECYCLE_ARR(g_life_alice) },
    { "Bob", 0, 0, FAKE_LIFECYCLE_ARR(g_life_bob) },
    { "Carol", 0, 0, FAKE_LIFECYCLE_ARR(g_life_carol) },
    { "Dave", 1800, 9000, FAKE_LIFECYCLE_ARR(g_life_dave) },
    { "Eve", 3500, 12000, FAKE_LIFECYCLE_ARR(g_life_eve) },
    { "Frank", 6500, 16000, FAKE_LIFECYCLE_ARR(g_life_frank) },
    { "Grace", 9500, 19000, FAKE_LIFECYCLE_ARR(g_life_grace) },
    { "Henry", 12500, 0, FAKE_LIFECYCLE_ARR(g_life_henry) },
    { "小明", 14500, 21500, FAKE_LIFECYCLE_ARR(g_life_xiaoming) },
    { "小红", 17500, 0, FAKE_LIFECYCLE_ARR(g_life_xiaohong) }
};
#define FAKE_LIFECYCLE_COUNT ((int)(sizeof(g_fake_lifecycle_users) / sizeof(g_fake_lifecycle_users[0])))

/* Optional runtime harness controls (environment variables or CLI, test-only):
 *   overlay_test.exe [rotating|lifecycle|more|example|roster] [--manual]
 *   --manual                 never auto-exit; keep the console open to stop it
 *   OVERLAY_TEST_RUN_MS      stop automatically after this many milliseconds
 *   OVERLAY_TEST_WAKE_MS     override callbacks with a fixed wake interval
 *   OVERLAY_TEST_DEADLINE_MS arm one next-deadline wake after this delay
 *   OVERLAY_TEST_SCENARIO    rotating (default), lifecycle, more, example, roster
 *   OVERLAY_TEST_ALPHA       override window background opacity (0.0-1.0)
 *   OVERLAY_TEST_REBUILD_MS  rebuild fonts/style after this delay (harness hook)
 *   OVERLAY_TEST_SCALE       new user scale for the rebuild check
 *   OVERLAY_TEST_TRACE       print poll/wake timestamps
 *   OVERLAY_TEST_ORDER_TRACE include rendered row states in the trace
 *   OVERLAY_TEST_UI_TRACE    print Settings control rectangles for UI scripts
 *   OVERLAY_TEST_USE_SAVED_CONFIG  ignore cfg overrides and load the saved profile
 * Rotating and lifecycle schedule callback wake-ups only at state transitions.
 * The harness prints how many polls and callback wake-ups occurred on exit. */
static volatile LONG g_fake_poll_count = 0;
static volatile LONG g_fake_wake_count = 0;
static volatile LONG g_fake_worker_stop = 0;
static bool          g_fake_deadline_parsed = false;
static uint64_t      g_fake_deadline_until_ms = 0;
static volatile LONG64 g_fake_script_start_ms = 0;
static bool          g_fake_trace_enabled = false;

static uint64_t fake_script_start_value(void) {
    return (uint64_t)InterlockedCompareExchange64(&g_fake_script_start_ms, 0, 0);
}

static uint64_t fake_script_start_ms(uint64_t now_ms) {
    if (fake_script_start_value() == 0) {
        InterlockedCompareExchange64(&g_fake_script_start_ms, (LONG64)now_ms, 0);
    }
    return fake_script_start_value();
}

static int fake_rotating_poll(uint64_t now_ms, uint32_t *user_ids, char (*names)[128],
                              int *states, uint64_t *activity_ms, int max_count) {
    uint64_t start = fake_script_start_ms(now_ms);
    uint64_t elapsed = now_ms >= start ? now_ms - start : 0;
    uint64_t phase = (elapsed / FAKE_ROTATE_INTERVAL_MS) % 8;
    uint64_t cycle_base = start + (elapsed / (FAKE_ROTATE_INTERVAL_MS * 8)) * FAKE_ROTATE_INTERVAL_MS * 8;
    int count = FAKE_COUNT < (size_t)max_count ? (int)FAKE_COUNT : max_count;
    for (int i = 0; i < count; i++) {
        int state = 0;
        if ((uint64_t)i == phase) state = 1;
        else if ((uint64_t)i == (phase + 2) % 8) state = 2;
        else if ((uint64_t)i == (phase + 4) % 8) state = 3;
        else if ((uint64_t)i == (phase + 6) % 8) state = 4;
        user_ids[i] = (uint32_t)(i + 1);
        snprintf(names[i], 128, "%s", fake_names[i]);
        states[i] = state;
        if (activity_ms != NULL) activity_ms[i] = state != 0 ? cycle_base + phase * FAKE_ROTATE_INTERVAL_MS : 0;
    }
    return count;
}

static int fake_lifecycle_poll(uint64_t now_ms, uint32_t *user_ids, char (*names)[128],
                               int *states, uint64_t *activity_ms, int max_count) {
    uint64_t start = fake_script_start_ms(now_ms);
    uint64_t elapsed = now_ms >= start ? now_ms - start : 0;
    uint64_t cycle_base = start + (elapsed / FAKE_LIFECYCLE_PERIOD_MS) * FAKE_LIFECYCLE_PERIOD_MS;
    uint64_t t = elapsed % FAKE_LIFECYCLE_PERIOD_MS;
    int count = 0;
    for (int i = 0; i < FAKE_LIFECYCLE_COUNT && count < max_count; i++) {
        const fake_lifecycle_user &user = g_fake_lifecycle_users[i];
        if (t < user.join_ms) continue;
        if (user.leave_ms != 0 && t >= user.leave_ms) continue;
        int state = 0;
        uint64_t activity = 0;
        for (int e = 0; e < user.episode_count; e++) {
            const fake_lifecycle_episode &ep = user.episodes[e];
            if (t < ep.start_ms) break;
            if (t < ep.end_ms) {
                state = ep.state;
                activity = cycle_base + ep.start_ms;
                break;
            }
            activity = cycle_base + ep.end_ms; /* latest stop for a passive user */
        }
        user_ids[count] = (uint32_t)(201 + i);
        snprintf(names[count], 128, "%s", user.name);
        states[count] = state;
        if (activity_ms != NULL) activity_ms[count] = activity;
        count++;
    }
    return count;
}

/* Next scheduled transition for the real-time scripted scenarios. Returns false
 * for static scenarios and when a fixed wake interval overrides scripting. */
static bool fake_next_script_event_ms(uint64_t now_ms, uint64_t *deadline_ms) {
    uint64_t start = fake_script_start_value();
    if (start == 0) return false;
    if (g_fake_scenario == FAKE_SCENARIO_ROTATING) {
        uint64_t elapsed = now_ms >= start ? now_ms - start : 0;
        uint64_t next = elapsed / FAKE_ROTATE_INTERVAL_MS * FAKE_ROTATE_INTERVAL_MS + FAKE_ROTATE_INTERVAL_MS;
        *deadline_ms = start + next;
        return true;
    }
    if (g_fake_scenario == FAKE_SCENARIO_LIFECYCLE) {
        uint64_t elapsed = now_ms >= start ? now_ms - start : 0;
        uint64_t cycle_base = start + (elapsed / FAKE_LIFECYCLE_PERIOD_MS) * FAKE_LIFECYCLE_PERIOD_MS;
        uint64_t rel = elapsed % FAKE_LIFECYCLE_PERIOD_MS;
        uint64_t next = FAKE_LIFECYCLE_PERIOD_MS;
        auto consider = [&](uint64_t event_ms) {
            if (event_ms > rel && event_ms < next) next = event_ms;
        };
        for (int i = 0; i < FAKE_LIFECYCLE_COUNT; i++) {
            const fake_lifecycle_user &user = g_fake_lifecycle_users[i];
            consider(user.join_ms);
            if (user.leave_ms != 0) consider(user.leave_ms);
            for (int e = 0; e < user.episode_count; e++) {
                consider(user.episodes[e].start_ms);
                consider(user.episodes[e].end_ms);
            }
        }
        *deadline_ms = cycle_base + next;
        return true;
    }
    return false;
}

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

/* Event-shaped callbacks for rotating/lifecycle: sleep until the next actual
 * state transition, then wake the renderer once. No periodic polling is used. */
static DWORD WINAPI fake_script_waker(void *arg) {
    (void)arg;
    uint64_t deadline = 0;
    while (InterlockedCompareExchange(&g_fake_worker_stop, 0, 0) == 0) {
        if (fake_script_start_value() == 0) {
            Sleep(1);
            continue;
        }
        uint64_t now = monotonic_now_ms();
        if (deadline == 0) {
            if (!fake_next_script_event_ms(now, &deadline)) {
                Sleep(1);
                continue;
            }
        }
        if (deadline > now) {
            uint64_t wait = deadline - now;
            Sleep((DWORD)(wait > 20 ? 20 : wait));
            continue;
        }
        if (InterlockedCompareExchange(&g_fake_worker_stop, 0, 0) != 0) break;
        InterlockedIncrement(&g_fake_wake_count);
        if (g_fake_trace_enabled) {
            printf("[fake wake]  t=%llu due=%llu\n",
                   (unsigned long long)now, (unsigned long long)deadline);
            fflush(stdout);
        }
        overlay_window_request_redraw();
        deadline = 0; /* compute the next transition after this observation */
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
    if (g_fake_trace_enabled) {
        printf("[fake poll]  t=%llu\n", (unsigned long long)monotonic_now_ms());
        fflush(stdout);
    }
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
    if (g_fake_scenario == FAKE_SCENARIO_ROTATING) {
        return fake_rotating_poll(now_ms, user_ids, names, states, activity_ms, max_count);
    }
    if (g_fake_scenario == FAKE_SCENARIO_LIFECYCLE) {
        return fake_lifecycle_poll(now_ms, user_ids, names, states, activity_ms, max_count);
    }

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

/* ---- Entry point ---- */
static bool fake_parse_scenario(const char *name, fake_scenario *out) {
    if (_stricmp(name, "rotating") == 0 || _stricmp(name, "rotate") == 0) {
        *out = FAKE_SCENARIO_ROTATING;
    } else if (_stricmp(name, "lifecycle") == 0 || _stricmp(name, "join-leave") == 0) {
        *out = FAKE_SCENARIO_LIFECYCLE;
    } else if (_stricmp(name, "more") == 0) {
        *out = FAKE_SCENARIO_MORE;
    } else if (_stricmp(name, "example") == 0) {
        *out = FAKE_SCENARIO_EXAMPLE;
    } else if (_stricmp(name, "roster") == 0) {
        *out = FAKE_SCENARIO_ROSTER;
    } else {
        return false;
    }
    return true;
}

static void fake_print_usage(const char *exe) {
    printf("Usage: %s [rotating|lifecycle|more|example|roster] [--manual]\n", exe);
    printf("  lifecycle  real-time joins, leaves and state changes (24 s loop)\n");
    printf("  rotating   eight users whose active states rotate every 800 ms\n");
    printf("  more       14 users with --- More --- and all display states\n");
    printf("  --manual   never auto-exit; keep the console open to stop it\n");
}

int main(int argc, char **argv) {
    overlay_config_t cfg = overlay_config_default();
    /* Standalone: start at center-ish position */
    cfg.window_x      = 200;
    cfg.window_y      = 200;
    cfg.window_width  = 350;
    cfg.window_height = 400;

    char scenario[32];
    DWORD scenario_len = GetEnvironmentVariableA("OVERLAY_TEST_SCENARIO", scenario, sizeof(scenario));
    if (scenario_len > 0 && scenario_len < sizeof(scenario)) {
        fake_scenario parsed = g_fake_scenario;
        if (fake_parse_scenario(scenario, &parsed)) g_fake_scenario = parsed;
        else printf("Unknown OVERLAY_TEST_SCENARIO '%s'; using rotating data.\n", scenario);
    }
    for (int i = 1; i < argc; i++) {
        if (_stricmp(argv[i], "--manual") == 0) {
            g_fake_manual_mode = true;
        } else if (_stricmp(argv[i], "--help") == 0 || _stricmp(argv[i], "-h") == 0) {
            fake_print_usage(argv[0]);
            return 0;
        } else {
            fake_scenario parsed = g_fake_scenario;
            if (fake_parse_scenario(argv[i], &parsed)) {
                g_fake_scenario = parsed;
            } else {
                printf("Unknown argument '%s'.\n", argv[i]);
                fake_print_usage(argv[0]);
                return 2;
            }
        }
    }
    char trace_value[8];
    g_fake_trace_enabled = GetEnvironmentVariableA("OVERLAY_TEST_TRACE", trace_value, sizeof(trace_value)) > 0;

    printf("=== Mumble Speaking Users Overlay — Standalone Test ===\n");
    printf("Scenario: %s\n", fake_scenario_name(g_fake_scenario));
    if (g_fake_manual_mode) {
        printf("Manual test mode: this run does NOT end automatically.\n");
        printf("Keep this console window open. Press Ctrl+C or close this console to stop the test.\n");
        printf("Clicking the overlay X only hides it. Do not launch manual mode hidden or without a console.\n\n");
    } else {
        printf("Automatic test mode: stops after OVERLAY_TEST_RUN_MS when set, or press Ctrl+C.\n\n");
    }
    fflush(stdout);

    char alpha_text[32];
    DWORD alpha_len = GetEnvironmentVariableA("OVERLAY_TEST_ALPHA", alpha_text, sizeof(alpha_text));
    if (alpha_len > 0 && alpha_len < sizeof(alpha_text)) {
        float alpha = (float)atof(alpha_text);
        if (alpha >= 0.0f && alpha <= 1.0f) cfg.alpha = alpha;
    }

    /* The standalone harness supplies fake server data, so mark it connected
     * to exercise the speaker list rather than the not-connected placeholder. */
    overlay_window_set_connected(true);
    char saved_value[8];
    bool use_saved_config = GetEnvironmentVariableA("OVERLAY_TEST_USE_SAVED_CONFIG", saved_value, sizeof(saved_value)) > 0;
    int rc = render_thread_start(use_saved_config ? NULL : &cfg, fake_poll_speakers, NULL);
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
    int interval_ms = (n > 0 && n < sizeof(env_value)) ? atoi(env_value) : 0;
    if (interval_ms <= 0 && g_fake_scenario == FAKE_SCENARIO_ROSTER) {
        interval_ms = 20; /* roster keeps its fine-grained inspection-hold timing */
    }
    if (interval_ms > 0) {
        waker = CreateThread(NULL, 0, fake_callback_waker,
                             (void *)(uintptr_t)interval_ms, 0, NULL);
    } else if (g_fake_scenario == FAKE_SCENARIO_ROTATING
               || g_fake_scenario == FAKE_SCENARIO_LIFECYCLE) {
        waker = CreateThread(NULL, 0, fake_script_waker, NULL, 0, NULL);
    }
    if (g_fake_trace_enabled) {
        printf("[fake harness] waker=%p mode=%s\n", (void *)waker,
               interval_ms > 0 ? "interval" : "scripted");
        fflush(stdout);
    }

    n = GetEnvironmentVariableA("OVERLAY_TEST_RUN_MS", env_value, sizeof(env_value));
    int run_ms = (n > 0 && n < sizeof(env_value)) ? atoi(env_value) : 0;
    if (!g_fake_manual_mode && run_ms > 0) {
        Sleep((DWORD)run_ms);
        render_thread_stop();
    }

    /* Automatic runs without RUN_MS and manual runs stay alive until the
     * console is interrupted or the process is otherwise stopped. */
    while (render_thread_is_running()) {
        Sleep(100);
    }

    if (waker != NULL) {
        InterlockedExchange(&g_fake_worker_stop, 1);
        WaitForSingleObject(waker, 2000);
        CloseHandle(waker);
    }

    printf("Overlay test stopped. Goodbye! (polls=%ld callback_wakeups=%ld)\n",
           (long)InterlockedCompareExchange(&g_fake_poll_count, 0, 0),
           (long)InterlockedCompareExchange(&g_fake_wake_count, 0, 0));
    return 0;
}

#endif /* OVERLAY_STANDALONE_TEST */
