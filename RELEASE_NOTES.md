## v0.2.2

### Hotfix

- Fixed an issue where always-on-top could stop working.

### Changes

- Reworked speaker ordering into a sticky visible roster: existing rows stay in place while outside speakers replace the least recently spoken row. Added `No reorder (fixed order)`.
- Clicking or scrolling inside the overlay now freezes row order until the pointer moves away.
- Switched to on-demand rendering and removed the FPS, VSync, refresh-rate, and FPS logging settings.
- Added system font rendering with per-monitor DPI scaling; `Scale` now scales the entire UI rather than just text.
- Added customizable `Status colors`, `Custom title`, and manual `Language` selection (`Auto`, `简体中文`, `English`) in `Settings`.
- Shortened the Chinese muted label from `静音说话` to `静音`.
- Reorganized `Settings` sections and refined overlay alignment and scrollbar styling.

### Fixes

- Fixed dragging `Scale` causing repeated font rebuilds on every intermediate step.
- Fixed overlay width jumping when users changed speaking states.
- Fixed extra transparent strips along the right and bottom edges of the overlay window.

### Installation

Windows only (other platforms untested).

1. Download `plugin.dll` from the release assets.
2. Open Mumble and go to `Settings` > `Plugins` > `Install Plugin`.
3. Select `plugin.dll` and enable `Speaking Users Overlay`.

Full changelog: https://github.com/LTHPKBTE/mumble-overlay-plugin/compare/v0.2.0...v0.2.2