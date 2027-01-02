# Speaking Users Overlay

实时显示 Mumble 服务器当前发言用户的悬浮窗插件。

[English](./README.md)

## 功能

- 区分说话、密语、喊话、本地静音发言与空闲状态，支持自定义状态颜色
- 列表位置稳定，支持不重排、空闲淡出隐藏与频道过滤
- 支持调节透明度、UI 缩放、窗口置顶、鼠标穿透及自定义标题
- 支持自动匹配或手动切换中英文界面

## 安装

目前仅测试了 Windows。从 [Releases](https://github.com/LTHPKBTE/mumble-overlay-plugin/releases) 下载 `plugin.dll`，或[从源码编译](#构建)。

1. 打开 Mumble，进入 `设置` > `插件`。
2. 点击 `安装插件` 并选择 `plugin.dll`。
3. 在列表中勾选启用 `Speaking Users Overlay`。

手动安装（Windows）可直接将 `plugin.dll` 复制到 `%APPDATA%\Mumble\Mumble\Plugins\`。

## 使用说明

插件加载后悬浮窗会自动显示。

![默认悬浮窗](docs/screenshots/main.png) ![溢出与透明背景](docs/screenshots/more-transparent.png) ![自定义标题与颜色](docs/screenshots/example-custom-color.png)

### 鼠标穿透与全局快捷键

开启 `鼠标穿透` 后，标题栏和 `设置` 按钮会隐藏，鼠标点击直接穿透到下方窗口。

全局快捷键可在 `设置` 中修改：

- `切换穿透`（默认 `Ctrl+Shift+P`）：关闭鼠标穿透。
- `显示窗口`（默认 `Ctrl+Shift+H`）：恢复被 `X` 隐藏的窗口。

快捷键需包含 `Ctrl`、`Alt`、`Shift` 之一，不支持 `Win` 键与 `F12`，且两者不能重复。为防止窗口失控，快捷键注册失败时会自动禁用对应的 `鼠标穿透` 或 `X` 隐藏功能，直到冲突解决。

### 列表与显示设置

列表按 正在发言 > 刚停麦 > 从未发言 排序。

已在可见列表中的用户会保持原位，列表外有人发言时再替换最久未发言的一行。

取消勾选 `一直显示所有用户` 后，可调整停麦用户的淡出与超时隐藏。

![设置面板](docs/screenshots/settings.png)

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

渲染机制、线程模型、全局快捷键与字体回退细节见[技术说明](docs/TECHNICAL.md)。

## 协议

MIT，参见 [LICENSE](LICENSE)。

`include/MumblePlugin.h` 来自 Mumble 项目（BSD-3-Clause），子模块依赖遵循各自原有开源协议（MIT / zlib）。