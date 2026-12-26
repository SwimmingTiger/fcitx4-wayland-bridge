# 测试说明

本文档记录可以独立验证的测试层次，以及 UOS/KWin 环境下需要人工参与的
端到端测试步骤。

## 1. 编译检查

```bash
make clean
make
./build/fcitx4-wayland-bridge --version
./build/fcitx4-wayland-bridge --help
```

预期：

- 无编译错误、无链接错误；
- 版本与 Makefile 中的 `VERSION` 一致；
- `--help` 不要求连接 Wayland 或 fcitx。

## 2. 普通 Wayland 连接下的拒绝行为

在桌面的普通终端中运行：

```bash
./build/fcitx4-wayland-bridge
```

预期立即退出，退出码非 0，并提示 `zwp_input_method_v1 is not available`，
说明必须由 KWin 启动。这是保护性行为，不是故障。

## 3. fcitx4 D-Bus 检查

```bash
./build/fcitx4-wayland-bridge --check-fcitx
```

或者：

```bash
make check-fcitx
```

该测试不依赖 KWin，也不依赖 Chromium。它验证：

- 当前用户会话总线可用；
- fcitx4 服务 `org.fcitx.Fcitx` 正在运行；
- `/inputmethod` 的 `CreateICv3`、`SetCapacity`、`FocusIn`、
  `FocusOut`、`DestroyIC` 可用；
- 当前 fcitx 输入法名称可以被读取。

成功退出码为 0。若系统同时安装了两套 GLib，可以用系统库临时覆盖运行：

```bash
LD_LIBRARY_PATH=/usr/lib/$(dpkg-architecture -qDEB_HOST_MULTIARCH) \
  ./build/fcitx4-wayland-bridge --check-fcitx
```

`make check` 只运行不依赖桌面会话的快速验证（`--version` 和 `--help`），
供 Debian 打包时的 `dh_auto_test` 使用；它不会连接 fcitx。

## 3.1 隔离集成测试

仓库里还有一个完全隔离的集成测试：

```bash
make check-integration
```

它使用 `dbus-run-session` 启动私有 D-Bus 会话，运行一个假的
`org.fcitx.Fcitx` 服务，并通过 `tests/mock-input-method-server.c` 模拟
KWin 的 `zwp_input_method_v1`、`wl_compositor`、`wl_shm` 和
`zwp_input_panel_v1` 全局对象，以及脚本化键盘事件。测试验证：

- 键盘 keymap 和 modifiers 的传递以及 XKB keysym 计算；
- fcitx 返回 0 时通过 `context.key` 转发原按键；
- fcitx 返回 1 时不转发按键；
- `UpdatePreedit` 到 `preedit_cursor`/`preedit_string` 的映射；
- `CommitString` 到 `commit_string` 的映射；
- `ForwardKey` 到 `keysym` 的映射；
- deactivate 后不向已被 KWin/模拟服务销毁的 context 发送请求；
- 退出时调用 fcitx 的 `FocusOut`/`DestroyIC`。

当环境中有可用的 X11 `DISPLAY` 时，测试还会启动
`tests/fake-candidate-window.c`，在当前 X11 显示上创建一个位于屏幕上方的
离屏、override-redirect 的 `cpis-panel-service` 测试窗口，并验证：

- 桥接程序创建 overlay input-panel surface；
- 第一帧 320×88 的像素被正确捕获并以 `WL_SHM_FORMAT_XRGB8888` 上传，
  四象限颜色和坐标方向正确；
- 测试窗口经 `SIGUSR1` 变为 360×88 并更换配色后，镜像能重建 buffer、
  上传新尺寸和新像素；
- 测试窗口经 `SIGUSR2` 取消映射后，桥接程序以 NULL buffer 提交隐藏；
- 隐藏后再次发送 `SIGUSR2` 重新映射，桥接程序能再次上传并隐藏，确认 KWin 式
  “当前 buffer 不 release，直到被下一个 buffer 替换”的行为不会导致
  单 buffer 死锁。

测试窗口和真实 Sogou 候选窗使用相同的 WM_CLASS，桥接程序没有测试专用的
窗口选择逻辑。如果测试时桌面上有真实 CPIS 候选窗正在显示，请先按 Esc 或
切换到英文关闭它，再运行测试；否则桥接可能优先捕获真实候选窗而测试失败。

没有 `DISPLAY` 或没有 X11 时，候选窗部分自动跳过，键盘/预编辑/提交测试
仍然执行。也可以显式跳过：

```bash
FCITX4_BRIDGE_TEST_SKIP_MIRROR=1 make check-integration
```

基础测试不访问真实 fcitx、KWin、Chromium 或桌面 Wayland socket；候选窗
子测试会在当前 X11 显示中短暂创建离屏窗口，但不会向真实应用输入字符。
测试需要 `dbus-run-session`（通常随 `dbus` 包提供）；缺少该工具时测试
会以 77 退出。

## 4. 启用脚本的隔离测试

可以在临时目录中验证脚本不会破坏其他输入法配置。下面用假的 `busctl`
阻止脚本访问真实 KWin，用临时 `XDG_CONFIG_HOME`/`XDG_STATE_HOME` 隔离配置文件：

```bash
TMP=$(mktemp -d)
mkdir -p "$TMP/bin" "$TMP/config" "$TMP/state" "$TMP/home"
printf '#!/bin/sh\nexit 1\n' > "$TMP/bin/busctl"
chmod +x "$TMP/bin/busctl"
cat > "$TMP/config/kwinrc" <<'EOF'
[Wayland]
InputMethod=/usr/share/applications/some-other-ime.desktop
VirtualKeyboardEnabled=false
EOF
cp data/fcitx4-wayland-bridge.desktop "$TMP/test.desktop"

PATH="$TMP/bin:$PATH" HOME="$TMP/home" \
XDG_CONFIG_HOME="$TMP/config" XDG_STATE_HOME="$TMP/state" \
FCITX4_WAYLAND_BRIDGE_DESKTOP="$TMP/test.desktop" \
  scripts/fcitx4-wayland-bridge-setup enable

PATH="$TMP/bin:$PATH" HOME="$TMP/home" \
XDG_CONFIG_HOME="$TMP/config" XDG_STATE_HOME="$TMP/state" \
FCITX4_WAYLAND_BRIDGE_DESKTOP="$TMP/test.desktop" \
  scripts/fcitx4-wayland-bridge-setup status

PATH="$TMP/bin:$PATH" HOME="$TMP/home" \
XDG_CONFIG_HOME="$TMP/config" XDG_STATE_HOME="$TMP/state" \
FCITX4_WAYLAND_BRIDGE_DESKTOP="$TMP/test.desktop" \
  scripts/fcitx4-wayland-bridge-setup disable

grep -E '^(InputMethod|VirtualKeyboardEnabled)=' "$TMP/config/kwinrc"
```

启用时应写入本桥接程序的桌面文件路径，并在状态目录中保存原有值；禁用后应
恢复原来的 `InputMethod` 和 `VirtualKeyboardEnabled`。

## 5. KWin 启动验证

以桌面用户身份安装软件包并启用：

```bash
fcitx4-wayland-bridge --check-fcitx
fcitx4-wayland-bridge-setup enable
# 注销并重新登录
```

重新登录后：

```bash
fcitx4-wayland-bridge-setup status
```

预期：

```text
KWin VirtualKeyboard.enabled: true
KWin VirtualKeyboard.available: true
桥接进程: 正在运行
```

`available=true` 表示 KWin 已读取并接受输入法命令。`桥接进程: 正在运行`
取决于此时是否已经聚焦过文本输入；KWin 可能在第一个输入框被聚焦时才启动
桥接程序。此时可以查看进程：

```bash
ps -eo pid,args | grep '[f]citx4-wayland-bridge'
```

KWin 5.27 源码/行为要点：

- 输入法命令只对 KWin 自己创建的私有 Wayland 连接可见；
- 进程由 KWin 的 `QProcess` 启动，环境中有 `WAYLAND_SOCKET`；
- 在 UOS 实测中，运行中修改 `kwinrc [Wayland] InputMethod` 不会更新
  `VirtualKeyboard.available`，注销重新登录后才读取新配置。

## 6. 浏览器端到端验证

完全退出 LBrowser，然后以原生 Wayland 和 Wayland IME 启动：

```bash
export CHROME_EXTRA_FLAGS="--ozone-platform=wayland --use-gl=angle --use-angle=gles --enable-wayland-ime"
/opt/apps/cn.loongnix.lbrowser/files/cn.loongnix.lbrowser
```

检查：

1. `chrome://gpu` 的 `Ozone platform` 为 `wayland`；
2. `GL_RENDERER` 为 ANGLE/Mali；
3. 打开一个普通网页输入框，点击；
4. 按 `Ctrl+Space` 激活 fcitx4 中文输入法；
5. 输入拼音，确认出现 fcitx 候选窗口，选择候选后中文进入输入框；
6. 确认候选窗出现在文本插入点附近，而不是屏幕左上角或屏幕外；原 CPIS
   候选窗应保持离屏，屏幕上只应看到一个候选窗；
7. 继续输入让候选栏宽度变化，确认镜像候选窗宽度随之变化，并且没有明显
   重影或冻结；
8. 切换焦点到另一个窗口再回来，确认输入不崩溃、桥接进程仍存在。

首版只支持键盘选词，鼠标点击候选词、悬停和翻页按钮属于未支持功能。

如果 fcitx 当前是“英文/关闭”状态，先通过 `fcitx-remote` 或 fcitx 配置确认
当前输入法。调试时可以在桌面文件 `Exec` 末尾临时加 `--debug`，重新登录后
查看 KWin 转发的 stderr。

## 7. 启用/禁用回滚检查

```bash
fcitx4-wayland-bridge-setup disable
fcitx4-wayland-bridge-setup status
```

确认：

- `kwinrc [Wayland] InputMethod` 已恢复为启用前值，或已被删除；
- `VirtualKeyboardEnabled` 已恢复为启用前值，或已被删除；
- 重新登录后不再自动启动桥接进程。

注意：在 UOS 的当前 KWin 中禁用配置也可能不会立即停止当前会话里的进程；
脚本会提示注销，并给出当前会话中手动终止进程的命令。

## 8. 日志与调试

- `--debug` 会输出激活/失焦、键值、`ProcessKeyEvent` 返回值、
  fcitx 信号、Wayland 上下文错误，以及候选窗镜像的 X11 连接、窗口识别、
  尺寸和显示/隐藏日志。
- 桥接程序的 stderr 由 KWin 的 `ForwardedErrorChannel` 转发；具体落盘位置
  取决于 UOS 会话启动方式。
- 检查 KWin 是否加载了输入法命令：
  `fcitx4-wayland-bridge-setup status` 中的 `available`。
- 检查 fcitx：
  `fcitx-remote`、`fcitx-diagnose`、`busctl --user introspect org.fcitx.Fcitx /inputmethod`。
- 检查设备输入法环境：
  `env | grep -E 'GTK_IM_MODULE|QT_IM_MODULE|XMODIFIERS|XDG_SESSION_TYPE'`，
  但要让 Chromium 原生 Wayland 使用本桥接程序，关键仍是
  `--enable-wayland-ime` + KWin 输入法，而不是 Qt 环境变量。

## 9. 已知无法由自动化测试完全覆盖的部分

- KWin 5.27 在 UOS 会话中无法在测试脚本内重启；运行中的配置重载行为需要
  注销重新登录来验证。
- KWin 的 `zwp_input_method_v1` 只对 KWin 启动的私有连接可见，普通测试
  客户端无法伪造这个连接。
- 自动化测试使用自制离屏候选窗和 mock input-panel 服务端，验证了捕获、
  上传和隐藏像素，但不能代替真实 KWin 的 overlay 摆放结果；候选窗是否
  贴着 Chromium 插入点仍需要在注销重登后的真实会话中人工确认。
- 真实的搜狗输入法引擎状态依赖用户会话和配置；`--check-fcitx` 只验证
  D-Bus 上下文协议，不发送会产生候选词的中文按键。
