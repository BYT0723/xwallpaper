# Spec Delta: Monitor 输出壁纸记忆 (monitor-hotplug-memory)

Status: implemented

## Objective

让 daemon 运行期间重新出现的显示器自动恢复它上次的壁纸，即使那次壁纸是普通
`set`（`keep=0`）而没有走 `clear --keep`。

背景：现有实现只在 `clear --keep` 时把壁纸写成 `keep=1` 的 per-output 记忆。
普通 `set` 写的 `keep=0` 条目在输出关闭/断开后的第一次
`xw_app_save_state()` 中被删除，因此 autorandr 切走再切回时该屏只剩空白。
本 delta 把 `keep=0` 的输出条目也当作「跨热插拔记忆」，并在 reconfigure 时恢复。

关联原 spec：`docs/specs/monitor-hotplug.md`（本 delta 取代其中
「无记忆的新输出保持空白」的约束；`keep=1` 语义不变）。

## Current Behavior

- `entry_from_index()` 对所有窗口都写 `have_geom=1` 和实际几何。
- `xw_app_save_state()` 只保留「无窗口且 `keep=1`」的旧条目；无窗口的 `keep=0`
  条目被丢弃。
- `xw_app_reconfigure()` 的新输出恢复循环只匹配 `keep==1`。
- 输出不在场时，`restore_entry()` 会退回保存的几何创建 `-g` 窗口
  （旧条目可能出现离屏幽灵窗口）。

## New Behavior

1. **状态区分输出与 `-g`**
   - xrandr output 窗口：`have_geom=0`（状态行 geom 列写 `-`），恢复时按输出名
     重解析几何。
   - `-g` 窗口（`Screen` / `grp_*` / 自定义名）：`have_geom=1`，沿用保存几何。
   - 向后兼容：旧文件里 output 条目仍是 `have_geom=1`；下一次
     `xw_app_save_state()` 会把活跃 output 重写为 `have_geom=0`。

2. **保存时保留离场输出的当前壁纸**
   `xw_app_save_state()` 的保留规则改为：
   - 无活跃窗口、`keep=1`：保留（原行为）。
   - 无活跃窗口、`keep=0` 且 `have_geom=0`（真实输出）：**保留**。
   - 无活跃窗口、`keep=0` 且 `have_geom=1`（`-g`）：丢弃（原行为，避免野名复活）。
   - 同名条目去重，`keep=1` 优先。

3. **热插拔恢复接受 keep=0**
   `xw_app_reconfigure()` 对「已连接、有 CRTC、无窗口」的输出查找 state 条目时，
   接受 `keep=0` 或 `keep=1`；同名重复时优先 `keep=1`。恢复成功后由
   `save_state` 以 `keep=0` 的活跃窗口形式回写。

4. **输出不在场时不再造幽灵窗口**
   `restore_entry()` 对 `have_geom=0` 且输出无法解析的条目直接跳过；`have_geom=1`
   的 `-g` 条目仍按保存几何恢复。启动恢复和 `restore` 命令都适用。

5. **显式 clear 才算遗忘**
   `xw_app_clear()` 在 `cfg.keep==0` 时删除目标的 `keep=0` state 条目：
   - `clear -m X`：删除 name=X 的 `keep=0` 条目。
   - `clear --all`：删除所有 `keep=0` 条目（含离场输出的记忆）。
   - `clear --keep`：不删除，交由既有的 `xw_app_keep*` 写 `keep=1`。
   - `keep=1` 条目不被普通 clear 删除。

## Commands

```sh
Build:      make
Run tests:  make test
Xvfb tests: make test-xvfb
Check deps: make check-client-libs
Debug:      XW_DEBUG_DAEMON=1 ./xwallpaperd
Manual smoke (live X):
  ./xwallpaperd &
  ./xwallpaper set -m eDP-1 tests/data/red.png   # 写入 keep=0 + have_geom=0
  xrandr --output eDP-1 --off                    # state 保留 eDP-1 条目
  xrandr --output eDP-1 --auto                   # reconfigure 自动恢复
  ./xwallpaper clear -m eDP-1                    # 删除 keep=0 记忆
  xrandr --output eDP-1 --off && xrandr --output eDP-1 --auto
                                                 # 不再自动恢复
```

## Project Structure

```
src/app.c/.h     xw_app_window_info 增加 is_geometry；entry_from_index 写
                 have_geom；save_state 保留离场输出；reconfigure 接受 keep=0；
                 restore_entry 跳过不可解析输出；xw_app_clear 删除 keep=0
src/state.c/.h   xw_state_drop_current(path, name|NULL)：删除 keep=0 条目
tests/test_state.c                  drop_current 单元测试
tests/integration/test_reconfigure.c keep=0 恢复、保存保留、clear 遗忘
docs/specs/monitor-hotplug.md       同步原 spec 的约束
docs/specs/monitor-hotplug-memory.md 本文件
```

## Code Style

沿用仓库风格（C11、`xw_<module>_<action>`、无冗余注释）。示例：

```c
/* 旧条目里没有活跃窗口的 keep=0 输出记忆也要跨会话保留 */
if (!old[i].keep && old[i].have_geom)
  continue; /* -g 野名仍按旧规则丢弃 */
out[n++] = old[i];
```

## Testing Strategy

- 单元 `make test`：`xw_state_drop_current` 的按名/全量删除、`keep=1` 保留、
  文件不存在时无副作用。
- 集成 `make test-xvfb`（`tests/integration/test_reconfigure.c`）：
  1. state 里仅有某输出的 `keep=0` 条目、无窗口 → reconfigure 恢复窗口，
     且回写条目 `have_geom=0`、`keep=0`。
  2. `save_state` 保留离场输出 `keep=0` 条目，丢弃 `-g` 的 `keep=0` 条目，
     保留 `keep=1`。
  3. `clear --all` / `clear -m` 删除 `keep=0`，保留 `keep=1`。
  4. 启动恢复遇到不可解析的 `have_geom=0` 条目不创建几何幽灵窗口。
- 门禁顺序：`make test` → `make test-xvfb` → `make check-client-libs`。

## Boundaries

- Always: 保持 state 行格式向后兼容（旧行可读，新行可被旧版本按输出名解析）；
  跑三门禁；输出条目恢复时按实时 xrandr 几何。
- Ask first: 改 Wayland 热插拔处理；新增 CLI 子命令；引入 EDID/序列号身份。
- Never: CLI 链重库；无活跃输出的 `keep=1` 被普通 clear 删除；
  `-g` 野名被自动复活；输出不在场时创建离屏幽灵窗口。

## Success Criteria

1. autorandr / xrandr 关闭再打开某输出后，该输出自动恢复上次 `set` 的壁纸，
   无需 `clear --keep` 或手动 `set`。
2. `state` 中离场输出保留 `keep=0` 且 geom 为 `-`；在场输出仍为 `keep=0`、
   geom 为 `-`。
3. 输出关闭状态下重启 daemon，不创建该输出的几何幽灵窗口。
4. `clear -m X` 或 `clear --all` 后，被清输出不再自动恢复；`keep=1` 记忆不受影响。
5. `-g` 的过期 `keep=0` 窗口仍被 reconfigure 清理且不会在下次保存后残留。
6. `make test`、`make test-xvfb`、`make check-client-libs` 全绿。

## Out of Scope (Deferred)

- EDID/序列号身份：同名换屏仍会套用旧壁纸；留待独立 delta。
- 每输出多版本历史：仍只保留最近一次。
- Wayland 热插拔重排：compositor 负责，本次不动。
- 清理离场输出记忆的专用 CLI：当前用 `clear --all` 或重新 `set`。

## Open Questions

无。
