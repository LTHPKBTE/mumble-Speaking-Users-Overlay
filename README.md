# Speaking Users Overlay

A Mumble overlay plugin that shows who is currently talking, whispering, shouting, or locally muted on the server.

[中文说明](./README_CN.md)

## Features

- Live speaker list with separate indicators for talking, whispering, shouting, and locally muted speakers
- Active and recent speakers sorted to the top, with optional idle fade-out and channel filtering
- Adjustable opacity, UI scale, always-on-top, and mouse passthrough
- Auto-detects system language (English / Chinese)

## Installation

Only Windows is tested. Download `plugin.dll` from [Releases](https://github.com/LTHPKBTE/mumble-overlay-plugin/releases), or [build from source](#build).

1. Open Mumble and go to `Settings` > `Plugins`.
2. Click `Install Plugin` and select `plugin.dll`.
3. Enable `Speaking Users Overlay` in the list.

For manual installation on Windows, copy `plugin.dll` to `%APPDATA%\Mumble\Mumble\Plugins\`.

## Usage

The overlay opens once connected to a server. Drag the `"Speaking Users"` title to move it, click `Settings` to configure, or click `X` to hide the window.

### Mouse Passthrough and Hotkeys

Enabling `Mouse passthrough` hides the title bar and lets clicks pass through to underlying windows.

Global hotkeys (configured in `Settings`):

- `Toggle Passthrough` (default `Ctrl+Shift+P`): turns mouse passthrough off.
- `Show Window` (default `Ctrl+Shift+H`): restores a window hidden with `X`.

Bindings require at least one modifier (`Ctrl`, `Alt`, or `Shift`), cannot share the same hotkey, and exclude `Win` and `F12`. To prevent locking yourself out of the overlay, `Mouse passthrough` or hiding via `X` is disabled whenever its corresponding hotkey fails to register.

### Speaker List and Settings

Users are sorted into three groups: active speakers (newest first) -> recently stopped -> never spoken. Locally muted users still count as active while transmitting and are shown as `Muted`.

A few settings with non-obvious behavior:

- `Show recently speaking users`, which fades stopped speakers to `Idle user opacity` and hides them after `Idle timeout (s)`.
- `Allow risky opacity`: unlocks `Text opacity` and `Idle user opacity` below `0.2`.

### Framerate Control

When `VSync` is enabled, FPS limits below are ignored. Otherwise, the cap switches by state in priority order: `Settings FPS` (panel open) > `Clickable FPS` > `Passthrough FPS`.

Enabling `Auto-detect monitor refresh rate` syncs `Clickable FPS` and `Settings FPS` to the current monitor's refresh rate (`30`–`350` Hz). See [Technical Notes](docs/TECHNICAL.md#framerate-control) for timer and driver details.

## Troubleshooting and Config

### Opaque Overlay on NVIDIA GPUs

If the overlay renders as a solid rectangle instead of transparent:

1. Open `NVIDIA Control Panel` > `Manage 3D settings` > `Program Settings`.
2. Select `Mumble.exe`.
3. Set `Vulkan/OpenGL present method` to `Prefer native`.
4. Restart Mumble completely.

### Hidden or Off-Screen Window

Use the `Show Window` hotkey (default `Ctrl+Shift+H`), or open `Settings` and click `Show Window` / `Reset Position`.

Config file path: `%APPDATA%\Mumble\SpeakingOverlay.cfg`.

## Build

Only Windows has been tested; Linux and macOS may build from source.

```bash
git clone --recurse-submodules https://github.com/LTHPKBTE/mumble-overlay-plugin.git
# Or if already cloned:
git submodule update --init --recursive

cmake -B build
cmake --build build
```

Output on Windows: `build/Release/plugin.dll`.

Standalone test binary (without Mumble):

```bash
cmake -B build -DOVERLAY_BUILD_STANDALONE=ON
cmake --build build
./build/overlay_test
```

See [Technical Notes](docs/TECHNICAL.md) for threading, hotkey registration, and GLFW wrapper details.

## License

MIT. See [LICENSE](LICENSE).

`include/MumblePlugin.h` is from Mumble (BSD-3-Clause). Submodule dependencies retain their respective licenses (MIT / zlib).