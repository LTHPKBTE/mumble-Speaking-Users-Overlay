/*
 * overlay_window.c — GLFW + Dear ImGui overlay window implementation
 *
 * Creates a floating overlay with:
 *   - Transparency control (alpha slider)
 *   - Optional mouse passthrough
 *   - Always-on-top
 *   - Live list of currently speaking users
 *   - System language detection for UI strings
 *
 * Uses Dear ImGui C++ API directly.
 */

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"

#include <GLFW/glfw3.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>

#include <windows.h>
#include <mmsystem.h>    /* timeBeginPeriod / timeEndPeriod for fallback timer */
#pragma comment(lib, "winmm.lib")

#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

/* ---- Overlay internal header ---- */
#include "overlay_window.h"

/* Forward-declare wrapper stats (don't include glfw_attrib_wrapper.h — its macro
 * would redirect glfwSetWindowAttrib in apply_config_to_window()). */
bool OverlayGlfwAttribGetStats(long long *out_skipped, long long *out_passed);

/* ========================================================================
 * Log callback — set by plugin.c to forward messages to Mumble
 * ======================================================================== */
static overlay_log_fn g_log_fn = NULL;

void overlay_window_set_log_callback(overlay_log_fn fn) {
    g_log_fn = fn;
}

#define OW_LOG(msg) do { \
    fprintf(stderr, "[overlay] %s\n", msg); \
    if (g_log_fn) g_log_fn(msg); \
} while(0)

#define OW_LOGF(fmt, ...) do { \
    char _ow_buf[512]; \
    snprintf(_ow_buf, sizeof(_ow_buf), fmt, __VA_ARGS__); \
    fprintf(stderr, "[overlay] %s\n", _ow_buf); \
    if (g_log_fn) g_log_fn(_ow_buf); \
} while(0)

/* ========================================================================
 * Localisation: detect system language
 * ======================================================================== */
static int g_lang_is_chinese = 0;

static void detect_system_language(void) {
    LANGID langID = GetUserDefaultUILanguage();
    WORD primary  = PRIMARYLANGID(langID);
    g_lang_is_chinese = (primary == LANG_CHINESE
                         || primary == LANG_CHINESE_SIMPLIFIED
                         || primary == LANG_CHINESE_TRADITIONAL);
}

#define LOC(chinese, english)  (g_lang_is_chinese ? (chinese) : (english))

/* Shared UI strings. Keeping one definition per label means wording changes
 * happen in one place and the renderer/layout code reuse the same string. */
static const char *ui_text_title(void) {
    return LOC("说话列表", "Speaking Users");
}

static const char *ui_text_settings(void) {
    return LOC("设置", "Settings");
}

static const char *ui_text_nobody(void) {
    return LOC("当前没人说话...", "Nobody is speaking...");
}

static const char *ui_text_status(int state) {
    switch (state) {
        case 1: return LOC("说话", "Talking");
        case 2: return LOC("密语", "Whisper");
        case 3: return LOC("喊话", "Shout");
        case 4: return LOC("静音说话", "Muted");
        default: return LOC("空闲", "Idle");
    }
}

static const char *ui_text_more(void) {
    return LOC("--- 更多 ---", "--- More ---");
}

/* ========================================================================
 * Internal state
 * ======================================================================== */
static GLFWwindow      *g_window         = NULL;
static overlay_config_t g_config;
static bool             g_settings_open  = false;
static bool             g_first_frame    = true;
static bool             g_window_hidden  = false;   /* user clicked close */
static bool             g_user_hid_window = false;  /* true when user clicked X */
static bool             g_user_saw_speaking_after_hide = false;

/* ---- Request flags (set from Mumble main thread, consumed by render thread) ---- */
static volatile bool    g_request_show          = false;
static volatile bool    g_request_reset_position = false;

/* ---- Display change flag (set by WM_DISPLAYCHANGE in window proc) ---- */
static volatile bool    g_display_changed       = false;

/* ---- RegisterHotKey conflict flag — triggers settings auto-popup on first frame ---- */
static volatile bool    g_hotkey_conflict_on_init = false;

/* ---- Legacy VSync flag — old config had VSync on; force off + warn on first frame ---- */
static volatile bool    g_vsync_legacy_warning    = false;
static bool             g_was_legacy_upgrade      = false;  /* persists after popup, for UI warning */

/* ---- Optimization: cached values to avoid redundant work ---- */
static bool   g_last_topmost     = true;    /* last always_on_top for viewport mgmt */

/* ---- User list scrolling / activity state ---- */
static double  g_last_mouse_activity_time = 0.0; /* ImGui::GetTime() of last hover/scroll */
static bool    g_scrolled_by_user         = false; /* user manually scrolled */
static float   g_last_scroll_y            = 0.0f;  /* last known scroll position */

/* ---- Drag state (smooth window dragging) ---- */
static bool    g_drag_active  = false;
static int     g_drag_win_x   = 0;
static int     g_drag_win_y   = 0;
static float   g_drag_mouse_x = 0.0f;
static float   g_drag_mouse_y = 0.0f;

/* ---- Height auto-sizing ---- */
static int     g_last_content_h = 0;

/* ---- Debug FPS periodic logging ---- */
static double  g_last_fps_log_time = 0.0;

/* ---- Per-frame profiling (always active, only logged when debug_show_fps is on) ---- */
#define PROF_SAMPLES 5
static LARGE_INTEGER g_prof_freq;
static LARGE_INTEGER g_prof_t0;
static LARGE_INTEGER g_prof_t1[PROF_SAMPLES];
static int           g_prof_idx = 0;
static void prof_tick(void) {
    if (g_prof_idx < PROF_SAMPLES) {
        QueryPerformanceCounter(&g_prof_t1[g_prof_idx]);
        g_prof_idx++;
    }
}
/* Always reset at frame start — QPC is ~20 ns, negligible overhead. */
#define PROF_BEGIN() do { g_prof_idx = 0; QueryPerformanceCounter(&g_prof_t0); } while(0)
#define PROF_TICK() prof_tick()

/* ---- High-resolution waitable timer (replaces Sleep + timeBeginPeriod) ---- */
static HANDLE  g_frame_timer = NULL;
static bool    g_using_time_period = false;  /* true if fallback timer needed timeBeginPeriod */
static void cleanup_time_period(void);  /* forward decl — defined near shutdown */

/* ---- Current effective target interval (determined each frame from priority rules) ---- */
static double  g_frame_target_interval = 0.0;
static double  g_last_frame_time       = 0.0;

/* ---- Global hotkeys: RegisterHotKey ---- */
#define HOTKEY_ID_TOGGLE         100
#define HOTKEY_ID_SHOW           101
#define HOTKEY_ID_TOGGLE_STAGING 102
#define HOTKEY_ID_SHOW_STAGING   103

#define HOTKEY_SLOT_TOGGLE 0
#define HOTKEY_SLOT_SHOW   1
#define HOTKEY_SLOT_COUNT  2

/* Candidate validation result (also used by the settings capture UI). */
typedef enum {
    HOTKEY_CANDIDATE_OK = 0,
    HOTKEY_CANDIDATE_UNSUPPORTED_KEY,
    HOTKEY_CANDIDATE_F12_RESERVED,
    HOTKEY_CANDIDATE_NEEDS_MODIFIER,
    HOTKEY_CANDIDATE_WIN_RESERVED,
    HOTKEY_CANDIDATE_DUPLICATE
} hotkey_candidate_result_t;

/* Runtime registration state, one entry per logical slot. The Win32 ID that
 * actually owns the registered hotkey may be either its canonical or staging
 * ID, depending on how many successful swaps that slot has performed. */
typedef struct {
    bool     registered;
    int      current_id;
    DWORD    last_error;       /* GetLastError from a failed registration, or 0 */
    bool     rejected_policy;  /* stored binding violates key/modifier policy */
} hotkey_runtime_t;

static hotkey_runtime_t g_hotkey_runtime[HOTKEY_SLOT_COUNT] = {
    { false, HOTKEY_ID_TOGGLE, 0, false },
    { false, HOTKEY_ID_SHOW,   0, false }
};
static const int g_hotkey_canonical_id[HOTKEY_SLOT_COUNT] = { HOTKEY_ID_TOGGLE, HOTKEY_ID_SHOW };
static const int g_hotkey_staging_id[HOTKEY_SLOT_COUNT]   = { HOTKEY_ID_TOGGLE_STAGING, HOTKEY_ID_SHOW_STAGING };

static volatile LONG g_hotkey_toggle_passthrough = 0;
static volatile LONG g_hotkey_show_window        = 0;

/* WNDPROC for subclassing */
static WNDPROC g_prev_wndproc       = NULL;

/* ---- Forward declarations ---- */
static LRESULT CALLBACK overlay_window_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
static void apply_config_to_window(void);
static void on_window_close(GLFWwindow *win);
static void register_all_hotkeys(void);
static void unregister_all_hotkeys(void);

static float clamp01f(float v);
static ImVec4 with_text_alpha(ImVec4 color);

/* ========================================================================
 * Font: load CJK glyphs for Chinese / Japanese / Korean
 * ======================================================================== */
static void load_cjk_font(void) {
    ImGuiIO& io = ImGui::GetIO();

    /* List of candidate CJK font paths (tried in order) */
    static const char *candidates[] = {
        "C:/Windows/Fonts/msyh.ttc",       /* Microsoft YaHei */
        "C:/Windows/Fonts/msyhbd.ttc",     /* Microsoft YaHei Bold */
        "C:/Windows/Fonts/simhei.ttf",     /* SimHei */
        "C:/Windows/Fonts/simsun.ttc",     /* SimSun */
        "C:/Windows/Fonts/yahei.ttf",      /* alternative */
        NULL
    };

    /* First, ensure default font is loaded so we have ASCII glyphs */
    io.Fonts->AddFontDefault();

    ImFontConfig config;
    config.MergeMode   = true;
    config.FontDataOwnedByAtlas = false;
    /* Slightly reduced glyph ranges to keep atlas size manageable */
    static const ImWchar ranges[] = {
        0x0020, 0x00FF,   /* Basic Latin + Latin-1 Supplement */
        0x0100, 0x024F,   /* Latin Extended-A/B */
        0x2000, 0x206F,   /* General Punctuation */
        0x3000, 0x30FF,   /* CJK Symbols, Hiragana, Katakana */
        0x4E00, 0x9FFF,   /* CJK Unified Ideographs */
        0xFF00, 0xFFEF,   /* Fullwidth forms */
        0
    };

    for (int i = 0; candidates[i] != NULL; i++) {
        ImFont *font = io.Fonts->AddFontFromFileTTF(candidates[i], 16.0f, &config, ranges);
        if (font != NULL) {
            OW_LOGF("Loaded CJK font: %s", candidates[i]);
            return; /* success */
        }
    }

    /* No CJK font found – not a fatal error; non-ASCII will show as fallback */
    OW_LOG("No CJK font found, non-ASCII glyphs unavailable");
}

/* ========================================================================
 * Global hotkeys — RegisterHotKey
 * ======================================================================== */

/* Only Ctrl/Alt/Shift are accepted as user-selectable modifiers. */
static int normalize_hotkey_mods(int mods) {
    return mods & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN);
}

static bool hotkey_mods_policy_valid(int mods) {
    mods = normalize_hotkey_mods(mods);
    if (mods & MOD_WIN) return false; /* reserved by the operating system */
    return (mods & (MOD_ALT | MOD_CONTROL | MOD_SHIFT)) != 0;
}

static hotkey_candidate_result_t validate_hotkey_candidate(int vk, int mods,
                                                            int other_vk, int other_mods) {
    if (vk == 0) return HOTKEY_CANDIDATE_UNSUPPORTED_KEY;
    if (vk == VK_F12) return HOTKEY_CANDIDATE_F12_RESERVED;
    mods = normalize_hotkey_mods(mods);
    if (mods & MOD_WIN) return HOTKEY_CANDIDATE_WIN_RESERVED;
    if (!(mods & (MOD_ALT | MOD_CONTROL | MOD_SHIFT))) return HOTKEY_CANDIDATE_NEEDS_MODIFIER;
    if (other_vk != 0 && vk == other_vk
        && mods == normalize_hotkey_mods(other_mods)) return HOTKEY_CANDIDATE_DUPLICATE;
    return HOTKEY_CANDIDATE_OK;
}

static const char *hotkey_candidate_error_text(hotkey_candidate_result_t result) {
    switch (result) {
        case HOTKEY_CANDIDATE_UNSUPPORTED_KEY:
            return LOC("不支持的按键。请换一个键。", "Unsupported key. Press another key.");
        case HOTKEY_CANDIDATE_F12_RESERVED:
            return LOC("F12 保留给调试器，请换一个键。", "F12 is reserved for the debugger; choose another key.");
        case HOTKEY_CANDIDATE_NEEDS_MODIFIER:
            return LOC("快捷键必须包含 Ctrl、Alt、Shift 之一。",
                       "A hotkey must include at least one of Ctrl, Alt, or Shift.");
        case HOTKEY_CANDIDATE_WIN_RESERVED:
            return LOC("包含 Windows 键的组合由系统保留，请换一个组合。",
                       "Combinations that include the Windows key are reserved by the OS; choose another combination.");
        case HOTKEY_CANDIDATE_DUPLICATE:
            return LOC("该组合已用于插件的另一个快捷键。",
                       "That combination is already assigned to the plugin's other hotkey.");
        default:
            return "";
    }
}

/* User-facing explanation for a Windows hotkey registration error. Codes and
 * meanings follow Microsoft's English System Error Codes / RegisterHotKey docs.
 * Raw API names and diagnostic detail stay in the technical log. */
static const char *hotkey_error_reason(DWORD error) {
    switch (error) {
        case ERROR_HOTKEY_ALREADY_REGISTERED:
            return LOC("此快捷键已被其他程序占用", "This hotkey is already in use by another program");
        case ERROR_ACCESS_DENIED:
            return LOC("系统拒绝注册此快捷键", "Windows refused to register this hotkey");
        case ERROR_INVALID_PARAMETER:
            return LOC("不支持此快捷键组合", "This hotkey combination is not supported");
        case ERROR_NOT_ENOUGH_MEMORY:
            return LOC("系统资源不足，暂时无法注册快捷键", "Windows does not have enough resources to register this hotkey right now");
        default:
            return LOC("系统暂时无法注册此快捷键", "Windows could not register this hotkey");
    }
}

/* Convert a Win32 VK + modifiers to a RegisterHotKey call. MOD_NOREPEAT
 * prevents the hotkey from auto-repeating while held. Caller supplies the ID
 * so a candidate can be tried without disturbing the currently active slot. */
static bool register_one_hotkey(HWND hwnd, int id, int vk, int mods, DWORD *error_out) {
    if (error_out != NULL) *error_out = 0;
    if (hwnd == NULL) {
        if (error_out != NULL) *error_out = ERROR_INVALID_WINDOW_HANDLE;
        return false;
    }
    if (vk == 0) {
        if (error_out != NULL) *error_out = ERROR_INVALID_PARAMETER;
        return false;
    }
    UINT fsModifiers = (UINT)normalize_hotkey_mods(mods) | MOD_NOREPEAT;
    if (RegisterHotKey(hwnd, (int)id, fsModifiers, (UINT)vk) != 0) {
        return true;
    }
    if (error_out != NULL) *error_out = GetLastError();
    return false;
}

static void log_hotkey_failure(int slot, const char *reason, DWORD error) {
    OW_LOGF("Hotkey slot %s registration failed (%s, error=%lu)",
            slot == HOTKEY_SLOT_TOGGLE ? "TogglePassthrough" : "ShowWindow",
            reason, (unsigned long)error);
}

/* Register one slot during initialisation/reset. No old registration is
 * touched; the canonical ID is used when the slot has no active registration. */
static bool register_hotkey_slot(int slot) {
    hotkey_runtime_t *rt = &g_hotkey_runtime[slot];
    int vk   = slot == HOTKEY_SLOT_TOGGLE ? g_config.hotkey_toggle_vk : g_config.hotkey_show_vk;
    int mods = slot == HOTKEY_SLOT_TOGGLE ? g_config.hotkey_toggle_mods : g_config.hotkey_show_mods;

    rt->registered = false;
    rt->last_error = 0;
    rt->rejected_policy = false;
    rt->current_id = g_hotkey_canonical_id[slot];

    if (vk == 0) {
        OW_LOGF("Hotkey slot %s is unbound",
                slot == HOTKEY_SLOT_TOGGLE ? "TogglePassthrough" : "ShowWindow");
        return false;
    }
    if (!hotkey_mods_policy_valid(mods)) {
        rt->rejected_policy = true;
        log_hotkey_failure(slot, "key/modifier policy", ERROR_INVALID_PARAMETER);
        return false;
    }

    HWND hwnd = g_window != NULL ? glfwGetWin32Window(g_window) : NULL;
    DWORD err = 0;
    int candidate = rt->current_id;
    if (!register_one_hotkey(hwnd, candidate, vk, mods, &err)) {
        rt->last_error = err;
        log_hotkey_failure(slot, "RegisterHotKey", err);
        return false;
    }
    rt->registered = true;
    return true;
}

static void register_all_hotkeys(void) {
    if (g_window == NULL) return;
    if (glfwGetWin32Window(g_window) == NULL) return;
    for (int slot = 0; slot < HOTKEY_SLOT_COUNT; slot++) {
        register_hotkey_slot(slot);
    }
}

static void unregister_all_hotkeys(void) {
    if (g_window != NULL) {
        HWND hwnd = glfwGetWin32Window(g_window);
        if (hwnd != NULL) {
            for (int slot = 0; slot < HOTKEY_SLOT_COUNT; slot++) {
                UnregisterHotKey(hwnd, g_hotkey_canonical_id[slot]);
                UnregisterHotKey(hwnd, g_hotkey_staging_id[slot]);
            }
        }
    }
    for (int slot = 0; slot < HOTKEY_SLOT_COUNT; slot++) {
        g_hotkey_runtime[slot].registered = false;
        g_hotkey_runtime[slot].current_id = g_hotkey_canonical_id[slot];
    }
}

/*
 * Atomically replace one slot's binding. The candidate is first registered
 * under this slot's alternate ID while the old registration is still active.
 * Only after that succeeds is the old ID released. On failure the old binding
 * (and its runtime state) is left completely untouched.
 */
static bool replace_registered_hotkey(int slot, int vk, int mods) {
    hotkey_runtime_t *rt = &g_hotkey_runtime[slot];
    HWND hwnd = g_window != NULL ? glfwGetWin32Window(g_window) : NULL;
    int candidate = rt->registered
        ? (rt->current_id == g_hotkey_canonical_id[slot] ? g_hotkey_staging_id[slot] : g_hotkey_canonical_id[slot])
        : g_hotkey_canonical_id[slot];

    DWORD err = 0;
    if (!register_one_hotkey(hwnd, candidate, vk, mods, &err)) {
        rt->rejected_policy = false;
        rt->last_error = err;
        log_hotkey_failure(slot, "RegisterHotKey (replacement)", err);
        return false;
    }

    if (rt->registered) {
        UnregisterHotKey(hwnd, rt->current_id);
    }
    rt->current_id = candidate;
    rt->registered = true;
    rt->last_error = 0;
    rt->rejected_policy = false;
    OW_LOGF("Hotkey slot %s %s (vk=%d mods=%d runtime_id=%d)",
            slot == HOTKEY_SLOT_TOGGLE ? "TogglePassthrough" : "ShowWindow",
            rt->registered ? "registered" : "not registered", vk, normalize_hotkey_mods(mods), candidate);
    return true;
}

/* ========================================================================
 * Auto-detect monitor refresh rate (30-350 Hz, clamped)
 * Returns the detected rate, or 0 on failure.
 * ======================================================================== */
static int detect_monitor_refresh_rate(void) {
    if (g_window == NULL) return 0;

    /* Find which monitor the window centre falls on */
    int wx, wy, ww, wh;
    glfwGetWindowPos(g_window, &wx, &wy);
    glfwGetWindowSize(g_window, &ww, &wh);
    int cx = wx + ww / 2;
    int cy = wy + wh / 2;

    int count;
    GLFWmonitor** monitors = glfwGetMonitors(&count);
    for (int i = 0; i < count; i++) {
        int mx, my, mw, mh;
        glfwGetMonitorWorkarea(monitors[i], &mx, &my, &mw, &mh);
        if (cx >= mx && cx < mx + mw && cy >= my && cy < my + mh) {
            const GLFWvidmode* mode = glfwGetVideoMode(monitors[i]);
            if (mode != NULL && mode->refreshRate > 0) {
                int rate = (int)(mode->refreshRate + 0.5f);
                if (rate < 30)  return 30;
                if (rate > 350) return 350;
                return rate;
            }
            break;
        }
    }
    /* Fallback: try the primary monitor */
    if (count > 0) {
        const GLFWvidmode* mode = glfwGetVideoMode(monitors[0]);
        if (mode != NULL && mode->refreshRate > 0) {
            int rate = (int)(mode->refreshRate + 0.5f);
            if (rate < 30)  return 30;
            if (rate > 350) return 350;
            return rate;
        }
    }
    return 0;
}

/* Apply auto-detected refresh to clickable + settings FPS (if enabled). */
static void overlay_apply_auto_refresh(void) {
    if (!g_config.auto_detect_refresh) return;
    int rate = detect_monitor_refresh_rate();
    if (rate > 0) {
        g_config.fps_clickable    = rate;
        g_config.fps_settings_open = rate;
        OW_LOGF("Auto-detected monitor refresh rate: %d Hz", rate);
    }
}

/* ========================================================================
 * Configuration defaults
 * ======================================================================== */
overlay_config_t overlay_config_default(void) {
    overlay_config_t cfg;
    cfg.window_x          = 100;
    cfg.window_y          = 100;
    cfg.window_width      = 320;
    cfg.window_height     = 400;
    cfg.alpha             = 0.85f;
    cfg.text_alpha        = 1.0f;
    cfg.window_scale      = 1.0f;
    cfg.mouse_passthrough = false;
    cfg.always_on_top     = true;
    cfg.max_visible_speakers = 8;
    cfg.dangerous_alpha_allowed = false;
    cfg.show_all_users       = true;   /* always show all known users */
    cfg.show_recent_speakers = false;  /* off by default */
    cfg.idle_user_alpha   = 0.3f;
    cfg.idle_timeout_seconds = 5;
    cfg.show_current_channel_only = false;
    cfg.mumble_logging_enabled = true;
    cfg.debug_show_fps = false;
    cfg.vsync_enabled    = false;
    cfg.fps_passthrough  = 15;
    cfg.fps_clickable    = 60;
    cfg.fps_settings_open = 60;
    cfg.auto_detect_refresh = true;
    cfg.hotkey_toggle_vk   = 'P';
    cfg.hotkey_toggle_mods = MOD_CONTROL | MOD_SHIFT;
    cfg.hotkey_show_vk     = 'H';
    cfg.hotkey_show_mods   = MOD_CONTROL | MOD_SHIFT;
    return cfg;
}

/* ========================================================================
 * Config persistence — simple key=value file on disk
 * ======================================================================== */
static const char *overlay_config_path(void) {
    static char path[1024];
    const char *appdata = getenv("APPDATA");
    if (appdata) {
        snprintf(path, sizeof(path), "%s\\Mumble\\SpeakingOverlay.cfg", appdata);
        return path;
    }
    return NULL;
}

static void overlay_config_save(void) {
    const char *cfg_path = overlay_config_path();
    if (!cfg_path) {
        OW_LOG("Config save failed: could not determine config path");
        return;
    }

    /* Ensure parent directory exists */
    {
        char dir[1024];
        snprintf(dir, sizeof(dir), "%s", cfg_path);
        char *last_sep = strrchr(dir, '\\');
        if (last_sep != NULL) {
            *last_sep = '\0';
            if (!CreateDirectoryA(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
                /* Log but continue — fopen will also fail if dir is unusable */
                OW_LOGF("Config save: could not create directory %s (error %lu)", dir, GetLastError());
            }
        }
    }

    FILE *f = fopen(cfg_path, "w");
    if (!f) {
        OW_LOGF("Config save failed: could not open %s for writing", cfg_path);
        return;
    }
    fprintf(f, "window_x=%d\n",        g_config.window_x);
    fprintf(f, "window_y=%d\n",        g_config.window_y);
    fprintf(f, "window_width=%d\n",    g_config.window_width);
    fprintf(f, "window_height=%d\n",   g_config.window_height);
    fprintf(f, "alpha=%.3f\n",         (double)g_config.alpha);
    fprintf(f, "text_alpha=%.3f\n",    (double)g_config.text_alpha);
    fprintf(f, "window_scale=%.3f\n",  (double)g_config.window_scale);
    fprintf(f, "mouse_passthrough=%d\n", g_config.mouse_passthrough ? 1 : 0);
    fprintf(f, "always_on_top=%d\n",   g_config.always_on_top ? 1 : 0);
    fprintf(f, "max_visible_speakers=%d\n", g_config.max_visible_speakers);
    fprintf(f, "show_all_users=%d\n",  g_config.show_all_users ? 1 : 0);
    fprintf(f, "show_recent_speakers=%d\n", g_config.show_recent_speakers ? 1 : 0);
    fprintf(f, "idle_user_alpha=%.3f\n",(double)g_config.idle_user_alpha);
    fprintf(f, "idle_timeout_seconds=%d\n", g_config.idle_timeout_seconds);
    fprintf(f, "show_current_channel_only=%d\n", g_config.show_current_channel_only ? 1 : 0);
    fprintf(f, "mumble_logging_enabled=%d\n", g_config.mumble_logging_enabled ? 1 : 0);
    fprintf(f, "debug_show_fps=%d\n", g_config.debug_show_fps ? 1 : 0);
    fprintf(f, "vsync_enabled=%d\n", g_config.vsync_enabled ? 1 : 0);
    fprintf(f, "fps_passthrough=%d\n", g_config.fps_passthrough);
    fprintf(f, "fps_clickable=%d\n", g_config.fps_clickable);
    fprintf(f, "fps_settings_open=%d\n", g_config.fps_settings_open);
    fprintf(f, "auto_detect_refresh=%d\n", g_config.auto_detect_refresh ? 1 : 0);
    fprintf(f, "hotkey_toggle_vk=%d\n",   g_config.hotkey_toggle_vk);
    fprintf(f, "hotkey_toggle_mods=%d\n",  g_config.hotkey_toggle_mods);
    fprintf(f, "hotkey_show_vk=%d\n",     g_config.hotkey_show_vk);
    fprintf(f, "hotkey_show_mods=%d\n",    g_config.hotkey_show_mods);
    fclose(f);
}

/* Set to true by overlay_config_load when legacy config keys are detected.
 * Used to force VSync off on upgrade (old configs often had it enabled, which
 * causes high CPU usage from GPU driver busy-wait). */
static bool g_config_is_legacy = false;

static void overlay_config_load(overlay_config_t *cfg) {
    /* Start from defaults, then override from file if it exists */
    *cfg = overlay_config_default();
    g_config_is_legacy = false;

    const char *cfg_path = overlay_config_path();
    if (!cfg_path) {
        OW_LOG("Config load: could not determine config path, using defaults");
        return;
    }

    FILE *f = fopen(cfg_path, "r");
    if (!f) {
        /* File doesn't exist — normal for first run, don't log as error */
        return;
    }

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        /* Strip trailing newline */
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';

        int ival;
        float fval;
        if (sscanf(line, "window_x=%d", &ival) == 1)             cfg->window_x = ival;
        else if (sscanf(line, "window_y=%d", &ival) == 1)        cfg->window_y = ival;
        else if (sscanf(line, "window_width=%d", &ival) == 1)    cfg->window_width = ival;
        else if (sscanf(line, "window_height=%d", &ival) == 1)   cfg->window_height = ival;
        else if (sscanf(line, "alpha=%f", &fval) == 1)           cfg->alpha = fval;
        else if (sscanf(line, "text_alpha=%f", &fval) == 1)      cfg->text_alpha = fval;
        else if (sscanf(line, "window_scale=%f", &fval) == 1)    cfg->window_scale = fval;
        else if (sscanf(line, "mouse_passthrough=%d", &ival) == 1) cfg->mouse_passthrough = (ival != 0);
        else if (sscanf(line, "always_on_top=%d", &ival) == 1)   cfg->always_on_top = (ival != 0);
        else if (sscanf(line, "max_visible_speakers=%d", &ival) == 1) cfg->max_visible_speakers = ival;
        else if (sscanf(line, "show_all_users=%d", &ival) == 1)      cfg->show_all_users = (ival != 0);
        else if (sscanf(line, "show_idle_users=%d", &ival) == 1) {
            /* backward compat: old config key maps to show_all_users */
            cfg->show_all_users = (ival != 0);
        }
        else if (sscanf(line, "show_recent_speakers=%d", &ival) == 1) cfg->show_recent_speakers = (ival != 0);
        else if (sscanf(line, "idle_user_alpha=%f", &fval) == 1)   cfg->idle_user_alpha = fval;
        else if (sscanf(line, "idle_timeout_seconds=%d", &ival) == 1) cfg->idle_timeout_seconds = ival;
        else if (sscanf(line, "show_current_channel_only=%d", &ival) == 1) cfg->show_current_channel_only = (ival != 0);
        else if (sscanf(line, "dangerous_alpha_allowed=%d", &ival) == 1) cfg->dangerous_alpha_allowed = (ival != 0);
        else if (sscanf(line, "mumble_logging_enabled=%d", &ival) == 1) cfg->mumble_logging_enabled = (ival != 0);
        else if (sscanf(line, "debug_show_fps=%d", &ival) == 1) cfg->debug_show_fps = (ival != 0);
        else if (sscanf(line, "custom_fps_enabled=%d", &ival) == 1) {
            /* backward compat: old flag → modern split config.
             * VSync is forced off on legacy upgrade regardless of old setting
             * — GPU driver busy-wait at high refresh rates makes it undesirable
             * for an overlay. The user can re-enable it in settings if desired. */
            g_config_is_legacy = true;
            cfg->fps_passthrough  = 15;
            cfg->fps_clickable    = 60;
            cfg->fps_settings_open = 60;
            /* vsync stays at default (false) */
        }
        else if (sscanf(line, "custom_fps_value=%d", &ival) == 1) {
            /* backward compat: apply old single-value setting to modern split config */
            cfg->fps_clickable    = ival;
            cfg->fps_settings_open = ival;
        }
        else if (sscanf(line, "vsync_enabled=%d", &ival) == 1) cfg->vsync_enabled = (ival != 0);
        else if (sscanf(line, "fps_passthrough=%d", &ival) == 1) cfg->fps_passthrough = ival;
        else if (sscanf(line, "fps_clickable=%d", &ival) == 1) cfg->fps_clickable = ival;
        else if (sscanf(line, "fps_settings_open=%d", &ival) == 1) cfg->fps_settings_open = ival;
        else if (sscanf(line, "auto_detect_refresh=%d", &ival) == 1) cfg->auto_detect_refresh = (ival != 0);
        else if (sscanf(line, "hotkey_toggle_vk=%d", &ival) == 1)   cfg->hotkey_toggle_vk = ival;
        else if (sscanf(line, "hotkey_toggle_mods=%d", &ival) == 1)  cfg->hotkey_toggle_mods = ival;
        else if (sscanf(line, "hotkey_show_vk=%d", &ival) == 1)     cfg->hotkey_show_vk = ival;
        else if (sscanf(line, "hotkey_show_mods=%d", &ival) == 1)    cfg->hotkey_show_mods = ival;
        /* hotkey_compat_mode, fps_idle, idle_fps_timeout are no longer
         * supported — silently ignore if present in old configs */
    }
    fclose(f);
}

/* ========================================================================
 * GLFW error callback
 * ======================================================================== */
static void glfw_error_callback(int error, const char *description) {
    (void)error;
    OW_LOGF("GLFW error %d: %s", error, description);
}

/* ========================================================================
 * Initialize
 * ======================================================================== */
int overlay_window_init(const overlay_config_t *cfg) {
    /* Load persisted config (if any), then override with the provided one */
    overlay_config_load(&g_config);
    if (cfg != NULL) {
        /* Only override fields that aren't zero/default */
        if (cfg->window_x != 0 || cfg->window_y != 0 ||
            cfg->window_width != 0 || cfg->window_height != 0) {
            if (cfg->window_width  > 0) g_config.window_width  = cfg->window_width;
            if (cfg->window_height > 0) g_config.window_height = cfg->window_height;
            g_config.window_x = cfg->window_x;
            g_config.window_y = cfg->window_y;
        }
        /* Always honor explicitly-set boolean/float overrides */
        g_config.alpha             = cfg->alpha;
        g_config.text_alpha        = cfg->text_alpha;
        g_config.show_all_users    = cfg->show_all_users;
        g_config.show_recent_speakers = cfg->show_recent_speakers;
        g_config.idle_user_alpha   = cfg->idle_user_alpha;
        g_config.show_current_channel_only = cfg->show_current_channel_only;
        g_config.window_scale      = cfg->window_scale;
        g_config.mouse_passthrough = cfg->mouse_passthrough;
        g_config.always_on_top     = cfg->always_on_top;
        if (cfg->max_visible_speakers > 0)
            g_config.max_visible_speakers = cfg->max_visible_speakers;
        g_config.dangerous_alpha_allowed = cfg->dangerous_alpha_allowed;
        g_config.idle_timeout_seconds = cfg->idle_timeout_seconds;
        g_config.mumble_logging_enabled = cfg->mumble_logging_enabled;
        g_config.vsync_enabled      = cfg->vsync_enabled;
        g_config.fps_passthrough    = cfg->fps_passthrough;
        g_config.fps_clickable      = cfg->fps_clickable;
        g_config.fps_settings_open  = cfg->fps_settings_open;
        g_config.auto_detect_refresh = cfg->auto_detect_refresh;

        /* Legacy config upgrade: force VSync off. Old configs often had it
         * enabled, which causes high CPU usage from GPU driver busy-wait.
         * The first frame will pop up settings with a notice. */
        if (g_config_is_legacy) {
            g_config.vsync_enabled = false;
            g_vsync_legacy_warning = true;
        }

        if (cfg->hotkey_toggle_vk != 0 || cfg->hotkey_toggle_mods != 0) {
            g_config.hotkey_toggle_vk   = cfg->hotkey_toggle_vk;
            g_config.hotkey_toggle_mods = cfg->hotkey_toggle_mods;
        }
        if (cfg->hotkey_show_vk != 0 || cfg->hotkey_show_mods != 0) {
            g_config.hotkey_show_vk     = cfg->hotkey_show_vk;
            g_config.hotkey_show_mods   = cfg->hotkey_show_mods;
        }
    }
    detect_system_language();

    /* --- GLFW --- */
    glfwSetErrorCallback(glfw_error_callback);
    if (!glfwInit()) {
        OW_LOG("Failed to initialize GLFW");
        return OW_ERR_GLFW;
    }

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
    glfwWindowHint(GLFW_TRANSPARENT_FRAMEBUFFER, GLFW_TRUE);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE); /* Keep hidden until the native window attributes are applied. */
    glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
    glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);

    g_window = glfwCreateWindow(g_config.window_width, g_config.window_height,
                                "Mumble Speaking Overlay", NULL, NULL);
    if (g_window == NULL) {
        OW_LOG("Failed to create GLFW window");
        glfwTerminate();
        return OW_ERR_GLFW;
    }

    glfwSetWindowPos(g_window, g_config.window_x, g_config.window_y);

    {
        HWND hwnd = glfwGetWin32Window(g_window);
        if (hwnd != NULL && g_prev_wndproc == NULL) {
            g_prev_wndproc = (WNDPROC)SetWindowLongPtr(hwnd, GWLP_WNDPROC, (LONG_PTR)overlay_window_proc);
        }
    }

    glfwMakeContextCurrent(g_window);
    if (g_config.vsync_enabled) {
        glfwSwapInterval(1);
        g_frame_target_interval = 0.0;
    } else {
        glfwSwapInterval(0);
        g_frame_target_interval = 1.0 / (double)g_config.fps_passthrough;
    }

    /* Auto-detect monitor refresh rate on first start (before applying config). */
    overlay_apply_auto_refresh();

    /* Create high-resolution waitable timer (Win10 1803+, no global side effects). */
    g_frame_timer = CreateWaitableTimerExW(NULL, NULL,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
        TIMER_ALL_ACCESS);
    /* Fallback to regular waitable timer on older Windows (< 1803).
     * Regular waitable timers use the system default resolution (~15.6 ms),
     * so we need timeBeginPeriod(1) for acceptable frame pacing. */
    if (g_frame_timer == NULL) {
        g_frame_timer = CreateWaitableTimer(NULL, TRUE, NULL);
        if (g_frame_timer != NULL) {
            timeBeginPeriod(1);
            g_using_time_period = true;
            atexit(cleanup_time_period);  /* ensure timeEndPeriod even on abnormal exit */
        }
    }

    /* --- Dear ImGui --- */
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = NULL;

    /* Enable viewports so the settings panel can be a true separate OS window */
    io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;

    /* Load CJK font */
    load_cjk_font();

    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    style.Alpha = 1.0f;
    style.Colors[ImGuiCol_WindowBg].w = clamp01f(g_config.alpha);
    style.Colors[ImGuiCol_ChildBg].w = 0.0f;
    io.FontGlobalScale = g_config.window_scale;

    /* --- Backend init --- */
    if (!ImGui_ImplGlfw_InitForOpenGL(g_window, true)) {
        OW_LOG("Failed to init ImGui GLFW backend");
        ImGui::DestroyContext();
        glfwDestroyWindow(g_window);
        glfwTerminate();
        return OW_ERR_IMGUI;
    }

    if (!ImGui_ImplOpenGL3_Init("#version 130")) {
        OW_LOG("Failed to init ImGui OpenGL3 backend");
        ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext();
        glfwDestroyWindow(g_window);
        glfwTerminate();
        return OW_ERR_IMGUI;
    }

    /* Install close callback */
    glfwSetWindowCloseCallback(g_window, on_window_close);

    /* Register global hotkeys before applying window flags so that recovery
     * availability is known when deciding whether passthrough/hiding is safe. */
    register_all_hotkeys();

    if (g_config.mouse_passthrough && !g_hotkey_runtime[HOTKEY_SLOT_TOGGLE].registered) {
        g_config.mouse_passthrough = false;
        OW_LOG("Toggle-passthrough hotkey unavailable: mouse passthrough disabled for safety");
        overlay_config_save();
    }
    if (!g_hotkey_runtime[HOTKEY_SLOT_SHOW].registered && g_window_hidden) {
        g_window_hidden = false;
        g_user_hid_window = false;
        OW_LOG("Show-window hotkey unavailable: restoring overlay visibility for safety");
    }

    /* Any unavailable slot on startup opens Settings on the first frame so the
     * persistent per-slot error state and warnings are immediately visible. */
    g_hotkey_conflict_on_init = !g_hotkey_runtime[HOTKEY_SLOT_TOGGLE].registered
                             || !g_hotkey_runtime[HOTKEY_SLOT_SHOW].registered;

    /* Apply config (passthrough, toolwindow, topmost) via native/glfw APIs safely */
    apply_config_to_window();

    g_first_frame = true;

    /* Initialise optimisation cache to match the freshly loaded config. */
    g_last_topmost   = g_config.always_on_top;

    /* Init profiling timer frequency */
    QueryPerformanceFrequency(&g_prof_freq);

    /* Show the window only after the initial native state has been applied. */
    if (!g_window_hidden) {
        glfwShowWindow(g_window);
    }
    
    return OW_OK;
}

/* ========================================================================
 * Window close callback
 * ======================================================================== */
static void on_window_close(GLFWwindow *win) {
    (void)win;
    glfwSetWindowShouldClose(g_window, GLFW_FALSE);
    if (!g_hotkey_runtime[HOTKEY_SLOT_SHOW].registered) {
        /* Hiding without a working Show hotkey would leave no way back. */
        g_settings_open = true;
        OW_LOG("Show-window hotkey unavailable: hide request blocked");
        return;
    }
    g_window_hidden = true;
    g_user_hid_window = true;
    glfwHideWindow(g_window);
}

/* ========================================================================
 * Apply current config to the GLFW window natively
 * ======================================================================== */
static float clamp01f(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static ImVec4 with_text_alpha(ImVec4 color) {
    color.w *= clamp01f(g_config.text_alpha);
    return color;
}

/* ========================================================================
 * Subclass window proc to enforce passthrough and toolwindow styles
 * ======================================================================== */
static LRESULT CALLBACK overlay_window_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    /* Intercept style changes at the OS kernel level to enforce passthrough state */
    if (msg == WM_STYLECHANGING && wParam == GWL_EXSTYLE) {
        STYLESTRUCT* style = (STYLESTRUCT*)lParam;
        if (g_config.mouse_passthrough) {
            style->styleNew |= WS_EX_LAYERED | WS_EX_TRANSPARENT;
        } else {
            style->styleNew &= ~WS_EX_TRANSPARENT;
        }
        /* Always hide from taskbar */
        style->styleNew |= WS_EX_TOOLWINDOW;
        style->styleNew &= ~WS_EX_APPWINDOW;
    }

    /* Global hotkey (RegisterHotKey) */
    if (msg == WM_HOTKEY) {
        int id = (int)wParam;
        /* A slot's active Win32 ID alternates between its canonical and staging
         * IDs after atomic replacements, so match the runtime state. */
        if (g_hotkey_runtime[HOTKEY_SLOT_TOGGLE].registered
            && id == g_hotkey_runtime[HOTKEY_SLOT_TOGGLE].current_id) {
            InterlockedExchange(&g_hotkey_toggle_passthrough, 1);
            return 0;
        } else if (g_hotkey_runtime[HOTKEY_SLOT_SHOW].registered
                   && id == g_hotkey_runtime[HOTKEY_SLOT_SHOW].current_id) {
            InterlockedExchange(&g_hotkey_show_window, 1);
            return 0;
        }
    }

    /* Display mode changed (resolution / refresh rate / monitor plugged).
     * Set flag to re-detect on next frame — cheap, low-frequency event. */
    if (msg == WM_DISPLAYCHANGE) {
        g_display_changed = true;
    }

    if (msg == WM_NCHITTEST && g_config.mouse_passthrough) {
        return HTTRANSPARENT;
    }
    if (g_prev_wndproc != NULL) {
        return CallWindowProc(g_prev_wndproc, hwnd, msg, wParam, lParam);
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

static void apply_config_to_window(void) {
    ImGuiStyle& style = ImGui::GetStyle();

    style.Alpha = 1.0f;
    style.Colors[ImGuiCol_WindowBg].w = clamp01f(g_config.alpha);

    if (!g_window) return;

    /* Never keep click-through active without its escape hotkey. */
    if (g_config.mouse_passthrough && !g_hotkey_runtime[HOTKEY_SLOT_TOGGLE].registered) {
        g_config.mouse_passthrough = false;
    }

    glfwSetWindowAttrib(g_window, GLFW_FLOATING,
        g_config.always_on_top ? GLFW_TRUE : GLFW_FALSE);

    /* Apply vsync / framerate limiter.
     * Vsync is off by default (NVIDIA/AMD drivers busy-wait on vsync, burning CPU).
     * Framerate is controlled via a high-resolution waitable timer per-frame. */
    if (g_config.vsync_enabled) {
        glfwSwapInterval(1);
        g_frame_target_interval = 0.0;
    } else {
        glfwSwapInterval(0);
        /* Start with passthrough FPS — real FPS is recalculated each frame by priority rules. */
        int fps = g_config.fps_passthrough;
        if (fps < 1) fps = 15;
        if (fps > 400) fps = 400;
        g_frame_target_interval = 1.0 / (double)fps;
    }

    /* Let GLFW track the native mouse-passthrough state (GLFW 3.3.2+) */
#if defined(GLFW_MOUSE_PASSTHROUGH)
    glfwSetWindowAttrib(g_window, GLFW_MOUSE_PASSTHROUGH,
        g_config.mouse_passthrough ? GLFW_TRUE : GLFW_FALSE);
#endif

    HWND hwnd = glfwGetWin32Window(g_window);
    if (hwnd) {
        LONG_PTR exstyle = GetWindowLongPtr(hwnd, GWL_EXSTYLE);

        /* 
         * Add WS_EX_TOOLWINDOW and remove WS_EX_APPWINDOW to hide from taskbar.
         * Preserve WS_EX_LAYERED if GLFW set it for transparent framebuffer.
         */
        exstyle |= WS_EX_TOOLWINDOW;
        exstyle &= ~WS_EX_APPWINDOW;

        /* Enable click-through by adding WS_EX_TRANSPARENT */
        if (g_config.mouse_passthrough) {
            exstyle |= WS_EX_LAYERED | WS_EX_TRANSPARENT;
        } else {
            exstyle &= ~WS_EX_TRANSPARENT;
        }

        SetWindowLongPtr(hwnd, GWL_EXSTYLE, exstyle);

        /* 
         * DO NOT call SetLayeredWindowAttributes here! 
         * Calling it forces constant alpha and breaks the per-pixel alpha of 
         * GLFW's transparent framebuffer, causing a pure black background.
         */

        SetWindowPos(hwnd,
            g_config.always_on_top ? HWND_TOPMOST : HWND_NOTOPMOST,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}

/* ========================================================================
 * Return a const pointer to the current runtime configuration.
 * Avoids copying the entire struct (30+ fields) every frame.
 * ======================================================================== */
const overlay_config_t* overlay_window_get_config_ptr(void) {
    return &g_config;
}

/* ========================================================================
 * Render one frame
 * ======================================================================== */
bool overlay_window_frame(overlay_poll_speakers_fn poll, void *userdata) {
    if (glfwWindowShouldClose(g_window)) {
        return false;
    }

    /* Do not sleep and return early while the window is hidden.
     * Skipping frames would stop ImGui input and detached settings viewports from being pumped. */
    PROF_BEGIN();
    glfwPollEvents();
    PROF_TICK();

    ImGuiIO& io = ImGui::GetIO();
    if (g_config.mouse_passthrough && !io.WantCaptureMouse) {
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    } else {
        io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    }

    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();
    PROF_TICK();

    /* ---- Process display change (monitor resolution / refresh rate) ---- */
    if (g_display_changed) {
        g_display_changed = false;
        overlay_apply_auto_refresh();
        apply_config_to_window();
    }

    /* ---- Recovery safety: never stay click-through or hidden without its key ---- */
    if (g_config.mouse_passthrough && !g_hotkey_runtime[HOTKEY_SLOT_TOGGLE].registered) {
        g_config.mouse_passthrough = false;
        apply_config_to_window();
    }
    if (g_window_hidden && !g_hotkey_runtime[HOTKEY_SLOT_SHOW].registered) {
        g_window_hidden = false;
        g_user_hid_window = false;
        g_user_saw_speaking_after_hide = false;
        glfwShowWindow(g_window);
        g_settings_open = true;
    }

    /* ---- Process global keyboard shortcuts ---- */
    if (InterlockedCompareExchange(&g_hotkey_toggle_passthrough, 0, 1) == 1) {
        if (g_hotkey_runtime[HOTKEY_SLOT_TOGGLE].registered) {
            g_config.mouse_passthrough = !g_config.mouse_passthrough;
            apply_config_to_window();
        }
    }
    if (InterlockedCompareExchange(&g_hotkey_show_window, 0, 1) == 1) {
        if (g_window_hidden && g_hotkey_runtime[HOTKEY_SLOT_SHOW].registered) {
            g_window_hidden = false;
            g_user_hid_window = false;
            g_user_saw_speaking_after_hide = false;
            glfwShowWindow(g_window);
        }
    }

    /* ---- Handle request flags ---- */
    if (g_request_show && g_window_hidden) {
        g_request_show = false;
        g_window_hidden = false;
        g_user_hid_window = false;
        g_user_saw_speaking_after_hide = false;
        glfwShowWindow(g_window);
    }
    if (g_request_reset_position) {
        g_request_reset_position = false;
        overlay_config_t def = overlay_config_default();
        g_config.window_x = def.window_x;
        g_config.window_y = def.window_y;
        g_config.window_width = def.window_width;
        g_config.window_height = def.window_height;
        glfwSetWindowPos(g_window, g_config.window_x, g_config.window_y);
        glfwSetWindowSize(g_window, g_config.window_width, g_config.window_height);
        if (g_window_hidden) {
            g_window_hidden = false;
            g_user_hid_window = false;
            glfwShowWindow(g_window);
        }
    }

    /* ---- Poll the speaker list even when the main window is hidden. ---- */
    uint32_t user_ids[OVERLAY_MAX_POLL_USERS];
    char     names[OVERLAY_MAX_POLL_USERS][128];
    int      states[OVERLAY_MAX_POLL_USERS];
    int user_count = poll ? poll(userdata, user_ids, names, states, OVERLAY_MAX_POLL_USERS) : 0;
    if (user_count < 0) user_count = 0;
    if (user_count > OVERLAY_MAX_POLL_USERS) user_count = OVERLAY_MAX_POLL_USERS;
    PROF_TICK();

    /* The registry already returns rows in display order (active speakers first,
     * most recently started speech first). Keep that order verbatim. */
    int display_count = user_count;

    /* ---- Auto-show logic ---- */
    if (g_window_hidden && !g_user_hid_window && user_count > 0) {
        if (!g_user_saw_speaking_after_hide) {
            g_user_saw_speaking_after_hide = true;
            g_window_hidden = false;
            glfwShowWindow(g_window);
        }
    } else if (user_count == 0) {
        g_user_saw_speaking_after_hide = false;
    }

    /* ---- Low-power sleep when window is hidden ---- */
    if (g_window_hidden) {
        /* Properly end the ImGui frame (ImGui::NewFrame was called above) */
        ImGui::EndFrame();
        /*
         * glfwWaitEventsTimeout processes OS messages (needed for the
         * low-level keyboard hook on Windows) and sleeps for up to 50 ms.
         * This drops CPU usage from 100% of vsync to near 0% while hidden,
         * while still waking promptly for hotkeys (Ctrl+Shift+P/H).
         */
        glfwWaitEventsTimeout(0.05);
        return true;
    }

    /* ================================================================
     * Main panel rendering area
     * ================================================================ */
    if (!g_window_hidden) {
        ImGuiWindowFlags main_flags = ImGuiWindowFlags_NoTitleBar
                                    | ImGuiWindowFlags_NoResize
                                    | ImGuiWindowFlags_NoCollapse
                                    | ImGuiWindowFlags_NoBringToFrontOnFocus
                                    | ImGuiWindowFlags_NoSavedSettings
                                    | ImGuiWindowFlags_NoScrollbar
                                    | ImGuiWindowFlags_NoScrollWithMouse
                                    | ImGuiWindowFlags_AlwaysAutoResize;

        if (g_config.mouse_passthrough) {
            main_flags |= ImGuiWindowFlags_NoInputs;
        }

        ImGuiViewport* main_viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(main_viewport->Pos);
        ImGui::SetNextWindowViewport(main_viewport->ID);

        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 4.0f));

        float win_alpha = clamp01f(g_config.alpha);
        ImGuiStyle& style = ImGui::GetStyle();

        /*
         * Push style colors with applied alpha every frame unconditionally.
         * ImGui's PushStyleColor/PopStyleColor work as a stack: we push N colors
         * at the start of the frame and pop them at the end.  Skipping pushes
         * based on a cache would let the base (opaque) style leak through.
         */
        const int PUSHED_STYLE_COUNT = 10;
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(style.Colors[ImGuiCol_Border].x, style.Colors[ImGuiCol_Border].y, style.Colors[ImGuiCol_Border].z, style.Colors[ImGuiCol_Border].w * win_alpha));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(style.Colors[ImGuiCol_Button].x, style.Colors[ImGuiCol_Button].y, style.Colors[ImGuiCol_Button].z, style.Colors[ImGuiCol_Button].w * win_alpha));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(style.Colors[ImGuiCol_ButtonHovered].x, style.Colors[ImGuiCol_ButtonHovered].y, style.Colors[ImGuiCol_ButtonHovered].z, style.Colors[ImGuiCol_ButtonHovered].w * win_alpha));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(style.Colors[ImGuiCol_ButtonActive].x, style.Colors[ImGuiCol_ButtonActive].y, style.Colors[ImGuiCol_ButtonActive].z, style.Colors[ImGuiCol_ButtonActive].w * win_alpha));
        ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(style.Colors[ImGuiCol_Separator].x, style.Colors[ImGuiCol_Separator].y, style.Colors[ImGuiCol_Separator].z, style.Colors[ImGuiCol_Separator].w * win_alpha));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(style.Colors[ImGuiCol_ScrollbarBg].x, style.Colors[ImGuiCol_ScrollbarBg].y, style.Colors[ImGuiCol_ScrollbarBg].z, style.Colors[ImGuiCol_ScrollbarBg].w * win_alpha));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(style.Colors[ImGuiCol_ScrollbarGrab].x, style.Colors[ImGuiCol_ScrollbarGrab].y, style.Colors[ImGuiCol_ScrollbarGrab].z, style.Colors[ImGuiCol_ScrollbarGrab].w * win_alpha));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(style.Colors[ImGuiCol_ScrollbarGrabHovered].x, style.Colors[ImGuiCol_ScrollbarGrabHovered].y, style.Colors[ImGuiCol_ScrollbarGrabHovered].z, style.Colors[ImGuiCol_ScrollbarGrabHovered].w * win_alpha));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(style.Colors[ImGuiCol_ScrollbarGrabActive].x, style.Colors[ImGuiCol_ScrollbarGrabActive].y, style.Colors[ImGuiCol_ScrollbarGrabActive].z, style.Colors[ImGuiCol_ScrollbarGrabActive].w * win_alpha));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(style.Colors[ImGuiCol_FrameBg].x, style.Colors[ImGuiCol_FrameBg].y, style.Colors[ImGuiCol_FrameBg].z, style.Colors[ImGuiCol_FrameBg].w * win_alpha));

        int pushed_colors = PUSHED_STYLE_COUNT;

        ImGui::Begin("SpeakingOverlayMain", NULL, main_flags);
        ImGui::PopStyleVar();

        bool is_interactive_hovered = false;

        ImVec4 base_text_col = ImGui::GetStyleColorVec4(ImGuiCol_Text);
        base_text_col.w = clamp01f(g_config.text_alpha);
        ImGui::PushStyleColor(ImGuiCol_Text, base_text_col); pushed_colors++;

        float max_w = 0.0f;
        for (int i = 0; i < display_count; i++) {
            char text_buf[256];
            snprintf(text_buf, sizeof(text_buf), "  \xe2\x97\x8f  %s  ", names[i]);
            float w = ImGui::CalcTextSize(text_buf).x;

            const char *status_text = ui_text_status(states[i]);
            float st_w = ImGui::CalcTextSize(status_text).x;
            float row_w = w + st_w + 30.0f; 
            if (row_w > max_w) max_w = row_w;
        }

        float top_bar_w = 0.0f;
        if (!g_config.mouse_passthrough) {
            top_bar_w = ImGui::CalcTextSize(ui_text_title()).x
                      + ImGui::CalcTextSize(ui_text_settings()).x
                      + ImGui::CalcTextSize("X").x + 40.0f;
        }
        if (max_w < top_bar_w) max_w = top_bar_w;
        
        int max_vis = g_config.max_visible_speakers;
        if (display_count > max_vis) {
            max_w += ImGui::GetStyle().ScrollbarSize + 10.0f; 
        }

        const float list_text_indent = ImGui::CalcTextSize("  ").x;
        if (user_count == 0) {
            float empty_w = ImGui::CalcTextSize(ui_text_nobody()).x + list_text_indent + 20.0f;
            if (max_w < empty_w) max_w = empty_w;
        }

        if (!g_config.mouse_passthrough) {
            float title_h = ImGui::GetFrameHeight() + 4.0f;
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);

            ImVec2 title_pos = ImGui::GetCursorScreenPos();
            ImGui::TextColored(with_text_alpha(ImVec4(1.0f, 1.0f, 1.0f, 1.0f)), "%s", ui_text_title());

            float btn_w = ImGui::CalcTextSize(ui_text_settings()).x + 12.0f;
            float close_w = ImGui::CalcTextSize("X").x + 12.0f;
            float btn_area = btn_w + 4.0f + close_w;

            ImGui::SameLine(0.0f, -1.0f);
            float cx = ImGui::GetCursorPosX();
            
            float right_edge = ImGui::GetCursorStartPos().x + max_w;
            float btn_target_x = right_edge - btn_area;
            if (btn_target_x < cx) btn_target_x = cx;
            ImGui::SetCursorPosX(btn_target_x);

            if (ImGui::SmallButton(ui_text_settings())) {
                g_settings_open = !g_settings_open;
            }
            if (ImGui::IsItemHovered()) is_interactive_hovered = true;

            ImGui::SameLine(0.0f, 2.0f);
            ImGui::SetCursorPosX(btn_target_x + btn_w + 4.0f);
            if (ImGui::SmallButton("X")) {
                if (g_hotkey_runtime[HOTKEY_SLOT_SHOW].registered) {
                    g_user_hid_window = true;
                    g_window_hidden = true;
                    glfwHideWindow(g_window);
                    g_drag_active = false;
                } else {
                    /* Keep the window visible and surface the persistent warning. */
                    g_settings_open = true;
                    OW_LOG("Show-window hotkey unavailable: hide request blocked");
                }
            }
            if (ImGui::IsItemHovered()) {
                if (g_hotkey_runtime[HOTKEY_SLOT_SHOW].registered) {
                    ImGui::SetTooltip("%s", LOC("隐藏窗口（插件继续运行）", "Hide window (plugin keeps running)"));
                } else {
                    ImGui::SetTooltip("%s", LOC("显示窗口快捷键不可用，已阻止隐藏。", "Show-window hotkey is unavailable; hiding is blocked."));
                }
                is_interactive_hovered = true;
            }
        }

        if (!g_config.mouse_passthrough) ImGui::Separator();

        bool should_snap_to_top = false;
        bool mouse_hovering = ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow);
        if (mouse_hovering || ImGui::IsAnyItemActive() || ImGui::IsAnyItemFocused()) {
            g_last_mouse_activity_time = ImGui::GetTime();
        }
        double idle_seconds = ImGui::GetTime() - g_last_mouse_activity_time;
        if (g_config.mouse_passthrough) {
            /* Passthrough is explicitly documented to stay at the top. Clear the
             * user-scroll latch here; the idle branch below never runs while it
             * is set, so otherwise scrolling before enabling passthrough pins the
             * list at the old offset indefinitely. */
            g_scrolled_by_user = false;
            should_snap_to_top = true;
        } else if (idle_seconds > 10.0) {
            if (!g_scrolled_by_user) should_snap_to_top = true;
        } else {
            g_scrolled_by_user = false;
        }

        if (user_count == 0) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + list_text_indent);
            ImGui::TextColored(with_text_alpha(ImVec4(0.45f, 0.45f, 0.45f, 1.0f)), "%s", ui_text_nobody());
        } else {
            int pinned_count = (display_count < max_vis) ? display_count : max_vis;
            // Add 4px margin to prevent floating-point rounding from forcing a scrollbar unnecessarily
            float child_h = pinned_count * ImGui::GetTextLineHeightWithSpacing() + 4.0f;
            if (display_count > max_vis) {
                child_h += 6.0f;
                child_h += ImGui::GetTextLineHeightWithSpacing();
            }

            // Dynamically configure child flags: suppress scrollbar when count fits without scrolling
            ImGuiWindowFlags child_flags = ImGuiWindowFlags_NoSavedSettings;
            if (display_count <= max_vis) {
                child_flags |= ImGuiWindowFlags_NoScrollbar;
            }

            ImGui::BeginChild("SpeakerList", ImVec2(max_w, child_h), ImGuiChildFlags_None, child_flags);

            if (should_snap_to_top) {
                ImGui::SetScrollHereY(0.0f);
            } else {
                float cur_scroll = ImGui::GetScrollY();
                if (cur_scroll != g_last_scroll_y && cur_scroll > 0.0f) {
                    g_scrolled_by_user = true;
                    g_last_mouse_activity_time = ImGui::GetTime();
                }
                g_last_scroll_y = cur_scroll;
            }

            for (int di = 0; di < display_count; di++) {
                int i = di;
                bool is_idle = (states[i] == 0);

                /* Filter: skip idle users unless show_all_users or show_recent_speakers */
                if (is_idle && !g_config.show_all_users && !g_config.show_recent_speakers) continue;

                ImVec4 col;
                switch (states[i]) {
                    case 1: col = ImVec4(0.2f, 1.0f, 0.3f, 1.0f); break;
                    case 2: col = ImVec4(1.0f, 0.9f, 0.2f, 1.0f); break;
                    case 3: col = ImVec4(1.0f, 0.25f, 0.25f, 1.0f); break;
                    case 4: col = ImVec4(0.65f, 0.7f, 0.8f, 1.0f); break;
                    default: col = ImVec4(0.7f, 0.7f, 0.7f, 1.0f); break;
                }
                const char *status_text = ui_text_status(states[i]);

                if (di == pinned_count) {
                    ImGui::Separator();
                    ImGui::TextColored(with_text_alpha(ImVec4(0.4f, 0.4f, 0.4f, 1.0f)), "%s", ui_text_more());
                }

                bool is_pinned = (di < pinned_count);
                ImVec4 name_col = col;
                if (!is_pinned) name_col.w *= 0.7f;
                if (is_idle) name_col.w *= g_config.idle_user_alpha;

                ImGui::TextColored(with_text_alpha(name_col), "  \xe2\x97\x8f  %s  ", names[i]);

                ImGui::SameLine(0.0f, -1.0f);
                float text_w = ImGui::CalcTextSize(status_text).x;
                float avail_w = ImGui::GetContentRegionAvail().x;
                float cur_x = ImGui::GetCursorPosX();
                float target_x = cur_x + avail_w - text_w;
                if (target_x > cur_x) {
                    ImGui::SetCursorPosX(target_x);
                }
                ImVec4 st_col = ImVec4(0.5f, 0.5f, 0.5f, is_pinned ? 1.0f : 0.5f);
                if (is_idle) st_col.w *= g_config.idle_user_alpha;
                ImGui::TextColored(with_text_alpha(st_col), "%s", status_text);
            }
            ImGui::EndChild();

            // Exclude scrollbar area from drag detection to avoid conflict with scrolling
            if (display_count > max_vis) {
                ImVec2 child_min = ImGui::GetItemRectMin();
                ImVec2 child_max = ImGui::GetItemRectMax();
                float scrollbar_width = ImGui::GetStyle().ScrollbarSize;
                ImVec2 scrollbar_min = ImVec2(child_max.x - scrollbar_width, child_min.y);
                if (ImGui::IsMouseHoveringRect(scrollbar_min, child_max, false)) {
                    is_interactive_hovered = true;
                }
            }
        }

        ImGui::Dummy(ImVec2(max_w, 0.0f));

        // New drag logic: drag anywhere on the main window except over interactive elements
        if (!g_config.mouse_passthrough) {
            bool can_drag = ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows) && !is_interactive_hovered;
            
            if (can_drag || g_drag_active) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }
            
            if (can_drag && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                g_drag_active = true;
                glfwGetWindowPos(g_window, &g_drag_win_x, &g_drag_win_y);
                ImVec2 mouse = ImGui::GetIO().MousePos;
                g_drag_mouse_x = mouse.x;
                g_drag_mouse_y = mouse.y;
            }
            if (g_drag_active) {
                if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    ImVec2 mouse = ImGui::GetIO().MousePos;
                    int new_x = g_drag_win_x + (int)(mouse.x - g_drag_mouse_x);
                    int new_y = g_drag_win_y + (int)(mouse.y - g_drag_mouse_y);
                    g_config.window_x = new_x;
                    g_config.window_y = new_y;
                    glfwSetWindowPos(g_window, new_x, new_y);
                } else {
                    g_drag_active = false;
                }
            }
        }

        /* --- Core fix: use GetCursorPosY() for accurate content height, add 2-px tolerance --- */
        if (!g_drag_active) {
            float target_w_f = max_w + ImGui::GetStyle().WindowPadding.x * 2.0f;
            // Use GetCursorPosY() instead of GetWindowSize() to get the true layout height
            float target_h_f = ImGui::GetCursorPosY() + ImGui::GetStyle().WindowPadding.y;
            
            int target_w = (int)(target_w_f + 0.5f);
            int target_h = (int)(target_h_f + 0.5f);
            
            // Enforce a minimum native window size so it never shrinks into a state from which it cannot expand
            if (target_w < 150) target_w = 150;
            if (target_h < 40)  target_h = 40;
            
            int cur_w, cur_h;
            glfwGetWindowSize(g_window, &cur_w, &cur_h);
            
            // 2-pixel tolerance to prevent infinite resize loops at the OS level.
            // This fixes TopMost and OBS capture breaking due to 60 FPS continuous resizing.
            if (abs(cur_w - target_w) > 2 || abs(cur_h - target_h) > 2) {
                glfwSetWindowSize(g_window, target_w, target_h);
                g_config.window_width = target_w;
                g_config.window_height = target_h;
            }
            g_first_frame = false;

            /* Auto-popup settings on first launch if:
             * - RegisterHotKey failed (conflict), or
             * - Config was upgraded from a legacy version (VSync forced off).
             * Only on the very first frame, never during gameplay. */
            if (g_hotkey_conflict_on_init || g_vsync_legacy_warning) {
                if (g_vsync_legacy_warning) {
                    g_was_legacy_upgrade = true;
                }
                g_hotkey_conflict_on_init = false;
                g_vsync_legacy_warning    = false;
                g_settings_open = true;
            }
        }

        ImGui::PopStyleColor(pushed_colors);
        ImGui::End();
    }

    /* ================================================================
     * Settings panel (rendered independently from main-window visibility)
     * ================================================================ */
    if (g_settings_open) {
        ImGui::Begin(ui_text_settings(), &g_settings_open, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
            // Track whether any relevant setting has changed
            bool settings_changed = false;

            float a = g_config.alpha;
            if (ImGui::SliderFloat(LOC("窗口透明度", "Window opacity"), &a, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_None)) settings_changed = true;
            float ta = g_config.text_alpha;
            if (ImGui::SliderFloat(LOC("文字透明度", "Text opacity"), &ta, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_None)) settings_changed = true;

            // Dangerous alpha cap only applies to text alpha; window alpha is always free
            bool any_low = (ta < 0.2f);
            if (any_low && !g_config.dangerous_alpha_allowed) {
                if (ta < 0.2f) ta = 0.2f;
            }
            g_config.alpha = a;
            g_config.text_alpha = ta;

            if (ImGui::Checkbox(LOC("允许危险透明度", "Allow risky opacity"), &g_config.dangerous_alpha_allowed)) settings_changed = true;
            if (any_low && !g_config.dangerous_alpha_allowed) {
                ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.0f, 1.0f),
                    LOC("文字透明度不低于 0.2。\n勾选后可调低。", "Text opacity has a minimum of 0.2.\nCheck to allow lower values."));
            }

            ImGui::Separator();

            if (ImGui::SliderFloat(LOC("缩放", "Scale"), &g_config.window_scale, 1.0f, 4.0f, "%.1f", ImGuiSliderFlags_None)) settings_changed = true;
            {
                ImGuiIO& io = ImGui::GetIO();
                io.FontGlobalScale = g_config.window_scale;
            }

            ImGui::Separator();

            if (ImGui::Checkbox(LOC("窗口置顶", "Always on top"), &g_config.always_on_top)) settings_changed = true;

            {
                bool toggle_available = g_hotkey_runtime[HOTKEY_SLOT_TOGGLE].registered;
                if (!toggle_available) ImGui::BeginDisabled();
                if (ImGui::Checkbox(LOC("鼠标穿透", "Mouse passthrough"), &g_config.mouse_passthrough)) settings_changed = true;
                if (!toggle_available) ImGui::EndDisabled();
            }
            if (g_config.mouse_passthrough) {
                ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.0f, 1.0f),
                    LOC("启用后将无法用鼠标点击窗口。\n使用快捷键可关闭穿透。", "Cannot click the window once enabled.\nUse the hotkey to disable passthrough."));
            }

            ImGui::Separator();

            if (ImGui::SliderInt(LOC("可见发言人数", "Visible speakers"), &g_config.max_visible_speakers, 1, 64, "%d", ImGuiSliderFlags_None)) settings_changed = true;

            ImGui::Separator();

            /* ---- User display options ---- */
            if (ImGui::Checkbox(LOC("一直显示所有用户", "Always show all users"), &g_config.show_all_users)) {
                settings_changed = true;
                if (g_config.show_all_users) {
                    g_config.show_recent_speakers = false;
                }
            }
            if (g_config.show_all_users) {
                ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                    LOC("所有已知用户将始终显示在列表中。", "All known users will always be shown in the list."));
            } else {
                ImGui::Spacing();
                if (ImGui::Checkbox(LOC("显示刚刚发言的用户", "Show recently speaking users"), &g_config.show_recent_speakers)) settings_changed = true;
                if (g_config.show_recent_speakers) {
                    if (ImGui::SliderFloat(LOC("空闲用户透明度", "Idle user opacity"), &g_config.idle_user_alpha, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_None)) settings_changed = true;
                    if (g_config.idle_user_alpha < 0.2f && !g_config.dangerous_alpha_allowed) {
                        g_config.idle_user_alpha = 0.2f;
                    }
                    if (ImGui::SliderInt(LOC("空闲超时（秒）", "Idle timeout (s)"), &g_config.idle_timeout_seconds, 1, 120, "%d", ImGuiSliderFlags_None)) settings_changed = true;
                    ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                        LOC("超过超时时间的用户将从当前列表隐藏。", "Idle users past the timeout are hidden from the list."));
                } else {
                    ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                        LOC("仅显示正在发言的用户。", "Only show users who are currently speaking."));
                }
            }

            ImGui::Spacing();
            if (ImGui::Checkbox(LOC("仅显示当前频道用户", "Only show current channel"), &g_config.show_current_channel_only)) settings_changed = true;
            if (g_config.show_current_channel_only) {
                ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                    LOC("仅显示与你在同一频道的用户。", "Only show users in the same channel as you."));
            }

            ImGui::Separator();

            if (ImGui::Checkbox(LOC("在 Mumble 输出日志", "Log to Mumble console"), &g_config.mumble_logging_enabled)) settings_changed = true;

            ImGui::Separator();

            /* ---- Debug options ---- */
            ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                LOC("调试选项", "Debug options"));
            if (ImGui::Checkbox(LOC("每10秒输出帧率到日志", "Log FPS every 10s"), &g_config.debug_show_fps)) settings_changed = true;

            ImGui::Separator();

            /* ---- Global hotkeys ---- */
            {
                ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                    LOC("全局快捷键", "Global hotkeys"));

                /* Format a Win32 VK + modifiers as a human-readable string using ImGui::GetKeyName */
                auto format_hotkey = [](int vk, int mods) -> std::string {
                    if (vk == 0) return LOC("未设置", "Unset");
                    /* Map common VK codes to ImGuiKey for GetKeyName */
                    ImGuiKey ikey = ImGuiKey_None;
                    if (vk >= 'A' && vk <= 'Z') ikey = (ImGuiKey)(ImGuiKey_A + (vk - 'A'));
                    else if (vk >= '0' && vk <= '9') ikey = (ImGuiKey)(ImGuiKey_0 + (vk - '0'));
                    else if (vk >= VK_F1 && vk <= VK_F24) ikey = (ImGuiKey)(ImGuiKey_F1 + (vk - VK_F1));
                    else switch (vk) {
                        case VK_SPACE:   ikey = ImGuiKey_Space; break;
                        case VK_RETURN:  ikey = ImGuiKey_Enter; break;
                        case VK_TAB:     ikey = ImGuiKey_Tab; break;
                        case VK_ESCAPE:  ikey = ImGuiKey_Escape; break;
                        case VK_BACK:    ikey = ImGuiKey_Backspace; break;
                        case VK_DELETE:  ikey = ImGuiKey_Delete; break;
                        case VK_INSERT:  ikey = ImGuiKey_Insert; break;
                        case VK_HOME:    ikey = ImGuiKey_Home; break;
                        case VK_END:     ikey = ImGuiKey_End; break;
                        case VK_PRIOR:   ikey = ImGuiKey_PageUp; break;
                        case VK_NEXT:    ikey = ImGuiKey_PageDown; break;
                        case VK_LEFT:    ikey = ImGuiKey_LeftArrow; break;
                        case VK_RIGHT:   ikey = ImGuiKey_RightArrow; break;
                        case VK_UP:      ikey = ImGuiKey_UpArrow; break;
                        case VK_DOWN:    ikey = ImGuiKey_DownArrow; break;
                        case VK_OEM_MINUS:    ikey = ImGuiKey_Minus; break;
                        case VK_OEM_PERIOD:   ikey = ImGuiKey_Period; break;
                        case VK_OEM_COMMA:    ikey = ImGuiKey_Comma; break;
                        case VK_OEM_1:        ikey = ImGuiKey_Semicolon; break;
                        case VK_OEM_2:        ikey = ImGuiKey_Slash; break;
                        case VK_OEM_3:        ikey = ImGuiKey_GraveAccent; break;
                        case VK_OEM_4:        ikey = ImGuiKey_LeftBracket; break;
                        case VK_OEM_5:        ikey = ImGuiKey_Backslash; break;
                        case VK_OEM_6:        ikey = ImGuiKey_RightBracket; break;
                        case VK_OEM_7:        ikey = ImGuiKey_Apostrophe; break;
                        default: break;
                    }
                    std::string s;
                    if (mods & MOD_CONTROL) s += "Ctrl+";
                    if (mods & MOD_SHIFT)   s += "Shift+";
                    if (mods & MOD_ALT)     s += "Alt+";
                    if (mods & MOD_WIN)     s += "Win+";
                    const char *kn = ikey != ImGuiKey_None ? ImGui::GetKeyName(ikey) : nullptr;
                    s += kn ? kn : std::to_string(vk);
                    return s;
                };

                /* Static state for hotkey capture */
                static int  g_hotkey_capture_target = 0; /* 0=none, 1=toggle, 2=show */
                static bool g_hotkey_capture_active = false;
                static hotkey_candidate_result_t g_hotkey_candidate_error = HOTKEY_CANDIDATE_OK;
                static DWORD g_hotkey_register_error = 0;

                const ImVec4 col_ok(0.45f, 0.9f, 0.55f, 1.0f);
                const ImVec4 col_err(1.0f, 0.35f, 0.35f, 1.0f);
                const ImVec4 col_warn(1.0f, 0.8f, 0.3f, 1.0f);

                auto hotkey_button = [&](const char* label, const char* label_en,
                                         int *pvk, int *pmods, int target_id) {
                    ImGui::Text("%s", LOC(label, label_en));
                    ImGui::SameLine(180.0f);
                    std::string cap_text;
                    if (g_hotkey_capture_active && g_hotkey_capture_target == target_id) {
                        cap_text = LOC("请按键...（按 Esc 取消）", "Press a key... (Esc to cancel)");
                    } else {
                        cap_text = format_hotkey(*pvk, *pmods);
                    }
                    if (ImGui::Button(cap_text.c_str(), ImVec2(200.0f, 0.0f))) {
                        g_hotkey_capture_active = true;
                        g_hotkey_capture_target = target_id;
                        g_hotkey_candidate_error = HOTKEY_CANDIDATE_OK;
                        g_hotkey_register_error = 0;
                    }

                    if (g_hotkey_capture_active && g_hotkey_capture_target == target_id) {
                        ImGuiIO& io_cap = ImGui::GetIO();
                        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                            g_hotkey_capture_active = false;
                            g_hotkey_candidate_error = HOTKEY_CANDIDATE_OK;
                            g_hotkey_register_error = 0;
                        } else {
                            /* Poll all named keys for capture */
                            for (int ki = ImGuiKey_NamedKey_BEGIN; ki < ImGuiKey_NamedKey_END; ki++) {
                                ImGuiKey k = (ImGuiKey)ki;
                                /* Skip modifiers */
                                if (k == ImGuiKey_LeftCtrl || k == ImGuiKey_RightCtrl
                                 || k == ImGuiKey_LeftShift || k == ImGuiKey_RightShift
                                 || k == ImGuiKey_LeftAlt || k == ImGuiKey_RightAlt
                                 || k == ImGuiKey_LeftSuper || k == ImGuiKey_RightSuper)
                                    continue;
                                if (ImGui::IsKeyPressed(k, false)) {
                                    /* Map ImGuiKey back to VK */
                                    int nvk = 0;
                                    if (k >= ImGuiKey_A && k <= ImGuiKey_Z)
                                        nvk = 'A' + (ki - ImGuiKey_A);
                                    else if (k >= ImGuiKey_0 && k <= ImGuiKey_9)
                                        nvk = '0' + (ki - ImGuiKey_0);
                                    else if (k >= ImGuiKey_F1 && k <= ImGuiKey_F24)
                                        nvk = VK_F1 + (ki - ImGuiKey_F1);
                                    else switch (k) {
                                        case ImGuiKey_Space:       nvk = VK_SPACE; break;
                                        case ImGuiKey_Enter:       nvk = VK_RETURN; break;
                                        case ImGuiKey_Tab:         nvk = VK_TAB; break;
                                        case ImGuiKey_Backspace:   nvk = VK_BACK; break;
                                        case ImGuiKey_Delete:      nvk = VK_DELETE; break;
                                        case ImGuiKey_Insert:      nvk = VK_INSERT; break;
                                        case ImGuiKey_Home:        nvk = VK_HOME; break;
                                        case ImGuiKey_End:         nvk = VK_END; break;
                                        case ImGuiKey_PageUp:      nvk = VK_PRIOR; break;
                                        case ImGuiKey_PageDown:    nvk = VK_NEXT; break;
                                        case ImGuiKey_LeftArrow:   nvk = VK_LEFT; break;
                                        case ImGuiKey_RightArrow:  nvk = VK_RIGHT; break;
                                        case ImGuiKey_UpArrow:     nvk = VK_UP; break;
                                        case ImGuiKey_DownArrow:   nvk = VK_DOWN; break;
                                        case ImGuiKey_Minus:       nvk = VK_OEM_MINUS; break;
                                        case ImGuiKey_Period:      nvk = VK_OEM_PERIOD; break;
                                        case ImGuiKey_Comma:       nvk = VK_OEM_COMMA; break;
                                        case ImGuiKey_Semicolon:   nvk = VK_OEM_1; break;
                                        case ImGuiKey_Slash:       nvk = VK_OEM_2; break;
                                        case ImGuiKey_GraveAccent: nvk = VK_OEM_3; break;
                                        case ImGuiKey_LeftBracket: nvk = VK_OEM_4; break;
                                        case ImGuiKey_Backslash:   nvk = VK_OEM_5; break;
                                        case ImGuiKey_RightBracket:nvk = VK_OEM_6; break;
                                        case ImGuiKey_Apostrophe:  nvk = VK_OEM_7; break;
                                        default: break;
                                    }
                                    g_hotkey_candidate_error = HOTKEY_CANDIDATE_OK;
                                    g_hotkey_register_error = 0;
                                    if (nvk == 0) {
                                        g_hotkey_candidate_error = HOTKEY_CANDIDATE_UNSUPPORTED_KEY;
                                    } else {
                                        int nmods = 0;
                                        if (io_cap.KeyCtrl)  nmods |= MOD_CONTROL;
                                        if (io_cap.KeyShift) nmods |= MOD_SHIFT;
                                        if (io_cap.KeyAlt)   nmods |= MOD_ALT;
                                        if (io_cap.KeySuper) nmods |= MOD_WIN;

                                        if (nvk == *pvk
                                            && normalize_hotkey_mods(nmods) == normalize_hotkey_mods(*pmods)) {
                                            /* Re-entering the current combination is a no-op, not a conflict
                                             * with our own existing registration. */
                                            g_hotkey_capture_active = false;
                                        } else {
                                        int other_vk, other_mods;
                                        if (target_id == 1) {
                                            other_vk = g_config.hotkey_show_vk;
                                            other_mods = g_config.hotkey_show_mods;
                                        } else {
                                            other_vk = g_config.hotkey_toggle_vk;
                                            other_mods = g_config.hotkey_toggle_mods;
                                        }
                                        hotkey_candidate_result_t valid =
                                            validate_hotkey_candidate(nvk, nmods, other_vk, other_mods);
                                        if (valid != HOTKEY_CANDIDATE_OK) {
                                            g_hotkey_candidate_error = valid;
                                        } else {
                                            int slot = target_id == 1 ? HOTKEY_SLOT_TOGGLE : HOTKEY_SLOT_SHOW;
                                            /* Candidate must register successfully before the live
                                             * config or the old working binding is touched. */
                                            if (replace_registered_hotkey(slot, nvk, nmods)) {
                                                *pvk = nvk;
                                                *pmods = nmods;
                                                settings_changed = true;
                                                g_hotkey_capture_active = false;
                                            } else {
                                                g_hotkey_register_error = g_hotkey_runtime[slot].last_error;
                                            }
                                        }
                                        }
                                    }
                                    break;
                                }
                            }
                        }
                    }

                    /* Per-slot truth: never imply a binding works merely because a key is displayed. */
                    int slot = target_id == 1 ? HOTKEY_SLOT_TOGGLE : HOTKEY_SLOT_SHOW;
                    hotkey_runtime_t &rt = g_hotkey_runtime[slot];
                    /* Indentation belongs to the layout, not to translatable text. */
                    const float status_indent = ImGui::CalcTextSize("  ").x;
                    ImGui::Indent(status_indent);
                    if (rt.registered) {
                        ImGui::TextColored(col_ok, "%s", LOC("已注册，当前有效。", "Registered and active."));
                    } else if (*pvk == 0) {
                        ImGui::TextColored(col_warn, "%s",
                            target_id == 1
                                ? LOC("未绑定：鼠标穿透已禁用。", "Unbound: mouse passthrough is disabled.")
                                : LOC("未绑定：已禁止隐藏窗口。", "Unbound: hiding the window is disabled."));
                    } else if (rt.rejected_policy) {
                        ImGui::TextColored(col_err, "%s",
                            target_id == 1
                                ? LOC("不符合快捷键规则，已禁用鼠标穿透；请重新设置。",
                                      "This combination does not meet the hotkey rules; mouse passthrough is disabled. Set it again.")
                                : LOC("不符合快捷键规则，已禁止隐藏窗口；请重新设置。",
                                      "This combination does not meet the hotkey rules; hiding the window is disabled. Set it again."));
                    } else {
                        char err_text[384];
                        snprintf(err_text, sizeof(err_text),
                                 target_id == 1
                                     ? LOC("无法使用：%s（错误代码 %lu）。鼠标穿透已禁用。",
                                           "Unavailable: %s (error code %lu). Mouse passthrough is disabled.")
                                     : LOC("无法使用：%s（错误代码 %lu）。已禁止隐藏窗口。",
                                           "Unavailable: %s (error code %lu). Hiding the window is disabled."),
                                 hotkey_error_reason(rt.last_error), (unsigned long)rt.last_error);
                        ImGui::TextColored(col_err, "%s", err_text);
                    }

                    if (g_hotkey_capture_active && g_hotkey_capture_target == target_id) {
                        if (g_hotkey_candidate_error != HOTKEY_CANDIDATE_OK) {
                            ImGui::TextColored(col_err, "%s", hotkey_candidate_error_text(g_hotkey_candidate_error));
                        } else if (g_hotkey_register_error != 0) {
                            char err_text[384];
                            if (rt.registered) {
                                snprintf(err_text, sizeof(err_text),
                                         LOC("无法使用：%s（错误代码 %lu）。原来的快捷键仍然有效。",
                                             "Unavailable: %s (error code %lu). The previous hotkey is still active."),
                                         hotkey_error_reason(g_hotkey_register_error),
                                         (unsigned long)g_hotkey_register_error);
                            } else {
                                snprintf(err_text, sizeof(err_text),
                                         LOC("无法使用：%s（错误代码 %lu）。",
                                             "Unavailable: %s (error code %lu)."),
                                         hotkey_error_reason(g_hotkey_register_error),
                                         (unsigned long)g_hotkey_register_error);
                            }
                            ImGui::TextColored(col_err, "%s", err_text);
                        }
                    }
                    ImGui::Unindent(status_indent);
                };

                hotkey_button("切换穿透", "Toggle Passthrough",
                    &g_config.hotkey_toggle_vk, &g_config.hotkey_toggle_mods, 1);
                hotkey_button("显示窗口", "Show Window",
                    &g_config.hotkey_show_vk, &g_config.hotkey_show_mods, 2);

                ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f),
                    LOC("快捷键必须包含 Ctrl、Alt、Shift 之一；不支持 Windows 键组合与 F12。",
                        "Hotkeys must include at least one of Ctrl, Alt, or Shift; Windows-key combinations and F12 are not supported."));
            }

            ImGui::Separator();

            /* ---- Framerate control (multi-profile, no vsync by default) ---- */
            {
                ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                    LOC("帧率控制", "Framerate control"));

                /* Vsync toggle */
                if (ImGui::Checkbox(LOC("垂直同步", "VSync"), &g_config.vsync_enabled)) settings_changed = true;
                if (g_config.vsync_enabled) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.15f, 1.0f),
                        LOC("部分系统上，开启垂直同步可能导致高 CPU 占用。",
                            "On some systems, VSync may cause high CPU usage."));
                }
                if (g_was_legacy_upgrade) {
                    ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.15f, 1.0f),
                        LOC("已从旧版配置升级，垂直同步已自动关闭。如需开启请手动勾选。",
                            "VSync was turned off after upgrading from an older config. Re-enable it above if needed."));
                }

                /* Auto-detect monitor refresh rate */
                {
                    bool old_auto = g_config.auto_detect_refresh;
                    if (ImGui::Checkbox(LOC("自动检测显示器刷新率", "Auto-detect monitor refresh rate"),
                                        &g_config.auto_detect_refresh)) {
                        settings_changed = true;
                        if (g_config.auto_detect_refresh && !old_auto) {
                            overlay_apply_auto_refresh();
                        }
                    }
                }

                ImGui::Separator();

                /* Helper: FPS input with +/-1 buttons and 15/30/60 presets */
                auto fps_input = [&](const char* label, const char* label_en, int* fps, bool disabled) {
                    ImGui::Text("%s", LOC(label, label_en));
                    ImGui::SameLine(180.0f);
                    ImGui::PushItemWidth(60.0f);
                    ImGuiInputTextFlags flags = ImGuiInputTextFlags_None;
                    if (disabled) flags |= ImGuiInputTextFlags_ReadOnly;
                    if (disabled) ImGui::BeginDisabled();
                    if (ImGui::InputInt((std::string("##fps_") + label_en).c_str(), fps, 0, 0, flags)) {
                        if (*fps < 15) *fps = 15;
                        if (*fps > 400) *fps = 400;
                        settings_changed = true;
                    }
                    if (disabled) ImGui::EndDisabled();
                    ImGui::PopItemWidth();
                    ImGui::SameLine();
                    if (disabled) ImGui::BeginDisabled();
                    if (ImGui::SmallButton((std::string("15##") + label_en).c_str())) { *fps = 15;  settings_changed = true; }
                    ImGui::SameLine();
                    if (ImGui::SmallButton((std::string("30##") + label_en).c_str())) { *fps = 30;  settings_changed = true; }
                    ImGui::SameLine();
                    if (ImGui::SmallButton((std::string("60##") + label_en).c_str())) { *fps = 60;  settings_changed = true; }
                    if (disabled) ImGui::EndDisabled();
                };

                ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f),
                    LOC("优先级：打开设置时 FPS > 可点击时 FPS > 点击穿透时 FPS。范围 15-400。",
                        "Priority: Settings FPS > Clickable FPS > Passthrough FPS. Range 15-400."));

                if (!g_config.vsync_enabled) {
                    bool auto_locked = g_config.auto_detect_refresh;

                    fps_input("点击穿透时 FPS", "Passthrough FPS", &g_config.fps_passthrough, false);
                    fps_input("可点击时 FPS", "Clickable FPS", &g_config.fps_clickable, auto_locked);
                    fps_input("打开设置时 FPS", "Settings FPS", &g_config.fps_settings_open, auto_locked);

                    if (auto_locked) {
                        ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f),
                            LOC("可点击时 FPS 和打开设置时 FPS 已自动设为显示器刷新率。",
                                "Clickable FPS and Settings FPS are set automatically from the monitor refresh rate."));
                    }
                } else {
                    ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f),
                        LOC("开启垂直同步时，上述帧率设置无效。",
                            "When VSync is enabled, the FPS settings above have no effect."));
                }
            }

            // Only refresh window properties when the user actually changed a relevant setting
            if (settings_changed) {
                apply_config_to_window();
            }

            ImGui::Separator();

            if (g_window_hidden) {
                if (ImGui::Button(LOC("显示窗口", "Show Window"), ImVec2(-1.0f, 0.0f))) {
                    g_window_hidden = false;
                    g_user_hid_window = false;
                    glfwShowWindow(g_window);
                }
            }

            if (ImGui::Button(LOC("重置窗口位置", "Reset Position"), ImVec2(-1.0f, 0.0f))) {
                overlay_config_t def = overlay_config_default();
                g_config.window_x = def.window_x;
                g_config.window_y = def.window_y;
                g_config.window_width = def.window_width;
                g_config.window_height = def.window_height;
                glfwSetWindowPos(g_window, g_config.window_x, g_config.window_y);
                glfwSetWindowSize(g_window, g_config.window_width, g_config.window_height);
                settings_changed = true;
                if (g_window_hidden) {
                    g_window_hidden = false;
                    g_user_hid_window = false;
                    glfwShowWindow(g_window);
                }
            }

            if (ImGui::Button(LOC("重置所有设置", "Reset All Settings"), ImVec2(-1.0f, 0.0f))) {
                overlay_config_t def = overlay_config_default();
                g_config.alpha             = def.alpha;
                g_config.text_alpha        = def.text_alpha;
                g_config.window_scale      = def.window_scale;
                g_config.mouse_passthrough = def.mouse_passthrough;
                g_config.always_on_top     = def.always_on_top;
                g_config.max_visible_speakers = def.max_visible_speakers;
                g_config.dangerous_alpha_allowed = def.dangerous_alpha_allowed;
                g_config.show_all_users       = def.show_all_users;
                g_config.show_recent_speakers = def.show_recent_speakers;
                g_config.idle_user_alpha   = def.idle_user_alpha;
                g_config.idle_timeout_seconds = def.idle_timeout_seconds;
                g_config.show_current_channel_only = def.show_current_channel_only;
                g_config.mumble_logging_enabled = def.mumble_logging_enabled;
                g_config.vsync_enabled      = def.vsync_enabled;
                g_config.fps_passthrough    = def.fps_passthrough;
                g_config.fps_clickable      = def.fps_clickable;
                g_config.fps_settings_open  = def.fps_settings_open;
                g_config.auto_detect_refresh = def.auto_detect_refresh;
                g_config.hotkey_toggle_vk   = def.hotkey_toggle_vk;
                g_config.hotkey_toggle_mods = def.hotkey_toggle_mods;
                g_config.hotkey_show_vk     = def.hotkey_show_vk;
                g_config.hotkey_show_mods   = def.hotkey_show_mods;
                /* Re-register all hotkeys with defaults */
                unregister_all_hotkeys();
                register_all_hotkeys();
                /* Re-detect when resetting all settings */
                overlay_apply_auto_refresh();
                g_config.window_x = def.window_x;
                g_config.window_y = def.window_y;
                g_config.window_width = def.window_width;
                g_config.window_height = def.window_height;
                glfwSetWindowPos(g_window, g_config.window_x, g_config.window_y);
                glfwSetWindowSize(g_window, g_config.window_width, g_config.window_height);
                {
                    ImGuiIO& io_reset = ImGui::GetIO();
                    io_reset.FontGlobalScale = g_config.window_scale;
                }
                settings_changed = true;
                if (g_window_hidden) {
                    g_window_hidden = false;
                    g_user_hid_window = false;
                    glfwShowWindow(g_window);
                }
            }

            /* Save config to disk when settings change or panel is about to close */
            if (settings_changed || !g_settings_open) {
                overlay_config_save();
            }
        ImGui::End();
    }

    /* ================================================================
     * Render
     * ================================================================ */
    ImGui::Render();

    {
        int fb_w, fb_h;
        glfwGetFramebufferSize(g_window, &fb_w, &fb_h);
        glViewport(0, 0, fb_w, fb_h);
        /* Preserve alpha 0 when clearing so DWM can compose the transparent framebuffer correctly. */
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }

    ImDrawData *draw_data = ImGui::GetDrawData();
    if (draw_data != NULL) {
        ImGui_ImplOpenGL3_RenderDrawData(draw_data);
    }

    {
        ImGuiIO& io = ImGui::GetIO();
        if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
            ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
            /* Only perform per-viewport context switches when there are
             * actually detached platform windows (e.g. Settings panel).
             * When only the main viewport exists (Size == 1), the
             * makeContextCurrent + UpdatePlatformWindows + RenderPlatformWindowsDefault
             * dance is a no-op that still calls into wglMakeCurrent every frame,
             * wasting ~9% CPU according to profiling. */
            if (pio.Viewports.Size > 1) {
                GLFWwindow *backup_current = glfwGetCurrentContext();
                ImGui::UpdatePlatformWindows();
                ImGui::RenderPlatformWindowsDefault();
                glfwMakeContextCurrent(backup_current);
            }
        }
    }

    /*
     * Manage all detached ImGui viewports (e.g., Settings window):
     * hide them from the taskbar and synchronize their TopMost status.
     *
     * Cache g_last_topmost so the expensive GetPlatformIO + enumeration
     * is only done when the setting actually changes.  The inner loop
     * already short-circuits per-viewport if no update is needed.
     */
    if (g_config.always_on_top != g_last_topmost) {
        g_last_topmost = g_config.always_on_top;
        HWND main_hwnd = glfwGetWin32Window(g_window);
        ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
        for (int i = 0; i < pio.Viewports.Size; i++) {
            ImGuiViewport* vp = pio.Viewports[i];
            if (vp->PlatformHandle != NULL) {
                HWND hwnd = glfwGetWin32Window((GLFWwindow*)vp->PlatformHandle);

                /* Exclude the main overlay window, which is already managed by apply_config_to_window() */
                if (hwnd != NULL && hwnd != main_hwnd) {
                    LONG_PTR exstyle = GetWindowLongPtr(hwnd, GWL_EXSTYLE);

                    /* Ensure the viewport remains a tool window (hidden from taskbar) */
                    LONG_PTR needed = exstyle | WS_EX_TOOLWINDOW;
                    needed &= ~WS_EX_APPWINDOW;

                    /* Check if the current Z-order state matches the global setting */
                    bool is_topmost = (exstyle & WS_EX_TOPMOST) != 0;
                    bool needs_z_update = (is_topmost != g_config.always_on_top);

                    if (exstyle != needed || needs_z_update) {
                        SetWindowLongPtr(hwnd, GWL_EXSTYLE, needed);

                        /* Apply HWND_TOPMOST or HWND_NOTOPMOST dynamically */
                        HWND insert_after = g_config.always_on_top ? HWND_TOPMOST : HWND_NOTOPMOST;
                        SetWindowPos(hwnd, insert_after, 0, 0, 0, 0,
                                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE
                                     | SWP_FRAMECHANGED | SWP_NOREDRAW);
                    }
                }
            }
        }
    }

    glfwSwapBuffers(g_window);
    PROF_TICK();

    /* ---- Debug: periodic FPS + per-stage profiling (after full frame) ---- */
    if (g_config.debug_show_fps) {
        double now = glfwGetTime();
        if (now - g_last_fps_log_time >= 10.0) {
            g_last_fps_log_time = now;
            if (g_prof_idx >= 4 && g_prof_freq.QuadPart > 0) {
                double us[4];
                const LARGE_INTEGER *prev = &g_prof_t0;
                for (int pi = 0; pi < 4; pi++) {
                    us[pi] = (double)(g_prof_t1[pi].QuadPart - prev->QuadPart)
                           * 1000000.0 / (double)g_prof_freq.QuadPart;
                    prev = &g_prof_t1[pi];
                }
                long long wrp_skip = 0, wrp_pass = 0;
                OverlayGlfwAttribGetStats(&wrp_skip, &wrp_pass);
                long long wrp_total = wrp_skip + wrp_pass;
                int wrp_pct = wrp_total > 0 ? (int)(100LL * wrp_skip / wrp_total) : 0;
                OW_LOGF("FPS: %.1f (tgt:%d)  [poll:%.0fus newfrm:%.0fus keys+speak:%.0fus ui+rendr+swap:%.0fus]  wrapper: %lld/%lld saved (%d%%)",
                        (double)ImGui::GetIO().Framerate,
                        g_frame_target_interval > 0.0 ? (int)(1.0 / g_frame_target_interval) : 0,
                        us[0], us[1], us[2], us[3],
                        wrp_skip, wrp_total, wrp_pct);
            }
        }
    }

    /* ---- Recalculate target FPS based on priority rules ---- */
    if (!g_config.vsync_enabled && !g_window_hidden) {
        int target_fps;
        if (g_settings_open) {
            /* Highest priority: settings panel is open */
            target_fps = g_config.fps_settings_open;
        } else if (!g_config.mouse_passthrough) {
            /* Window is clickable (not in passthrough mode) */
            target_fps = g_config.fps_clickable;
        } else {
            /* Passthrough mode */
            target_fps = g_config.fps_passthrough;
        }
        if (target_fps < 1) target_fps = 1;
        if (target_fps > 400) target_fps = 400;
        g_frame_target_interval = 1.0 / (double)target_fps;
    }

    /* ---- Frame pacing via high-resolution waitable timer ----
     * Sleeps the full remaining time in a single SetWaitableTimer call.
     * The timer has sub-ms precision on Win10 1803+; any late-wake jitter
     * (typically < 1 ms) is absorbed by g_last_frame_time resetting to the
     * actual wall-clock time — it does not accumulate across frames.
     * Fallback: Sleep() when no waitable timer is available (extremely rare). */
    if (g_frame_target_interval > 0.0) {
        double now = glfwGetTime();
        if (g_last_frame_time > 0.0) {
            double remaining = g_last_frame_time + g_frame_target_interval - now;

            if (remaining > 0.0) {
                if (g_frame_timer != NULL) {
                    /* SetWaitableTimer with 100ns units.
                     * Negative QuadPart = relative time. */
                    LARGE_INTEGER due;
                    due.QuadPart = (LONGLONG)(remaining * -10000000.0);
                    if (due.QuadPart == 0) {
                        due.QuadPart = -1;  /* minimum non-zero relative time */
                    }
                    SetWaitableTimer(g_frame_timer, &due, 0, NULL, NULL, FALSE);
                    WaitForSingleObject(g_frame_timer, INFINITE);
                } else {
                    /* Last-resort fallback: Sleep().
                     * On modern Windows with timeBeginPeriod(1) this gives ~1ms
                     * granularity. Without it, ~15.6ms — but this path is only
                     * reached if BOTH CreateWaitableTimerExW and CreateWaitableTimer
                     * failed, which is extremely unlikely. */
                    DWORD sleep_ms = (DWORD)(remaining * 1000.0);
                    if (sleep_ms > 0) {
                        Sleep(sleep_ms);
                    }
                }
            }
        }
        g_last_frame_time = glfwGetTime();
    }

    /* Track window position / size for config persistence */
    glfwGetWindowPos(g_window, &g_config.window_x, &g_config.window_y);
    glfwGetWindowSize(g_window, &g_config.window_width, &g_config.window_height);

    return true;
}

/* ========================================================================
 * Shutdown
 * ======================================================================== */
/* ---- atexit handler: ensure timeEndPeriod even on abnormal exit ---- */
static void cleanup_time_period(void) {
    if (g_using_time_period) {
        timeEndPeriod(1);
        g_using_time_period = false;
    }
}

void overlay_window_shutdown(void) {
    if (g_frame_timer != NULL) {
        CloseHandle(g_frame_timer);
        g_frame_timer = NULL;
    }
    cleanup_time_period();

    unregister_all_hotkeys();

    if (g_window != NULL) {
        if (g_prev_wndproc != NULL) {
            HWND hwnd = glfwGetWin32Window(g_window);
            if (hwnd != NULL) {
                SetWindowLongPtr(hwnd, GWLP_WNDPROC, (LONG_PTR)g_prev_wndproc);
            }
            g_prev_wndproc = NULL;
        }
        overlay_config_save();

        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext();
        glfwDestroyWindow(g_window);
        g_window = NULL;
    }
    glfwTerminate();
}

/* ========================================================================
 * Get current config
 * ======================================================================== */
void overlay_window_get_config(overlay_config_t *cfg) {
    *cfg = g_config;
}

/* ========================================================================
 * Request API — called from Mumble main thread
 * ======================================================================== */
void overlay_window_request_show(void) {
    g_request_show = true;
}

void overlay_window_request_reset_position(void) {
    g_request_reset_position = true;
}