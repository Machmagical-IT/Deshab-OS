# OmerataOS r8：移植 QuickJS（`qjs.app`，ring-3 JavaScript REPL）

本轮把 Fabrice Bellard 的 **QuickJS 2026-06-04**（完整 ES 引擎：BigInt、RegExp、Promise、Map/Set、TypedArray、Proxy、生成器等）freestanding 编译成 OmerataOS 的 ring-3 应用 `/bin/qjs.app`，作为桌面上的 **QuickJS REPL 窗口**运行。没有替换原有浏览器（MuJS）；两者并存。

![QuickJS 窗口初始状态：完整 banner、0.14 / 6.00 MB 堆计数](r8-qjs-repl.png)

## 一、架构总览

```
apps/qjs_app.c            ring-3 应用（窗口、REPL、键盘、输出环形缓冲、看门狗）
apps/quickjs/             QuickJS 2026-06-04 上游源码（仅 quickjs.c 一处 1 行补丁）
apps/qjs_port/include/    自有 freestanding libc 头（port_base.h + 18 个包装头 + sys/time.h）
apps/qjs_port/qjs_port.c  堆池分配器 + 字符串/数字转换/printf/qsort/时间/ctype（740 行）
apps/qjs_port/qjs_math.c  x87 + 纯 C libm：sin/cos/tan/exp/log/pow/…（456 行）
apps/qjs_port/qjs_libgcc.c  64 位除/取模辅助例程（系统无 32 位 libgcc，75 行）
```

- **上游源码**：`apps/quickjs/` 只保留编译引擎必需文件：`quickjs.c/h`、`quickjs-atom.h`、`quickjs-opcode.h`、`cutils.c/h`、`dtoa.c/h`、`libregexp.c/h/-opcode.h`、`libunicode.c/h/-table.h`、`list.h`、`VERSION`、`LICENSE`、`Changelog`；不含 `qjs.c` / `quickjs-libc.c` / `qjsc.c`。
- **唯一补丁**：`quickjs.c` 第 71 行 `#if !defined(__EMSCRIPTEN__)` → `#if !defined(__EMSCRIPTEN__) && !defined(__OMERATA__)`，关闭 `CONFIG_ATOMICS`（避免 `pthread` / `stdatomic`）。`CONFIG_STACK_CHECK` 保留，运行时 `JS_SetMaxStackSize(rt, 300*1024)`，低于用户栈 1 MiB。
- **无任何宿主依赖**：不链接 libc / libm / libgcc；`ld -m elf_i386 -T apps/app.ld` 链接后 `nm -u` 为 0 个未解析符号。产物 `qjs.app` 纯二进制 805,996 B，由内核按 `/bin/qjs.app` 载入 12 MiB ring-3 槽位。
- **内核改动**（`kernel/gui.c`）：仅 3 行——开机 `app_load_external("/bin/qjs.app")` 预加载，Dock 立即出现 QuickJS 图标（与内置终端同为深色 `>_` 图标）；启动日志 `gui: registered 19 apps`。`build.sh` 在 `browser.app` 段后新增 QuickJS 编译段；`tools/mk_app_manifest.py` 自动把 `qjs.app` 写入 `/bin/apps.sha256`（6 images）。

## 二、freestanding 适配层（`apps/qjs_port/`）

### 1. 私有堆池分配器（`qjs_port.c`）

- `static unsigned char qjs_pool[6 * 1024 * 1024]` 位于 `.bss`（16 字节对齐）；内核载入前清零整个 12 MiB 窗口，因此 `.bss` 指针、静态变量在槽位切换后依然有效。
- 块头 16 字节 `{magic 0x514A5348, size, used, next}`；首次适配、分配切分、`free` 相邻空闲块合并、`realloc` 优先原地伸缩。导出 `qjs_heap_used_bytes()` / `qjs_heap_total_bytes()` 供标题栏显示。
- 为什么单独一池：ring3 应用没有内核堆接口，且 QuickJS 的 `JSMallocFunctions` 需要可计量的 `malloc_usable_size` 与稳定基址；独立池还能在 QEMU 里用「分配 20000 对象 → GC」直观验证释放回池。

### 2. libc 子集

- `malloc/calloc/realloc/free/malloc_usable_size`、`abort/exit`。
- 字符串全家族（`memcpy/memmove/memset/memcmp/memchr`、`strlen/strcpy/strncpy/strcat/strcmp/strncmp/strchr/strrchr/strstr/strdup` 等）、`strtol/strtoul/strtoll/strtoull/strtod/atoi/atof/abs/labs`、`qsort`（堆排序，避免递归栈）/`bsearch`。
- 完整 `vsnprintf/snprintf/sprintf`：支持 `%lld/%llu/%x/%X/%p/%f/%g/%e/%c/%s/%zu`、宽度/精度/`*`。
- `stdio` 为丢弃桩（`stdout/stderr/stdin = NULL`），输出统一走应用注入的 `print`/`console`。
- 时间：`qjs_port_set_time(long epoch_sec, int tz_min, int uptime_ms)` 由应用在每次绘制/按键前用内核 RTC 注入；`time/gmtime_r/gmtime/localtime_r/localtime/timegm/mktime/gettimeofday/clock_gettime` 基于 `days_from_civil / civil_from_days` 实现；`struct tm` 带 `tm_gmtoff/tm_zone`（QuickJS `getTimezoneOffset` 需要）。`getenv` 恒 NULL。
- `port_base.h` 处理：`#ifndef NULL` 守卫、`alloca(n) __builtin_alloca(n)`、`PRId64/PRIx64/PRIu64`、`assert(x)` 空操作、`isnan/isinf/isfinite/signbit` 走 builtin、`setjmp=__builtin_setjmp`；18 个包装头（`assert.h ctype.h errno.h fenv.h float.h inttypes.h limits.h malloc.h math.h setjmp.h stdarg.h stddef.h stdint.h stdio.h stdlib.h string.h time.h sys/time.h`）每个 4 行直接包含 `port_base.h`。

### 3. libm（`qjs_math.c`）

- x87 内联汇编（`fsin/fcos/fpatan/fsqrt/fprem/fyl2x/f2xm1/fscale` 等）加纯 C 修正：`fabs/floor/ceil/trunc/rint/round/modf/sqrt/sin/cos/tan/atan2/atan/asin/acos/fmod/log/log2/log10/exp/exp2/expm1/log1p/pow/sinh/cosh/tanh/asinh/acosh/atanh/cbrt/hypot/fmin/fmax/fma/copysign/frexp/ldexp/scalbn/nextafter/lrint/llrint/nan`。
- 通过 `QJS_HOST_TEST` 宏在 x86_64 宿主机与非 freestanding 的 glibc 对拍单元测试全部通过（`ALL MATH OK`）；同一份源码在 `-m32 -ffreestanding` 下编进 `qjs.app`。

### 4. 编译器运行时（`qjs_libgcc.c`）

- 32 位 x86 工具链没有 libgcc，手写 `__udivmoddi4/__udivdi3/__umoddi3/__divdi3/__moddi3/__divmoddi4`，供 BigInt 除法与 `dtoa` 使用。`1+2*3` 到 BigInt 大数除法均实测通过。

## 三、ring-3 应用 `qjs.app`（`apps/qjs_app.c`，516 行）

### 运行时

- 应用描述：`id="qjs"`、`title="QuickJS"`、`glyph="J"`、`icon=ICON_TERMINAL(1)`、`dock_name="QuickJS"`，窗口 640×440，位置 (192,110)。
- `JS_NewRuntime2(&js_mf, 0)` 传入自写 `JSMallocFunctions`（`js_malloc/js_free/js_realloc/malloc_usable_size`，复刻上游 `js_def_malloc` 的 `malloc_count/malloc_size/malloc_limit` 记账，底层就是 6 MiB 池）。JS 堆上限 **5 MiB**，GC 阈值 1 MiB。
- **看门狗**：`JS_SetInterruptHandler` 在每次求值期间轮询 `A->uptime_ms() - eval_t0 > 4000ms` 即中断，返回 `InternalError: interrupted`；主循环不被阻塞（同线程求值，超过 4 秒由引擎主动退出）。
- **宿主全局对象**：
  - `print(...args)` 输出一行；`console.log/info/warn/error` 等价；
  - `gc()` 触发 `JS_RunGC` 并刷新标题栏堆计数；
  - `qjsVersion()` 返回 `"2026-06-04"`。
- **求值与输出**：`JS_Eval(..., "<repl>", JS_EVAL_TYPE_GLOBAL)`；对象结果先 `JS_JSONStringify`，失败（循环引用/函数）回退 `JS_ToCString`；未捕获异常打印红色 `!! Uncaught ...`；每次求值后循环 `JS_ExecutePendingJob(rt, &err)`（最多 256 次）驱动 Promise/async，未处理拒绝打印 `!! Unhandled rejection`。

### 界面

- 白色窗口 + 自定义标题区：左侧 `QuickJS v2026-06-04 JS engine`，右侧蓝色等宽 `used / 6.00 MB` 堆计数（每次求值/GC 后刷新）。
- 深色圆角控制台 `0x00121A24`：输出环形缓冲 16 KiB（超长自动丢弃首行滚动）；按字符 8px 宽度自动折行，最多保留 400 视觉行，只显示末尾 `(ch-34)/17` 行。
- 行着色：`> ` 蓝 `0x0079C0FF`，`<= ` 绿 `0x007EE787`，`!! ` 红 `0x00FF7B72`，`Qu…` 黄 `0x00FFD866`。
- 底部 `> ` 提示符 + 输入行（超过 56 字符显示尾部）+ 光标块。初始 banner 四行：版本为黄色 `QuickJS 2026-06-04 (OmerataOS ring-3 port)`，其余为灰白提示。
- **按键**：Enter(13/10) 回显 `> input`、压入 8 条历史、求值；Backspace(8/127)；Ctrl+L(12) 清屏；Ctrl+C(3) 取消当前行并输出 `> ^C`；Ctrl+P(16)/Ctrl+N(14) 历史翻页；Ctrl+V(22) 经 `A->clip_get` 从系统剪贴板粘贴；可打印 ASCII 32..126 追加（单行输入上限 256 字节）。
- **RTC**：每次 draw/key 前调用 `A->rtc_info(&r)`，按 `sec - tz_min*60` 计算 UTC 秒注入 `qjs_port_set_time()`，与内核 `timer_epoch` 一致；实测 `new Date().toString()` → `Tue Dec 22 2026 00:12:10 GMT+0800`。

### 槽位与状态保持

`qjs.app` 预加载在 ring-3 槽位 1（device=0、browser=2、notes=3、todo=4）。内核切换应用时保存/恢复整个 12 MiB 槽位（含 6 MiB 堆池），所以从 QuickJS 切到浏览器再切回，REPL 历史、全局变量与已分配对象全部保留——实测切换到 Browser 再点 Dock 切回后，历史仍在、堆仍为 0.14 MB、输入 `40+2` 得 `42`。

![切到 Browser 再切回 QuickJS：历史保留，堆 0.14/6.00 MB，继续求值 40+2=42](r8-qjs-slotswitch.png)

## 四、构建集成（`build.sh`）

```bash
QJS_CFLAGS="-m32 -ffreestanding -fno-pic -fno-stack-protector -fno-builtin
  -fno-asynchronous-unwind-tables -O2 -nostdinc -D__OMERATA__
  -DCONFIG_VERSION=\"2026-06-04\" -Iapps/qjs_port/include -Iapps/quickjs
  -I$(gcc -m32 -print-file-name=include) -U__unix__ -U__linux__ -Ulinux"
```

依次编译 `quickjs.c cutils.c dtoa.c libregexp.c libunicode.c qjs_port.c qjs_math.c qjs_libgcc.c` 到 `build/qjs/`，再编 `apps/qjs_app.c`，`ld -m elf_i386 -T apps/app.ld` 链接，`objcopy -O binary` 得 `build/qjs/qjs.app` 并复制到 `tools/rootfs/bin/qjs.app`。构建输出：`qjs.app: 805996 bytes`，`apps.sha256: 6 images`，`kernel.bin: 1011162 bytes (1975 sectors)`，`out/omerata.img` 64 MiB。

## 五、QEMU 实测（BIOS + q35 + e1000/slirp）

启动日志：`ring3: /bin/qjs.app loaded (… bytes) into slot 1` → `ring3: 'qjs' registered in slot 1, draw 200dde0` → `gui: registered 19 apps` → `gui: desktop loop`。Dock 右侧倒数第二个深色 `>_` 图标（第 19 个，Browser 指南针图标左边）即 QuickJS；单击一次触发 dock 激活，再点一次开窗。

| 测试 | 输入 | 结果 |
| --- | --- | --- |
| 算术 | `1+2*3` | `7` |
| 数组/箭头函数 | `[1,2,3].map(x=>x*x)` | `[1,4,9]` |
| 对象 JSON | `({a:1,b:[2,3]})` | `{"a":1,"b":[2,3]}` |
| 浮点 | `Math.sqrt(2)` | `1.4142135623730951` |
| 浮点精度 | `0.1+0.2` | `0.30000000000000004` |
| 字符串 | `"abc".toUpperCase()+"!"` | `ABC!` |
| 循环 | `var s=0; for(let i=1;i<=100;i++)s+=i; s` | `5050` |
| BigInt | `2n**64n` | `18446744073709551616` |
| BigInt 大数除法 | `123456789012345678901234567890n/987654321n` | `124999998873437499901`（与 Python 一致） |
| RegExp | `/hello(\d+)/.exec("hello42")` | `["hello42","42"]` |
| console | `console.log("hi", 42)` | `hi 42` |
| Date | `new Date().toString()` | `Tue Dec 22 2026 00:12:10 GMT+0800` |
| Set/sort | `[...new Set([3,1,3,2])].sort()` | `[1,2,3]` |
| Promise | `Promise.resolve(42).then(x=>print("promise",x))` | 先 `{}`（Promise），排空任务后输出 `promise 42` |
| try/catch | `try { null.x } catch(e) { e.name }` | `TypeError` |
| 未捕获异常 | `null.x` | `!! Uncaught TypeError: cannot read property 'x' of null` |
| 内存压力 | `let arr=[]; for(let i=0;i<20000;i++)arr.push({i}); arr.length` | `20000`，标题栏堆 `1.75 / 6.00 MB` |
| GC 回池 | `arr=null; gc(); arr` | `null`，标题栏堆回落到 `0.14 / 6.00 MB` |
| 看门狗 | `while(true){}` | 约 4 秒后 `!! Uncaught InternalError: interrupted`；随后 `1+1` → `2`，界面未卡死 |
| 槽位切换 | 切到 Browser 再切回 QuickJS，输入 `40+2` | 历史保留，`42` |

![基础 REPL 演示：算术、数组、JSON、sqrt、字符串、循环、BigInt、Date](r8-qjs-demo1.png)
![进阶特性：Set/sort、大数除法、RegExp、Promise + console、try/catch](r8-qjs-features.png)
![20000 个对象：标题栏堆 1.75 / 6.00 MB](r8-qjs-heap.png)
![GC 后堆回落到 0.14 / 6.00 MB](r8-qjs-gc.png)
![死循环 4 秒后被看门狗中断，随后 1+1=2 恢复正常](r8-qjs-interrupt.png)

## 六、硬限制

- **单线程**：`CONFIG_ATOMICS` 关闭，无 `Worker`、`SharedArrayBuffer`、`Atomics`；Promise 微任务靠每次求值后同步排空。
- **内存**：私有堆池 6 MiB（`.bss`），JS 堆上限 5 MiB，GC 阈值 1 MiB；超过即抛 `InternalError: out of memory`。
- **输入**：单行 REPL，行长上限 256 字节，仅 ASCII 32..126 可键入（可 Ctrl+V 粘贴剪贴板），无多行编辑/自动补全，历史 8 条。
- **时间**：`while(true){}` 类阻塞超过 4 秒被中断；单次合法长计算也可能被截断（限制明确，可分段执行）。
- **无宿主 I/O**：不提供文件系统、网络、`std`/`os` 模块（`getenv` 恒 NULL，stdio 为丢弃桩）；宿主 API 仅 `print/console/gc/qjsVersion` 与 `Date`（内核 RTC）。
- **异常恢复**：求值异常返回 REPL 继续可用；槽位切换依赖内核保存/恢复 12 MiB 窗口，若未来内核槽位策略改动需同步回归 `arr`/历史保持。

## 七、构建与运行

```bash
cd /home/user/OmerataOS
export PATH=$HOME/.cargo/bin:$PATH
PATH=$PWD/tools/nasm/usr/bin:$PATH ./build.sh
python3 tools/make_iso.py

# 启动 BIOS 硬盘（完整可执行文件路径）
/home/user/OmerataOS/tools/qemu/usr/bin/qemu-system-i386 \
  -L /home/user/OmerataOS/tools/qemu/usr/share/qemu \
  -machine q35 -m 256 \
  -drive file=/home/user/OmerataOS/out/omerata.img,format=raw,if=ide,file.locking=off \
  -vga std
```

进入桌面后点击 Dock 右侧倒数第二个深色 `>_` 图标（Browser 左边）两次打开 QuickJS 窗口，直接输入 JavaScript 回车；Ctrl+L 清屏，Ctrl+C 取消当前行，Ctrl+P/N 翻历史，Ctrl+V 粘贴。`out/omerata.img` 与重打的 `out/omerata-installer.iso`（68,218,880 B）均已包含 `qjs.app`。