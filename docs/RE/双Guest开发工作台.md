# Deshab 开发者与网安工作台

首批用户是要在两种系统复核同一份构建产物的开发者，以及做日志核对、事件复盘、依赖清点的防守人员。试点任务：用 Linux 编译工具处理一份自有项目的日志，切到 Windows 用原生 GUI 核对报告，回 Deshab 导出结果；第二天冷启动继续工作。实验课是次要渠道。

| 用户动作 | 代码现状 | 发布门槛 |
|---|---|---|
| `dsl uname -a`、`dsl printf "%s" "hello world"` | 两个 Deshab Shell 共用带引号的 argv 解析；沿既有 Linux exec IPC 返回。`dsl push` / `pull` 是显式文件传输 | 真机或嵌套 VMX 中核对输出、退出码、断线和含空格参数。默认不解释管道、变量或重定向 |
| `dsl workbench pkg-config --modversion Qt6Widgets gtk4` | `workbench` 对应 Linux guest 的 `/tmp/workbench`。新开发卷配方保留 Qt/GTK 的头文件与工具链；轻量 rootfs 的库布局不变 | 新卷冷启动；编译并显示一个 Qt 与一个 GTK 窗口；作品和包清单跨重启保留 |
| `dsw whoami.exe` | ELF 和 DKM Shell 都能探测 `kern.guest.windows.exec` v1；服务未注册会报错，不执行本地 PE | Windows 交互用户 Agent 注册后，对拍含空格参数、UTF-8 输出和非零退出码；Agent 掉线不重放命令 |
| 点击 Deshab 桌面或启动台的 Windows | 客户端调用 `kern.guest.windows.enter` v1；服务缺席显示状态窗口 | 只有首帧可见、输入可交接、返回通道可用时才进入；失焦时释放所有按键 |
| Windows 桌面点 Return to Deshab | 制备 WIM 时放入公共桌面入口，弹出返回按钮；按钮向本机会话管道发请求，超时可重试 | 确认 Deshab 重获画面和键鼠后才回 ACK；Windows 文档、会话和进程不关闭。自定义 Shell 须提供同一按钮 |

## 镜像制备

在有 pacstrap、arch-chroot、已配置签名密钥环的 Arch 构建机运行 `sudo bash CODE/linux/build_workbench_volume.sh /staging/workbench.img`（父目录须存在，目标须不存在）。配方安装 Qt 6、GTK 4、GCC、Make、CMake、Ninja、pkgconf、Git、Python、SQLite、jq、file 和 diffutils。生成前在 chroot 编译并运行两个链接探针；完整版本表随卷保存为 `/packages.txt`。这只验证开发库，图形显示另测。独立开发树不会被基础 rootfs 的头文件裁剪清掉。

在**全新发行暂存树**中将该卷置于 `SYSTEM/DATA/persist/deshab-persist.img`，用包含新版 `guest_boot.sh` 的 Linux rootfs；不要替换使用者的持久卷。默认开发卷 6 GiB，打包器默认 DATA 仅 3 GiB，制备开发版时显式设置 `DESHAB_DATA_SIZE_GIB`（例如 10，并检查 DATA 总量）和足以容纳三个分区的 `DESHAB_IMAGE_SIZE_GIB`。启动后 `/tmp/workbench` 在 Linux guest 中进入开发树，数据写入该卷。升级现有卷要先支持导出和迁移；不默认共享宿主目录、剪贴板或凭据。

## Windows 后端交付顺序

1. VMM：在明确版本的本地授权镜像上，记录 OVMF → Windows 登录 → 首帧；取证与放行标准分开，每次构建保留串口、帧和版本。启动进度不等同 Agent 在线。
2. Agent：使用 guest 私有设备通道与宿主握手，协商版本、会话 ID 和能力。`dsw` 仅来自本机已登录用户，在当前 Windows 用户会话运行指定程序；保留原始 Windows 命令行，命令解释器须显式调用。记录请求 ID、结果和退出码，不默认记录参数及输出。定义输出上限、截断提示、超时和取消；断线作废在途请求，不自动重试。
3. 显示与输入：Deshab 合成器持有唯一焦点；进入请求验证首帧、键鼠路由和返回能力后才切换。Windows 当前会话的 `DeshabFocus.v1` 命名管道仅接受单字节 `01`（返回），同会话用户可写；宿主完成交接才回复 `01`。另设由宿主截获的 `Ctrl+Alt+F12` 作为紧急返回。现阶段没有注册这两项宿主服务，也没有管道服务端；客户端接线不能视为功能已通。
4. 验收：连续进出 20 次，含按住修饰键、Guest 卡住、Agent 重启；全程无误输入、无文档丢失。Linux、Windows 各自验证正常与异常退出，明确拒绝没有服务能力的调用。

## 试点和发布决定

先找 3 名跨平台 GUI 开发者和 2 名安全运维，用各自可公开的测试项目或脱敏日志跑上述任务。记录从取得镜像到第一次交付、切换失败次数、重启后是否能继续、原始数据是否只在选择的 guest 出现。5 人中至少 4 人能独立完成且零文件丢失，再扩大试点。在 GUI、焦点、持久化三项有实测前，开发卷和 Windows 入口都标为预览；安全分析采用副本与显式导出，本机 Ring 0 模块不是不可信代码沙箱。
