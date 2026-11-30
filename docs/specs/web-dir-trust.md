# Spec: web-dir-trust（外部目录/文件的信任边界）

## Objective

`project.json` 来自 workshop，是不可信输入。WE 的 `directory` / `file` 属性
允许 `value` 写绝对路径或 `file://`；旧实现会直接挂载/别名，导致恶意壁纸
可以在用户只“换一张壁纸”的情况下读取 `~/.ssh`、浏览器配置等任意文件并外发。

新规则：

- `project.json` 默认值只能引用**壁纸根目录内**的路径。
- 只有用户通过 `--set-property` 显式设置的值，才允许绝对路径 / `file://`。
- 相对路径始终 `realpath` + 根前缀校验，`../` 不能逃逸。

## Behavior

- `directory` 属性（`fetchall` / `ondemand`）：默认值指向外部目录时不挂载、
  不发文件事件、随机文件回调返回空串，并向 stderr 打一行提示；显式覆盖照常。
- `file` 属性：默认值为外部路径时不注册 `/_xw/file/<id>` 别名；显式覆盖照常。
- 页面的 `applyUserProperties` 仍会看到原始默认值，但 http 源无法读
  `file://`/绝对路径，因此没有可用通道。

## Hardening (P2)

- 并发连接上限 `XW_HTTP_MAX_CONN`（32）：超出直接关闭，不创建线程。
- 每个请求先 `open(O_NOFOLLOW)`，`fstat` 确认 regular file，再用
  `/proc/self/fd/<fd>` 反查真实路径并与已校验的 canonical 路径逐字比较；
  防止 `realpath`/`stat` 与打开之间的符号链接替换（TOCTOU）。
- `/_xw/file/<id>` 的别名在注册时 `realpath`，比较基于 canonical 路径。

## Testing Strategy

- `tests/test_web_props.c`：`file://` / 绝对路径判定。
- `tests/test_web_dir.c`：相对路径限制、`../` 拒绝、绝对默认拒绝、
  显式覆盖允许。
- `tests/test_web_http.c`：既有 200/206/HEAD/403 用例，加连接上限用例。
- `make test` / `make test-xvfb` / `make check-client-libs` 全绿。

## Boundaries

- Always：外部路径只能由用户显式设置；相对路径不得逃逸根目录；
  打开后必须验证 fd 的真实路径。
- Ask first：允许 `project.json` 默认值引用根外路径的豁免机制。
- Never：为了兼容旧壁纸重新放开“默认值即绝对路径”；把 `--set-property`
  的值当作不可信输入以外的来源。

## 影响

之前把绝对路径写在 `project.json` 默认值里的壁纸（例如本地歌词目录），
需要用户执行一次：

```
xwallpaper --set-property <prop>=/abs/path -m <output>
```

之后覆盖会持久化，切换壁纸再回来仍生效。
