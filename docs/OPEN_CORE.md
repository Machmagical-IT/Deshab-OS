# 开源 / 商业边界与许可策略（Open Core）

> 状态：2026-12 草案，随代码评审更新。适用于 `Machmagical-IT/Deshab-OS` 主仓库。
> 目的：在不分裂代码库的前提下，明确哪些能力永久开源、哪些能力以商业方式交付，
> 以及 OEM / SaaS 需要哪些可插拔点。

## 1. 基本原则

1. **一份上游核心**：OEM 差异优先通过数据（配置、清单、资源）、外部模块与签名完成。
   需要修改内核、驱动或系统应用的深度定制，可按合同以私有补丁集或商业分支交付；
   通用能力回归上游，不在公开仓库硬编码机型或品牌逻辑。
2. **开源部分可独立构建、独立启动**：拿不到任何商业组件时，
   `build.ps1 -Variant release` + `INSTALL/build_installer.sh` 仍能产出可装机系统。
3. **商业部分不污染核心**：商业能力只能通过已冻结的 ABI / 文件格式接入
   （DKM `.drv`、ZTS `.zts`、`kern.*` / `srv.*` 总线、FUCK 配置、清单文件）。
4. **失败可见**：商业组件缺失时打错误码并降级到明确的安全状态，
   不做"静默假装成功"。

## 2. 许可现状

| 组件 | 许可 | 说明 |
|---|---|---|
| 根目录 `LICENSE` | Apache-2.0 | 覆盖本仓库自有代码（UTSM、DKM、引导器、工具、安装器脚本） |
| Linux guest（`SYSTEM/ESP/boot/linux-bzImage`、rootfs 镜像） | GPLv2 | 作为**独立 VM 镜像**分发，不静态链接进 UTSM，边界清晰 |
| 第三方 vendor（`CODE/third_party/`，libvterm / dr_mp3 / hankaku 等） | MIT / Apache-2.0 / Unlicense | 见 `CODE/third_party/NOTICE.md`，不得改为闭源 |

**关键事实**：Apache-2.0 允许任何人（含 OEM）闭源分发衍生品且无需回馈。
因此商业护城河不能建立在"代码版权"上，而应建立在
**OEM 定制工程、签名、云服务、认证、SLA** 上（见 §6）。

## 3. 目录归属

### 3.1 开源核心（永久 Apache-2.0）

```text
CODE/UTSM/            内核本体、调度器、DRR、VMM、加密原语
CODE/boot/            BOOTX64.EFI（UEFI 直接装载器）
CODE/DKM/             DKM 驱动 ABI、加载器、服务总线、全部内置驱动
CODE/zts/             .zts 模块工具链、示例模块、签名工具
CODE/firstInit/       首次启动向导
CODE/login/           登录
CODE/desktop/        桌面与开始菜单
CODE/tools/           diskinfo / pe-tools 等
CODE/linux/           打包器、镜像构建脚本（不含 Linux 源码本身）
INSTALL/              安装器 ISO 构建与发布脚本
docs/                 架构与设计文档
build.ps1 / build.bat 主构建入口
```

### 3.2 商业层（不入本仓库，或按合同交付）

```text
OEM 品牌包          开机动画、登录/桌面主题、OEM 标识、多语言文案
OEM 深度定制包      私有内核/驱动/系统应用补丁、商业分支及定制构建
机型 BSP            板级驱动（EC/GPIO/面板时序/风扇曲线/电源序列）
出厂配置            签名后的 FUCK、STARTMENU.CNF、预装应用清单
设备管理代理        遥测上报、灰度通道客户端、远程取证打包
SaaS 控制面         设备 fleet、灰度策略、签名签发、审计、监控与服务端源码
签名服务            私钥保管、清单签发、EPOCH 管理
认证测试套件        "DeshabOS Certified" 兼容性用例与报告
```

### 3.3 构建产物（不入库）

`ISO/*.img`、`SYSTEM/**` 的生成物、`.build_tmp/`、`INSTALL/.build/`、
`INSTALL/.isotree/`、签名私钥（`*.key` / `*.pem`，必须离线保存）。

## 4. 对外冻结的 ABI / 格式

以下内容一旦修改即视为破坏性变更，需在 `docs/STATUS.md` 登记并升版本：

| 项目 | 位置 | 冻结内容 |
|---|---|---|
| DKM 驱动 ABI | `CODE/DKM/dkm_shared.h` | `driver_desc` 布局、`driver_init/exit` 签名、`dkm_kernel_api` 槽位（只允许尾部追加） |
| 服务总线 | 名称约定 | `kern.*` / `srv.*` 服务名与文本协议（如 `srv.zts.execute` 的 `"name\|in\|cap"`） |
| ZTS 模块格式 | `docs/RE/ZTS子系统设计.md` §1 | 760B 头 + 16B 对齐 + ET_REL 正文；重定位集合 |
| ZTS 信任链 | 同上 §6.1 | `TRUST.RSA` / `MANIFEST` / `MANIFEST.SIG` / `EPOCH` 布局与语义 |
| FUCK 配置 | `SYSTEM/ESP/system/deshab64/FUCK` | 分区名与键名（新增键必须带默认值） |
| 镜像形状 | `CODE/linux/pack_system_image.sh` | 25GiB GPT：p1 ESP 7GiB / p2 DATA 3GiB / p3 NTFS 余量；三个 GUID |
| 发布资产 | `INSTALL/publish_release.ps1` | `deshab-release.img.gz.partNNN`、`SHA256SUMS`、`deshab-installer.iso` |
| 安装器 cmdline | `INSTALL/installer/initramfs/init` | `installer.repo` / `installer.tag` / `installer.url` / `installer.console` |

## 5. OEM 可插拔点

已具备：

- **变体配置**：`build/configs/<variant>/{FUCK,firstInit.txt}`，打包时注入，不改代码。
- **品牌资源**：启动画面由 `console_fb` / desktop 从 ESP 读取，可替换为 OEM 资源。
- **驱动白名单**：`SYSTEM/ESP/driver/manifest.json` + FUCK `[drivers]` 开关。
- **模块热更**：`.zts` 模块与 `ZTS.CNF` 自动加载列表。
- **应用注册**：`STARTMENU.CNF` / `PEAPPS.CNF` / `LINUXAPP.CNF` / `AUTOEXEC.BAT`。

待补（商业层接入前必须完成）：

1. **清单签名接入发布流程**：`zts_sign.py sign` 目前手工调用；发布脚本应支持
   `-SignKey` 并在签名缺失时拒绝产出 release 变体。
2. **机型描述文件**：把板级差异（如 `[apic]`、`[drivers]` 组合）收敛成
   `build/configs/<oem>/profile.cnf`，由 manifest 引用，而不是复制整份 FUCK。
3. **公钥可替换**：`TRUST.RSA` 目前只读单个文件；OEM 多密钥轮换需要
   `TRUST.RSA` + `TRUST.RSA.NEXT` 的双密钥过渡窗口。

## 6. 商业面与收费口径

商业交付分为两个可独立购买、也可组合的产品层：

| 产品 | 内容 | 开放边界 | 收费口径 |
|---|---|---|---|
| OEM 深度定制 | 品牌包、BSP、出厂配置、私有驱动、内核/系统应用改造、定制镜像与认证 | 上游核心保持 Apache-2.0；合同新增的私有补丁、商业分支和交付物可闭源 | 定制工程费 + 按机型 / 出货台数授权 |
| 设备管理 SaaS | ZTS 远程热更（差分 + 事务 + A/B 回滚）、EPOCH 管理、灰度下发、attest 遥测、DRR 取证、审计与监控 | **控制面、服务端源码、私钥和运营数据闭源**；设备端仅经稳定 ABI / 网络协议接入 | 按在线设备 / 月，或按私有部署授权 |
| 支持订阅 | LTS 分支、安全补丁 SLA、私有驱动维护 | 按合同约定 | 按年 |

OEM 授权不自动包含 SaaS：只买定制系统的客户可离线运行完整设备功能；
需要集中管理、远程更新和云端审计时再单独订阅 SaaS，避免用网络服务绑架本地系统。

技术映射：ZTS 的差分更新、事务、A/B 和签名清单是 SaaS 的设备端底座；
DRR 的 recovery log 与 attest 结果是遥测与取证的数据源。仓库只保留开放客户端、
协议和接入 ABI，不放入 SaaS 管理后台、服务端实现、生产私钥或客户数据。

## 7. 信任链与发布流程

```text
离线私钥 (zts-signing.key)
   └─ zts_sign.py sign --zts-dir SYSTEM/ESP/zts --key ...
        ├─ MANIFEST       (EPOCH + 每模块 SHA-256)
        ├─ MANIFEST.SIG   (RSA-2048/SHA-256)
        └─ TRUST.RSA      (公钥模数，随镜像分发)
系统启动 → zts.drv driver_init → zts_sign_init()
   ├─ 无 TRUST.RSA        → 未签名模式（开发镜像）
   ├─ 验签失败/清单缺失    → 信任根损坏，全部模块加载 ZTS-E11
   └─ EPOCH < 已记录值     → 拒绝（防降级）
```

发布侧：`INSTALL/publish_release.ps1` 负责镜像分卷与 GitHub Release；
安装器 `INSTALL/deshab-installer.iso` 只从 Release 拉取已发布资产，
因此 **私钥永不进入分发链**。

## 8. 风险清单

1. Apache-2.0 允许闭源分发：不能指望许可证带来收入，必须靠签名与云服务。
2. Linux guest 是 GPLv2：修改 guest 内核后分发需提供对应源码，保持独立 VM 边界。
3. 签名私钥泄露 = 设备管理通道失守：私钥离线、签发留审计、`TRUST.RSA.NEXT` 轮换。
4. 商标与"Certified"标识需要独立的商标使用条款，不能写进 Apache-2.0 许可正文。
5. 未签名模式（无 `TRUST.RSA`）仅限开发机；发布镜像必须带签名清单。

## 9. 变更流程

- 新增目录：在本文件 §3 登记归属，否则默认视为开源核心。
- 修改 §4 冻结项：先在 `docs/STATUS.md` 登记，再改代码，并在 PR 说明兼容策略。
- 商业组件接入：在线 SaaS 与可插拔商业组件只经 §4 的 ABI / 开放协议接入；
  OEM 深度定制可维护合同范围内的私有补丁集或商业分支，需要新公共 ABI 时先补文档再实现。
- 新增错误码：按 `CLAUDE.md` 的 `<MODULE>-E##` 规则登记到 `docs/STATUS.md`。
