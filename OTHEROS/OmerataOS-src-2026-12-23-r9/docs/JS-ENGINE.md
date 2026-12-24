# OmerataOS 浏览器 JS 引擎：MuJS

浏览器不再使用 jsmini 手写解释器。`apps/browser_app.c` 扫描页面 `<script>` 后仍然调用同一个 `js_run()` 接口，但该接口现在由 `apps/mujs_bridge.c` 转到 MuJS ES5.1 引擎。引擎、libc 垫片和浏览器都在 ring3 flat binary 内运行，不依赖宿主进程。

## 源码组成

| 路径 | 作用 |
|---|---|
| `apps/mujs/` | MuJS 源码（入口 `one.c`，含 `mujs.h`、`jsi.h`、`COPYING`） |
| `apps/mujs_port/include/port_base.h` | freestanding 32 位类型、stdio、setjmp、数学声明 |
| `apps/mujs_port/mujs_port.c` | 768 KiB 静态堆、字符串/stdio/ctype/time 桩、x87 数学、64 位除法辅助 |
| `apps/mujs_bridge.c` | `js_run()` / `js_set_document()` 桥接，`document`、`window`、`location`、`localStorage`、定时器与 DOM 查找 |
| `apps/jsmini.h` | 浏览器与脚本引擎的接口声明；文件名保留是为了不改动原有调用点 |

`jsmini.c` 仍保留在源码树里作为历史实现/回退参考，但 `build.sh` 的浏览器链接行已经不再包含 `jsmini.o`。

## 为什么能放进 ring3

MuJS 本身约 13,000 行 C，编译后目标文件约 394 KB。真正的难点是它默认假设有 libc。端口层自己提供：

- `mjs_alloc()` 的 first-fit/free/coalesce 分配器，池大小 768 KiB；
- `memcpy/memmove/memset/memcmp/strlen/strcmp/strncmp/strcpy/strncpy/strcat/strchr/strrchr/strstr`；
- `strtol/strtoul/strtod/atoi`、简化 `snprintf/sprintf/printf`；
- `FILE`、`time/gmtime/localtime/mktime/strftime` 桩；
- x87 `sqrt/sin/cos/tan/atan/atan2/log/log10`，以及 `floor/ceil/fabs/fmod/pow/exp/asin/acos` 近似实现；
- `__udivdi3/__umoddi3/__divdi3/__moddi3/__udivmoddi4`；
- `setjmp/longjmp` 使用 GCC `__builtin_setjmp/__builtin_longjmp`，避免 32 位 glibc 依赖。

最终 `browser.app` 从 jsmini 版的约 37 KB 增至 274,892 B；BSS 约 11.26 MiB，仍在 `APP_SIZE=0xC00000`（12 MiB）以内。

## 已验证能力

本地页 `local:///www/index.html` 实际输出：

```text
JS OK - MuJS | 1+2+3+4=10 | twice(7)=14 | map=2,4,6,8 |
JSON={"doubled":[2,4,6,8],"engine":"MuJS","sum":10} | regex=true
```

对应脚本覆盖：

- `let` / `const`（MuJS 原本只认 `var`，本工程在词法层把 `let/const` 映射为 `var`，不实现 TDZ）；
- 数组字面量、`length`、`map()`、`join()`；
- 对象字面量、`JSON.stringify()`；
- 正则字面量 `/MuJS/i`、`test()`；
- 函数表达式、闭包、`for` 循环、字符串拼接；
- `document.write()`。

MuJS 还支持 `try/catch`、`RegExp`、`Date`、原型链、`new`、`this` 等 ES5.1 特性。

## 明确不支持

- 箭头函数 `=>`、模板字符串、`class`、解构、Promise/async、模块；
- 真正的块级作用域/TDZ（`let/const` 只是 `var` 兼容）；
- 完整 DOM：`getElementById/querySelector` 只扫描 `id=` 并返回普通对象；`addEventListener`、`setTimeout` 是桩；
- `fetch` / XHR / Cookie / 真正的 `window.location` 导航；
- 与 Chromium 等价的 CSS 布局和事件循环。

因此百度首页仍然通过 `remote_mode` 的 Chromium 帧显示（`docs/browser-baidu.png`），页面自带的现代 bundle 不在 guest 内执行。MuJS 负责本地页和简单页面脚本，不能把“能打开百度”宣传成“完整百度前端已原生运行”。

## 集成点

`apps/browser_app.c`：

```c
static void js_render(const char *src, char *out, int max)
{
    js_set_document(src);
    ...
    js_run(body, (int)(p - body), js_out_cb, js_alert_cb);
    ...
}
```

`js_out_cb` 把 `document.write` 的输出追加到 HTML 缓冲区，之后走原有 `html_to_text()` 的标签剥离、实体解码和折行；`js_alert_cb` 写入状态栏。

## 构建

```bash
cd /home/user/OmerataOS
PATH=$PWD/tools/nasm/usr/bin:$PATH ./build.sh
```

`build.sh` 中 MuJS 的关键步骤：

```bash
gcc -m32 -ffreestanding -fno-pic -fno-stack-protector -fno-builtin \
    -fno-asynchronous-unwind-tables -O2 -nostdinc \
    -Iapps/mujs_port/include -Iapps/mujs \
    -I$(gcc -m32 -print-file-name=include) \
    -U__unix__ -U__linux__ -Ulinux \
    -c apps/mujs/one.c -o "$BUILD/apps/mujs.o"

ld -m elf_i386 -T apps/app.ld -o "$BUILD/apps/browser.elf" \
    "$BUILD/apps/browser.o" "$BUILD/apps/mujs_bridge.o" \
    "$BUILD/apps/mujs.o" "$BUILD/apps/mujs_port.o"
```

## 已知工程风险

- `snprintf` 的 `%g/%e` 是简化实现，数字格式化不保证与 glibc 完全一致；
- `Date` 的 time/gmtime 是桩，日期相关脚本可能得到固定值；
- `pow/exp` 为近似实现；
- 768 KiB 堆对大型页面 bundle 偏小，超限会报 `JS heap exhausted`；
- `MuJS` 的 `.eh_frame` 仍是 orphan section，当前链接可用但不参与异常处理。
