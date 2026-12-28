## Speaking Users Overlay v0.2.0

### Changes

- Active speakers now sort by most recent speech start (switching between talk, whisper, and shout keeps the same turn), followed by recently stopped and never-spoken users.
- Raised tracked user limit from 64 to 1024.
- Locally muted speakers now stay active and show as `Muted` (previously `Idle`) without fading out or timing out while speaking.
- `Idle timeout (s)` now hides stopped speakers from view instead of deleting them.
- Joining, syncing, or changing channels no longer triggers recent-speaker status or resets fade timers.
- Hotkeys now require `Ctrl`, `Alt`, or `Shift` (excluding `Win`, `F12`, and duplicate bindings) and display registration status in `Settings`.
- Unavailable or invalid startup hotkeys now open `Settings` and disable `Mouse passthrough` or hiding via `X` until fixed.

### Fixes

- Fixed nameless idle rows after timed-out users switched channels without speaking.
- Fixed a stray scrollbar strip appearing on the right edge when the list wasn't scrollable.
- Fixed `Mouse passthrough` not returning the list to the top after manual scrolling.
- Fixed MSVC builds on legacy code pages (explicit UTF-8) and the standalone test exiting immediately on startup.

### Installation

Windows only (other platforms untested).

1. Download `plugin.dll` from the release assets.
2. Open Mumble and go to `Settings` > `Plugins` > `Install Plugin`.
3. Select `plugin.dll` and enable `Speaking Users Overlay`.

Full changelog: https://github.com/LTHPKBTE/mumble-overlay-plugin/compare/v0.1.1...v0.2.0
