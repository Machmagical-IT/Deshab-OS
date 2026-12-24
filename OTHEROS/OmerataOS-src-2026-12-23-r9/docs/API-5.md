# API 5 发布说明

- 版本：`OMERATA-API-5`
- 签名：`OMERATA-API-5`
- 兼容性：只追加字段，保留 API 1–4 的前缀布局
- 关联文档：[`docs/API.md`](API.md)

## 1. 新增能力

API 5 把窗口生命周期开放给应用，不再要求应用只能画内容、由桌面代为管理窗口。

| 字段 | 签名 | 行为 |
|---|---|---|
| `win_minimize` | `int (*)(const char *app_id)` | 最小化窗口并保留运行状态；成功 0，失败 -1 |
| `win_close` | `int (*)(const char *app_id)` | 关闭窗口，应用继续运行，可从 Dock 再次打开 |
| `win_zoom` | `int (*)(const char *app_id)` | 全屏 / 还原窗口 |
| `win_state` | `int (*)(const char *app_id)` | 返回 1 可见、0 隐藏、-1 无此应用 |
| `show_desktop` | `int (*)(int on)` | 1 隐藏全部窗口，0 恢复；返回当前状态 |
| `mission_control` | `int (*)(void)` | 打开调度中心，返回 0 |

对应 syscall 编号为 38–43。`app_id` 必须是 31 字符以内的已注册应用 id。

## 2. 系统侧同步改动

- 窗口控制统一走 `gui_win_*` 包装层，复用现有最小化/关闭/缩放动画和 Dock 状态。
- `show_desktop` 会保存当前可见窗口集合，恢复时按原 Z 序重新置顶；不会把原本已最小化的窗口误恢复。
- 新增 macOS 风格热区：
  - **左上角**停留约 280 ms：打开调度中心；
  - **右下角**停留约 280 ms：显示桌面 / 再次触发恢复。
  - 指针按住、存在弹层或锁屏时不会触发，避免误操作。
- 调度中心、Launchpad、Cmd+Tab、Spotlight、Quick Look、Dock 放大、窗口边缘吸附等既有 macOS 风格能力保持不变。

## 3. 迁移建议

旧应用无需修改即可继续运行；需要窗口控制的应用升级到 API 5：

```c
if (A->win_state && A->win_state("hello") == 1)
    A->win_minimize("hello");
```

加载器会在 `app_entry` 中传入同一张表；API 5 应用可直接访问索引 38–43。未使用的新字段不会改变旧字段偏移。

## 4. 验收清单

2026-12-01 实测（QEMU Q35 + AHCI）：

- 硬盘镜像启动进入桌面，内核 558,490 B 正常加载。
- 左上角热区停留后打开调度中心，点击缩略图可回到对应窗口。
- 右下角热区隐藏全部窗口，再次触发可恢复窗口。
- 安装 ISO 在空磁盘上完成 100% 安装并校验，重启后进入桌面。
- `out/omerata.img` MD5 `8f8667833e198bc74536e7ac60e8b6eb`。
- `out/omerata-installer.iso` MD5 `0dac43f82fe81529fce0fd5d1571edf0`。

![左上角热区打开调度中心](api5-hotcorner-mission-control.png)

![右下角热区显示桌面](api5-hotcorner-show-desktop.png)

- `ktest` 保持 11/11。
- 外部 `browser.app` 可正常装载。
- 安装器可安装/卸载签名包。
- 调度中心 F3 可打开、点击窗口可前置、Esc 退出。
- 左上角热区进入调度中心；右下角热区显示/恢复桌面。
- API 5 窗口调用不崩溃、不越界，返回码符合上表。
