# Speaking Users Overlay

实时显示 Mumble 服务器当前发言用户的悬浮窗插件。

[English](./README.md)

## 功能

- 区分普通说话、密语、喊话及本地静音后的发言状态
- 发言中与刚停麦用户置顶，支持 FIFO 排序、重排冷却、空闲淡出隐藏与频道过滤
- 支持调节透明度、UI 缩放、窗口置顶及鼠标穿透
- 自动匹配系统语言（中文 / English）

## 安装

目前仅测试了 Windows。从 [Releases](https://github.com/LTHPKBTE/mumble-overlay-plugin/releases) 下载 `plugin.dll`，或[从源码编译](#构建)。

1. 打开 Mumble，进入 `设置` > `插件`。
2. 点击 `安装插件` 并选择 `plugin.dll`。
3. 在列表中勾选启用 `Speaking Users Overlay`。

手动安装（Windows）可直接将 `plugin.dll` 复制到 `%APPDATA%\Mumble\Mumble\Plugins\`。

## 使用说明

插件加载后悬浮窗会自动显示。

### 鼠标穿透与全局快捷键

开启 `鼠标穿透` 后，标题栏和 `设置` 按钮会隐藏，鼠标点击直接穿透到下方窗口。

全局快捷键可在 `设置` 中修改：

- `切换穿透`（默认 `Ctrl+Shift+P`）：关闭鼠标穿透。
- `显示窗口`（默认 `Ctrl+Shift+H`）：恢复被 `X` 隐藏的窗口。

快捷键需包含 `Ctrl`、`Alt`、`Shift` 之一，不支持 `Win` 键与 `F12`，且两者不能重复。为防止窗口失控，快捷键注册失败时会自动禁用对应的 `鼠标穿透` 或 `X` 隐藏功能，直到冲突解决。

### 列表与显示设置

列表按 正在发言 > 刚停麦 > 从未发言 排序。被本地静音或拉低音量的用户，说话时仍算活跃状态，显示为 `静音说话`。

部分需要留意的设置项：

- `先发言先显示（FIFO）`：默认后开口的排最前；开启后正在发言的用户保持先开口在前。
- `列表重排冷却（秒）`：冷却期内已有位置保持不变，新出现的用户暂排末尾。
- `显示刚刚发言的用户`：停麦用户按 `空闲用户透明度` 淡出，并在 `空闲超时（秒）` 后隐藏。
- `允许危险透明度`：允许将 `文字透明度` 和 `空闲用户透明度` 调至 `0.2` 以下。
- `缩放`：同步缩放整个界面，跨显示器移动时自动适配目标屏幕 DPI。
- 字体：优先使用 Segoe UI 与微软雅黑等系统字体；找不到系统字体时会退回内置后备字体（不支持 CJK 字符）。

### 帧率控制

关闭 `设置` 面板后仅在状态变化时按需重绘。

实现细节见[技术说明](docs/TECHNICAL.md#framerate-control)。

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