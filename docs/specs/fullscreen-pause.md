# Spec Delta: 全屏客户端自动暂停壁纸

Status: implemented

继承 `docs/specs/dpms-freeze-web.md`；仅描述本次变化。

## Objective
当 X11 上其他客户端进入全屏时，自动暂停被其覆盖的壁纸，降低 WebKit 渲染与音频占用；退出全屏后恢复。复用 DPMS 的 `set_paused` 路径。

## Current Behavior
- `backend.h` 的 `set_paused` 仅由 DPMS 熄屏驱动。
- 暂态 `dpms_paused` 与用户手动 `ctl_paused` 独立。
- Web Audio 的 `AudioContext` 不受暂停控制。

## New Behavior
1. X11 检测同时使用 EWMH 与根窗口栈/几何回退：保留 `_NET_CLIENT_LIST` / `_NET_WM_STATE_FULLSCREEN` 判断；通过 `XQueryTree(root)` 检查壁纸之上、映射且覆盖壁纸矩形的 root 子窗口（覆盖 override-redirect/无 EWMH 状态的全屏应用）。忽略其他桌面（sticky 允许）、壁纸之下的窗口、desktop/dock/toolbar/notification/tooltip/menu/splash 类型及自身窗口；有 EWMH 全屏状态的托管客户端不按最大化处理。
2. 根窗口 `SubstructureNotify`/`PropertyChange` 以及托管客户端 `_NET_WM_STATE`/`_NET_WM_DESKTOP`/`_NET_WM_WINDOW_TYPE` 变化会标记立即重扫；现有 500ms 轮询保留为兜底。
3. 每个 `XWWindow` 维护自动暂停状态，有效状态为 `DPMS 熄屏 || 全屏覆盖`。只在状态变化或创建/重载时调用后端 `set_paused`。
4. web 后端把 `dpms_paused` 泛化为 `auto_paused`，仍与用户手动暂停独立；自动暂停期间 `xw_web_we_want` / `xw_web_media_want` 返回 0，不启动采集/媒体推送。
5. `AudioContext` / `webkitAudioContext` 被 shim 跟踪：暂停时 suspend 原本 running 的上下文，恢复时仅 resume 这些上下文。
6. `set_paused` 区分 `XW_PAUSE_SCREEN`（DPMS：隐藏窗口）与 `XW_PAUSE_FULLSCREEN`（全屏覆盖：保留窗口映射与最后一帧，冻结页面时间：rAF/定时器、CSS/WAAPI 动画、媒体和 AudioContext）。“暂停”不再清空画面，半透明全屏窗口后仍能看到冻结的壁纸。

## Success Criteria
- 全屏客户端出现后（含无 EWMH 状态的 override-redirect 窗口），被覆盖壁纸立即保留最后一帧并冻结，静音，媒体暂停；退出后恢复。轮询兜底也能在 500ms 内发现变化。
- 全屏变化事件能立即触发重扫；dock/桌面面板、壁纸下方窗口、其他桌面窗口不触发暂停。
- 手动暂停、DPMS 与全屏自动暂停互不覆盖；DPMS 仍隐藏窗口避免唤醒显示器。
- 自动暂停期间 WE audio/media want 为 0。
- Web Audio running 上下文暂停并选择性恢复。
- `make test`、`make test-xvfb`、`make check-client-libs` 通过。

## Boundaries
- 不做：Wayland 全屏检测、终止 WebProcess、CLI 新命令。
- 不做：像素级遮挡/透明度判断；任何映射且几何上完整覆盖壁纸的 root 子窗口都视为覆盖。
- 不改：手动暂停语义、协议兼容性、CLI 依赖。
