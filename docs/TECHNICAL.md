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

### Priority System

The target FPS is evaluated every frame from the current overlay state:

| Priority | State | Config Key | Default |
|---|---|---|---|
| 1 (highest) | Settings panel is open | `fps_settings_open` | 60 |
| 2 | Main window is clickable | `fps_clickable` | 60 |
| 3 (lowest) | Mouse passthrough is active | `fps_passthrough` | 15 |

When `vsync_enabled` is `true`, these profiles are ignored and `glfwSwapInterval(1)` is used instead.

### Legacy Config Upgrade (VSync)

Older versions stored framerate options under `custom_fps_enabled`. When a config file containing `custom_fps_enabled` is loaded:

- VSync is forced off regardless of the previous setting, to avoid the GPU driver busy-wait issue described below.
- The settings panel opens on the first frame with an upgrade notice.
- Re-enabling VSync afterwards works normally and persists across launches, because `custom_fps_enabled` is dropped once the config is saved in the new format.

### Auto-Detect Monitor Refresh Rate

When `auto_detect_refresh` is enabled (default), the plugin determines the refresh rate of the monitor containing the window center:

```
glfwGetWindowPos / Size -> window center -> glfwGetMonitors workarea intersection -> glfwGetVideoMode.refreshRate
```

The result is rounded to the nearest integer, clamped to `30`–`350` Hz, and written to both `fps_clickable` and `fps_settings_open`.

Detection runs at plugin initialization (after creating the GLFW window), when toggling `auto_detect_refresh` on, on `Reset All Settings`, and on `WM_DISPLAYCHANGE` (resolution, refresh rate, or monitor hot-plug events). Using `WM_DISPLAYCHANGE` avoids polling and does not trigger on window drags or regular repaints.

### Framerate Limiter Implementation

After `glfwSwapBuffers`, the limiter computes the remaining frame budget (`remaining = last_frame_time + (1.0 / target_fps) - now`) and sleeps using a waitable timer:

```c
if (remaining > 0.0 && g_frame_timer != NULL) {
    LARGE_INTEGER due;
    due.QuadPart = (LONGLONG)(remaining * -10000000.0);  // 100ns units
    SetWaitableTimer(g_frame_timer, &due, 0, NULL, NULL, FALSE);
    WaitForSingleObject(g_frame_timer, INFINITE);
}
```

After waiting, `g_last_frame_time` is reset to the current wall-clock time so late wakeups (from OS scheduling or preemption) do not accumulate drift into subsequent frames. Sub-millisecond wakeup jitter from a high-resolution waitable timer is small enough for an overlay that no busy-spin loop is needed.

### Hidden Window Low-Power Mode

When the overlay is hidden via `X`, the render loop calls `glfwWaitEventsTimeout(0.05)` instead of rendering frames, sleeping up to 50 ms while still processing OS messages and kernel-delivered `WM_HOTKEY` events.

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

The render thread owns the GLFW window and ImGui context. Because Mumble API calls are restricted to the main thread, the renderer reads a snapshot via `speaking_users_get_visible` under the same lock without freeing records or maintaining separate timestamp arrays.

Visibility mode is decoupled from record retention:
- `SU_MODE_ALL` returns all named users.
- `SU_MODE_ACTIVE_ONLY` returns users in non-passive speaking states.
- `SU_MODE_RECENT` returns active users plus users who actually spoke and stopped within the timeout.

Timeouts hide users from view without deleting their records; records are only freed by `speaking_users_remove`, `speaking_users_clear` (disconnect), or `speaking_users_destroy`. `TALKING_MUTED` counts as active for sorting and timeout checks and is rendered with a distinct muted style.

Ordering places active speakers first (most recent speech-episode start on top), followed by stopped speakers (most recent stop first), then users who have never spoken (by join order) with deterministic tie-breaking. Both the poll buffer and renderer snapshots use `OVERLAY_MAX_POLL_USERS` (`1024`), independent of `max_visible_speakers` (`1`–`64`).

Settings are persisted to `%APPDATA%\Mumble\SpeakingOverlay.cfg` on every UI change and at shutdown, with migration handling for legacy config keys.

### Source Files

| File | Purpose |
|---|---|
| `src/plugin.c` | Mumble plugin entry point, callbacks, main/render thread lifecycle |
| `src/overlay_window.c` | GLFW window, ImGui UI, settings panel, frame limiter, `RegisterHotKey` integration |
| `src/overlay_window.h` | Config struct and public window API |
| `src/speaking_users.c` | Thread-safe speaking user store |
| `src/speaking_users.h` | Speaking user API |
| `src/render_thread.c` | Render thread loop |
| `src/render_thread.h` | Render thread API |
| `src/glfw_attrib_wrapper.h` | `glfwSetWindowAttrib` dedup macro |
| `src/glfw_attrib_wrapper.cpp` | Attribute cache implementation |
| `src/imgui_impl_glfw_overlay.cpp` | ImGui GLFW backend wrapper |