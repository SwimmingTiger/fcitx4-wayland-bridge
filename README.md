# fcitx4-wayland-bridge

这是一个把 **Fcitx 4**（以及 UOS 的搜狗 fcitx4 输入法模块）桥接到
**KWin 的 Wayland input-method-v1 协议**的小程序。它让原生 Wayland 应用
（典型代表是 Chromium/Chrome）也能使用 fcitx4 输入法，而不需要把浏览器
退回 X11/XWayland。

本项目面向 UOS Desktop 20 Professional / KWin 5.27 这类仍然使用 fcitx4
的桌面环境。测试环境为 ARM64、Kirin 9006C、Wayland 会话、fcitx 4.2.9、
搜狗输入法 `com.sogou.ime.next.uos`。

## 为什么需要它

- UOS V20 默认使用 fcitx 4；搜狗 UOS 目前提供的也是 fcitx4 模块。
- fcitx4 本身没有 Wayland text-input 支持，原来的 Wayland 输入法方案
  （fcitx5、IBus）不能直接接管 fcitx4 和搜狗的状态。
- Qt 程序（例如 deepin-terminal）能输入中文，是因为加载了 Qt 的
  `libfcitxplatforminputcontextplugin.so`，通过 D-Bus 直接连接 fcitx4。
  这条路只对 Qt 程序有效。
- Chromium 原生 Wayland 使用 `text-input-v3` 协议，它不会加载 Qt 的
  fcitx 插件。浏览器启动参数 `--enable-wayland-ime` 只是打开 Chromium
  一侧的 Wayland IME 支持，**还必须有 Wayland 合成器侧的输入法实现**。
- KWin 5.27 提供了 `zwp_input_method_v1`。但该接口只对 KWin 通过私有
  `WAYLAND_SOCKET` 启动的“输入法进程”可见。普通 Wayland 客户端看不到它，
  桥接程序也不能作为普通客户端手动启动。

本程序就是 KWin 启动的那个输入法进程：它接收 KWin 的键盘事件，通过
D-Bus 调用 fcitx4 的输入上下文接口，再把预编辑和提交字符串送回给
Wayland 文本输入客户端。由于 fcitx4 的候选窗仍然是 X11 窗口，本程序还会
捕获该窗口的像素，把它镜像到 KWin 的 `zwp_input_panel_v1` overlay
surface 上，由 KWin 按文本插入点摆位。

## 工作方式概览

```text
Chromium (text-input-v3)
          │  preedit / commit / keys
          ▼
       KWin 5.27
          │  zwp_input_method_v1 + 私有 WAYLAND_SOCKET
          ▼
fcitx4-wayland-bridge
          │  org.fcitx.Fcitx D-Bus 输入上下文
          ▼
   Fcitx 4 + 搜狗 fcitx4 模块
          │  X11 候选窗（cpis-panel-service / Fcitx Input Window）
          │  XGetImage 捕获
          ▼
fcitx4-wayland-bridge
          │  wl_shm buffer + zwp_input_panel_v1 overlay
          ▼
       KWin 5.27（按 text-input 光标矩形摆放候选窗）
```

更详细的协议、按键和信号处理见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)，
验证步骤见 [docs/TESTING.md](docs/TESTING.md)。

## 环境要求

- KWin 5.27 系列，或实现了 `zwp_input_method_v1` 且允许隐藏该全局对象的
  KWin 版本；UOS Desktop 20 Professional 已验证过相关 KWin 行为。
- 正在运行的 **fcitx 4**，以及一个可用的 fcitx4 输入法引擎
  （如 UOS 搜狗输入法）。
- Chromium/Chrome 原生 Wayland 模式，并开启 `--enable-wayland-ime`。
- 构建时需要：GCC、Make、pkg-config、`wayland-scanner`、
  `libwayland-dev`、`libxkbcommon-dev`、`libx11-dev`、`libglib2.0-dev`。
- 运行时会链接：`libwayland-client`、`libxkbcommon`、`libgio-2.0`、
  `libglib-2.0`、`libX11`；软件包通过 `${shlibs:Depends}` 自动声明。
- 候选窗镜像依赖 KWin 的 XWayland 和可连接的 `DISPLAY`。fcitx4/搜狗的
  候选窗本身是 X11 窗口；没有 X11 时桥接仍可输入和提交文字，但不会显示
  候选窗。

> 本项目只桥接 fcitx4。fcitx5、IBus 不需要这个桥；如果将来 UOS 完全迁移到
> fcitx5，应直接使用 fcitx5 自带的 Wayland 模块。

## 编译

```bash
make
./build/fcitx4-wayland-bridge --version
```

`make` 会用 `wayland-scanner` 生成 `protocols/input-method-unstable-v1.xml`
的客户端代码，并把它放进 `build/`，不会修改源码目录。

如果系统在 `/usr/local` 下又安装了一套 GLib，可能出现 pkg-config 找到
`/usr/local` 的头文件/库的情况。要确保使用发行版系统库，可以这样构建：

```bash
PKG_CONFIG_LIBDIR=/usr/lib/$(dpkg-architecture -qDEB_HOST_MULTIARCH)/pkgconfig:/usr/share/pkgconfig \
  make
```

构建之后可以运行不依赖图形会话的隔离集成测试：

```bash
make check-integration
```

它使用私有 D-Bus 和模拟的 Wayland input-method 服务端，验证键盘转发、
预编辑/提交字符串、`ForwardKey` 和 deactivate 清理，不会影响真实桌面。
在存在可用的 X11 显示时，测试还会创建一个离屏的假候选窗，校验候选窗
捕获、`wl_shm` 上传、尺寸变化和隐藏流程；没有 X11 时这部分自动跳过。
测试说明见 [docs/TESTING.md](docs/TESTING.md)。

## 检查 fcitx4 接口

在任何窗口中运行：

```bash
fcitx4-wayland-bridge --check-fcitx
```

它会创建并销毁一个临时 fcitx4 输入上下文，依次调用
`CreateICv3`、`SetCapacity(CAPACITY_PREEDIT)`、`FocusIn`、`FocusOut`、
`DestroyIC`，并打印当前 fcitx 输入法。成功时会看到类似：

```text
Fcitx D-Bus 服务: org.fcitx.Fcitx
当前输入法: com.sogou.ime.next.uos
检查通过: 输入上下文创建、聚焦、失焦和销毁均成功。
```

如果失败，先确认 fcitx 正在运行并且当前用户就是桌面会话用户。

## 安装并启用

安装 deb 后执行：

```bash
sudo apt install ./fcitx4-wayland-bridge_0.2.0_arm64.deb
fcitx4-wayland-bridge --check-fcitx
fcitx4-wayland-bridge-setup enable
```

**然后注销并重新登录**。KWin 在启动会话时读取 `kwinrc [Wayland] InputMethod`
和 `VirtualKeyboardEnabled`，并由 KWin 自己以其私有 Wayland 连接启动桥接程序。

> **UOS/KWin 5.27 实测注意**：在本次开发的 UOS 环境中，运行中的 KWin 没有
> 实时应用对 `[Wayland] InputMethod` 的修改（`VirtualKeyboard.available`
> 一直保持 `false`）。脚本会检测到这一点并提示注销。不要因此手动运行
> `fcitx4-wayland-bridge`：普通会话连接中看不到 `zwp_input_method_v1`，
> 手动运行只会得到“必须先由 KWin 启动”的错误。

如果 KWin 的“虚拟键盘”设置界面（系统设置 → 虚拟键盘）列出了
“Fcitx 4 Wayland 输入法桥接”，也可以在那里选择；本项目提供的启用脚本
直接写入同一组 KWin 配置，不依赖该设置界面是否存在。

检查状态：

```bash
fcitx4-wayland-bridge-setup status
```

启用后应当能看到桥接进程、`VirtualKeyboard.available=true`，以及 KWin
配置中的桌面文件路径。注意 `available=true` 只表示 KWin 已加载了输入法
命令；真正执行桥接进程是在有文本输入框被聚焦时。

## 浏览器配置

LBrowser/Chrome 138 不会自动切换到 Wayland Ozone 平台，也不会自动开启
Wayland IME。可用的启动组合是：

```bash
export CHROME_EXTRA_FLAGS="--ozone-platform=wayland --use-gl=angle --use-angle=gles --enable-wayland-ime"
/opt/apps/cn.loongnix.lbrowser/files/cn.loongnix.lbrowser
```

参数含义：

- `--ozone-platform=wayland`：使用原生 Wayland。
- `--use-gl=angle --use-angle=gles`：在 Mali-G78 上使用 ANGLE GLES 硬件渲染。
- `--enable-wayland-ime`：让 Chromium 使用 Wayland text-input 协议。
- 不需要设置 `OZONE_PLATFORM`（不存在）或 `CHROME_FLAGS`；Chromium 从
  Chrome 114 起会读取 `CHROME_EXTRA_FLAGS`。

修改启动环境后要先完全退出所有 LBrowser 窗口再启动，否则新进程可能只是把
请求转发给已经运行的旧实例。`CHROME_EXTRA_FLAGS` 会作用于所有 Chromium/
Electron 应用，更适合只放在 LBrowser 的启动器或桌面会话脚本里，而不是全局
`~/.profile`。

打开 `chrome://gpu` 确认：

1. `Ozone platform: wayland`
2. `GL_RENDERER` 以 `ANGLE (ARM, Mali-G78, ...)` 开头
3. `Compositing: Hardware accelerated`

然后点击一个原生 Wayland 页面的输入框，按 `Ctrl+Space` 打开 fcitx4 输入法，
输入中文。此时应该能看到 fcitx 的预编辑和候选窗口，候选窗口由 KWin 放在
文本插入点附近，回车/空格提交后的中文应进入 Chromium 输入框。

> 候选面板只在 fcitx 处于中文组词状态时出现。英文状态下 fcitx 不生成
> 候选词，桥接也不会显示候选面板；按当前 fcitx/搜狗配置的中英文切换键
> （本环境为 Shift）切回中文即可。桥接程序不改变 fcitx 的触发键设置。

## 禁用/回滚

```bash
fcitx4-wayland-bridge-setup disable
```

脚本会恢复启用前的 `InputMethod` 和 `VirtualKeyboardEnabled` 配置，并删除
自己写入的 `InputMethod` 值（不会动不相关的输入法配置）。和启用一样，UOS
KWin 5.27 通常需要注销重新登录才能完全停止桥接进程。当前会话中如果确认
不再需要它，可以按脚本给出的命令终止进程：

```bash
pkill -TERM -f '^/usr/bin/fcitx4-wayland-bridge( |$)'
```

如需手工恢复，脚本在
`${XDG_STATE_HOME:-$HOME/.local/state}/fcitx4-wayland-bridge/` 中保存了
启用前的配置值以及 `kwinrc.before-enable` 备份。

## 已知限制

- **没有 surrounding text 支持**：桥接程序不声明
  `CAPACITY_SURROUNDING_TEXT`，因此 fcitx 不能读取光标周围文本，也不会
  发出删除周围文本的请求（如退格修改已有文本的某些高级行为）。
- **候选窗镜像依赖 X11 窗口结构**：桥接程序按 WM_CLASS
  `cpis-panel-service`（高度至少 50 像素）或 fcitx classic 的
  `Fcitx Input Window` 识别候选窗，并用 `XGetImage` 捕获。搜狗/CPIS
  更新窗口类名、层级或样式后，可能需要调整识别逻辑；候选窗捕获失败时
  文字输入和提交不受影响，只是没有候选框。
- **候选窗必须保持离屏或未映射**：桥接程序不调用 fcitx4 的
  `SetCursorRect`，因此当前 Sogou/CPIS 候选窗保持原来的离屏状态，不会与
  镜像窗口重复。若某些 fcitx UI 把原始候选窗显示在屏幕内，本版本不会
  自动隐藏它，可能出现两个候选窗。
- **首版只支持键盘选词**：镜像只复制候选窗图像，不转发鼠标点击、悬停或
  翻页操作。可以用键盘上下左右、空格/回车选词；鼠标点击候选词尚未支持。
- **候选窗由 KWin 按 text-input 光标矩形摆放**：KWin 5.27 只在 input-panel
  surface 首次映射、尺寸变化和输出变化时重新定位。候选栏宽度变化会触发
  重定位；宽度不变但光标移动（例如换行）时，位置可能暂时不跟随。
- **候选窗像素按不透明 XRGB8888 上传**：当前 CPIS 候选窗像素 alpha 全为
  255，所以显示正确。如果候选窗使用阴影或半透明边缘，这些像素会按不透明
  颜色显示，可能留下深色边缘。
- **焦点切换时可能丢失未完成的预编辑**：KWin 在发出 `deactivate` 事件后
  会立即销毁服务端输入上下文，桥接端不能再向它发送提交请求。未完成的
  预编辑可能在切走焦点时丢弃。已提交的文本不受影响。
- **密码输入框不特殊处理**：没有设置 `CAPACITY_PASSWORD`，密码框中仍可能
  弹出候选窗口。
- **ForwardKey 在 Chromium text-input-v3 下能力有限**：fcitx4 的
  `ForwardKey` 会映射为协议的 `keysym` 请求。KWin 对 text-input-v3 的
  keysym 回退只支持少量按键，任意标点/按键转发不保证在所有 Chromium
  版本中可用。正常的预编辑和 `commit_string` 中文输入不受此限制。
- **只支持 KWin input-method-v1**：这是 KWin 5.27/UOS 这套输入法集成所
  使用的协议；不支持 GNOME/Wlroots 的 text-input、input-method-v2 或
  fcitx5 的 Wayland 前端。
- **一个 KWin 只能有一个输入法进程**：不要同时配置 maliit、fcitx5 或其他
  输入法进程。启用本桥接程序前请确认 `[Wayland] InputMethod` 没有被
  其他虚拟键盘占用。
- **KWin 配置不一定即时生效**：UOS 的 KWin 5.27 在本次测试中没有实时重载
  `InputMethod`，需要注销重新登录。启用/禁用脚本会尝试调用
  `org.kde.KWin.reconfigure`，但以 KWin 的实际行为为准。
- **fcitx4 已停止上游维护**：本项目是让现有 UOS 环境继续工作的兼容桥接，
  不代表推荐长期使用 fcitx4。

## 故障排查

**桥接进程没有启动**

```bash
fcitx4-wayland-bridge-setup status
kreadconfig5 --file kwinrc --group Wayland --key InputMethod
kreadconfig5 --file kwinrc --group Wayland --key VirtualKeyboardEnabled
```

确认 `enabled=true`、`available=true`、`InputMethod` 指向
`/usr/share/applications/fcitx4-wayland-bridge.desktop`。如果 KWin 正在运行
但 `available=false`，请注销重新登录。

**手动运行时提示 `zwp_input_method_v1 is not available`**

这是预期行为。KWin 只把该全局对象暴露给它自己启动的输入法连接。必须通过
KWin 配置启动，不要手动运行桥接程序。

**`--check-fcitx` 失败**

先确认 fcitx4 正在运行：

```bash
pgrep -a -x fcitx
fcitx-remote
fcitx-diagnose | head
```

`--check-fcitx` 使用当前 D-Bus 会话；不要用 `sudo` 或从此桌面之外的用户
运行它。

**Chromium 中按输入法热键没有反应**

- 确认浏览器启动参数中有 `--enable-wayland-ime`，并且是**原生 Wayland**
  窗口（`chrome://gpu` 中 `Ozone platform` 为 `wayland`）。
- 确认浏览器完全重启过；单实例转交给旧进程时新环境变量不会生效。
- 确认焦点在真实的文本输入框中，而不是页面空白区域。
- 查看 KWin 是否加载了输入法命令，以及 fcitx4 是否在运行：
  `fcitx4-wayland-bridge-setup status`、`fcitx-remote`。

**能打字但看不到候选框**

- 确认当前安装的是带候选窗镜像的 0.2.0 或更高版本，并且已经在安装后注销
  重新登录（KWin 5.27 不会实时重载输入法命令）。
- 确认 KWin/XWayland 的 X11 显示可用：
  `echo "$DISPLAY"`、`DISPLAY=:1 xwininfo -root -tree | grep -i cpis`。
  正常情况下，空闲时 CPIS 候选窗可能是 `IsUnMapped`，组合输入时变为
  `IsViewable`，位置仍可能在屏幕外。
- 临时在桌面文件的 `Exec` 末尾加上 `--debug` 并重新登录，观察 KWin
  转发的 stderr 中是否出现 `Opened X11 display for candidate mirroring`、
  `Found candidate X11 window` 和 `Mirroring candidate window`。
- 查看桥接进程是否能识别当前 fcitx UI：
  `busctl --user call org.fcitx.Fcitx /inputmethod org.fcitx.Fcitx.InputMethod GetCurrentUI`。
  本版本主要验证的是 `fcitx-classic-ui` + Sogou CPIS 候选窗。

**有候选窗口，但选词后文字不进入浏览器**

可以临时用 `fcitx4-wayland-bridge --debug` 的调试日志检查 fcitx 是否发出了
`CommitString`、桥接是否收到了对应的 Wayland 上下文请求。桥接程序的
stderr 由 KWin 转发到启动它的会话日志中；也可在桌面文件中给 `Exec` 加上
`--debug` 后重新登录观察。若使用的是 text-input-v3 浏览器，还要确认
Chromium 版本本身支持 Wayland text-input-v3。

**浏览器内的输入法热键与系统冲突**

检查 fcitx 配置中的触发键和 KWin/桌面快捷键是否冲突。桥接程序只转发
KWin 抓取到的键盘事件，不改变 fcitx 的热键配置。

## 从源码构建 deb

确认系统已安装 `debhelper`、`libwayland-dev`、`libxkbcommon-dev`、
`libx11-dev`、`libglib2.0-dev` 等构建依赖。仓库中的 `debian/` 使用
`debhelper-compat (= 13)` 和 `3.0 (native)` 源码格式。

```bash
dpkg-buildpackage -b -us -uc
# 或
debuild -b -us -uc
```

生成的文件位于上级目录，例如
`../fcitx4-wayland-bridge_0.2.0_arm64.deb`。安装：

```bash
sudo apt install ./fcitx4-wayland-bridge_0.2.0_arm64.deb
```

打包规则为了避免构建机上的 `/usr/local` 库污染，会在 `debian/rules` 中
把 `PKG_CONFIG_LIBDIR` 指向发行版的 multiarch pkgconfig 目录。

## 项目结构

```text
fcitx4-wayland-bridge/
├── protocols/
│   └── input-method-unstable-v1.xml   vendored Wayland 协议
├── src/
│   └── fcitx4-wayland-bridge.c        Wayland + fcitx4 D-Bus 桥接实现
├── data/
│   └── fcitx4-wayland-bridge.desktop  KWin 输入法桌面文件
├── scripts/
│   └── fcitx4-wayland-bridge-setup    启用/禁用/状态脚本
├── debian/                            Debian 打包
├── docs/
│   ├── ARCHITECTURE.md
│   └── TESTING.md
├── tests/
│   ├── fake-fcitx.c                  私有 D-Bus 上的假 fcitx 服务
│   ├── mock-input-method-server.c    模拟 KWin input-method 服务端
│   ├── fake-candidate-window.c       离屏 CPIS 候选窗测试替身
│   └── run-integration.sh            隔离集成测试入口
├── Makefile
└── LICENSE
```

## 许可

本项目使用 MIT 许可，见 [LICENSE](LICENSE)。
`protocols/input-method-unstable-v1.xml` 来自 wayland-protocols，保留原始
Intel 版权和 MIT 许可声明。
