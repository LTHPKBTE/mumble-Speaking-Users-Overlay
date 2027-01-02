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
#include "imgui_internal.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include "misc/freetype/imgui_freetype.h"

#include <GLFW/glfw3.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>

#include <windows.h>

#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

/* ---- Overlay internal headers ---- */
#include "overlay_window.h"
#include "display_order.h"
#include "inspect_hold.h"
#include "monotonic_clock.h"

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
static overlay_config_t g_config;

static void detect_system_language(int language_mode) {
    if (language_mode == OVERLAY_LANGUAGE_ZH) {
        g_lang_is_chinese = 1;
        return;
    }
    if (language_mode == OVERLAY_LANGUAGE_EN) {
        g_lang_is_chinese = 0;
        return;
    }
#ifdef OVERLAY_STANDALONE_TEST
    /* Test harness only: choose the automatic-detection result on one desktop. */
    char test_lang[16];
    DWORD test_lang_len = GetEnvironmentVariableA("OVERLAY_TEST_LANGUAGE", test_lang, sizeof(test_lang));
    if (test_lang_len > 0 && test_lang_len < sizeof(test_lang)) {
        if (_stricmp(test_lang, "en") == 0) {
            g_lang_is_chinese = 0;
            return;
        }
        if (_stricmp(test_lang, "zh") == 0) {
            g_lang_is_chinese = 1;
            return;
        }
    }
#endif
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
    const char *custom = g_config.custom_title;
    while (*custom == ' ' || *custom == '\t') custom++;
    if (*custom != '\0') return custom;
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
        case 4: return LOC("静音", "Muted");
        default: return LOC("空闲", "Idle");
    }
}

static const char *ui_text_more(void) {
    return LOC("--- 更多 ---", "--- More ---");
}

static const char *ui_text_not_connected(void) {
    return LOC("暂未连接任何服务器", "Not connected to any server.");
}

/* ========================================================================
 * Internal state
 * ======================================================================== */
static GLFWwindow      *g_window         = NULL;
static bool             g_settings_open  = false;
static bool             g_first_frame    = true;
static bool             g_window_hidden  = false;   /* user clicked close */
static bool             g_user_hid_window = false;  /* true when user clicked X */
static bool             g_user_saw_speaking_after_hide = false;

/* ---- Request flags (set from Mumble main thread, consumed by render thread) ---- */
static volatile bool    g_request_show          = false;
static volatile bool    g_request_reset_position = false;
static volatile LONG    g_server_connected      = 0; /* set from Mumble thread, read by renderer */

/* ---- Event-driven wake-up. Auto-reset event signalled by Mumble callbacks. ---- */
static HANDLE           g_redraw_event          = NULL;
static volatile LONG    g_redraw_pending        = 0; /* request arrived before event creation */

/* ---- DPI / FreeType font state ---- */
static UINT             g_window_dpi            = 96;
static float            g_dpi_scale             = 1.0f;
static bool             g_dpi_change_pending    = false;
static bool             g_font_rebuild_pending  = false;
static bool             g_freetype_loader_set   = false;

/* ---- RegisterHotKey conflict flag — triggers settings auto-popup on first frame ---- */
static volatile bool    g_hotkey_conflict_on_init = false;

/* ---- Optimization: cached values to avoid redundant work ---- */
static bool   g_last_topmost     = true;    /* last always_on_top for viewport mgmt */
static HWND   g_settings_hwnd_placed = NULL; /* detached Settings window already positioned */
static HWND   g_settings_hwnd_pending = NULL;
static int    g_settings_pending_frames = 0;
static int    g_settings_placed_x = 0;
static int    g_settings_placed_y = 0;

/* ---- User list scrolling / activity state ---- */
static double  g_last_mouse_activity_time = 0.0; /* ImGui::GetTime() of last hover/scroll */
static bool    g_scrolled_by_user         = false; /* user manually scrolled */
static float   g_last_scroll_y            = 0.0f;  /* last known scroll position */

/* ---- Sticky visible roster and event-driven debounce state ---- */
static display_order_t g_display_order;
static bool            g_order_fixed_mode = false;
static int             g_order_visible_capacity = 0;
static inspect_hold_t  g_inspect_hold;

/* ---- Drag state (smooth window dragging) ---- */
static bool    g_drag_active  = false;
static int     g_drag_win_x   = 0;
static int     g_drag_win_y   = 0;
static float   g_drag_mouse_x = 0.0f;
static float   g_drag_mouse_y = 0.0f;

/* ---- Height auto-sizing ---- */
static int     g_last_content_h = 0;

/* ---- Redraw scheduling ----
 * followup_frames counts transient frames still owed after the current one
 * (layout settling, viewport placement, font rebuilds). Timed redraws such as
 * the text cursor blink are handled separately through a monotonic deadline. */
#define OVERLAY_UI_SETTLE_FRAMES 8u
static uint32_t g_ui_followup_frames = 0;
static bool     g_ui_settings_was_open = false;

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
static void overlay_rebuild_fonts_and_style(void);
static bool overlay_handle_font_rebuilds(void);
static void overlay_update_settings_window(void);
static void overlay_request_ui_frames(uint32_t frames);
static void overlay_wait_for_work(uint32_t timeout_ms);
static DWORD overlay_next_wake_timeout_ms(uint64_t poll_deadline_ms, uint64_t order_deadline_ms,
                                          uint64_t ui_deadline_ms);

/* ========================================================================
 * Fonts: FreeType + LightHinting, system Segoe UI + Microsoft YaHei
 * ======================================================================== */
#define OVERLAY_FONT_BASE_SIZE 16.0f

/* Latin, punctuation and symbols are taken from Segoe UI. */
static const ImWchar k_overlay_latin_ranges[] = {
    0x0020, 0x00FF,   /* Basic Latin + Latin-1 Supplement */
    0x0100, 0x024F,   /* Latin Extended-A/B */
    0x2000, 0x206F,   /* General Punctuation */
    0x20A0, 0x20CF,   /* Currency Symbols */
    0x2190, 0x21FF,   /* Arrows */
    0x2200, 0x22FF,   /* Mathematical Operators */
    0x2460, 0x24FF,   /* Enclosed Alphanumerics */
    0x2500, 0x257F,   /* Box Drawing */
    0x25A0, 0x25FF,   /* Geometric Shapes (includes the row bullet) */
    0x2600, 0x26FF,   /* Miscellaneous Symbols */
    0x2700, 0x27BF,   /* Dingbats */
    0
};

/* CJK punctuation, kana, ideographs and fullwidth forms come from YaHei. */
static const ImWchar k_overlay_cjk_ranges[] = {
    0x2E80, 0x2EFF,   /* CJK Radicals Supplement */
    0x3000, 0x30FF,   /* CJK Symbols and Punctuation + Hiragana/Katakana */
    0x3100, 0x312F,   /* Bopomofo */
    0x3190, 0x31FF,   /* Kanbun, Bopomofo Extended, Katakana Phonetic Extensions */
    0x3200, 0x32FF,   /* Enclosed CJK Letters and Months */
    0x3400, 0x4DBF,   /* CJK Unified Ideographs Extension A */
    0x4E00, 0x9FFF,   /* CJK Unified Ideographs */
    0xF900, 0xFAFF,   /* CJK Compatibility Ideographs */
    0xFE10, 0xFE1F,   /* Vertical Forms */
    0xFE30, 0xFE4F,   /* CJK Compatibility Forms */
    0xFF00, 0xFFEF,   /* Halfwidth and Fullwidth Forms */
    0
};

/* Used only if Segoe UI is unavailable and YaHei has to become the primary. */
static const ImWchar k_overlay_all_ranges[] = {
    0x0020, 0x024F,
    0x2000, 0x206F,
    0x20A0, 0x20CF,
    0x2190, 0x22FF,
    0x2460, 0x257F,
    0x25A0, 0x27BF,
    0x2E80, 0x2EFF,
    0x3000, 0x32FF,
    0x3400, 0x4DBF,
    0x4E00, 0x9FFF,
    0xF900, 0xFAFF,
    0xFE10, 0xFE1F,
    0xFE30, 0xFE4F,
    0xFF00, 0xFFEF,
    0
};

static std::string system_font_path(const char *filename) {
    char windir[MAX_PATH];
    UINT len = GetWindowsDirectoryA(windir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return std::string();
    std::string path(windir);
    path += "\\Fonts\\";
    path += filename;
    return path;
}

static bool font_file_available(const std::string &path) {
    if (path.empty()) return false;
    DWORD attrs = GetFileAttributesA(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

/* LightHinting stays in FreeType's grayscale FT_RENDER_MODE_NORMAL path.
 * Do not add LCD or LCD_V targets: subpixel coverage is unsuitable for a
 * transparent, composited overlay. */
static ImFontConfig overlay_font_config(void) {
    ImFontConfig cfg;
    cfg.FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LightHinting;
    cfg.FontNo = 0;
    cfg.OversampleH = 1;
    cfg.OversampleV = 1;
    return cfg;
}

/*
 * (Re)build the atlas and derived style metrics for the current DPI and user
 * scale. Called once before the first frame and between frames whenever DPI
 * changes or the user's scale setting is committed.
 */
static void overlay_rebuild_fonts_and_style(void) {
    ImGuiIO& io = ImGui::GetIO();
    ImFontAtlas* atlas = io.Fonts;

    float dpi_scale = (float)g_window_dpi / 96.0f;
    if (dpi_scale < 0.75f) dpi_scale = 0.75f;
    if (dpi_scale > 4.0f)  dpi_scale = 4.0f;
    float user_scale = g_config.window_scale;
    if (user_scale < 1.0f) user_scale = 1.0f;
    if (user_scale > 4.0f) user_scale = 4.0f;
    float ui_scale = dpi_scale * user_scale;
    if (ui_scale > 8.0f) ui_scale = 8.0f;
    float font_px = OVERLAY_FONT_BASE_SIZE * ui_scale;

    if (!g_freetype_loader_set) {
        atlas->SetFontLoader(ImGuiFreeType::GetFontLoader());
        g_freetype_loader_set = true;
    }
    atlas->FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LightHinting;
    atlas->ClearFonts();

    ImFontConfig primary_cfg = overlay_font_config();
    ImFont* primary = NULL;
    const char* primary_name = NULL;
    const char* cjk_name = NULL;

    /* Preferred: Segoe UI for Latin/symbols, with YaHei merged for CJK. */
    std::string segoe_path = system_font_path("segoeui.ttf");
    if (font_file_available(segoe_path)) {
        primary = atlas->AddFontFromFileTTF(segoe_path.c_str(), font_px, &primary_cfg,
                                            k_overlay_latin_ranges);
        if (primary != NULL) primary_name = "segoeui.ttf";
    }

    static const char* cjk_candidates[] = {
        "msyh.ttc",      /* Microsoft YaHei */
        "msyhbd.ttc",    /* Microsoft YaHei Bold */
        "simhei.ttf",    /* SimHei */
        "simsun.ttc",    /* SimSun */
        NULL
    };

    if (primary != NULL) {
        for (int i = 0; cjk_candidates[i] != NULL; i++) {
            std::string cjk_path = system_font_path(cjk_candidates[i]);
            if (!font_file_available(cjk_path)) continue;
            ImFontConfig merge_cfg = overlay_font_config();
            merge_cfg.MergeMode = true;
            if (atlas->AddFontFromFileTTF(cjk_path.c_str(), font_px, &merge_cfg,
                                          k_overlay_cjk_ranges) != NULL) {
                cjk_name = cjk_candidates[i];
                break;
            }
        }
    } else {
        /* No Segoe UI: try a system CJK font as the primary face. */
        for (int i = 0; cjk_candidates[i] != NULL; i++) {
            std::string cjk_path = system_font_path(cjk_candidates[i]);
            if (!font_file_available(cjk_path)) continue;
            primary = atlas->AddFontFromFileTTF(cjk_path.c_str(), font_px, &primary_cfg,
                                                k_overlay_all_ranges);
            if (primary != NULL) {
                primary_name = cjk_candidates[i];
                cjk_name = cjk_candidates[i];
                break;
            }
        }
    }

    if (primary == NULL) {
        /* Last resort: ImGui's embedded vector font, still through FreeType. */
        ImFontConfig fallback_cfg = overlay_font_config();
        primary = atlas->AddFontDefaultVector(&fallback_cfg);
        primary_name = "embedded default font";
        OW_LOG("System fonts unavailable; using embedded vector font (CJK glyphs unavailable)");
    }

    io.FontDefault = NULL;

    /* Rebuild from fresh defaults so repeated DPI changes never compound
     * padding or rounding. window_scale now scales the whole UI, not just text. */
    ImGuiStyle fresh;
    fresh.ScaleAllSizes(ui_scale);
    fresh.FontSizeBase = font_px;
    fresh.FontScaleMain = 1.0f;
    fresh.FontScaleDpi = 1.0f;
    fresh.Alpha = 1.0f;
    fresh.Colors[ImGuiCol_WindowBg].w = clamp01f(g_config.alpha);
    fresh.Colors[ImGuiCol_ChildBg].w = 0.0f;
    ImGui::GetStyle() = fresh;

    g_dpi_scale = dpi_scale;
    OW_LOGF("Fonts rebuilt: DPI %u (%.2fx), UI scale %.2fx, %.1fpx, %s%s%s, FreeType LightHinting (grayscale)",
            (unsigned)g_window_dpi, (double)dpi_scale, (double)ui_scale, (double)font_px,
            primary_name ? primary_name : "none",
            (cjk_name != NULL && primary_name != cjk_name) ? " + " : "",
            (cjk_name != NULL && primary_name != cjk_name) ? cjk_name : "");
}

static bool overlay_handle_font_rebuilds(void) {
    bool rebuilt = false;
#ifdef OVERLAY_STANDALONE_TEST
    /* Test harness only: exercise the same runtime atlas/style rebuild used
     * by DPI changes and the scale slider, optionally at a new user scale. */
    static uint64_t test_start_ms = 0;
    static bool test_rebuild_done = false;
    if (!test_rebuild_done) {
        if (test_start_ms == 0) test_start_ms = monotonic_now_ms();
        char delay_text[32];
        DWORD n = GetEnvironmentVariableA("OVERLAY_TEST_REBUILD_MS", delay_text, sizeof(delay_text));
        if (n > 0 && n < sizeof(delay_text)) {
            int delay_ms = atoi(delay_text);
            if (delay_ms > 0 && monotonic_now_ms() - test_start_ms >= (uint64_t)delay_ms) {
                char scale_text[32];
                if (GetEnvironmentVariableA("OVERLAY_TEST_SCALE", scale_text, sizeof(scale_text)) > 0) {
                    float new_scale = (float)atof(scale_text);
                    if (new_scale >= 1.0f && new_scale <= 4.0f) g_config.window_scale = new_scale;
                }
                g_font_rebuild_pending = true;
                test_rebuild_done = true;
            }
        }
    }
#endif
    if (g_dpi_change_pending) {
        g_dpi_change_pending = false;
        HWND hwnd = g_window ? glfwGetWin32Window(g_window) : NULL;
        if (hwnd != NULL) {
            UINT dpi = GetDpiForWindow(hwnd);
            if (dpi >= 48 && dpi <= 768) g_window_dpi = dpi;
        }
        g_font_rebuild_pending = true;
    }
    if (g_font_rebuild_pending) {
        g_font_rebuild_pending = false;
        overlay_rebuild_fonts_and_style();
        rebuilt = true;
    }
    return rebuilt;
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
 * Configuration defaults
 * ======================================================================== */
static const float k_overlay_default_state_colors[OVERLAY_STATE_COLOR_COUNT][3] = {
    { 0.70f, 0.70f, 0.70f }, /* Idle */
    { 0.20f, 1.00f, 0.30f }, /* Talking */
    { 1.00f, 0.90f, 0.20f }, /* Whisper */
    { 1.00f, 0.25f, 0.25f }, /* Shout */
    { 0.45f, 0.72f, 1.00f }  /* Muted while transmitting */
};

/* One persisted RGB triple per Mumble talking state, in state order. */
static const char *const k_overlay_color_keys[OVERLAY_STATE_COLOR_COUNT] = {
    "idle", "talking", "whisper", "shout", "muted"
};

static void overlay_trim_title(char *title) {
    char *start = title;
    while (*start == ' ' || *start == '\t') start++;
    if (start != title) memmove(title, start, strlen(start) + 1);
    size_t len = strlen(title);
    while (len > 0 && (title[len - 1] == ' ' || title[len - 1] == '\t')) {
        title[--len] = '\0';
    }
}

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
    cfg.fixed_speaker_order  = false;
    cfg.dangerous_alpha_allowed = false;
    cfg.show_all_users       = true;   /* always show all known users */
    cfg.show_recent_speakers = false;  /* off by default */
    cfg.idle_user_alpha   = 0.3f;
    cfg.idle_timeout_seconds = 5;
    cfg.show_current_channel_only = false;
    cfg.mumble_logging_enabled = true;
    cfg.language = OVERLAY_LANGUAGE_AUTO;
    cfg.custom_title[0] = '\0';
    memcpy(cfg.state_colors, k_overlay_default_state_colors, sizeof(cfg.state_colors));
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
    fprintf(f, "fixed_speaker_order=%d\n", g_config.fixed_speaker_order ? 1 : 0);
    fprintf(f, "show_all_users=%d\n",  g_config.show_all_users ? 1 : 0);
    fprintf(f, "show_recent_speakers=%d\n", g_config.show_recent_speakers ? 1 : 0);
    fprintf(f, "idle_user_alpha=%.3f\n",(double)g_config.idle_user_alpha);
    fprintf(f, "idle_timeout_seconds=%d\n", g_config.idle_timeout_seconds);
    fprintf(f, "show_current_channel_only=%d\n", g_config.show_current_channel_only ? 1 : 0);
    fprintf(f, "mumble_logging_enabled=%d\n", g_config.mumble_logging_enabled ? 1 : 0);
    fprintf(f, "language=%d\n", g_config.language);
    {
        char saved_title[OVERLAY_TITLE_MAX_BYTES];
        memcpy(saved_title, g_config.custom_title, sizeof(saved_title));
        saved_title[sizeof(saved_title) - 1] = '\0';
        overlay_trim_title(saved_title);
        fprintf(f, "title=%s\n", saved_title);
    }
    for (int state = 0; state < OVERLAY_STATE_COLOR_COUNT; state++) {
        fprintf(f, "state_color_%s=%.6f,%.6f,%.6f\n", k_overlay_color_keys[state],
                (double)g_config.state_colors[state][0],
                (double)g_config.state_colors[state][1],
                (double)g_config.state_colors[state][2]);
    }
    fprintf(f, "hotkey_toggle_vk=%d\n",   g_config.hotkey_toggle_vk);
    fprintf(f, "hotkey_toggle_mods=%d\n",  g_config.hotkey_toggle_mods);
    fprintf(f, "hotkey_show_vk=%d\n",     g_config.hotkey_show_vk);
    fprintf(f, "hotkey_show_mods=%d\n",    g_config.hotkey_show_mods);
    fclose(f);
}

static void overlay_config_load(overlay_config_t *cfg) {
    /* Start from defaults, then override from file if it exists */
    *cfg = overlay_config_default();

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
        else if (sscanf(line, "fixed_speaker_order=%d", &ival) == 1) cfg->fixed_speaker_order = (ival != 0);
        else if (sscanf(line, "fifo_speaking_order=%d", &ival) == 1) {
            /* Older configs: the checked FIFO option becomes fixed order. */
            cfg->fixed_speaker_order = (ival != 0);
        }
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
        else if (sscanf(line, "language=%d", &ival) == 1) {
            if (ival == OVERLAY_LANGUAGE_AUTO || ival == OVERLAY_LANGUAGE_ZH || ival == OVERLAY_LANGUAGE_EN)
                cfg->language = ival;
        }
        else if (strncmp(line, "title=", 6) == 0) {
            snprintf(cfg->custom_title, sizeof(cfg->custom_title), "%s", line + 6);
            overlay_trim_title(cfg->custom_title);
        }
        else if (strncmp(line, "state_color_", 12) == 0) {
            for (int state = 0; state < OVERLAY_STATE_COLOR_COUNT; state++) {
                char prefix[48];
                snprintf(prefix, sizeof(prefix), "state_color_%s=", k_overlay_color_keys[state]);
                size_t prefix_len = strlen(prefix);
                if (strncmp(line, prefix, prefix_len) != 0) continue;
                float r, g, b;
                if (sscanf(line + prefix_len, "%f,%f,%f", &r, &g, &b) == 3
                    && isfinite(r) && isfinite(g) && isfinite(b)
                    && r >= 0.0f && r <= 1.0f && g >= 0.0f && g <= 1.0f
                    && b >= 0.0f && b <= 1.0f) {
                    cfg->state_colors[state][0] = r;
                    cfg->state_colors[state][1] = g;
                    cfg->state_colors[state][2] = b;
                }
                break;
            }
        }
        else if (sscanf(line, "hotkey_toggle_vk=%d", &ival) == 1)   cfg->hotkey_toggle_vk = ival;
        else if (sscanf(line, "hotkey_toggle_mods=%d", &ival) == 1)  cfg->hotkey_toggle_mods = ival;
        else if (sscanf(line, "hotkey_show_vk=%d", &ival) == 1)     cfg->hotkey_show_vk = ival;
        else if (sscanf(line, "hotkey_show_mods=%d", &ival) == 1)    cfg->hotkey_show_mods = ival;
        /* hotkey_compat_mode, fps_idle, idle_fps_timeout are no longer
         * supported — silently ignore if present in old configs */
    }
    fclose(f);
    cfg->custom_title[sizeof(cfg->custom_title) - 1] = '\0';
    overlay_trim_title(cfg->custom_title);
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
        g_config.fixed_speaker_order = cfg->fixed_speaker_order;
        g_config.dangerous_alpha_allowed = cfg->dangerous_alpha_allowed;
        g_config.idle_timeout_seconds = cfg->idle_timeout_seconds;
        g_config.mumble_logging_enabled = cfg->mumble_logging_enabled;
        if (cfg->language == OVERLAY_LANGUAGE_AUTO || cfg->language == OVERLAY_LANGUAGE_ZH
            || cfg->language == OVERLAY_LANGUAGE_EN) {
            g_config.language = cfg->language;
        }
        memcpy(g_config.custom_title, cfg->custom_title, sizeof(g_config.custom_title));
        g_config.custom_title[sizeof(g_config.custom_title) - 1] = '\0';
        overlay_trim_title(g_config.custom_title);
        memcpy(g_config.state_colors, cfg->state_colors, sizeof(g_config.state_colors));

        if (cfg->hotkey_toggle_vk != 0 || cfg->hotkey_toggle_mods != 0) {
            g_config.hotkey_toggle_vk   = cfg->hotkey_toggle_vk;
            g_config.hotkey_toggle_mods = cfg->hotkey_toggle_mods;
        }
        if (cfg->hotkey_show_vk != 0 || cfg->hotkey_show_mods != 0) {
            g_config.hotkey_show_vk     = cfg->hotkey_show_vk;
            g_config.hotkey_show_mods   = cfg->hotkey_show_mods;
        }
    }
    detect_system_language(g_config.language);

    /* Auto-reset wake-up event used by the event-driven render loop. */
    if (g_redraw_event == NULL) {
        g_redraw_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (g_redraw_event == NULL) {
            OW_LOG("Failed to create redraw event; callback wake-ups unavailable");
        } else if (InterlockedExchange(&g_redraw_pending, 0) != 0) {
            SetEvent(g_redraw_event);
        }
    }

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
        if (hwnd != NULL) {
            UINT dpi = GetDpiForWindow(hwnd);
            if (dpi >= 48 && dpi <= 768) g_window_dpi = dpi;
            if (g_prev_wndproc == NULL) {
                g_prev_wndproc = (WNDPROC)SetWindowLongPtr(hwnd, GWLP_WNDPROC, (LONG_PTR)overlay_window_proc);
            }
        }
    }
    g_dpi_change_pending = false;
    g_font_rebuild_pending = false;
    g_freetype_loader_set = false;

    glfwMakeContextCurrent(g_window);
    glfwSwapInterval(0);

    /* --- Dear ImGui --- */
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = NULL;

    /* Enable viewports so the settings panel can be a true separate OS window */
    io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;

    /* Load the system fonts through FreeType and derive style metrics from
     * the window's actual DPI and the user's scale setting. */
    overlay_rebuild_fonts_and_style();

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
    display_order_reset(&g_display_order);
    g_order_fixed_mode = g_config.fixed_speaker_order;
    g_order_visible_capacity = g_config.max_visible_speakers;
    inspect_hold_reset(&g_inspect_hold);

    /* Initialise optimisation cache to match the freshly loaded config. */
    g_last_topmost   = g_config.always_on_top;
    g_ui_followup_frames = 0;
    g_ui_settings_was_open = false;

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

#ifdef OVERLAY_STANDALONE_TEST
/* Expose real item rectangles to desktop UI scripts when explicitly enabled. */
static void overlay_test_trace_ui_item(const char *name, bool active) {
    static int trace_enabled = -1;
    if (trace_enabled < 0) {
        char value[8];
        trace_enabled = GetEnvironmentVariableA("OVERLAY_TEST_UI_TRACE", value, sizeof(value)) > 0 ? 1 : 0;
    }
    if (!trace_enabled) return;
    ImVec2 mn = ImGui::GetItemRectMin();
    ImVec2 mx = ImGui::GetItemRectMax();
    printf("[ui] name=%s min=%.1f,%.1f max=%.1f,%.1f active=%d\n", name, mn.x, mn.y, mx.x, mx.y, active ? 1 : 0);
    fflush(stdout);
}
#define OVERLAY_TRACE_UI_ITEM(name, active) overlay_test_trace_ui_item((name), (active))
#else
#define OVERLAY_TRACE_UI_ITEM(name, active) ((void)0)
#endif

/* The main overlay can have no visible backing panel. Draw a 1 px down-right
 * dark shadow behind its text instead of relying on an opaque background or
 * LCD subpixel rendering (which is deliberately not used on transparency). */
static void overlay_text_with_shadow(ImVec4 color, const char *text) {
    if (text == NULL) return;
    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float shadow_alpha = clamp01f(color.w) * 0.8f;
    if (shadow_alpha > 0.0f) {
        draw_list->AddText(ImVec2(pos.x + 1.0f, pos.y + 1.0f),
                           ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, shadow_alpha)),
                           text);
    }
    ImGui::TextColored(color, "%s", text);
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

    /* GLFW's Win32 backend applies the suggested rectangle for WM_DPICHANGED
     * and updates its content-scale state. Mark the font/style rebuild here,
     * then let the original window procedure perform the resize. */
    if (msg == WM_DPICHANGED) {
        g_dpi_change_pending = true;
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

    /* While the detached Settings window is open, temporarily demote the main
     * overlay from topmost. The normal Settings window can then sit above the
     * list and receive mouse input without fighting another topmost window. */
    bool overlay_topmost = g_config.always_on_top && !g_settings_open;
    glfwSetWindowAttrib(g_window, GLFW_FLOATING,
        overlay_topmost ? GLFW_TRUE : GLFW_FALSE);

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
            overlay_topmost ? HWND_TOPMOST : HWND_NOTOPMOST,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}

/* ========================================================================
 * Detached Settings window placement and Z-order
 *
 * ImGui's default viewport placement puts a newly detached window at
 * main_pos + (60, 60), directly under the topmost overlay. Put it beside the
 * overlay inside the monitor work area instead. While Settings is open, the
 * main overlay is temporarily demoted from topmost and the normal Settings
 * window is kept above it. When Settings closes, the configured topmost state
 * is restored. This keeps the list from covering the controls without relying
 * on a second topmost viewport (which interfered with hover/click tracking).
 * ======================================================================== */
/* True when `window` is higher than `reference` in the current Z-order. */
static bool overlay_window_is_above(HWND window, HWND reference) {
    for (HWND h = GetWindow(window, GW_HWNDPREV); h != NULL; h = GetWindow(h, GW_HWNDPREV)) {
        if (h == reference) return false; /* reference is above window */
    }
    return true;
}

static HWND overlay_find_settings_hwnd(HWND main_hwnd) {
    if (!g_settings_open) return NULL;
    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    for (int i = 0; i < pio.Viewports.Size; i++) {
        ImGuiViewport* vp = pio.Viewports[i];
        if (vp->PlatformHandle == NULL) continue;
        HWND hwnd = glfwGetWin32Window((GLFWwindow*)vp->PlatformHandle);
        if (hwnd != NULL && hwnd != main_hwnd) return hwnd;
    }
    return NULL;
}

static void overlay_update_settings_window(void) {
    if (g_window == NULL) return;
    HWND main_hwnd = glfwGetWin32Window(g_window);
    HWND settings_hwnd = overlay_find_settings_hwnd(main_hwnd);
    if (settings_hwnd == NULL) {
        bool was_open = (g_settings_hwnd_placed != NULL);
        g_settings_hwnd_placed = NULL;
        g_settings_hwnd_pending = NULL;
        g_settings_pending_frames = 0;
        if (was_open && g_config.always_on_top) {
            /* Settings closed: restore the main overlay's configured topmost. */
            glfwSetWindowAttrib(g_window, GLFW_FLOATING, GLFW_TRUE);
            SetWindowPos(main_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return;
    }

    /* Let ImGui/GLFW finish installing the new viewport's input callbacks and
     * settle its first layout before changing its native Z-order or position. */
    if (settings_hwnd != g_settings_hwnd_placed) {
        if (settings_hwnd != g_settings_hwnd_pending) {
            g_settings_hwnd_pending = settings_hwnd;
            g_settings_pending_frames = 0;
        }
        if (++g_settings_pending_frames < 6) return;
    }

    if (g_settings_hwnd_placed == NULL && g_config.always_on_top) {
        /* Demote the list before raising the normal Settings window. */
        glfwSetWindowAttrib(g_window, GLFW_FLOATING, GLFW_FALSE);
        SetWindowPos(main_hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    RECT main_rect = {0}, settings_rect = {0};
    GetWindowRect(main_hwnd, &main_rect);
    GetWindowRect(settings_hwnd, &settings_rect);
    int sw = settings_rect.right - settings_rect.left;
    int sh = settings_rect.bottom - settings_rect.top;

    /* Follow ImGui's AlwaysAutoResize growth (and main-window movement) only
     * while the user has not dragged the Settings window somewhere else. */
    bool newly_created = (settings_hwnd != g_settings_hwnd_placed);
    bool still_at_our_position = !newly_created
        && settings_rect.left == g_settings_placed_x
        && settings_rect.top == g_settings_placed_y;
    if (newly_created || still_at_our_position) {
        MONITORINFO mi;
        mi.cbSize = sizeof(mi);
        HMONITOR monitor = MonitorFromWindow(main_hwnd, MONITOR_DEFAULTTONEAREST);
        if (!GetMonitorInfoW(monitor, &mi)) {
            mi.rcWork.left = 0;
            mi.rcWork.top = 0;
            mi.rcWork.right = GetSystemMetrics(SM_CXSCREEN);
            mi.rcWork.bottom = GetSystemMetrics(SM_CYSCREEN);
        }
        const RECT& work = mi.rcWork;
        int gap = (int)(8.0f * g_dpi_scale + 0.5f);
        if (gap < 8) gap = 8;

        /* Preferred order: right of the list, left of it, below it, above it. */
        int x = main_rect.right + gap;
        int y = main_rect.top;
        if (x + sw > work.right) {
            int left_x = main_rect.left - gap - sw;
            if (left_x >= work.left) {
                x = left_x;
            } else {
                int below_y = main_rect.bottom + gap;
                int above_y = main_rect.top - gap - sh;
                if (below_y + sh <= work.bottom) {
                    y = below_y;
                    x = main_rect.left;
                } else if (above_y >= work.top) {
                    y = above_y;
                    x = main_rect.left;
                } else {
                    x = work.right - sw;
                }
            }
        }
        if (y + sh > work.bottom) y = work.bottom - sh;
        if (y < work.top) y = work.top;
        if (x + sw > work.right) x = work.right - sw;
        if (x < work.left) x = work.left;

        if (newly_created || x != settings_rect.left || y != settings_rect.top) {
            SetWindowPos(settings_hwnd, HWND_TOP,
                         x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        }
        g_settings_hwnd_placed = settings_hwnd;
        g_settings_placed_x = x;
        g_settings_placed_y = y;
    }

    /* Both windows are normal while Settings is open. If clicking the list
     * raised it above Settings, bring Settings back to the front. Do not
     * re-issue SetWindowPos when it is already above: redundant Z-order changes
     * can interfere with hover and click tracking in the detached viewport. */
    if (!overlay_window_is_above(settings_hwnd, main_hwnd)) {
        SetWindowPos(settings_hwnd, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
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
 * Event-driven wait helpers
 * ======================================================================== */
static void overlay_request_ui_frames(uint32_t frames) {
    if (frames > g_ui_followup_frames) g_ui_followup_frames = frames;
}

/* ImGui trickles rapid input across frames. Continue immediately while its
 * input queue still holds events so no click, key or wheel step waits for the
 * next OS message. */
static bool overlay_has_pending_input_events(void) {
    ImGuiContext *ctx = ImGui::GetCurrentContext();
    return ctx != NULL && ctx->InputEventsQueue.Size > 0;
}

/* Temporary numeric entry in a slider uses ImGui's text input. Its blinking
 * cursor is the only continuous visual timer; wake just after each phase. */
static uint64_t overlay_text_cursor_deadline_ms(void) {
    ImGuiContext *ctx = ImGui::GetCurrentContext();
    if (ctx == NULL || !ctx->IO.ConfigInputTextCursorBlink) return 0;
    if (!ctx->PlatformImeData.WantTextInput) return 0;

    double cursor = (double)ctx->InputTextState.CursorAnim;
    double remaining;
    if (cursor <= 0.0) {
        remaining = 0.8 - cursor;
    } else {
        double phase = fmod(cursor, 1.2);
        remaining = phase <= 0.8 ? 0.8 - phase : 1.2 - phase;
    }
    if (remaining < 0.0) remaining = 0.0;
    uint64_t delay_ms = (uint64_t)(remaining * 1000.0) + 2;
    return monotonic_now_ms() + delay_ms;
}

static DWORD overlay_next_wake_timeout_ms(uint64_t poll_deadline_ms, uint64_t order_deadline_ms,
                                          uint64_t ui_deadline_ms) {
    uint64_t now_ms = monotonic_now_ms();
    uint64_t earliest = 0;

    auto consider = [&](uint64_t deadline_ms) {
        if (deadline_ms == 0) return;
        if (earliest == 0 || deadline_ms < earliest) earliest = deadline_ms;
    };
    consider(poll_deadline_ms);   /* next recent-speaker idle expiry */
    consider(order_deadline_ms);  /* outside speaker debounce or inspection-hold release */
    consider(ui_deadline_ms);     /* text cursor blink */

    DWORD timeout_ms = INFINITE;
    if (earliest != 0) {
        if (earliest <= now_ms) {
            /* The boundary was reached while rendering. Wait one millisecond
             * rather than spinning in the same clock tick. */
            timeout_ms = 1;
        } else {
            uint64_t remaining = earliest - now_ms;
            timeout_ms = remaining >= (uint64_t)INFINITE ? INFINITE : (DWORD)remaining;
        }
    }
    return timeout_ms;
}

static void overlay_wait_for_work(uint32_t timeout_ms) {
    if (g_redraw_event != NULL) {
        /* Returns for either our Mumble-callback event or any queued window,
         * input, hotkey or display message. The next loop iteration calls
         * glfwPollEvents() to dispatch them. Auto-reset clears the event. */
        MsgWaitForMultipleObjects(1, &g_redraw_event, FALSE, (DWORD)timeout_ms, QS_ALLINPUT);
    } else {
        /* Degraded fallback if event creation failed: messages still wake us,
         * but callback wake-ups are unavailable, so poll at ~60 Hz. */
        DWORD fallback = (timeout_ms == INFINITE) ? 16 : (DWORD)timeout_ms;
        MsgWaitForMultipleObjects(0, NULL, FALSE, fallback, QS_ALLINPUT);
    }
}

/* ========================================================================
 * Render one frame
 * ======================================================================== */
bool overlay_window_frame(overlay_poll_speakers_fn poll, void *userdata) {
    if (glfwWindowShouldClose(g_window)) {
        return false;
    }

    glfwPollEvents();

    /* DPI changes arrive during glfwPollEvents. Rebuild before NewFrame so the
     * new atlas and scaled style are used by this very frame. */
    if (overlay_handle_font_rebuilds()) {
        overlay_request_ui_frames(2);
    }

    ImGuiIO& io = ImGui::GetIO();
    if (g_config.mouse_passthrough && !io.WantCaptureMouse) {
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    } else {
        io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    }

    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();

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
    uint64_t activity_ms[OVERLAY_MAX_POLL_USERS];
    int      row_source[OVERLAY_MAX_POLL_USERS];
    uint64_t poll_deadline_ms = 0;
    int user_count = poll ? poll(userdata, user_ids, names, states, activity_ms,
                                 OVERLAY_MAX_POLL_USERS, &poll_deadline_ms) : 0;
    if (user_count < 0) user_count = 0;
    if (user_count > OVERLAY_MAX_POLL_USERS) user_count = OVERLAY_MAX_POLL_USERS;

    /* The registry supplies every visible candidate in stable first-seen
     * order. The roster decides which of them occupy the pinned rows. */
    bool server_connected = InterlockedCompareExchange(&g_server_connected, 0, 0) != 0;
    int visible_capacity = g_config.max_visible_speakers;
    if (visible_capacity < 1) visible_capacity = 1;
    if (visible_capacity > DISPLAY_ORDER_MAX_VISIBLE) visible_capacity = DISPLAY_ORDER_MAX_VISIBLE;
    if (g_order_fixed_mode != g_config.fixed_speaker_order
        || g_order_visible_capacity != visible_capacity) {
        g_order_fixed_mode = g_config.fixed_speaker_order;
        g_order_visible_capacity = visible_capacity;
        display_order_reset(&g_display_order);
    }

    uint64_t order_now_ms = monotonic_now_ms();
    uint64_t inspect_deadline_ms = 0;

    /* Mouse passthrough never arms or extends the inspection hold. In normal
     * clickable mode a click or wheel inside the window starts it; leaving is
     * confirmed only after the pointer stays outside for the debounce time. */
    if (g_config.mouse_passthrough || g_window_hidden) {
        inspect_hold_reset(&g_inspect_hold);
    } else {
        bool pointer_inside_main = glfwGetWindowAttrib(g_window, GLFW_HOVERED) == GLFW_TRUE;
        bool interaction_inside_main = false;
        if (pointer_inside_main) {
            const ImGuiIO &frame_io = ImGui::GetIO();
            interaction_inside_main =
                ImGui::IsMouseClicked(ImGuiMouseButton_Left)
                || ImGui::IsMouseClicked(ImGuiMouseButton_Right)
                || ImGui::IsMouseClicked(ImGuiMouseButton_Middle)
                || frame_io.MouseWheel != 0.0f
                || frame_io.MouseWheelH != 0.0f;
        }
        inspect_hold_update(&g_inspect_hold, false, pointer_inside_main,
                            interaction_inside_main, order_now_ms);
        uint64_t confirmation_ms = 0;
        if (inspect_hold_next_deadline(&g_inspect_hold, &confirmation_ms)) {
            inspect_deadline_ms = confirmation_ms;
        }
    }
    bool order_frozen = inspect_hold_active(&g_inspect_hold);

    int display_count = 0;
    int pinned_display_count = 0;
    uint64_t order_deadline_ms = 0;
    if (!server_connected) {
        display_order_reset(&g_display_order);
    } else {
        display_candidate_t candidates[OVERLAY_MAX_POLL_USERS];
        for (int i = 0; i < user_count; i++) {
            candidates[i].id = user_ids[i];
            candidates[i].active = states[i] != 0;
            candidates[i].activity_ms = activity_ms[i];
        }
        display_count = display_order_update(&g_display_order, candidates, user_count,
                                             visible_capacity, order_now_ms,
                                             g_config.fixed_speaker_order, order_frozen);
        uint64_t pending_deadline_ms = 0;
        if (display_order_next_deadline(&g_display_order, order_frozen, &pending_deadline_ms)) {
            order_deadline_ms = pending_deadline_ms;
        }
        pinned_display_count = g_display_order.visible_count;
        if (pinned_display_count > display_count) pinned_display_count = display_count;
        int mapped = 0;
        for (int di = 0; di < display_count; di++) {
            int src = -1;
            for (int si = 0; si < user_count; si++) {
                if (user_ids[si] == g_display_order.ids[di]) {
                    src = si;
                    break;
                }
            }
            if (src >= 0) row_source[mapped++] = src;
        }
        display_count = mapped;
        if (pinned_display_count > display_count) pinned_display_count = display_count;
    }
    OVERLAY_TRACE_ORDER(order_now_ms, server_connected, order_frozen, g_inspect_hold.leave_pending, g_config.fixed_speaker_order, pinned_display_count, g_display_order.pending_count, display_count, row_source, user_ids, states);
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

    /* ---- Suspend with no timeout while the main window is hidden ---- */
    if (g_window_hidden) {
        /* Properly end the ImGui frame (ImGui::NewFrame was called above) */
        ImGui::EndFrame();
        /* Wake on window messages/hotkeys, Mumble callback events, or the stop
         * signal. No periodic polling is needed while hidden. */
        overlay_wait_for_work(INFINITE);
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
                                    | ImGuiWindowFlags_NoScrollWithMouse;

        if (g_config.mouse_passthrough) {
            main_flags |= ImGuiWindowFlags_NoInputs;
        }

        ImGuiViewport* main_viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(main_viewport->Pos);
        ImGui::SetNextWindowViewport(main_viewport->ID);

        /* Size the ImGui card explicitly to the same outer rectangle as the
         * native window. Relying on auto-fit here left a transparent strip on
         * the right and bottom that screenshots captured as extra background. */
        static float main_outer_w = 0.0f;
        static float main_outer_h = 0.0f;
        if (g_first_frame || main_outer_w < 1.0f || main_outer_h < 1.0f) {
            main_outer_w = g_config.window_width > 0 ? (float)g_config.window_width : 320.0f;
            main_outer_h = g_config.window_height > 0 ? (float)g_config.window_height : 400.0f;
        }
        ImGui::SetNextWindowSize(ImVec2(main_outer_w, main_outer_h), ImGuiCond_Always);

        ImGuiStyle& style = ImGui::GetStyle();
        /* Font size tracks DPI and the committed user scale. Layout constants
         * below are in base pixels and multiplied by this factor. */
        const float ui_scale = ImGui::GetFontSize() / OVERLAY_FONT_BASE_SIZE;
        const float main_pad_x = 13.0f * ui_scale;
        const float main_pad_y = style.WindowPadding.y;
        const float scrollbar_w = 4.0f * ui_scale;
        const float status_gap_min = 26.0f * ui_scale;
        const float status_scroll_gap = 6.0f * ui_scale;

        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 4.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(main_pad_x, main_pad_y));

        float win_alpha = clamp01f(g_config.alpha);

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
        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.78f, 0.84f, 0.94f, 0.38f * win_alpha));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(0.86f, 0.90f, 0.98f, 0.62f * win_alpha));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(0.94f, 0.96f, 1.0f, 0.82f * win_alpha));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(style.Colors[ImGuiCol_FrameBg].x, style.Colors[ImGuiCol_FrameBg].y, style.Colors[ImGuiCol_FrameBg].z, style.Colors[ImGuiCol_FrameBg].w * win_alpha));

        int pushed_colors = PUSHED_STYLE_COUNT;

        ImGui::Begin("SpeakingOverlayMain", NULL, main_flags);
        ImGui::PopStyleVar(2);

        bool is_interactive_hovered = false;

        ImVec4 base_text_col = ImGui::GetStyleColorVec4(ImGuiCol_Text);
        base_text_col.w = clamp01f(g_config.text_alpha);
        ImGui::PushStyleColor(ImGuiCol_Text, base_text_col); pushed_colors++;

        /* Reserve the same status column for every row regardless of its
         * current state, and centre each label inside that column. State
         * colours carry the distinction instead of wider copy. */
        float status_col_w = 0.0f;
        for (int state = 0; state < OVERLAY_STATE_COLOR_COUNT; state++) {
            float w = ImGui::CalcTextSize(ui_text_status(state)).x;
            if (w > status_col_w) status_col_w = w;
        }

        float content_w = 0.0f;
        for (int i = 0; i < display_count; i++) {
            char text_buf[256];
            int src = row_source[i];
            snprintf(text_buf, sizeof(text_buf), "\xe2\x97\x8f  %s", names[src]);
            float name_w = ImGui::CalcTextSize(text_buf).x;
            float row_w = name_w + status_gap_min + status_col_w;
            if (row_w > content_w) content_w = row_w;
        }

        const float btn_w = ImGui::CalcTextSize(ui_text_settings()).x + 12.0f;
        float close_w = ImGui::CalcTextSize("X").x + 12.0f;
        const float btn_area = btn_w + 4.0f + close_w;
        if (!g_config.mouse_passthrough) {
            /* Keep a clear gap between a custom title and the header buttons. */
            float header_w = ImGui::CalcTextSize(ui_text_title()).x
                           + 18.0f * ui_scale + btn_area;
            if (header_w > content_w) content_w = header_w;
        }

        /* Under "More" only rows beneath a non-empty pinned roster are shown.
         * Pending outside speakers stay out of sight until admitted. */
        bool render_rows = server_connected && pinned_display_count > 0 && display_count > 0;
        bool has_overflow = render_rows && display_count > pinned_display_count;

        const char *empty_text = server_connected ? ui_text_nobody() : ui_text_not_connected();
        if (!render_rows) {
            float empty_w = ImGui::CalcTextSize(empty_text).x;
            if (content_w < empty_w) content_w = empty_w;
        }
        if (content_w < 1.0f) content_w = 1.0f;

        if (!g_config.mouse_passthrough) {
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
            overlay_text_with_shadow(with_text_alpha(ImVec4(1.0f, 1.0f, 1.0f, 1.0f)), ui_text_title());

            ImGui::SameLine(0.0f, -1.0f);
            float cx = ImGui::GetCursorPosX();

            float right_edge = ImGui::GetCursorStartPos().x + content_w;
            float btn_target_x = right_edge - btn_area;
            if (btn_target_x < cx) btn_target_x = cx;
            ImGui::SetCursorPosX(btn_target_x);

            if (ImGui::SmallButton(ui_text_settings())) {
                g_settings_open = !g_settings_open;
            }
            OVERLAY_TRACE_UI_ITEM("main_settings", g_settings_open);
            if (ImGui::IsItemHovered()) is_interactive_hovered = true;

            ImGui::SameLine(0.0f, 2.0f);
            ImGui::SetCursorPosX(btn_target_x + btn_w + 4.0f);
            if (ImGui::SmallButton("X")) {
                if (g_hotkey_runtime[HOTKEY_SLOT_SHOW].registered) {
                    g_user_hid_window = true;
                    g_window_hidden = true;
                    glfwHideWindow(g_window);
                    g_drag_active = false;
                    inspect_hold_reset(&g_inspect_hold);
                } else {
                    /* Keep the window visible and surface the persistent warning. */
                    g_settings_open = true;
                    OW_LOG("Show-window hotkey unavailable: hide request blocked");
                }
            }
            OVERLAY_TRACE_UI_ITEM("main_close", g_window_hidden);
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

        if (!render_rows) {
            float empty_w = ImGui::CalcTextSize(empty_text).x;
            float centered_x = ImGui::GetCursorPosX() + (content_w - empty_w) * 0.5f;
            if (centered_x > ImGui::GetCursorPosX()) ImGui::SetCursorPosX(centered_x);
            overlay_text_with_shadow(with_text_alpha(ImVec4(0.45f, 0.45f, 0.45f, 1.0f)), empty_text);
        } else {
            int pinned_count = pinned_display_count;
            // Add 4px margin to prevent floating-point rounding from forcing a scrollbar unnecessarily
            float child_h = pinned_count * ImGui::GetTextLineHeightWithSpacing() + 4.0f;
            if (has_overflow) {
                child_h += 6.0f;
                child_h += ImGui::GetTextLineHeightWithSpacing();
            }

            // Dynamically configure child flags: suppress scrollbar when count fits without scrolling
            ImGuiWindowFlags child_flags = ImGuiWindowFlags_NoSavedSettings;
            if (!has_overflow) {
                child_flags |= ImGuiWindowFlags_NoScrollbar;
            }

            /* Thin rounded grab on a fully transparent track. The scrollbar
             * stays inside the content's right gutter and does not widen or
             * shift the rest of the card. */
            ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, scrollbar_w);
            ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, scrollbar_w * 0.5f);
            ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarPadding, 0.0f);
            ImGui::BeginChild("SpeakerList", ImVec2(content_w, child_h), ImGuiChildFlags_None, child_flags);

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
                int i = row_source[di];
                bool is_idle = (states[i] == OVERLAY_STATE_IDLE);

                /* Filter: skip idle users unless show_all_users or show_recent_speakers */
                if (is_idle && !g_config.show_all_users && !g_config.show_recent_speakers) continue;

                if (di == pinned_count) {
                    ImGui::Separator();
                    float more_w = ImGui::CalcTextSize(ui_text_more()).x;
                    float more_x = ImGui::GetCursorPosX()
                                 + (ImGui::GetContentRegionAvail().x - more_w) * 0.5f;
                    if (more_x > ImGui::GetCursorPosX()) ImGui::SetCursorPosX(more_x);
                    overlay_text_with_shadow(with_text_alpha(ImVec4(0.4f, 0.4f, 0.4f, 1.0f)), ui_text_more());
                }

                int state = states[i];
                if (state < 0 || state >= OVERLAY_STATE_COLOR_COUNT) state = OVERLAY_STATE_IDLE;
                bool is_pinned = (di < pinned_count);
                float row_alpha = is_pinned ? 1.0f : 0.7f;
                if (is_idle) row_alpha *= clamp01f(g_config.idle_user_alpha);
                /* One configurable colour identifies the state across the
                 * bullet, name and status label; opacity still follows the
                 * pinned/overflow and idle fade rules above. */
                ImVec4 row_col(clamp01f(g_config.state_colors[state][0]),
                               clamp01f(g_config.state_colors[state][1]),
                               clamp01f(g_config.state_colors[state][2]),
                               row_alpha);
                const char *status_text = ui_text_status(state);

                char row_text[256];
                snprintf(row_text, sizeof(row_text), "\xe2\x97\x8f  %s", names[i]);
                overlay_text_with_shadow(with_text_alpha(row_col), row_text);

                ImGui::SameLine(0.0f, -1.0f);
                float text_w = ImGui::CalcTextSize(status_text).x;
                float avail_w = ImGui::GetContentRegionAvail().x;
                float cur_x = ImGui::GetCursorPosX();
                float scroll_gap = has_overflow ? status_scroll_gap : 0.0f;
                float center_offset = (status_col_w - text_w) * 0.5f;
                float target_x = cur_x + avail_w - scroll_gap - center_offset - text_w;
                if (target_x > cur_x) {
                    ImGui::SetCursorPosX(target_x);
                }
                overlay_text_with_shadow(with_text_alpha(row_col), status_text);
            }
            ImGui::EndChild();
            ImGui::PopStyleVar(3);

            // Exclude scrollbar area from drag detection to avoid conflict with scrolling
            if (has_overflow) {
                ImVec2 child_min = ImGui::GetItemRectMin();
                ImVec2 child_max = ImGui::GetItemRectMax();
                ImVec2 scrollbar_min = ImVec2(child_max.x - scrollbar_w, child_min.y);
                if (ImGui::IsMouseHoveringRect(scrollbar_min, child_max, false)) {
                    is_interactive_hovered = true;
                }
            }
        }

        ImGui::Dummy(ImVec2(content_w, 0.0f));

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
            float target_w_f = content_w + main_pad_x * 2.0f;
            // Use GetCursorPosY() instead of GetWindowSize() to get the true layout height
            float target_h_f = ImGui::GetCursorPosY() + main_pad_y;
            if (target_w_f < 150.0f) target_w_f = 150.0f;
            if (target_h_f < 40.0f)  target_h_f = 40.0f;
            if (fabs(main_outer_w - target_w_f) > 0.01f || fabs(main_outer_h - target_h_f) > 0.01f) {
                main_outer_w = target_w_f;
                main_outer_h = target_h_f;
                overlay_request_ui_frames(2);
            }

            int target_w = (int)(target_w_f + 0.5f);
            int target_h = (int)(target_h_f + 0.5f);
            
            // Enforce a minimum native window size so it never shrinks into a state from which it cannot expand
            if (target_w < 150) target_w = 150;
            if (target_h < 40)  target_h = 40;
            
            int cur_w, cur_h;
            glfwGetWindowSize(g_window, &cur_w, &cur_h);
            
            // 2-pixel tolerance prevents repeated native resizes at the boundary,
            // keeping TopMost and OBS capture stable.
            if (abs(cur_w - target_w) > 2 || abs(cur_h - target_h) > 2) {
                glfwSetWindowSize(g_window, target_w, target_h);
                g_config.window_width = target_w;
                g_config.window_height = target_h;
            }
            g_first_frame = false;

#ifdef OVERLAY_STANDALONE_TEST
            {
                static int layout_trace = -1;
                if (layout_trace < 0) {
                    char value[8];
                    layout_trace = GetEnvironmentVariableA("OVERLAY_TEST_UI_TRACE", value, sizeof(value)) > 0 ? 1 : 0;
                }
                if (layout_trace) {
                    ImVec2 imgui_size = ImGui::GetWindowSize();
                    printf("[layout] scale=%.3f pad_x=%.2f content_w=%.2f native=%d,%d imgui=%.2f,%.2f\n",
                           (double)ui_scale, (double)main_pad_x, (double)content_w,
                           target_w, target_h, (double)imgui_size.x, (double)imgui_size.y);
                    fflush(stdout);
                }
            }
#endif

            /* Auto-popup settings on first launch if RegisterHotKey failed.
             * Only on the very first frame, never during gameplay. */
            if (g_hotkey_conflict_on_init) {
                g_hotkey_conflict_on_init = false;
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
            const float settings_scale = ImGui::GetFontSize() / OVERLAY_FONT_BASE_SIZE;
            const ImVec4 hint_col(0.62f, 0.62f, 0.62f, 1.0f);
            const ImVec4 section_col(0.66f, 0.76f, 0.90f, 1.0f);

            /* Uniform compact section headings; controls inside each group
             * follow the display order without extra separator lines. */
            auto section_header = [&](const char* label_zh, const char* label_en) {
                ImGui::Spacing();
                ImGui::TextColored(section_col, "%s", LOC(label_zh, label_en));
                ImGui::Separator();
            };
            auto small_hint = [&](const char* hint_zh, const char* hint_en) {
                ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * 0.82f);
                ImGui::TextColored(hint_col, "%s", LOC(hint_zh, hint_en));
                ImGui::PopFont();
            };

            /* ---- Appearance and window ---- */
            section_header("外观与窗口", "Appearance & window");

            /* Language: automatic detection or an explicit, persisted choice. */
            {
                int selected_language = g_config.language;
                bool language_changed = false;
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(LOC("语言", "Language"));
                ImGui::SameLine();
                if (ImGui::RadioButton(LOC("自动", "Auto"), selected_language == OVERLAY_LANGUAGE_AUTO)) {
                    selected_language = OVERLAY_LANGUAGE_AUTO;
                    language_changed = true;
                }
                OVERLAY_TRACE_UI_ITEM("language_auto", selected_language == OVERLAY_LANGUAGE_AUTO);
                ImGui::SameLine();
                if (ImGui::RadioButton("简体中文", selected_language == OVERLAY_LANGUAGE_ZH)) {
                    selected_language = OVERLAY_LANGUAGE_ZH;
                    language_changed = true;
                }
                OVERLAY_TRACE_UI_ITEM("language_zh", selected_language == OVERLAY_LANGUAGE_ZH);
                ImGui::SameLine();
                if (ImGui::RadioButton("English", selected_language == OVERLAY_LANGUAGE_EN)) {
                    selected_language = OVERLAY_LANGUAGE_EN;
                    language_changed = true;
                }
                OVERLAY_TRACE_UI_ITEM("language_en", selected_language == OVERLAY_LANGUAGE_EN);
                if (language_changed) {
                    g_config.language = selected_language;
                    detect_system_language(g_config.language);
                    settings_changed = true;
                }
            }

            ImGui::SetNextItemWidth(230.0f * settings_scale);
            if (ImGui::InputTextWithHint(LOC("自定义标题", "Custom title"),
                                         LOC("默认：说话列表", "Default: Speaking Users"),
                                         g_config.custom_title, sizeof(g_config.custom_title),
                                         ImGuiInputTextFlags_None)) {
                settings_changed = true;
            }
            OVERLAY_TRACE_UI_ITEM("custom_title", ImGui::IsItemActive());
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                overlay_trim_title(g_config.custom_title);
                settings_changed = true;
            }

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

            /* Status swatches open the built-in RGB picker; each change is
             * applied to the live overlay and saved immediately. */
            ImGui::TextUnformatted(LOC("状态颜色", "Status colors"));
            {
                static int popup_state = -1;
                const int order[OVERLAY_STATE_COLOR_COUNT] = {
                    OVERLAY_STATE_TALKING, OVERLAY_STATE_WHISPER, OVERLAY_STATE_SHOUT,
                    OVERLAY_STATE_MUTED, OVERLAY_STATE_IDLE
                };
                const float swatch_size = 22.0f * settings_scale;
                for (int n = 0; n < OVERLAY_STATE_COLOR_COUNT; n++) {
                    int state = order[n];
                    if (n > 0) ImGui::SameLine(0.0f, 10.0f * settings_scale);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(ui_text_status(state));
                    ImGui::SameLine(0.0f, 5.0f * settings_scale);
                    ImVec4 swatch(g_config.state_colors[state][0], g_config.state_colors[state][1],
                                  g_config.state_colors[state][2], 1.0f);
                    char color_id[32];
                    snprintf(color_id, sizeof(color_id), "##state_color_%d", state);
                    if (ImGui::ColorButton(color_id, swatch, ImGuiColorEditFlags_NoAlpha,
                                           ImVec2(swatch_size, swatch_size))) {
                        popup_state = state;
                        ImGui::OpenPopup("##state_color_popup");
                        overlay_request_ui_frames(2);
                    }
                    char trace_name[48];
                    snprintf(trace_name, sizeof(trace_name), "color_%s", k_overlay_color_keys[state]);
                    OVERLAY_TRACE_UI_ITEM(trace_name, popup_state == state && ImGui::IsPopupOpen("##state_color_popup"));
                }

                if (popup_state >= 0 && popup_state < OVERLAY_STATE_COLOR_COUNT
                    && ImGui::BeginPopup("##state_color_popup")) {
                    ImGui::TextUnformatted(ui_text_status(popup_state));
                    ImGui::SetNextItemWidth(240.0f * settings_scale);
                    ImGuiColorEditFlags picker_flags = ImGuiColorEditFlags_NoAlpha
                        | ImGuiColorEditFlags_DisplayRGB | ImGuiColorEditFlags_Uint8
                        | ImGuiColorEditFlags_PickerHueBar | ImGuiColorEditFlags_InputRGB;
                    if (ImGui::ColorPicker3("##state_color_picker", g_config.state_colors[popup_state], picker_flags)) {
                        settings_changed = true;
                    }
                    overlay_config_t def = overlay_config_default();
                    if (ImGui::SmallButton(LOC("恢复默认颜色", "Reset color"))) {
                        memcpy(g_config.state_colors[popup_state], def.state_colors[popup_state],
                               sizeof(g_config.state_colors[popup_state]));
                        settings_changed = true;
                    }
                    OVERLAY_TRACE_UI_ITEM("color_reset", false);
                    ImGui::EndPopup();
                }
            }

            if (ImGui::SliderFloat(LOC("缩放", "Scale"), &g_config.window_scale, 1.0f, 4.0f, "%.1f", ImGuiSliderFlags_None)) {
                settings_changed = true;
            }
            /* Keep the slider layout stable while dragging or typing a value.
             * Rebuild the atlas and style once, between frames, after the edit
             * is committed; rebuilding on every intermediate value would move
             * the active slider under the pointer. */
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                g_font_rebuild_pending = true;
                overlay_request_ui_frames(1);
            }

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

            /* ---- Speaker list ---- */
            section_header("说话列表", "Speaker list");

            if (ImGui::SliderInt(LOC("可见发言人数", "Visible speakers"), &g_config.max_visible_speakers, 1, 64, "%d", ImGuiSliderFlags_None)) settings_changed = true;

            if (ImGui::Checkbox(LOC("不重排（固定顺序）", "No reorder (fixed order)"), &g_config.fixed_speaker_order)) settings_changed = true;
            OVERLAY_TRACE_UI_ITEM("fixed_order", g_config.fixed_speaker_order);
            small_hint("列表外有人持续发言时，替换最久未发言的一行。",
                       "When someone outside the list keeps speaking, they replace the least recently spoken row.");
            if (g_config.fixed_speaker_order) {
                small_hint("按首次出现的先后固定排列。",
                           "Rows keep first-seen order.");
            }

            if (ImGui::Checkbox(LOC("一直显示所有用户", "Always show all users"), &g_config.show_all_users)) {
                settings_changed = true;
                if (g_config.show_all_users) {
                    g_config.show_recent_speakers = false;
                }
            }
            if (!g_config.show_all_users) {
                if (ImGui::Checkbox(LOC("显示刚刚发言的用户", "Show recently speaking users"), &g_config.show_recent_speakers)) settings_changed = true;
                if (g_config.show_recent_speakers) {
                    if (ImGui::SliderFloat(LOC("空闲用户透明度", "Idle user opacity"), &g_config.idle_user_alpha, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_None)) settings_changed = true;
                    if (g_config.idle_user_alpha < 0.2f && !g_config.dangerous_alpha_allowed) {
                        g_config.idle_user_alpha = 0.2f;
                    }
                    if (ImGui::SliderInt(LOC("空闲超时（秒）", "Idle timeout (s)"), &g_config.idle_timeout_seconds, 1, 120, "%d", ImGuiSliderFlags_None)) settings_changed = true;
                    ImGui::TextColored(hint_col,
                        LOC("超过超时时间的用户将从当前列表隐藏。", "Idle users past the timeout are hidden from the list."));
                } else {
                    ImGui::TextColored(hint_col,
                        LOC("仅显示正在发言的用户。", "Only show users who are currently speaking."));
                }
            }

            if (ImGui::Checkbox(LOC("仅显示当前频道用户", "Only show current channel"), &g_config.show_current_channel_only)) settings_changed = true;
            if (g_config.show_current_channel_only) {
                ImGui::TextColored(hint_col,
                    LOC("仅显示与你在同一频道的用户。", "Only show users in the same channel as you."));
            }

            /* ---- Global hotkeys ---- */
            {
                section_header("全局快捷键", "Global hotkeys");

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
                        ImGui::TextColored(col_ok, "%s", LOC("已生效", "Active"));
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

                ImGui::TextColored(hint_col,
                    LOC("需包含 Ctrl / Alt / Shift，不支持 Win 键与 F12。",
                        "Must include Ctrl / Alt / Shift; Win-key combinations and F12 are not supported."));
            }


            /* ---- Logging and debug ---- */
            section_header("日志与调试", "Logging & debug");

            if (ImGui::Checkbox(LOC("在 Mumble 输出日志", "Log to Mumble console"), &g_config.mumble_logging_enabled)) settings_changed = true;

            // Only refresh window properties when the user actually changed a relevant setting
            if (settings_changed) {
                apply_config_to_window();
                overlay_request_ui_frames(2);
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
                g_config.fixed_speaker_order = def.fixed_speaker_order;
                display_order_reset(&g_display_order);
                g_order_fixed_mode = def.fixed_speaker_order;
                g_order_visible_capacity = def.max_visible_speakers;
                g_config.dangerous_alpha_allowed = def.dangerous_alpha_allowed;
                g_config.show_all_users       = def.show_all_users;
                g_config.show_recent_speakers = def.show_recent_speakers;
                g_config.idle_user_alpha   = def.idle_user_alpha;
                g_config.idle_timeout_seconds = def.idle_timeout_seconds;
                g_config.show_current_channel_only = def.show_current_channel_only;
                g_config.mumble_logging_enabled = def.mumble_logging_enabled;
                g_config.language = def.language;
                g_config.custom_title[0] = '\0';
                memcpy(g_config.state_colors, def.state_colors, sizeof(g_config.state_colors));
                detect_system_language(g_config.language);
                g_config.hotkey_toggle_vk   = def.hotkey_toggle_vk;
                g_config.hotkey_toggle_mods = def.hotkey_toggle_mods;
                g_config.hotkey_show_vk     = def.hotkey_show_vk;
                g_config.hotkey_show_mods   = def.hotkey_show_mods;
                /* Re-register all hotkeys with defaults */
                unregister_all_hotkeys();
                register_all_hotkeys();
                g_config.window_x = def.window_x;
                g_config.window_y = def.window_y;
                g_config.window_width = def.window_width;
                g_config.window_height = def.window_height;
                glfwSetWindowPos(g_window, g_config.window_x, g_config.window_y);
                glfwSetWindowSize(g_window, g_config.window_width, g_config.window_height);
                g_font_rebuild_pending = true;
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

                    /* Detached Settings stays normal while open; the main overlay
                     * is temporarily demoted instead. */
                    bool secondary_topmost = g_config.always_on_top && !g_settings_open;
                    bool is_topmost = (exstyle & WS_EX_TOPMOST) != 0;
                    bool needs_z_update = (is_topmost != secondary_topmost);

                    if (exstyle != needed || needs_z_update) {
                        SetWindowLongPtr(hwnd, GWL_EXSTYLE, needed);

                        /* Apply HWND_TOPMOST or HWND_NOTOPMOST dynamically */
                        HWND insert_after = secondary_topmost ? HWND_TOPMOST : HWND_NOTOPMOST;
                        SetWindowPos(hwnd, insert_after, 0, 0, 0, 0,
                                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE
                                     | SWP_FRAMECHANGED | SWP_NOREDRAW);
                    }
                }
            }
        }
    }

    /* Place a newly created Settings viewport beside the list and keep it above
     * the topmost overlay. Runs after ImGui has created/updated the platform
     * window, so its real size and HWND are available. */
    overlay_update_settings_window();

    glfwSwapBuffers(g_window);

    /* ---- Wait for work: event-driven for both the overlay and Settings ----
     *
     * Suspend in MsgWaitForMultipleObjects until a window/input/hotkey message
     * arrives or a Mumble callback signals g_redraw_event. Finite timeouts are
     * the next recent-speaker expiry, an outside speaker's debounce deadline,
     * inspection-hold release confirmation, or a text cursor blink.
     *
     * Opening Settings, changing its layout, and rebuilding fonts need a few
     * immediate follow-up frames. ImGui may also still hold trickled input for
     * the next frame. Neither case runs a fixed-rate loop. */
    if (g_settings_open != g_ui_settings_was_open) {
        g_ui_settings_was_open = g_settings_open;
        overlay_request_ui_frames(g_settings_open ? OVERLAY_UI_SETTLE_FRAMES : 2u);
    }

    bool ui_input_pending = overlay_has_pending_input_events();
    uint64_t ui_blink_deadline_ms = overlay_text_cursor_deadline_ms();
    bool ui_followup_due = g_ui_followup_frames > 0;
    if (ui_followup_due) g_ui_followup_frames--;

    DWORD timeout_ms = 0;
    if (!ui_input_pending && !ui_followup_due) {
        uint64_t wake_deadline_ms = order_deadline_ms;
        if (inspect_deadline_ms != 0
            && (wake_deadline_ms == 0 || inspect_deadline_ms < wake_deadline_ms)) {
            wake_deadline_ms = inspect_deadline_ms;
        }
        timeout_ms = overlay_next_wake_timeout_ms(poll_deadline_ms, wake_deadline_ms,
                                                  ui_blink_deadline_ms);
    }
    overlay_wait_for_work((uint32_t)timeout_ms);

    /* Track window position / size for config persistence */
    glfwGetWindowPos(g_window, &g_config.window_x, &g_config.window_y);
    glfwGetWindowSize(g_window, &g_config.window_width, &g_config.window_height);

    return true;
}

/* ========================================================================
 * Shutdown
 * ======================================================================== */
void overlay_window_shutdown(void) {
    if (g_redraw_event != NULL) {
        HANDLE ev = g_redraw_event;
        g_redraw_event = NULL;
        CloseHandle(ev);
    }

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
void overlay_window_request_redraw(void) {
    HANDLE ev = (HANDLE)InterlockedCompareExchangePointer(
        (PVOID volatile *)&g_redraw_event, NULL, NULL);
    if (ev != NULL) {
        SetEvent(ev);
    } else {
        /* The render thread may not have created its event yet. Remember the
         * request so init signals it immediately after creation. */
        InterlockedExchange(&g_redraw_pending, 1);
    }
}

void overlay_window_request_show(void) {
    g_request_show = true;
    overlay_window_request_redraw();
}

void overlay_window_set_connected(bool connected) {
    InterlockedExchange(&g_server_connected, connected ? 1 : 0);
    overlay_window_request_redraw();
}

void overlay_window_request_reset_position(void) {
    g_request_reset_position = true;
    overlay_window_request_redraw();
}

#ifdef OVERLAY_STANDALONE_TEST
void overlay_test_trace_order(uint64_t now_ms, int connected, int frozen, int hold_pending,
                              int fixed, int pinned, int pending, int display_count,
                              const int *row_source, const uint32_t *user_ids, const int *states) {
    static int trace_enabled = -1;
    static char trace_line[32768];
    static char trace_last[32768];
    if (trace_enabled < 0) {
        char value[8];
        trace_enabled = GetEnvironmentVariableA("OVERLAY_TEST_ORDER_TRACE", value, sizeof(value)) > 0 ? 1 : 0;
    }
    if (!trace_enabled) return;

    int used = snprintf(trace_line, sizeof(trace_line),
        "[order] t=%llu conn=%d frozen=%d hold_pending=%d fixed=%d pinned=%d pending=%d rows=",
        (unsigned long long)now_ms, connected, frozen, hold_pending, fixed, pinned, pending);
    for (int di = 0; di < display_count && used > 0 && used < (int)sizeof(trace_line) - 32; di++) {
        int src = row_source[di];
        used += snprintf(trace_line + used, sizeof(trace_line) - (size_t)used,
                         "%s%u:%d", di == 0 ? "" : ",", (unsigned)user_ids[src], states[src]);
    }
    const char *state_key = strstr(trace_line, " conn=");
    if (used > 0 && state_key != NULL && strcmp(state_key, trace_last) != 0) {
        strncpy(trace_last, state_key, sizeof(trace_last) - 1);
        trace_last[sizeof(trace_last) - 1] = '\0';
        printf("%s\n", trace_line);
        fflush(stdout);
    }
}
#endif