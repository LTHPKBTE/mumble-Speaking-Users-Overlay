# Technical Notes

Implementation details and design notes for the Speaking Users Overlay plugin. For installation and usage, see [README.md](../README.md).

## Table of Contents

- [Framerate Control](#framerate-control)
- [Global Hotkeys (RegisterHotKey)](#global-hotkeys-registerhotkey)
- [High-Resolution Frame Timer](#high-resolution-frame-timer)
- [GPU Driver VSync Busy-Wait](#gpu-driver-vsync-busy-wait)
- [glfwSetWindowAttrib Wrapper](#glfwsetwindowattrib-wrapper)
- [Architecture](#architecture)

---

## Framerate Control

### Rendering Modes

| State | Rendering | Pacing / config |
|---|---|---|
| Settings panel open | Continuous frames | `fps_settings_open` (`15`–`400`), or VSync when `vsync_enabled` is true |
| Settings panel closed | Event-driven | No fixed FPS loop; render thread sleeps until a message, callback, or deadline wakes it |

`fps_clickable` and `fps_passthrough` remain in the config file for backward compatibility and no longer schedule redraws.

### Legacy Config Upgrade (VSync)

When loading a legacy config containing `custom_fps_enabled`:

- VSync is forced off to avoid the GPU driver busy-wait issue described below.
- The settings panel opens on the first frame with an upgrade notice.
- `custom_fps_enabled` is dropped on save, so subsequent VSync changes persist normally.

### Auto-Detect Monitor Refresh Rate

When `auto_detect_refresh` is enabled (default), the plugin reads the refresh rate of the monitor containing the window center:

```
glfwGetWindowPos / Size -> window center -> glfwGetMonitors workarea intersection -> glfwGetVideoMode.refreshRate
```

The value is rounded, clamped to `30`–`350` Hz, and written to `fps_settings_open`. Detection runs on init (after window creation), when toggling `auto_detect_refresh` on, on `Reset All Settings`, and on `WM_DISPLAYCHANGE`.

### Continuous Frame Limiter (Settings Open)

With Settings open and VSync off, the limiter computes the remaining budget after `glfwSwapBuffers` (`remaining = last_frame_time + (1.0 / target_fps) - now`) and sleeps on a waitable timer:

```c
if (remaining > 0.0 && g_frame_timer != NULL) {
    LARGE_INTEGER due;
    due.QuadPart = (LONGLONG)(remaining * -10000000.0);  // 100ns units
    SetWaitableTimer(g_frame_timer, &due, 0, NULL, NULL, FALSE);
    WaitForSingleObject(g_frame_timer, INFINITE);
}
```

`g_last_frame_time` is then reset to the current wall-clock time so late OS wake-ups do not accumulate drift.

### Event-Driven Redraw (Settings Closed)

With Settings closed, `overlay_window_frame` waits at the end of each frame via:

```c
MsgWaitForMultipleObjects(1, &g_redraw_event, FALSE, timeout_ms, QS_ALLINPUT);
```

`g_redraw_event` is an auto-reset Win32 event created during initialization. Wake conditions:

- Window, input, hotkey, or display messages: queued messages (`WM_HOTKEY`, `WM_DPICHANGED`, `WM_DISPLAYCHANGE`, input) wake `QS_ALLINPUT`.
- Mumble callbacks: speech, user, channel, and connection events call `overlay_window_request_redraw()`, which signals `g_redraw_event` via `SetEvent` (coalescing bursts; requests before event creation are latched).
- Recent-speaker expiry: in recent mode, `overlay_poll_speakers` queries `speaking_users_next_recent_expiry()` on channel-filtered rows (stopped speakers only) and schedules a wait for the earliest deadline.
- Pending display reorder: when visible rows differ from the desired order, `display_order_next_deadline()` schedules a wake at `anchor_ms + swap_cooldown_ms`.
- Diagnostics: `debug_show_fps` schedules wake-ups for the 10-second FPS log.

The renderer picks the earliest finite deadline (or `INFINITE` if none; `1` ms if a deadline was already reached during rendering). Timestamps and deadlines share `monotonic_now_ms()` in `src/monotonic_clock.c` (`QueryPerformanceCounter` in ms, avoiding `GetTickCount64`'s ~15.6 ms granularity).

When hidden via `X`, the frame ends and the thread waits with `INFINITE` instead of polling; hotkeys, messages, callbacks, and `render_thread_stop()` still wake it. If event creation fails, the renderer logs the error and falls back to a `16` ms message wait without an event handle.

---

## Global Hotkeys (RegisterHotKey)

### Why RegisterHotKey Replaced WH_KEYBOARD_LL

Earlier versions used a `WH_KEYBOARD_LL` hook on the render thread. When the frame limiter put the render thread to sleep, `CallNextHookEx` could stall until the next frame wake-up, causing system-wide keyboard lag at low FPS.

The current implementation uses `RegisterHotKey` with `MOD_NOREPEAT` so `WM_HOTKEY` is delivered asynchronously via the window message queue regardless of render thread sleep state.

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

## High-Resolution Frame Timer

On Windows 10 1803+, the frame limiter creates a high-resolution waitable timer:

```c
g_frame_timer = CreateWaitableTimerExW(NULL, NULL,
    CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
```

This provides sub-millisecond wakeup accuracy without altering the global system timer resolution.

On older Windows builds where `CreateWaitableTimerExW` returns `NULL`, it falls back to a standard `CreateWaitableTimer` paired with `timeBeginPeriod(1)`:

```c
g_frame_timer = CreateWaitableTimer(NULL, TRUE, NULL);
timeBeginPeriod(1);
g_using_time_period = true;
atexit(cleanup_time_period);
```

`cleanup_time_period()` runs both in `overlay_window_shutdown()` and via `atexit()` to restore `timeEndPeriod(1)` on abnormal exits. If both timer creation calls fail, the limiter falls back to `Sleep((DWORD)(remaining * 1000.0))`. Plain `Sleep()` without `timeBeginPeriod(1)` only has ~15.6 ms granularity, which is too coarse for 60+ FPS limiting.

---

## GPU Driver VSync Busy-Wait

With VSync enabled (`glfwSwapInterval(1)`), `glfwSwapBuffers` waits for vertical blank. Some NVIDIA and AMD drivers implement this wait as a spin-loop instead of an interrupt sleep, which can peg one CPU core near 100% at high refresh rates (e.g., 144 Hz), especially when the frame GPU workload is minimal. Turning VSync off (`glfwSwapInterval(0)`) and letting the waitable timer limiter pace frames keeps CPU usage low between frames.

---

## glfwSetWindowAttrib Wrapper

GLFW's `_glfwSetWindowMousePassthroughWin32` invokes `SetWindowLongPtr`, `SetWindowPos`, and `SetLayeredWindowAttributes` on every call even when the attribute value has not changed, costing roughly 70 us per frame at 144 Hz.

`src/glfw_attrib_wrapper.h` redirects `glfwSetWindowAttrib` via a macro:

```c
#define glfwSetWindowAttrib OverlayGlfwSetWindowAttrib
```

`OverlayGlfwSetWindowAttrib` (`src/glfw_attrib_wrapper.cpp`) caches the last-set value per `(window, attrib)` in an `unordered_map<AttribKey, int>` for `GLFW_MOUSE_PASSTHROUGH` and `GLFW_FLOATING`, skipping redundant Win32 calls. All other attributes pass straight through. `src/imgui_impl_glfw_overlay.cpp` includes this header before including the upstream ImGui GLFW backend, requiring no edits to the GLFW submodule.

When `debug_show_fps` is enabled, skip/pass statistics are logged every 10 seconds.

---

## Architecture

```
[Mumble main thread]                [Render thread]
  callbacks --> speaking_users (lock) <-- poll callback (read only)
  MumbleAPI allowed                  MumbleAPI forbidden
```

The Mumble main thread handles plugin callbacks (`onUserAdded`, `onUserTalkingStateChanged`, `onChannelEntered`, `onUserRemoved`, etc.) and updates `speaking_users` under an SRW lock. Each user record tracks join sequence, current channel, active state, whether the user has ever spoken, the monotonic millisecond start time of the current speech episode, and the end time of the last episode.

The render thread owns the GLFW window and ImGui context. Because Mumble API calls are restricted to the main thread, the renderer reads a snapshot via `speaking_users_get_visible(..., fifo_active)` under the same lock without freeing records or maintaining separate timestamp arrays, then passes its user IDs through `display_order_update`.

Visibility mode is decoupled from record retention:
- `SU_MODE_ALL` returns all named users.
- `SU_MODE_ACTIVE_ONLY` returns users in non-passive speaking states.
- `SU_MODE_RECENT` returns active users plus users who actually spoke and stopped within the timeout.

Timeouts hide users from view without deleting their records; records are only freed by `speaking_users_remove`, `speaking_users_clear` (disconnect), or `speaking_users_destroy`. `TALKING_MUTED` counts as active for sorting and timeout checks and is rendered with a distinct muted style.

Desired ordering places active speakers first, followed by stopped speakers (most recent stop first), then never-spoken users (by join order), with user ID as tie-breaker. Active speakers sort by latest speech start by default, or earliest start when `fifo_speaking_order` is enabled. Poll buffers and snapshots use `OVERLAY_MAX_POLL_USERS` (`1024`), independent of `max_visible_speakers` (`1`–`64`).

### Stable Display Order

`src/display_order.c` is a clockless, renderer-owned state machine controlling when already-visible rows may swap. Each poll supplies the desired user IDs, a monotonic ms timestamp, and `swap_cooldown_ms`:

- `swap_cooldown_ms == 0`: adopts the desired order immediately.
- `swap_cooldown_ms > 0`: removed rows vanish immediately and new rows append at the bottom in desired relative order. Existing rows keep their relative order until cooldown elapses since the last accepted reorder, at which point the full desired order is adopted and a new window starts.
- Filling an empty list or replacing every row starts a cooldown window; partial additions or removals do not extend an active window.
- If the desired order reverts before acceptance, the pending reorder is dropped without moving the anchor.
- `display_order_next_deadline()` exposes the wake deadline while a reorder is pending.
- Toggling FIFO, calling `Reset All Settings`, or disconnecting resets the stabiliser.
- Config keys: `swap_cooldown_ms` (`0`–`10000`, default `2000`; UI `0.0`–`10.0` s in `0.1` steps) and `fifo_speaking_order` (`0`/`1`, default `0`).

### FreeType Fonts, Hinting, and Text Contrast

`3rdparty/freetype` (`VER-2-14-3`) builds as a static `freetype` library without optional codecs or shaping dependencies. `cimgui` compiles `misc/freetype/imgui_freetype.cpp` with `IMGUI_ENABLE_FREETYPE` (alongside `IMGUI_ENABLE_STB_TRUETYPE` for cimgui symbol compatibility) and selects `ImGuiFreeType::GetFontLoader()` at runtime.

The OpenGL3 backend uses the dynamic `RendererHasTextures` atlas with `ImGuiFreeTypeLoaderFlags_LightHinting` (grayscale `FT_RENDER_MODE_NORMAL`, no LCD subpixel modes). Primary face is `%WINDIR%\Fonts\segoeui.ttf` (Latin, punctuation, symbols), merged with `msyh.ttc` (fallbacks: `msyhbd.ttc`, `simhei.ttf`, `simsun.ttc`) for CJK ranges. If Segoe UI is unavailable, a system CJK font serves as primary; if none load, the embedded ImGui vector font is used without CJK coverage.

Because the main overlay may have no opaque backing, its text renders with a 1 px down-right dark shadow at 80% text alpha. The Settings panel uses standard widget rendering.

### DPI Scaling and Runtime Font Rebuild

On creation, the overlay reads `GetDpiForWindow(hwnd)` and computes `ui_scale = (dpi / 96.0) * window_scale` (DPI factor clamped `0.75`–`4.0`, user `Scale` `1.0`–`4.0`, product capped at `8.0`). Fonts bake at `16.0 * ui_scale` px; a fresh `ImGuiStyle` is scaled via `ScaleAllSizes(ui_scale)` with `FontSizeBase` set to the baked size and `FontScaleMain` / `FontScaleDpi` kept at `1.0` (`io.FontGlobalScale` is unused).

`WM_DPICHANGED` flags a rebuild before forwarding to GLFW. On the next frame (after `glfwPollEvents()`, before `NewFrame`), the overlay re-reads `GetDpiForWindow`, clears the atlas, reloads fonts, and resets style from defaults to prevent compounding rounding drift. Changing `Scale` or calling `Reset All Settings` triggers the same rebuild.

### Monotonic Time Base

`src/monotonic_clock.c` exposes `monotonic_now_ms()`, converting `QueryPerformanceCounter` to ms across Mumble speech timestamps, idle expiry, reorder cooldown, and event-wait deadlines. Unit tests inject explicit ms timestamps directly.

Settings persist to `%APPDATA%\Mumble\SpeakingOverlay.cfg` on UI changes and shutdown, migrating legacy keys.

### Window Lifetime and Connection State

`mumble_init` starts the render thread regardless of connection state (populating existing users if already synchronized). `mumble_onServerConnected` and `mumble_onServerDisconnected` call `overlay_window_set_connected(false)`, clearing the registry without stopping the render thread. `mumble_onServerSynchronized` populates users then sets the flag to `true`. Only `mumble_shutdown` stops and joins the render thread.

While disconnected, the main panel shows `暂未连接任何服务器` / `Not connected to any server.` regardless of stale poll data. A window hidden with `X` stays hidden across connection transitions until `Show Window` is triggered.

An atomic starting state prevents duplicate render threads if synchronization fires mid-init and lets shutdown join a still-starting thread. The standalone harness reads `OVERLAY_TEST_RUN_MS`, `OVERLAY_TEST_WAKE_MS`, `OVERLAY_TEST_DEADLINE_MS`, `OVERLAY_TEST_REBUILD_MS`, `OVERLAY_TEST_SCALE`, and `OVERLAY_TEST_TRACE` for deterministic runtime checks.

### Source Files

| File | Purpose |
|---|---|
| `src/plugin.c` | Mumble plugin entry point, callbacks, main/render thread lifecycle |
| `src/overlay_window.c` | GLFW window, ImGui UI/settings, FreeType fonts and DPI rebuild, event wait/wake-up, continuous settings pacing, `RegisterHotKey` integration |
| `src/overlay_window.h` | Config struct and public window API |
| `src/speaking_users.c` | Thread-safe speaking user store, desired ordering, and next-expiry query |
| `src/speaking_users.h` | Speaking user API |
| `src/display_order.c` | Renderer-side cooldown, stable row order, and pending deadline |
| `src/display_order.h` | Display order stabiliser API |
| `src/monotonic_clock.c` | Shared QueryPerformanceCounter millisecond clock |
| `src/monotonic_clock.h` | Monotonic clock API |
| `src/render_thread.c` | Render thread loop and starting/running lifecycle |
| `src/render_thread.h` | Render thread API |
| `src/glfw_attrib_wrapper.h` | `glfwSetWindowAttrib` dedup macro |
| `src/glfw_attrib_wrapper.cpp` | Attribute cache implementation |
| `src/imgui_impl_glfw_overlay.cpp` | ImGui GLFW backend wrapper |