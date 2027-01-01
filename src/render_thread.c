/*
 * render_thread.c — Implementation
 *
 * A single render thread runs overlay_window_frame() until signalled to stop.
 * Uses platform atomics for the running/stop flags since Mumble callbacks
 * may arrive from different threads.
 */

#include "render_thread.h"

#include <stdlib.h>
#include <string.h>

#include <windows.h>
typedef HANDLE thread_handle_t;
#define THREAD_RETURN DWORD WINAPI
#define THREAD_EXIT(code) return (code)

/* ---- Atomic helpers ---- */
/* Use Interlocked* on Windows */
enum {
    RENDER_IDLE = 0,
    RENDER_STARTING = 1,
    RENDER_RUNNING = 2
};
static LONG g_state     = RENDER_IDLE;
static LONG g_stop_flag = 0;
#define ATOMIC_SET(dst, val)  InterlockedExchange(&(dst), (LONG)(val))
#define ATOMIC_GET(src)       InterlockedCompareExchange(&(src), 0, 0)

/* ---- Internal state ---- */
static thread_handle_t g_render_thread = NULL;

/* ---- Context passed to render thread ---- */
typedef struct {
    overlay_config_t          config;
    bool                      use_saved_config;  /* If true, pass NULL to overlay_window_init */
    overlay_poll_speakers_fn  poll_fn;
    void                     *userdata;
} render_thread_data_t;

/* ---- Thread entry point ---- */
static THREAD_RETURN render_thread_proc(void *arg) {
    render_thread_data_t *data = (render_thread_data_t *)arg;

    int rc = overlay_window_init(data->use_saved_config ? NULL : &data->config);
    if (rc != OW_OK) {
        free(data);
        ATOMIC_SET(g_state, RENDER_IDLE);
        THREAD_EXIT(1);
    }

    ATOMIC_SET(g_state, RENDER_RUNNING);

    while (!ATOMIC_GET(g_stop_flag)) {
        bool keep_going = overlay_window_frame(data->poll_fn, data->userdata);
        if (!keep_going) {
            break;
        }
    }

    overlay_window_shutdown();
    free(data);
    ATOMIC_SET(g_state, RENDER_IDLE);
    THREAD_EXIT(0);
}

/* ---- Public API ---- */

int render_thread_start(const overlay_config_t *cfg,
                        overlay_poll_speakers_fn poll, void *userdata) {
    /* Claim the starting state synchronously so a second call during window
     * initialisation cannot spawn another render thread. */
    if (InterlockedCompareExchange(&g_state, RENDER_STARTING, RENDER_IDLE) != RENDER_IDLE) {
        return -1;  /* already starting or running */
    }

    /* A previous initialisation may have failed, leaving a finished handle. */
    if (g_render_thread != NULL) {
        if (WaitForSingleObject(g_render_thread, 100) == WAIT_OBJECT_0) {
            CloseHandle(g_render_thread);
            g_render_thread = NULL;
        } else {
            ATOMIC_SET(g_state, RENDER_IDLE);
            return -1;
        }
    }

    render_thread_data_t *data =
        (render_thread_data_t *)malloc(sizeof(render_thread_data_t));
    if (data == NULL) {
        ATOMIC_SET(g_state, RENDER_IDLE);
        return -2;
    }
    /* If cfg is NULL, tell overlay_window_init to use saved config from disk */
    if (cfg != NULL) {
        data->config = *cfg;
        data->use_saved_config = false;
    } else {
        memset(&data->config, 0, sizeof(data->config));
        data->use_saved_config = true;
    }
    data->poll_fn  = poll;
    data->userdata = userdata;

    ATOMIC_SET(g_stop_flag, false);

    g_render_thread = CreateThread(NULL, 0, render_thread_proc, data, 0, NULL);
    if (g_render_thread == NULL) {
        free(data);
        ATOMIC_SET(g_state, RENDER_IDLE);
        return -3;
    }

    return 0;
}

void render_thread_stop(void) {
    if (g_render_thread == NULL) {
        return;  /* never started, or already joined */
    }

    /* Works in both STARTING and RUNNING states. If startup is still in
     * progress, the worker observes the stop flag as soon as init returns. */
    ATOMIC_SET(g_stop_flag, true);
    /* The event-driven loop may be suspended with no pending messages. */
    overlay_window_request_redraw();

    if (WaitForSingleObject(g_render_thread, 5000) == WAIT_OBJECT_0) {
        CloseHandle(g_render_thread);
        g_render_thread = NULL;
        ATOMIC_SET(g_state, RENDER_IDLE);
    }
}

bool render_thread_is_running(void) {
    return ATOMIC_GET(g_state) == RENDER_RUNNING;
}

bool render_thread_is_active(void) {
    return ATOMIC_GET(g_state) != RENDER_IDLE;
}
