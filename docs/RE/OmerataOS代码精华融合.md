# OmerataOS 代码精华融合说明

## 定位

`OTHEROS/OmerataOS-src-2026-12-23-r9` 是一套独立的 32 位 x86 操作系统源码（BIOS/UEFI 引导器 + freestanding C 内核 + Rust 解压模块 + BearSSL + MuJS/QuickJS 应用 + ext4 rootfs）。它与 DeshabOS 的 64 位 x86_64 UEFI 内核在位宽、页表、ABI 上均不兼容，因此**不做整树 vendor、不入镜像、不伪装成已可启动的 Guest**，而是提取其中四个自包含、零 libc、具备明确算法价值的实现，按 DeshabOS 原生 64 位 DKM ABI 重写并接入服务总线。

融合前的整树 vendor 尝试已通过 `git revert` 完全撤销，工作区与 HEAD 均无 `CODE/OmerataOS/` 残留。

## 来源 → 目标映射

| 精华模块 | OmerataOS 源 | DeshabOS 目标 | 关键算法/增强 | 暴露服务 |
|---|---|---|---|---|
| gzip/DEFLATE 解压器 | `kernel/rust/netcodec.rs`（`omerta-inflate`，RFC1951/1952） | `CODE/DKM/gzip/gzip.c` → `driver/misc/gzip.drv` | puff.c 规范 Huffman 解码；stored/fixed/dynamic 三类块；CRC32 + ISIZE 校验；Huffman 表驻留 BSS，零分配器/零 libc | `srv.decompress.gunzip`、`srv.decompress.selftest` |
| 堆金丝雀 + 双重释放检测 | `kernel/string.c`（r7 heap hardening） | `CODE/DKM/heap/heap.c`（原地增强，v0.2.0） | 32B 头（magic/size/flags/next）+ 16B 地址派生尾金丝雀；0xDD 释放投毒；段表归属校验；双释放/越界/非法释放拦截与审计计数；next 移入头部避免覆盖投毒；保留全部 `srv.mm.*` v1 ABI | 原 5 项 + `srv.mm.heap_check`、`srv.mm.heap_stats`、`srv.mm.heap_audit` |
| 内核包过滤防火墙 | `kernel/fw.c`（16 槽首条匹配规则表） | `CODE/DKM/fw/fw.c` → `driver/net/fw.drv` | 16 槽 allow/deny 规则（proto/port 通配、首条命中）、方向默认策略、命中与丢弃计数；纯策略求值器，由 netman/协议栈在收发路径消费 | `srv.net.fw.eval/add/del/get/flush/default/enable/stats/selftest` |
| cron 五段式解析器 | `kernel/cron.c`（位掩码解析与到期谓词） | `CODE/DKM/cron/cron.c` → `driver/misc/cron.drv` | `*`/范围/列表/`/step` → 64 位掩码；day-of-week 7 折叠到周日；行解析与到期谓词；纯计算内核，不绑定文件系统/定时器 | `srv.cron.parse/line_parse/due/selftest` |

## 编译与构建接入

- 编译参数与既有 DKM 驱动一致：`clang -target x86_64-unknown-none -std=c11 -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie -mcmodel=kernel -mno-red-zone -mno-sse -mno-sse2 -mno-mmx -msoft-float -m64 -Wall -Wextra -O2`。
- `build.ps1`：新增 `Build-DkmDriver` 调用产出 `driver/misc/gzip.drv`、`driver/net/fw.drv`、`driver/misc/cron.drv`；`heap.c` 沿用既有目标。
- `Makefile`：`DRV_SRCS` 追加三条映射。
- `SYSTEM/ESP/driver/manifest.json`：stage 3（optional）追加 `gzip` / `fw` / `cron` 三个 `required: false` 条目；`heap` 条目保留。四个驱动均为可选，失败不影响启动链。

## 验证结果

1. **DKM 编译参数语法校验**：四个源文件 `-Wall -Wextra` 零告警通过。
2. **宿主态 KAT / 功能验证**（mock 服务总线，实测调用 `driver_init` + 服务）：
   - gzip：`selftest=0`，stored / fixed / dynamic 三类向量解压 + CRC32 + ISIZE 全部匹配（解码 876B 重复串、26B fixed、57B stored）。
   - fw：`selftest=1`，首条匹配、通配、方向默认、catch-all 规则全部通过。
   - cron：`selftest=1`，`*`/step/单值/列表/范围+step/高位分钟/DOW 折叠、非法输入拒绝、行解析与 due 谓词全部通过。
   - heap：`ALL PASS`，覆盖正常分配与 `heap_check`、1 字节尾溢出金丝雀告警（`overflow=1`）、双重释放拦截（`double_free=1`）、0xDD 投毒、非法指针归属拦截（`bad_free=1`）、realloc 保内容与 calloc 清零；`allocs=6 frees=6 live=0`。
3. 注：heap 含 `cli`/`pushfq` 中断关开指令，宿主态验证时仅替换该两条内联汇编为无操作，核心算法逻辑与入库源码一致。

## 边界

- 仅移植算法/策略内核，不移植 OmerataOS 的引导器、32 位页表、BearSSL、MuJS/QuickJS、rootfs 或任何二进制镜像。
- `fw` 当前是策略求值器，尚未挂接到 `netman`/网卡收发路径；`cron` 当前是解析与到期谓词，尚未接入定时器与命令执行；消费方接线属后续独立工作。
- 新驱动尚未在 QEMU/实机镜像中跑过完整启动回归（当前为源码 + 构建链 + 宿主态功能验证），需在下次 `build.ps1` / `make` 产出镜像后做串口确认。
