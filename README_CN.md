# Speaking Users Overlay

Mumble 悬浮窗插件，实时显示当前服务器上正在说话、密语、喊话的用户，以及被本地静音的发言者。

[English](./README.md)

## 功能

- 实时区分说话、密语、喊话状态，以及本地静音后的发言状态
- 发言中与刚停麦的用户自动置顶，支持空闲淡出隐藏与频道过滤
- 支持调节透明度、UI 缩放、窗口置顶及鼠标穿透
- 自动匹配系统语言（中文 / English）

## 安装

目前仅测试了 Windows。从 [Releases](https://github.com/LTHPKBTE/mumble-overlay-plugin/releases) 下载 `plugin.dll`，或自行[从源码编译](#构建)。

1. 打开 Mumble，进入 `设置` > `插件`。
2. 点击 `安装插件` 并选择 `plugin.dll`。
3. 在列表中勾选启用 `Speaking Users Overlay`。

手动安装（Windows）可直接将 `plugin.dll` 复制到 `%APPDATA%\Mumble\Mumble\Plugins\`。

## 使用说明

连上服务器后悬浮窗会自动出现。拖动顶部的 `说话列表` 文字可移动位置，点击 `设置` 打开配置面板，点击 `X` 隐藏窗口。

### 鼠标穿透与全局快捷键

开启 `鼠标穿透` 后，标题栏和 `设置` 按钮会隐藏，鼠标点击直接穿透到下方窗口。

全局快捷键可在 `设置` 中修改：

- `切换穿透`（默认 `Ctrl+Shift+P`）：关闭鼠标穿透。
- `显示窗口`（默认 `Ctrl+Shift+H`）：恢复被 `X` 隐藏的窗口。

快捷键必须包含 `Ctrl`、`Alt`、`Shift` 之一，不能使用 `Win` 键或 `F12`，且两个快捷键不能重复。为防止窗口失控，若某个快捷键注册失败，对应的 `鼠标穿透` 或 `X` 隐藏功能会被禁用，直到冲突解决。

### 说话列表与设置

列表按 正在发言（后开口在前）> 刚停麦 > 从未发言 排序。被你本地静音或拉低音量的用户，说话时仍算活跃状态，显示为 `静音说话`。

部分需要留意的设置项：

- `显示刚刚发言的用户`：启用后停麦用户会按 `空闲用户透明度` 淡出，并在 `空闲超时（秒）` 后隐藏。
- `允许危险透明度`：允许将 `文字透明度` 和 `空闲用户透明度` 调至 `0.2` 以下。

### 帧率控制

开启 `垂直同步` 时，下方的 FPS 限制全部不生效。

关闭 `垂直同步` 时，按状态优先级切换上限：`打开设置时 FPS` > `可点击时 FPS` > `点击穿透时 FPS`。

开启 `自动检测显示器刷新率` 后，前两项会自动同步并锁定为窗口所在显示器的刷新率（`30`–`350` Hz）。定时器与驱动细节见[技术说明](docs/TECHNICAL.md#framerate-control)。

## 常见问题与配置

### NVIDIA 显卡下悬浮窗不透明

如果悬浮窗显示为纯色矩形而非半透明：

1. 打开 `NVIDIA 控制面板` > `管理 3D 设置` > `程序设置`。
2. 选择 `Mumble.exe`。
3. 将 `Vulkan/OpenGL 呈现方法` 改为 `优先本机`。
4. 完全退出并重启 Mumble。

### 窗口隐藏或移出屏幕

按 `显示窗口` 快捷键（默认 `Ctrl+Shift+H`），或打开 `设置` 点击 `显示窗口` / `重置窗口位置`。

配置文件路径：`%APPDATA%\Mumble\SpeakingOverlay.cfg`。

## 构建

仅在 Windows 下实测通过，Linux 和 macOS 可尝试从源码编译。

```bash
git clone --recurse-submodules https://github.com/LTHPKBTE/mumble-overlay-plugin.git
# 若已克隆仓库但未拉取子模块：
git submodule update --init --recursive

cmake -B build
cmake --build build
```

Windows 编译产物位于 `build/Release/plugin.dll`。

脱离 Mumble 独立编译测试程序：

```bash
cmake -B build -DOVERLAY_BUILD_STANDALONE=ON
cmake --build build
./build/overlay_test
```

线程模型、全局快捷键与 GLFW 封装细节见[技术说明](docs/TECHNICAL.md)。

## 协议

MIT，参见 [LICENSE](LICENSE)。

`include/MumblePlugin.h` 来自 Mumble 项目（BSD-3-Clause），子模块依赖遵循各自原有开源协议（MIT / zlib）。