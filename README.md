# Speaking Users Overlay

A Mumble overlay plugin that displays active speakers in real time.

[中文说明](./README_CN.md)

## Features

- Customizable status colours and labels for talking, whispering, shouting, muted speech, and idle
- Stable speaker rows with optional fixed order, idle fade-out, and channel filtering
- Adjustable opacity, UI scale, always-on-top, mouse passthrough, and custom title
- Automatic or manual EN/CN localization

## Installation

Only Windows is tested. Download `plugin.dll` from [Releases](https://github.com/LTHPKBTE/mumble-overlay-plugin/releases), or [build from source](#build).

1. Open Mumble and go to `Settings` > `Plugins`.
2. Click `Install Plugin` and select `plugin.dll`.
3. Enable `Speaking Users Overlay` in the list.

Manual install on Windows: copy `plugin.dll` to `%APPDATA%\Mumble\Mumble\Plugins\`.

## Usage

The overlay appears automatically when the plugin loads.

![Default overlay](docs/screenshots/main-en.png) ![Overflow and transparent mode](docs/screenshots/more-transparent-en.png) ![Custom title and colour](docs/screenshots/example-custom-color-en.png)

### Mouse Passthrough and Hotkeys

Enabling `Mouse passthrough` hides the title bar and lets clicks pass through to underlying windows.

Global hotkeys (configured in `Settings`):

- `Toggle Passthrough` (default `Ctrl+Shift+P`): turns mouse passthrough off.
- `Show Window` (default `Ctrl+Shift+H`): restores a window hidden with `X`.

Bindings require at least one modifier (`Ctrl`, `Alt`, or `Shift`), cannot share the same hotkey, and exclude `Win` and `F12`. To prevent losing control of the overlay, `Mouse passthrough` or hiding via `X` is disabled whenever its hotkey fails to register.

### Display and Settings

Users sort as active -> recently stopped -> never spoken.

Users already in `Visible speakers` keep their slots while outside speakers replace the least recently spoken row.

Unchecking `Always show all users` reveals recent-speaker fade-out and idle timeout options.

![Settings panel](docs/screenshots/settings-en.png)

## Troubleshooting and Config

### Opaque Overlay on NVIDIA GPUs

If the overlay renders as a solid rectangle instead of transparent:

1. Open `NVIDIA Control Panel` > `Manage 3D settings` > `Program Settings`.
2. Select `Mumble.exe`.
3. Set `Vulkan/OpenGL present method` to `Prefer native`.
4. Restart Mumble completely.

### Hidden or Off-Screen Window

Press your `Show Window` hotkey (default `Ctrl+Shift+H`), or open `Settings` and click `Show Window` / `Reset Position`.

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

See [Technical Notes](docs/TECHNICAL.md) for rendering, threading, hotkey registration, and font fallback details.

## License

MIT. See [LICENSE](LICENSE).

`include/MumblePlugin.h` is from Mumble (BSD-3-Clause). Submodule dependencies retain their respective licenses (MIT / zlib).