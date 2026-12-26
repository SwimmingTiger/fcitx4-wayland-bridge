# 架构说明

## 目标与环境

目标环境是 UOS Desktop 20 Professional 的 Wayland 会话：

- KWin 5.27.2（`dde-kwin` / `kwin-wayland`）
- fcitx 4.2.9 + 搜狗 UOS fcitx4 模块
- 原生 Wayland Chromium/Chrome（带 `--enable-wayland-ime`）

问题不是“Chromium 没有开启 IME”，而是 **fcitx4 没有 Wayland 输入法服务端**。
Qt 程序通过 Qt 的 fcitx 平台插件直接使用 fcitx4 的 D-Bus 输入上下文，
Chromium 不会加载这个 Qt 插件。因此需要一个独立进程，把 Wayland 输入法
协议翻译成 fcitx4 的 D-Bus 调用。

## 为什么不直接使用 fcitx5

fcitx5 有自己的 Wayland 模块和 KWin 集成，但它是另一套框架：

- fcitx5 不兼容 fcitx4 的插件/输入法实现；
- UOS 搜狗当前以 fcitx4 模块为主；
- 迁移到 fcitx5 需要另外验证输入法引擎、配置迁移和候选窗口，不适合作为
  保留现有 UOS 输入法体验的前提。

本项目只处理“如何让 KWin 的 Wayland text-input 客户端继续使用 fcitx4”这一层。

## KWin 5.27 的输入法集成

KWin 5.27 的输入法实现位于 `src/inputmethod.cpp` 和
`src/wayland/inputmethod_v1_interface.cpp`（KWin 源码）。

### 隐藏的全局对象

KWin 的 `WaylandServer` 对普通客户端隐藏 `zwp_input_method_v1` 和
`zwp_input_panel_v1`，只有 `inputMethodConnection()` 对应的客户端可以绑定。
这个连接由 KWin 自己创建，通过一个私有 socket 作为 `WAYLAND_SOCKET`
传给输入法进程。因此：

- 普通 Wayland 客户端看不到 `zwp_input_method_v1`；
- 不能手动在会话中启动桥接程序来“注册”输入法；
- 只有 KWin 启动的输入法进程才能实现这套协议。

### 启动方式

KWin 从 `kwinrc` 读取：

```ini
[Wayland]
InputMethod=/usr/share/applications/fcitx4-wayland-bridge.desktop
VirtualKeyboardEnabled=true
```

`InputMethod` 的值是一个 `.desktop` 文件路径，KWin 用 `KDesktopFile`
读取其中的 `Exec`。KWin 通过 `QProcess` 启动该命令，并设置：

- `WAYLAND_SOCKET=<私有 fd>`
- `QT_QPA_PLATFORM=wayland`（桥接程序不使用 Qt，但会忽略它）
- stderr 转发（`QProcess::ForwardedErrorChannel`）

`VirtualKeyboardEnabled` 必须在启动时为 true，否则 KWin 不会启动输入法进程。
本项目提供的桌面文件包含 `X-KDE-Wayland-VirtualKeyboard=true`，便于 KWin
的虚拟键盘 KCM 识别；主要启用方式仍是写入上述 `kwinrc` 配置。

### activate / deactivate 生命周期

KWin 在文本输入被激活时发送 `zwp_input_method_v1.activate(new_id context)`，
并期待输入法进程调用 `context.grab_keyboard()` 取得键盘事件。

在文本输入失活时 KWin 发送 `deactivate(context)`，**随后立即销毁其服务端
context 资源以及 keyboard 资源**。这一点与协议文档中“客户端在 deactivate
后销毁 context”的写法有所不同；对桥接程序来说重要的结论是：

- deactivate 之后不能再向该 context 发送 `destroy`、`commit_string`、
  `preedit_string`、`key` 等请求；
- 桥接端只能销毁自己的本地代理对象，并清空关联状态；
- 因此无法在 deactivate 之后补发预编辑的提交。这是候选预编辑在焦点切换
  时可能丢失的根本原因。

## 桥接程序的组成

`src/fcitx4-wayland-bridge.c` 是一个单文件 C 程序：

- Wayland 客户端：`libwayland-client`
- fcitx4 客户端：`libgio`/GDBus，访问会话总线上的
  `org.fcitx.Fcitx` 服务
- 键盘映射：`libxkbcommon`
- 候选窗捕获：Xlib（`libX11`）访问当前会话的 XWayland 显示
- 事件循环：GLib `GMainLoop`，外加一个监听 Wayland fd 的自定义
  `GSource` 和一个 50ms 的候选窗轮询定时器

### 初始化

1. 连接 D-Bus 会话总线，订阅
   `org.fcitx.Fcitx` / `org.fcitx.Fcitx.InputContext` 的信号。
2. 创建 XKB context；keymap 会在 keyboard grab 后由 KWin 提供。
3. `wl_display_connect(NULL)` 连接显示服务器。libwayland 会优先使用
   `WAYLAND_SOCKET`，因此 KWin 启动时会连接到那个私有输入法连接。
4. 绑定 registry 中的 `zwp_input_method_v1`（version 1）。如果找不到，
   说明程序不是由 KWin 作为输入法启动的，程序退出并给出明确错误。
5. 同时绑定 `wl_compositor`、`wl_shm` 和 `zwp_input_panel_v1`（均为
   version 1），创建 input-panel overlay surface。候选窗尚未出现时该
   surface 不附加 buffer，因此不会映射到屏幕。
6. 把 Wayland fd 加入 GLib 主循环，并启动候选窗轮询定时器。

D-Bus 和 XKB context 必须在第一次 Wayland roundtrip 之前初始化：如果
KWin 在桥接程序启动时已经有活动的文本输入，`activate` 以及随后的
keymap/键盘事件可能在 `wl_display_roundtrip()` 内就被派发。激活路径需要
D-Bus 来创建 fcitx 输入上下文，键盘 keymap 则依赖 XKB context。初始化
顺序错误会导致首次按键全部退化成直接转发；集成测试覆盖了这个竞态。

输入法上下文 **不** 在启动时创建，而是在第一次收到 `activate` 时创建。
这样可以避免在还没有任何文本输入时占用 fcitx 输入上下文。

## 键盘事件路径

```text
KWin
  │  wl_keyboard.keymap / modifiers / key
  ▼
桥接程序的 wl_keyboard listener
  │  xkb_state_key_get_one_sym() + modifier mask
  ▼
Fcitx InputContext.ProcessKeyEvent(keyval, keycode, state, type, time)
  │
  ├─ 返回 1（已消费）：不再转发
  └─ 返回 0（未消费）：context.key(serial, time, key, state) 转发原事件
```

### XKB 状态

桥接程序在 `wl_keyboard.modifiers` 事件里调用
`xkb_state_update_mask()`，这是 Wayland 客户端从合成器接收
“已序列化修饰键/布局状态”的标准方式。它不在每个 key 事件里调用
`xkb_state_update_key()`，以避免混用两套更新方式。这也与 QtWayland 的
实现方式一致。

每个 key 事件处理前：

- 使用 `xkb_state_key_get_one_sym(state, key + 8)` 取得 keysym；
- 使用 `xkb_state_serialize_mods(state, XKB_STATE_MODS_EFFECTIVE)` 取得
  修饰键位掩码；
- keycode 使用 `key + 8`，即 X11/XKB 风格的 keycode，供 fcitx 使用。

如果 keymap 还没有加载、sym 无效或 fcitx 不可用，桥接程序仍然会通过
`context.key` 转发原始事件，保证普通键盘输入不丢。

## 候选窗镜像路径

KWin 5.27 的 `zwp_input_method_v1` 没有把文本光标矩形作为事件送给输入法
进程；它只从应用的 text-input 协议读取 `cursorRectangle()`，并用这个矩形
摆放输入法创建的 **input-panel surface**（KWin 源码中的
`InputPanelV1Window::reposition()`）。普通 Wayland 客户端也拿不到 surface
的全局坐标。

fcitx4 和搜狗候选窗是独立的 X11 窗口，不能成为 KWin 的 input-panel
surface；在桥接程序不调用 fcitx4 `SetCursorRect` 时，CPIS 候选窗会保持
离屏或未映射。当前方案分两步解决：

1. 桥接程序捕获 fcitx4 的 X11 候选窗像素，保留 Sogou 候选窗的外观。
2. 桥接程序把像素上传到 `zwp_input_panel_v1` 的 overlay surface，由 KWin
   按真实 text-input 光标矩形把候选窗放在插入点附近。

桥接程序**不会**调用 `SetCursorRect`。这样原始 CPIS 候选窗继续留在屏幕
外，不会在屏幕上出现第二个候选窗。

### 候选窗识别

桥接程序每 50ms 轮询一次（只在当前 fcitx 输入上下文聚焦时工作）：

- 扫描 X11 根窗口的直接子窗口；
- 匹配 WM_CLASS 为 `cpis-panel-service` 且高度至少 50 像素的窗口，或
  class 为 `fcitx`、标题为 `Fcitx Input Window` 的窗口；
- 优先选择 mapped 的 CPIS 候选窗，其次 mapped 的 fcitx 候选窗，再其次
  保存一个未映射的候选窗 ID 作为后续轮询对象；
- 没有候选窗时每 100ms 重新扫描；已记住但暂时未映射时每 500ms 重新扫描；
- 已知窗口的 `XGetWindowAttributes()` 每次轮询都会检查，map 状态或尺寸
  变化会触发镜像或隐藏。

这个识别依赖当前 UOS 搜狗/CPIS 的窗口结构。CPIS 还会创建高度较小的辅助
窗口（例如 30 像素），高度过滤用于避开它们。`.desktop` 和协议层都不需要
修改。

### X11 捕获和 Wayland 上传

候选窗变为 `IsViewable` 后，桥接程序：

1. 用 `XGetImage()` 读取窗口的完整像素；当前 CPIS 窗口深度为 32、
   alpha 全为 255，也可以按普通 TrueColor 读取。
2. 按 XImage 的 red/green/blue mask 转换到小端 `0xffRRGGBB`，并计算
   FNV-1a 哈希；内容未变时跳过上传。
3. 用 `memfd_create()` + `mmap()` 创建共享内存，经 `wl_shm` 创建
   `WL_SHM_FORMAT_XRGB8888` buffer，再通过 `wl_surface.attach/damage/commit`
   提交给 input-panel surface。
4. 使用最多 4 个 buffer 的小池。KWin 会一直引用当前显示的 buffer，直到
   另一个 buffer 替换它才发送 `wl_buffer.release`；因此新帧必须用空闲
   buffer 提交，不能等待当前 buffer 的 release。旧 buffer 收到 release 后
   才能复用或销毁，尺寸变化时只销毁或重建空闲 buffer。
5. 候选窗变成未映射、失去输入上下文或 deactivate 时，以
   `attach(NULL)` + `commit` 隐藏镜像 surface。

overlay surface 在启动时创建一次，跨 activate/deactivate 复用。程序清理时
删除轮询定时器，隐藏并销毁 role/surface 和所有 buffer，关闭 X11 连接，再销毁
compositor/shm/input-panel 代理。

### 摆放和已知边界

- KWin 在 input-panel surface 首次映射、buffer 尺寸变化和输出变化时调用
  `reposition()`；它没有把 text-input 的 cursor-rectangle 变化连接到
  每次 reposition。候选栏宽度变化会触发重新定位；宽度不变但光标在文本中
  移动时，候选窗可能暂时停留在旧位置。
- 捕获只复制图像，不转发鼠标事件，也不处理悬停和翻页按钮点击。首版只支持
  键盘选词。
- 当前实现使用不透明 XRGB8888，忽略候选窗像素的 alpha；如果候选窗未来使用
  阴影或半透明边缘，会按不透明颜色显示。
- 如果 fcitx UI 把原始候选窗显示在屏幕内，桥接程序不会自动隐藏它；当前
  Sogou/CPIS 在未调用 `SetCursorRect` 时保持离屏，符合镜像方案的前提。

### 按键消费和转发

桥接程序调用 fcitx4 的：

```text
ProcessKeyEvent(keyval: u, keycode: u, state: u, type: i, time: u) -> i
```

`type` 使用 fcitx4 的 `FCITX_PRESS_KEY = 0` 和 `FCITX_RELEASE_KEY = 1`。
返回非零表示 fcitx 已经消费该按键；返回 0 表示应转发给应用。转发时使用
原始 `wl_keyboard.key` 事件的 serial、time、key 和 state，通过
`zwp_input_method_context_v1.key` 发回 KWin/KWin 的客户端。

`ForwardKey` 信号（fcitx4 主动要求转发的按键）映射为协议的 `keysym`
请求。这条路径在 text-input-v3 客户端上有 KWin 的 keysym 回退限制，详见
已知限制。

## fcitx4 D-Bus 接口

桥接程序使用：

- 服务：`org.fcitx.Fcitx`
- 对象：`/inputmethod`
- 方法接口：`org.fcitx.Fcitx.InputMethod`
- 上下文对象：`/inputcontext_<icid>`
- 上下文接口：`org.fcitx.Fcitx.InputContext`

### 创建与焦点

首次收到 `activate` 时：

1. `CreateICv3("fcitx4-wayland-bridge", getpid())`
2. 记录返回的 IC id，得到 `/inputcontext_<icid>` 路径；
3. `SetCapacity(CAPACITY_PREEDIT)`，其中 fcitx4 的
   `CAPACITY_PREEDIT = 1 << 1 = 2`；
4. `FocusIn()`。

同一个输入上下文会在多次 Wayland 激活/失活之间复用：失活时只调用
`FocusOut()`，再次激活时调用 `FocusIn()`。桥接程序退出或 fcitx D-Bus
调用失败时才调用 `DestroyIC()`。

如果 fcitx 在第一次激活时还没启动，桥接程序会每秒重试创建输入上下文；
在创建成功前，按键照常转发但不经过输入法。

### 能力位选择

桥接程序只声明 `CAPACITY_PREEDIT`。原因如下：

- 不声明 `CAPACITY_FORMATTED_PREEDIT`，fcitx 会发送 legacy
  `UpdatePreedit(s, i)`；其光标位置是 **UTF-8 字节偏移**，正好对应
  Wayland 的 `preedit_cursor`。
- 不声明 `CAPACITY_SURROUNDING_TEXT`，避免处理 fcitx4 使用 UTF-8 字符数、
  Wayland 使用字节数的单位差异，也无需承诺上下文文本同步。
- 不声明 `CAPACITY_CLIENT_SIDE_UI`，因此候选窗口仍由 fcitx 的 X11 UI
  提供候选内容和绘制结果；桥接程序只捕获并镜像该 X11 窗口的图像，不接收
  fcitx4 的 client-side UI 事件，也不自行计算候选词布局。
- 不声明 `CAPACITY_CLIENT_UNFOCUS_COMMIT`，让 fcitx 自己决定失焦时是否
  提交预编辑。实际由于 KWin 在 deactivate 后立刻销毁 context，桥接端无法
  补发失焦提交（见已知限制）。

代码里对 `UpdateFormattedPreedit` 做了防御性拼接处理，但目前不会主动请求
该信号。

### 信号映射

| fcitx4 信号 | 参数 | Wayland 处理 |
|---|---|---|
| `CommitString` | `(s)` | `commit_string(serial, text)` |
| `UpdatePreedit` | `(s, i)` | `preedit_cursor(cursor)` + `preedit_string(serial, text, "")` |
| `UpdateFormattedPreedit` | `(a(si), i)` | 拼接文本后同上（防御性） |
| `ForwardKey` | `(u, u, i)` | `keysym(serial, time, sym, state, modifiers)` |
| `DeleteSurroundingText` | `(i, u)` | 忽略（未声明 surrounding text） |
| `UpdateClientSideUI` | 复杂 | 忽略（未声明 client-side UI） |
| `CurrentIM` | `(sss)` | 仅调试日志 |
| `EnableIM` / `CloseIM` | 无 | 仅调试日志 |

信号通过 GDBus 订阅，按对象路径过滤，只处理当前 `/inputcontext_<icid>`。
`serial` 来自上下文的 `commit_state` 事件，初值为 0。`preedit_cursor`
使用 UTF-8 字节偏移；空 preedit 时发送 -1。

### D-Bus 同步调用的安全性

桥接程序在 Wayland 事件回调和 GLib 主循环里使用
`g_dbus_connection_call_sync()`。GDBus 的同步调用内部使用私有的
`GMainContext` 等待回复，不会重新进入桥接程序自己的默认主上下文，因此
不会重入 Wayland 事件派发。每次调用有 2 秒超时；
fcitx 调用失败时会销毁当前输入上下文并进入重试状态，按键仍然转发。

## 事件循环

桥接程序使用 GLib 默认主循环：

- D-Bus 信号在默认上下文中派发；
- fcitx 重试使用 `g_timeout_add_seconds`；
- SIGINT/SIGTERM 使用 `g_unix_signal_add`；
- Wayland fd 通过自定义 `GSource` 集成。
- X11 候选窗轮询使用 `g_timeout_add(50ms)`；X11 连接不在主循环中注册事件
  fd，捕获通过同步 `XGetImage` 完成，窗口很小，单次读取成本可控。

Wayland `GSource` 注意 `wl_display_prepare_read()` 与主循环 poll 的配合：

- `prepare` 无待处理事件时调用 `wl_display_prepare_read()`；
- 通过 `g_source_add_unix_fd()` 把 Wayland fd 加入 poll；
- `check`/`dispatch` 只在已 prepare 读时调用
  `wl_display_read_events()`，然后派发 pending；
- GSource 销毁时如果还处于 prepared 状态，调用
  `wl_display_cancel_read()`，避免留下未消费读准备状态。

## 与 Qt fcitx 插件的关系

Qt 的 fcitx 插件是一个 `QPlatformInputContext`，由 Qt 应用内部加载。它通过
D-Bus 使用和本桥接程序相同的 fcitx4 输入上下文 API，但它只在 Qt 事件循环
中工作，只服务 Qt 应用。

本桥接程序可视为把同样的 fcitx4 D-Bus 客户端逻辑放进一个独立的 Wayland
输入法进程，并把客户端事件源换成 KWin 的 `wl_keyboard`/input-method
context。两者不能互相替代：Qt 插件不能让 Chromium 使用输入法，桥接程序
也不需要 Qt 应用参与。

## 已知边界

- KWin input-method-v1 不提供光标矩形；桥接程序依赖 KWin 的 input-panel
  overlay 机制摆放候选窗，KWin 5.27 的重新定位触发条件有限（见上节）。
- 未声明 surrounding text 和 client-side UI，属于协议层面的主动取舍。
- 焦点切换时 KWin 立即销毁 context，导致无法补发失焦预编辑提交。
- `ForwardKey` 依赖 KWin 对 keysym 的事件回退，在 text-input-v3 客户端上
  并非所有 keysym 都能转换成应用可识别的文本/按键。
- 只支持 fcitx4。fcitx5/IBus 和 GNOME/Wlroots 合成器不在范围内。
- fcitx4 候选窗口捕获依赖 XWayland 和 `DISPLAY`，候选窗镜像也依赖搜狗/
  CPIS 的 X11 窗口类名和层级；找不到候选窗时预编辑和提交仍可工作，但
  没有候选框。
- 候选窗镜像首版只支持键盘选词，不支持鼠标点击，也不负责原始候选窗的
  隐藏；它依赖当前 CPIS 窗口在未设置 `SetCursorRect` 时保持离屏。
- UOS 的 KWin 5.27 实测不会即时重载 `[Wayland] InputMethod`，通常需要
  注销重新登录。
