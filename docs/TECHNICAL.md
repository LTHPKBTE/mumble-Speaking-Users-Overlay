# Technical Notes

Implementation details and design notes for the Speaking Users Overlay plugin. For installation and usage, see [README.md](../README.md).

## Table of Contents

- [On-Demand Rendering](#on-demand-rendering)
- [Global Hotkeys (RegisterHotKey)](#global-hotkeys-registerhotkey)
- [glfwSetWindowAttrib Wrapper](#glfwsetwindowattrib-wrapper)
- [Architecture](#architecture)

---

## On-Demand Rendering

The overlay and detached Settings window share one event-driven render loop. Frames are produced for window messages, Mumble state changes, and timed UI or roster deadlines.

`overlay_window_frame` waits at the end of each frame via:

```c
MsgWaitForMultipleObjects(1, &g_redraw_event, FALSE, timeout_ms, QS_ALLINPUT);
```

`g_redraw_event` is an auto-reset Win32 event created during initialization. Wake conditions:

- Window and input messages: mouse, keyboard, wheel, focus, hotkey, and display messages on the overlay or Settings windows wake `QS_ALLINPUT`.
- Mumble callbacks: speech, user, channel, and connection events call `overlay_window_request_redraw()`, which signals `g_redraw_event` via `SetEvent` (coalescing bursts; requests before event creation are latched).
- Recent-speaker expiry: in recent mode, `overlay_poll_speakers` queries `speaking_users_next_recent_expiry()` on channel-filtered rows (stopped speakers only) and schedules a wait for the earliest deadline.
- Outside-speaker debounce: `display_order_next_deadline()` reports the earliest 200 ms eligibility deadline while timing an active outsider (disabled in fixed mode or while frozen).
- Inspection hold: clicking or scrolling inside the clickable overlay arms `inspect_hold`; after the pointer leaves, `inspect_hold_next_deadline()` schedules the 400 ms release check.
- UI settling: opening Settings requests eight immediate follow-up frames for viewport creation, placement, and layout stabilization. Setting changes, font rebuilds, and closing Settings request two. This is a one-shot counter, not a recurring frame source.
- ImGui input queue: when ImGui's trickled input still holds events after a frame, the next frame is scheduled immediately so clicks, keys, and wheel steps are not left waiting for another OS message.
- Text entry: Ctrl+Click numeric entry in a slider uses ImGui's temporary text input. Its blinking cursor schedules a wake just after each visibility transition.

The renderer picks the earliest finite deadline (or `INFINITE` if none; `1` ms if a deadline was already reached during rendering). Timestamps and deadlines share `monotonic_now_ms()` in `src/monotonic_clock.c` (`QueryPerformanceCounter` in ms, avoiding `GetTickCount64`'s ~15.6 ms granularity).

When hidden via `X`, the frame ends and the thread waits with `INFINITE` instead of polling; hotkeys, messages, callbacks, and `render_thread_stop()` still wake it. If event creation fails, the renderer logs the error and falls back to a `16` ms message wait without an event handle.

---

## Global Hotkeys (RegisterHotKey)

### Why RegisterHotKey Replaced WH_KEYBOARD_LL

Earlier versions used a `WH_KEYBOARD_LL` hook on the render thread, which could delay system keyboard input while that thread was idle.

The current implementation uses `RegisterHotKey` with `MOD_NOREPEAT` so `WM_HOTKEY` is delivered asynchronously via the window message queue regardless of the render thread's wait state.

### Slot State and Registration

There are two logical hotkey slots (`Toggle Passthrough` and `Show Window`). Each slot has a canonical Win32 hotkey ID (`100` / `101`) and a staging ID (`102` / `103`). Per-slot runtime state tracks:

- Whether a hotkey is currently registered
- Which Win32 ID (`canonical` or `staging`) currently owns the registration
- The last `GetLastError()` code from a failed registration
- Whether a saved binding was rejected by validation rules

When `WM_HOTKEY` matches a registered slot's active ID, it sets the corresponding render-thread flag via `InterlockedExchange`, which the render loop checks once per frame.

### Binding Rules and User Feedback

Valid bindings require at least one of `MOD_CONTROL`, `MOD_ALT`, or `MOD_SHIFT`. `MOD_WIN` (reserved by Windows) and `VK_F12` (reserved for the debugger) are rejected, and both slots cannot share the same binding. A virtual key of `0` represents an unbound slot. Saved bindings that violate these rules are flagged as rejected rather than registered.

Registration errors record the raw API name and Win32 error code in the log, while the settings UI maps common codes (such as `ERROR_HOTKEY_ALREADY_REGISTERED`, `1409`) to localized explanations alongside the numeric code.

### Replacement Keeps the Old Working Binding

Hotkey capture converts the pressed `ImGuiKey` and active modifiers into a Win32 VK/modifier pair, validates it, and calls `replace_registered_hotkey(slot, vk, mods)`:

1. If the slot already has an active shortcut, the new binding is registered under the slot's staging ID first while the old ID remains registered.
2. Only if the new `RegisterHotKey` call succeeds is the old ID unregistered and `current_id` updated.
3. If it fails, the old registration, `current_id`, and saved config stay intact, and only the error state is updated.

Re-entering the already active combination is a no-op. `Reset All Settings` unregisters both slots and re-registers defaults through the same path. Unregistration clears both canonical and staging IDs to avoid leaked registrations.

### Recovery Safety Invariants

To keep the overlay from getting stuck in an unrecoverable state:

- If `Toggle Passthrough` is unavailable at startup, `mouse_passthrough` is forced off before window attributes are applied, persisted as off, and its checkbox is disabled with a red notice.
- If `Show Window` is unavailable, `X` and window-close requests are blocked. If a hidden state is ever detected without a registered `Show Window` shortcut, the window is restored and `Settings` opens.
- On any startup hotkey failure, `Settings` opens automatically on the first frame, and the per-slot red status remains visible until fixed.
- Failed hotkey changes keep the previous working binding active.

### Config Persistence

Hotkey settings are saved in the same config file and restored to defaults by `Reset All Settings`:

```ini
hotkey_toggle_vk=80    # 0x50 ('P')
hotkey_toggle_mods=3   # MOD_CONTROL | MOD_SHIFT
hotkey_show_vk=72      # 0x48 ('H')
hotkey_show_mods=3
```

---

## glfwSetWindowAttrib Wrapper

GLFW's window attribute setters forward every call to the platform layer even when the attribute value has not changed.

`src/glfw_attrib_wrapper.h` redirects `glfwSetWindowAttrib` via a macro:

```c
#define glfwSetWindowAttrib OverlayGlfwSetWindowAttrib
```

`OverlayGlfwSetWindowAttrib` (`src/glfw_attrib_wrapper.cpp`) caches the last-set value per `(window, attrib)` in an `unordered_map<AttribKey, int>` for `GLFW_MOUSE_PASSTHROUGH` and `GLFW_FLOATING`, skipping redundant platform calls. All other attributes pass straight through. `src/imgui_impl_glfw_overlay.cpp` includes this header before including the upstream ImGui GLFW backend, requiring no edits to the GLFW submodule.

---

## Architecture

```
[Mumble main thread]                [Render thread]
  callbacks --> speaking_users (lock) <-- poll callback (read only)
  MumbleAPI allowed                  MumbleAPI forbidden
```

The Mumble main thread handles plugin callbacks (`onUserAdded`, `onUserTalkingStateChanged`, `onChannelEntered`, `onUserRemoved`, etc.) and updates `speaking_users` under an SRW lock. Each user record tracks join sequence, current channel, active state, whether the user has ever spoken, the monotonic millisecond start time of the current speech episode, and the end time of the last episode.

The render thread owns the GLFW window and ImGui context. Because Mumble API calls are restricted to the main thread, the renderer reads a snapshot via `speaking_users_get_visible(...)` under the same lock without freeing records or maintaining separate timestamp arrays. The snapshot is returned in `join_seq` first-seen order; state and timestamps are metadata. The renderer passes user IDs, active flags, and activity timestamps through `display_order_update`.

Visibility mode is decoupled from record retention:
- `SU_MODE_ALL` returns all named users.
- `SU_MODE_ACTIVE_ONLY` returns users in non-passive speaking states.
- `SU_MODE_RECENT` returns active users plus users who actually spoke and stopped within the timeout.

Timeouts hide users from view without deleting their records; records are only freed by `speaking_users_remove`, `speaking_users_clear` (disconnect), or `speaking_users_destroy`. `TALKING_MUTED` counts as active for roster admission and timeout checks and is rendered with the configured muted status colour.

### Sticky Visible Roster

The registry returns candidates in `join_seq` order with `speech_started_ms` (active) or `last_spoke_ms` (passive, `0` if never spoken). `src/display_order.c` manages a clockless roster of up to `max_visible_speakers` (`1`–`64`) pinned rows; all candidates are returned in `ids` with `visible_count` pinned rows first and overflow below. Poll buffers remain `OVERLAY_MAX_POLL_USERS` (`1024`).

- Seeding: the first non-empty snapshot after reset fills the roster from leading candidates. Disconnect, mode/capacity changes, and `Reset All Settings` reset the roster.
- Existing rows: surviving rows keep their slots and refresh `active` and `activity_ms`. Absent rows are removed immediately.
- Debounce: an active outsider is timed from the first poll observing its current `speech_started_ms` (not from `speech_started_ms` itself), becoming eligible at `since_ms + 200`. Stopping, vanishing, a new episode token, or entering the roster cancels the timer.
- Admission: eligible outsiders are processed earliest-`since` first, then candidate order. Free slots append at the bottom; full rosters replace the victim in place.
- Victim: passive rows precede active rows. Within a group, the smallest activity timestamp is chosen (ties pick the lower row). If all rows are active, the earliest `speech_started_ms` makes room.
- Anti-oscillation: an active row evicted mid-speech is suppressed until observed passive or with a new `speech_started_ms`. Newly admitted rows are not preferred as victims over existing occupants.
- Vacancies: passive overflow fills empty rows immediately at the bottom; active outsiders still require debounce. While frozen, only removals occur and passive fill is deferred.
- Fixed order: `fixed_speaker_order=1` returns candidates in first-seen order with `visible_count = min(capacity, count)`.
- Inspection hold: `src/inspect_hold.c` arms on clicks or wheel input inside the clickable main window and persists while the pointer stays inside. Leaving starts a 400 ms release timer (cancelled on re-entry); passthrough clears and bypasses it. Frozen polls still refresh states and debounce timers without moving or admitting rows.
- Config: `fixed_speaker_order` (`0`/`1`, default `0`; legacy `fifo_speaking_order=1` migrates to `1`). `swap_cooldown_ms` is removed; entrance debounce is fixed at `200 ms`.

### FreeType Fonts, Hinting, and Text Contrast

`3rdparty/freetype` (`VER-2-14-3`) builds as a static `freetype` library without optional codecs or shaping dependencies. `cimgui` compiles `misc/freetype/imgui_freetype.cpp` with `IMGUI_ENABLE_FREETYPE` (alongside `IMGUI_ENABLE_STB_TRUETYPE` for cimgui symbol compatibility) and selects `ImGuiFreeType::GetFontLoader()` at runtime.

The OpenGL3 backend uses the dynamic `RendererHasTextures` atlas with `ImGuiFreeTypeLoaderFlags_LightHinting` (grayscale `FT_RENDER_MODE_NORMAL`, no LCD subpixel modes). Primary face is `%WINDIR%\Fonts\segoeui.ttf` (Latin, punctuation, symbols), merged with `msyh.ttc` (fallbacks: `msyhbd.ttc`, `simhei.ttf`, `simsun.ttc`) for CJK ranges. If Segoe UI is unavailable, a system CJK font serves as primary; if none load, the embedded ImGui vector font is used without CJK coverage.

Because the main overlay may have no opaque backing, its text renders with a 1 px down-right dark shadow at 80% text alpha. The Settings panel uses standard widget rendering.

### Appearance Customization and Layout

#### State Palette and Controls

Localized labels map to Mumble talking states `0`–`4`: `Idle` (`空闲`), `Talking` (`说话`), `Whisper` (`密语`), `Shout` (`喊话`), and `Muted` (`静音`).

`g_config.state_colors[state][0..2]` stores RGB values in `0..1` with defaults idle `(0.70, 0.70, 0.70)`, talking `(0.20, 1.00, 0.30)`, whisper `(1.00, 0.90, 0.20)`, shout `(1.00, 0.25, 0.25)`, and muted `(0.45, 0.72, 1.00)`. Each colour applies to the bullet, user name, and status label. Overflow rows multiply alpha by `0.7`, idle rows by `idle_user_alpha`, and all main-overlay text by `text_alpha` (with a 1 px down-right dark shadow at 80% of the resulting alpha).

Settings displays swatches in order Talking, Whisper, Shout, Muted, Idle. Each `ColorButton` opens a `ColorPicker3` (`Uint8` RGB inputs, no alpha) and persists `state_color_<name>=r,g,b`. `Reset color` copies the single default entry from `overlay_config_default()`; invalid or missing keys keep defaults.

#### Scrollbar

When rows overflow below `--- More ---`, the child window pushes `ScrollbarSize = 4 * ui_scale`, `ScrollbarRounding = 2 * ui_scale`, and `ScrollbarPadding = 0` (`ui_scale = ImGui::GetFontSize() / 16`). `ScrollbarBg` has alpha `0`; the grab uses `(0.78, 0.84, 0.94)` at `0.38` alpha, `(0.86, 0.90, 0.98)` at `0.62` hovered, and `(0.94, 0.96, 1.0)` at `0.82` active, each multiplied by window opacity.

#### Card Width and Alignment

Layout spacing scales with `ui_scale`, using `13 * ui_scale` horizontal outer padding. Row width requires `name_w + 26 * ui_scale + widest_status_w` (budgeting the widest of the five localized labels), while header width requires title width + `18 * ui_scale` + both buttons (empty-state text is also checked).

The main card uses an explicit size (`content_w + 2 * pad`) matching the GLFW target instead of ImGui auto-fit (which previously diverged by 6 px at 125% DPI and left transparent border strips). After layout, the renderer updates the target height from the final cursor Y and schedules up to two follow-up frames on size changes. Titles and buttons align to the content edge; status labels, `--- More ---`, and empty-state text are centred. In overflow mode, the status column is inset by an extra `6 * ui_scale` to clear the scrollbar.

#### Custom Title

`g_config.custom_title[64]` stores a single-line UTF-8 string (up to 63 bytes in `InputText`), trimmed of leading/trailing ASCII spaces and tabs on commit, load, and save. Empty values fall back to `LOC("说话列表", "Speaking Users")`. While the buffer is empty, the input displays the localized grey `InputTextWithHint` placeholder `默认：说话列表` / `Default: Speaking Users`. The GLFW/Win32 window title stays `Mumble Speaking Overlay`. Persisted as `title=<UTF-8>`, preserving `=` in the value.

#### Language

`g_config.language` is `0` automatic (default), `1` Simplified Chinese, or `2` English. Automatic mode checks `GetUserDefaultUILanguage()` (Chinese primary language selects Chinese, otherwise English; `OVERLAY_TEST_LANGUAGE` overrides automatic mode only). Changing language updates Settings, tooltips, status labels, and the fallback title immediately without overwriting a custom title. `Reset All Settings` resets language to automatic, clears `custom_title`, and restores default colours.

```ini
language=1
title=Forest 小队
state_color_idle=0.700000,0.700000,0.700000
state_color_talking=0.200000,1.000000,0.300000
state_color_whisper=1.000000,0.900000,0.200000
state_color_shout=1.000000,0.250000,0.250000
state_color_muted=0.450000,0.720000,1.000000
```

### DPI Scaling and Runtime Font Rebuild

On creation, the overlay reads `GetDpiForWindow(hwnd)` and computes `ui_scale = (dpi / 96.0) * window_scale` (DPI factor clamped `0.75`–`4.0`, user `Scale` `1.0`–`4.0`, product capped at `8.0`). Fonts bake at `16.0 * ui_scale` px; a fresh `ImGuiStyle` is scaled via `ScaleAllSizes(ui_scale)` with `FontSizeBase` set to the baked size and `FontScaleMain` / `FontScaleDpi` kept at `1.0` (`io.FontGlobalScale` is unused).

`WM_DPICHANGED` flags a rebuild before forwarding to GLFW. On the next frame (after `glfwPollEvents()`, before `NewFrame`), the overlay re-reads `GetDpiForWindow`, clears the atlas, reloads fonts, and resets style from defaults to prevent compounding rounding drift. A committed `Scale` edit or `Reset All Settings` triggers the same rebuild. The slider keeps its current layout while dragging or typing; the rebuild runs once after that interaction is committed.

### Monotonic Time Base

`src/monotonic_clock.c` exposes `monotonic_now_ms()`, converting `QueryPerformanceCounter` to ms across Mumble speech timestamps, idle expiry, entrance debounce, inspection-hold deadlines, text-cursor wake-ups, and event-wait deadlines. Unit tests inject explicit ms timestamps directly.

Settings persist to `%APPDATA%\Mumble\SpeakingOverlay.cfg` on UI changes and shutdown, migrating legacy keys.

### Window Lifetime and Connection State

`mumble_init` starts the render thread regardless of connection state (populating existing users if already synchronized). `mumble_onServerConnected` and `mumble_onServerDisconnected` call `overlay_window_set_connected(false)`, clearing the registry without stopping the render thread. `mumble_onServerSynchronized` populates users then sets the flag to `true`. Only `mumble_shutdown` stops and joins the render thread.

While disconnected, the main panel shows `暂未连接任何服务器` / `Not connected to any server.` regardless of stale poll data. A window hidden with `X` stays hidden across connection transitions until `Show Window` is triggered.

An atomic starting state prevents duplicate render threads if synchronization fires mid-init and lets shutdown join a still-starting thread. The standalone harness reads `OVERLAY_TEST_RUN_MS`, `OVERLAY_TEST_WAKE_MS`, `OVERLAY_TEST_DEADLINE_MS`, `OVERLAY_TEST_REBUILD_MS`, `OVERLAY_TEST_SCALE`, `OVERLAY_TEST_TRACE`, and `OVERLAY_TEST_LANGUAGE` (`zh`/`en`, applies only in automatic mode). Scenarios `rotating`, `lifecycle`, `more`, `example`, and `roster` are selectable via CLI; `--manual` keeps the process open until interrupted. `OVERLAY_TEST_UI_TRACE=1` prints `[ui]` item rects and `[layout]` outer dimensions; `OVERLAY_TEST_USE_SAVED_CONFIG=1` loads the saved config instead of test defaults.

### Source Files

| File | Purpose |
|---|---|
| `src/plugin.c` | Mumble plugin entry point, callbacks, main/render thread lifecycle |
| `src/overlay_window.c` | GLFW window, ImGui main/settings layout, customizable title and state palette, FreeType fonts and DPI rebuild, event wait/wake-up and redraw scheduling, `RegisterHotKey` integration |
| `src/overlay_window.h` | Config struct and public window API |
| `src/speaking_users.c` | Thread-safe speaking user store, stable first-seen snapshot, and next-expiry query |
| `src/speaking_users.h` | Speaking user API |
| `src/display_order.c` | Sticky visible roster, 200 ms entrance debounce, LRU victim selection, inspection freeze, fixed mode |
| `src/display_order.h` | Visible roster API and state |
| `src/inspect_hold.c` | Click/scroll inspection hold with 400 ms leave confirmation |
| `src/inspect_hold.h` | Inspection hold API and timing constant |
| `test/test_display_order.c` | Deterministic roster, debounce, replacement, fixed-order, and freeze tests |
| `test/test_standalone.c` | Standalone fake roster, `rotating`/`lifecycle`/`more`/`example` scripts, `--manual` mode, and UI trace hooks |
| `test/test_inspect_hold.c` | Deterministic click/scroll, leave confirmation, re-entry, and passthrough tests |
| `src/monotonic_clock.c` | Shared QueryPerformanceCounter millisecond clock |
| `src/monotonic_clock.h` | Monotonic clock API |
| `src/render_thread.c` | Render thread loop and starting/running lifecycle |
| `src/render_thread.h` | Render thread API |
| `src/glfw_attrib_wrapper.h` | `glfwSetWindowAttrib` dedup macro |
| `src/glfw_attrib_wrapper.cpp` | Attribute cache implementation |
| `src/imgui_impl_glfw_overlay.cpp` | ImGui GLFW backend wrapper |