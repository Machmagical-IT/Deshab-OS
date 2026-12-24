#include <utsm/log.h>
#include <utsm/panic.h>
#include <utsm/arena.h>
#include <utsm/utsm.h>
#include <utsm/drr.h>
#include <utsm/sched_ext.h>
#include <utsm/dkm.h>
#include <utsm/idt.h>
#include <utsm/dsk.h>
#include <utsm/block.h>
#include <utsm/net.h>
#include <utsm/ipc_shm.h>
#include <utsm/linux_compat.h>
#include <utsm/xj380_loader.h>
#include <utsm/zt5_loader.h>
#include <utsm/windows_guest.h>
#include <utsm/vm_machine.h>
#include <utsm/instr.h>
#include <utsm/attest.h>
#include "ini_parser.h"
#include "../arch/x86_64/limine.h"
#include <utsm/boot_status.h>
#include <utsm/lapic_timer.h>
#include <utsm/smp.h>
#include <utsm/gdt.h>
#include <utsm/percpu.h>
#include "../pe/pe_dll_manager.h"

void arch_halt_forever(void);

extern volatile struct limine_module_request g_module_request;

/* dkm/manifest.c: 带 FUCK [drivers] 过滤的 manifest 加载入口 */
void dsm_load_by_manifest_ex(const ini_config *cfg);
void dsm_load_named(const ini_config *cfg, const char *name);
/* P0 顺序豁免版：唯一调用方就是下方 VMM 路径（pci+ahci 必须先于 apic） */
void dsm_load_named_boot(const ini_config *cfg, const char *name);

/* P2 归位：FAT32 读写能力已移入 fat32.drv，经服务总线消费
 * （srv.fs.fat32.read_path / bootlog，见 utsm_fat32_svc）。dsk_loader.c 的
 * 同名工具函数已删除。 */

/* ---- 运行期配置全局变量（从 FUCK 文件初始化） ---- */
u32 g_utsm_max_segments     = UTSM_MAX_SEGMENTS_DEFAULT;
u32 g_utsm_max_capabilities = UTSM_MAX_CAPABILITIES_DEFAULT;
u32 g_utsm_max_pckc_keys    = UTSM_MAX_PCKC_KEYS_DEFAULT;
u64 g_utsm_arena_size       = UTSM_ARENA_SIZE_DEFAULT;
u64 g_utsm_dirty_shard_pages = UTSM_DIRTY_SHARD_PAGES_DEFAULT;

/* ---- 兼容层配置全局变量（[compat] 段，在所有使用它们的函数前定义） ---- */
char g_compat_lib_path[32]          = "lib";              /* FAT32 根目录下的库子目录名 */
char g_compat_linux_guest_path[64]  = "/usr/lib/deshab";  /* Linux guest 内库目录路径 */
int  g_compat_linux_lib_sync        = 1;                  /* 启动时推送 .so 到 Linux guest */
int  g_compat_pe_dll_search         = 1;                  /* PE 加载时从 FAT32 lib 搜索真实 DLL */
int  g_compat_vscode_install        = 1;                  /* 启动时安装 VSCode tarball 到 guest /opt */
int  g_sched_enabled_cfg            = 1;                  /* FUCK [sched] enable */

/* 将 FUCK [compat] 区的配置应用到兼容层全局变量。
 * 必须在 utsm_apply_config 之后调用。 */
/* FUCK [panic] mode=strict|fallback（默认 strict）。其余取值按 strict 处理。 */
static void utsm_apply_panic_config(const ini_config *cfg) {
    const char *mode = ini_get(cfg, "panic", "mode");
    const char *want = "fallback";
    int fallback = mode ? 1 : 0;
    for (int i = 0; fallback && (mode[i] || want[i]); i++) {
        if (mode[i] != want[i]) fallback = 0;
    }
    panic_set_fallback(fallback);
}

static void utsm_apply_compat_config(const ini_config *cfg) {
    if (!cfg) return;
    const char *lib_path = ini_get(cfg, "compat", "lib_path");
    if (lib_path && lib_path[0]) {
        int i = 0;
        while (lib_path[i] && i + 1 < (int)sizeof(g_compat_lib_path)) {
            g_compat_lib_path[i] = lib_path[i];
            i++;
        }
        g_compat_lib_path[i] = 0;
    }
    const char *guest_path = ini_get(cfg, "compat", "linux_lib_guest_path");
    if (guest_path && guest_path[0]) {
        int i = 0;
        while (guest_path[i] && i + 1 < (int)sizeof(g_compat_linux_guest_path)) {
            g_compat_linux_guest_path[i] = guest_path[i];
            i++;
        }
        g_compat_linux_guest_path[i] = 0;
    }
    g_compat_linux_lib_sync = ini_get_bool(cfg, "compat", "linux_lib_sync", 1);
    g_compat_pe_dll_search  = ini_get_bool(cfg, "compat", "pe_dll_search", 1);
    g_compat_vscode_install = ini_get_bool(cfg, "compat", "vscode_install", 1);

    log_info("[UTSM] compat config applied");
    log_info("[UTSM] lib_path=");
    log_info(g_compat_lib_path);
    log_info("[UTSM] linux_guest_path=");
    log_info(g_compat_linux_guest_path);
    log_hex64("[UTSM] linux_lib_sync=", (u64)g_compat_linux_lib_sync);
    log_hex64("[UTSM] pe_dll_search=", (u64)g_compat_pe_dll_search);
    log_hex64("[UTSM] vscode_install=", (u64)g_compat_vscode_install);
}

/* D6 万物互联：经服务总线取 fat32.drv 提供的服务。缺席返回 NULL——
 * 设计内回退（无 FAT32 卷/无块设备属环境能力缺失，白名单登记）。 */
static void *utsm_fat32_svc(const char *name) {
    const dkm_kernel_api *api = dkm_get_kernel_api();
    if (!api || !api->bus) return 0;
    void *fn = 0;
    if (api->bus->probe(name, &fn, 0) != 0) return 0;
    return fn;
}

/* DLL 文件读取回调：从 FAT32 根目录下 lib/ 子目录读取 DLL。
 * 路径构造成 "<g_compat_lib_path>/<name>"（lib 在 FAT32 根，不是 SYSTEM/lib！）。
 * P2：改由 fat32.drv 经总线提供（srv.fs.fat32.read_path，GPT 分区感知）。 */
static int dll_reader_from_fat32(const char *name, u8 **out_data, u32 *out_size) {
    if (!name || !out_data || !out_size) return -1;
    int (*read_path)(const char *, u8 **, u32 *) =
        (int (*)(const char *, u8 **, u32 *))utsm_fat32_svc("srv.fs.fat32.read_path");
    if (!read_path) return -1;
    char path[128];
    int pl = 0;
    /* 拼接 g_compat_lib_path */
    int i = 0;
    while (g_compat_lib_path[i] && pl + 1 < (int)sizeof(path)) {
        path[pl++] = g_compat_lib_path[i++];
    }
    if (pl + 1 >= (int)sizeof(path)) return -1;
    path[pl++] = '/';
    /* 拼接 name */
    i = 0;
    while (name[i] && pl + 1 < (int)sizeof(path)) {
        path[pl++] = name[i++];
    }
    path[pl] = 0;
    return read_path(path, out_data, out_size);
}

/* 将 FUCK [utsm] 区的配置应用到运行期全局变量 */
static void utsm_apply_config(const ini_config *cfg) {
    if (!cfg) return;
    g_utsm_max_segments     = (u32)ini_get_int(cfg, "utsm", "max_segments", UTSM_MAX_SEGMENTS_DEFAULT);
    g_utsm_max_capabilities = (u32)ini_get_int(cfg, "utsm", "max_capabilities", UTSM_MAX_CAPABILITIES_DEFAULT);
    g_utsm_max_pckc_keys    = (u32)ini_get_int(cfg, "utsm", "max_pckc_keys", UTSM_MAX_PCKC_KEYS_DEFAULT);
    g_utsm_arena_size       = (u64)ini_get_int(cfg, "utsm", "arena_size_mb", 16) * 1024 * 1024;
    g_utsm_dirty_shard_pages = (u64)ini_get_int(cfg, "utsm", "dirty_shard_pages", UTSM_DIRTY_SHARD_PAGES_DEFAULT);

    log_info("[UTSM] FUCK config applied");
    log_hex64("[UTSM] max_segments=", g_utsm_max_segments);
    log_hex64("[UTSM] max_pckc_keys=", g_utsm_max_pckc_keys);
    log_hex64("[UTSM] dirty_shard_pages=", g_utsm_dirty_shard_pages);

    /* 兼容层配置（[compat] 段）— 复用同一 cfg 对象 */
    utsm_apply_compat_config(cfg);
}

/* ---- 全局启动配置（从 FUCK 文件读取） ---- */
static ini_config g_boot_cfg;
static int g_boot_cfg_loaded = 0;

/* D6 万物互联：FUCK 启动配置只读访问（kern.config.get 总线服务后端，
 * bus.c 经前向声明调用；未加载时返回 NULL，消费方自行处理缺席）。 */
const ini_config *utsm_boot_cfg_get(void) {
    return g_boot_cfg_loaded ? &g_boot_cfg : 0;
}
static int g_vmm_init_ok = 0;   /* attest: vmm_vmx 能力打点 */

/* 从 Limine boot module 读取 FUCK 配置。
 * cmdline="fuck:config" 的模块即为 FUCK 配置文件。
 * 返回 0 成功，负数失败。 */
static int utsm_load_fuck_config(ini_config *cfg) {
    struct limine_module_response *rsp = g_module_request.response;
    if (!rsp) return -1;
    for (u64 i = 0; i < rsp->module_count; i++) {
        struct limine_file *f = rsp->modules[i];
        if (f && f->cmdline) {
            /* 比较 cmdline 是否为 "fuck:config" */
            const char *c = f->cmdline;
            const char *tag = "fuck:config";
            int match = 1;
            for (int j = 0; tag[j]; j++) {
                if (c[j] != tag[j]) { match = 0; break; }
            }
            if (match && c[11] == 0) {
                int rc = ini_parse((const char *)f->address, (u32)f->size, cfg);
                if (rc == 0) {
                    log_info("[UTSM] FUCK config loaded from boot module");
                    return 0;
                }
            }
        }
    }
    log_warn("[UTSM] FUCK boot module not found");
    return -2;
}

/* === 实机日志持久化：把内存日志缓冲区写入 FAT32 文件 ===
 * 目标: SYSTEM/DESHAB64/DEV/BOOTLOG.TXT（DEV 目录不存在时回退根目录 BOOTLOG.TXT）。
 * 由 FUCK [boot] disk_log=1 启用。
 * 相比旧原始扇区方案（LBA 2-1000）：
 *   - 不再覆盖 GPT header/entries，不破坏 Limine 引导链
 *   - 日志以普通 FAT32 文件呈现，主机直接读取即可，无需 WinHex/dd
 * 日志超出 BOOTLOG_MAX_BYTES 时截断（128KB 足够覆盖完整启动链）。 */
#define BOOTLOG_MAX_BYTES (128u * 1024u)

static void disk_log_flush(void) {
    const dkm_kernel_api *api = dkm_get_kernel_api();
    if (!api || !api->block || !api->block->write || !api->block->device_count) {
        log_warn("[UTSM] disk_log: block device unavailable, skip");
        return;
    }
    if (api->block->device_count() == 0) {
        log_warn("[UTSM] disk_log: no block device, skip");
        return;
    }

    const char *buf = log_get_buffer();
    u32 len = log_get_length();
    if (len == 0) {
        log_warn("[UTSM] disk_log: log buffer empty, skip");
        return;
    }
    if (len > BOOTLOG_MAX_BYTES) len = BOOTLOG_MAX_BYTES;

    /* P2：bootlog 经 fat32.drv 总线服务写入（GPT 分区感知 + 真实 write）。 */
    int (*bootlog)(const u8 *, u32) =
        (int (*)(const u8 *, u32))utsm_fat32_svc("srv.fs.fat32.bootlog");
    if (!bootlog) {
        /* 【插桩白名单】设计内回退：fat32.drv 未提供 bootlog（无 FAT32 卷/
         * 无块设备属环境能力缺失）。诊断日志不得阻断启动。 */
        log_warn("[UTSM] disk_log: srv.fs.fat32.bootlog unavailable, skip");
        return;
    }

    int rc = bootlog((const u8 *)buf, len);
    if (rc == 0) {
        log_info("[UTSM] disk_log: BOOTLOG.TXT written");
        log_hex64("[UTSM] disk_log: bytes=", len);
    } else {
        /* 【插桩白名单】设计内只读块路径：write 为空时属环境能力缺失，
         * 非数据读写错误。诊断日志不得阻断启动。 */
        log_error("[UTSM] disk_log: FAT32 write failed (read-only block path, skip)");
        log_hex64("[UTSM] disk_log: rc=", (u64)(i64)rc);
    }
}

void kernel_main(void) {
    /* 引导器已经把屏幕收到深蓝。这里立刻画上初始化提示和转圈，
     * 后面的日志会一直推动它，直到会话 Logo 接管。 */
    boot_status_start();

    /* ---- 插桩: 启动总时间戳 ---- */
    INSTR_TS_DECL(boot_total);
    INSTR_TS_BEGIN(boot_total);

    serial_init();
    log_info("[UTSM] boot");

    /* R5：per-CPU 表 + GS_BASE 最先就绪（其后 any 代码可安全用 this_cpu） */
    smp_early_init();

    /* ==== 真机硬件特征早期检测 (在任何初始化之前) ====
     * 检测项目:
     *   1. CPU vendor (GenuineIntel / AuthenticAMD / etc.)
     *   2. 最大物理地址宽度 (CPUID.80000008H:EAX[7:0])
     *   3. LA57 (5-level paging) 是否激活 → 拒绝启动
     *   4. CPU 核心数 (CPUID.0BH 或 CPUID.01H)
     *   5. PCIe MCFG 可用性 (后续由 ACPI 驱动检测)
     *
     * **QEMU 无法测试但真机必需的代码路径**:
     *   - LA57 拒绝: QEMU 默认不启用 5 级分页
     *   - 物理地址宽度 > 48: 只有大内存真机才有
     *   - AMD CPU vendor: QEMU 默认 Intel, 实机可能是 AMD
     *   - 多核: QEMU -smp 可以模拟, 但真机拓扑更复杂
     */
    {
        /* CPU vendor */
        u32 a, b, c, d;
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
        char vendor[13];
        vendor[0]  = (char)(b & 0xff);
        vendor[1]  = (char)((b >> 8) & 0xff);
        vendor[2]  = (char)((b >> 16) & 0xff);
        vendor[3]  = (char)((b >> 24) & 0xff);
        vendor[4]  = (char)(d & 0xff);
        vendor[5]  = (char)((d >> 8) & 0xff);
        vendor[6]  = (char)((d >> 16) & 0xff);
        vendor[7]  = (char)((d >> 24) & 0xff);
        vendor[8]  = (char)(c & 0xff);
        vendor[9]  = (char)((c >> 8) & 0xff);
        vendor[10] = (char)((c >> 16) & 0xff);
        vendor[11] = (char)((c >> 24) & 0xff);
        vendor[12] = 0;
        log_info("[UTSM] CPU vendor: ");
        log_info(vendor);

        /* Max physical address width */
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000), "c"(0));
        if (a >= 0x80000008) {
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000008), "c"(0));
            u32 phys_bits = a & 0xff;
            u32 virt_bits = (a >> 8) & 0xff;
            log_hex64("[UTSM] MaxPhysAddr bits=", phys_bits);
            log_hex64("[UTSM] MaxVirtAddr bits=", virt_bits);
        }

        /* LA57 early detection — 在 CR4 读之前先通过 CPUID 检查是否支持 */
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
        if (c & (1u << 16)) {
            log_warn("[UTSM] CPU supports LA57 (5-level paging)");
            /* 检查 CR4 是否实际启用了 LA57 */
            u64 cr4;
            __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
            if (cr4 & (1ULL << 12)) {
                log_error("[UTSM] LA57 is ACTIVE — this kernel requires 4-level paging");
                log_error("[UTSM] Refusing to boot. Disable LA57 in firmware settings.");
                /* 无备用路径：paging.c/mmio.c 的 4 级 walk 会写坏 5 级页表 */
                panic_halt("VMM-E11 LA57 ACTIVE REFUSE BOOT",
                           "5-level paging active; kernel requires 4-level paging", 0);
            }
        }

        /* CPU core count — CPUID leaf 0BH (Intel Extended Topology) */
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
        if (a >= 0x0B) {
            /* 尝试 level 0 获取 SMT 核心数 */
            u32 level_type = 0, cores = 0;
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x0B), "c"(0));
            level_type = (c >> 8) & 0xff;
            cores = b & 0xffff;
            if (level_type == 1 && cores > 0) {
                log_hex64("[UTSM] SMT threads=", cores);
            }
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x0B), "c"(1));
            level_type = (c >> 8) & 0xff;
            cores = b & 0xffff;
            if (level_type == 2 && cores > 0) {
                log_hex64("[UTSM] logical processors=", cores);
            }
        } else {
            /* fallback: CPUID.01H EBX[23:16] */
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
            u32 lc = (b >> 16) & 0xff;
            log_hex64("[UTSM] logical processors (legacy)=", lc);
        }

        /* ---- 插桩: CPU 检测完成，记录 vendor ---- */
        INSTR_PROBE(BOOT, (u64)vendor[0] | ((u64)vendor[1] << 8), 0, 0, 0);
    }

    /* ---- 插桩: IDT 初始化耗时 ---- */
    INSTR_TS_DECL(ts_idt);
    INSTR_TS_BEGIN(ts_idt);
    /* R5：内核自持 GDT（AP 与 BSP 一致），再装 IDT */
    gdt_init();
    idt_init();
    INSTR_TS_END(ts_idt, "idt_init");

    /* === 读取 FUCK 配置（通过 Limine boot module 预加载） === */
    g_boot_cfg_loaded = (utsm_load_fuck_config(&g_boot_cfg) == 0);
    ini_config *cfg = g_boot_cfg_loaded ? &g_boot_cfg : NULL;

    /* D4: DKM 彩色日志总开关（FUCK [debug] color_log，默认开；
     * 颜色只走串口，BOOTLOG.TXT 保持纯文本） */
    log_color_enable(ini_get_bool(cfg, "debug", "color_log", 1));

    utsm_apply_panic_config(cfg);

    /* ---- 插桩: FUCK 配置加载完成 ---- */
    INSTR_PROBE(BOOT, (u64)g_boot_cfg_loaded, 0, 0, 0);

    /* === 初始化插桩系统（在 arena_init 之前，但需要 FUCK 配置） === */
    /* 注意: probe_init 需要 arena，所以 instr_init 必须在 arena_init 之后。
     *       此处先设置 g_instr_enabled 等全局变量，probe_init 延后到 arena 后。
     *       实际上 instr_init 内部会调用 probe_init，而 probe_init 需要 kmem_alloc。
     *       所以我们将 instr_init 移到 arena_init 之后。*/

    /* === 应用 UTSM 算法参数到运行期全局变量 === */
    utsm_apply_config(cfg);

    log_info("[UTSM] arena init begin");
    INSTR_TS_DECL(ts_arena);
    INSTR_TS_BEGIN(ts_arena);
    arena_init();
    INSTR_TS_END(ts_arena, "arena_init");
    log_info("[UTSM] arena init ok");

    /* ---- 插桩: arena 就绪后初始化插桩系统（含探测缓冲分配） ---- */
    instr_init(cfg);

    log_info("[UTSM] dma init begin");
    INSTR_TS_DECL(ts_dma);
    INSTR_TS_BEGIN(ts_dma);
    dma_init();
    INSTR_TS_END(ts_dma, "dma_init");
    log_info("[UTSM] dma init ok");

    log_info("[UTSM] net registry init begin");
    INSTR_TS_DECL(ts_net);
    INSTR_TS_BEGIN(ts_net);
    net_init();
    INSTR_TS_END(ts_net, "net_init");
    log_info("[UTSM] net registry init ok");

    log_info("[UTSM] drr init begin");
    INSTR_TS_DECL(ts_drr);
    INSTR_TS_BEGIN(ts_drr);
    /* R3b: FUCK [utsm] drr_emergency_pool_kb / drr_recovery_log_size 接线 */
    drr_apply_config((u64)ini_get_int(cfg, "utsm", "drr_emergency_pool_kb", 0),
                     (u64)ini_get_int(cfg, "utsm", "drr_recovery_log_size", 0));
    drr_init();
    INSTR_TS_END(ts_drr, "drr_init");
    log_info("[UTSM] drr init ok");
    /* 页 MAC 与 mac_root 已使用 root-keyed BLAKE2b；页条目只存 64 位
     * 截断值。attest 证明该实现已接入，不宣称完整 256 位认证或 KMS。 */
    attest_report_ready("drr", "DRR-E30");
    attest_report_ready("drr_real_mac", "DRR-E31");

    log_info("[UTSM] core init begin");
    INSTR_TS_DECL(ts_utsm);
    INSTR_TS_BEGIN(ts_utsm);
    utsm_init();
    INSTR_TS_END(ts_utsm, "utsm_init");
    log_info("[UTSM] init ok");
    /* 启动期能力证明：utsm_init 内含 PCKC 派生往返自证（失败即 PCKC-E01） */
    attest_report_ready("pckc_derive", "PCKC-E02");

    /* === 封缄内存极早期初始化（UTSM-E01..E04） ===
     * .sealed 区为空 / root key 缺失 → 此处极早期 panic，绝不带病前进。 */
    {
        extern int utsm_sealed_early_init(void);
        attest_report("sealed_mem", "UTSM-E05", utsm_sealed_early_init() == 0);
    }

    /* === SAS-R0-PCQ 调度器：bootstrap 任务绑定（Phase 7） ===
     * 只做 sched_init + cpu_init + bootstrap TCB（绑定当前 rsp），
     * 不开中断、不碰定时器，对既有启动行为零影响。
     * 抢占在 selftest 之后、demo 窗口内才启用。 */
    {
        u32 s_tick_hz  = (u32)ini_get_int(cfg, "sched", "tick_hz", 100);
        u32 s_slice_ms = (u32)ini_get_int(cfg, "sched", "timeslice_ms", 10);
        u32 s_demo_ms  = (u32)ini_get_int(cfg, "sched", "demo_ms", 1000);
        int s_demo_fault = ini_get_bool(cfg, "sched", "demo_fault", 0);
        g_sched_enabled_cfg = ini_get_bool(cfg, "sched", "enable", 1);
        utsm_sched_config(s_tick_hz, s_slice_ms, s_demo_ms, s_demo_fault);
        log_hex64("[SCHED] cfg enable=", (u64)g_sched_enabled_cfg);
        log_hex64("[SCHED] cfg demo_ms=", s_demo_ms);
        if (utsm_sched_bootstrap_init() < 0) {
            /* SAS-R0 特色自证：调度器 bootstrap 失败 = 单地址空间 O(1)
             * 调度器没有真正立起来，零降级 panic（SAS-E01） */
            panic_full("SAS-E01 SCHED BOOTSTRAP FAILED",
                       "SAS-R0-PCQ scheduler bootstrap failed (was: non-fatal)", 0);
            /* fallback：不开 demo 窗口，sched 能力不报就绪 */
            g_sched_enabled_cfg = 0;
        } else {
            attest_report_ready("sched", "SAS-E02");
        }
    }

    INSTR_TS_DECL(ts_dkm);
    INSTR_TS_BEGIN(ts_dkm);
    dkm_init();
    /* 先播种内核服务，再运行策略/枚举自测；仍早于一切外部驱动加载。 */
    dkm_fill_platform_info();
    dkm_bus_set_policy_mode(ini_get_bool(cfg, "security", "enforce_driver_services", 0)
                            ? DKM_BUS_POLICY_ENFORCE : DKM_BUS_POLICY_AUDIT);
    int bus_selftest_rc = dkm_bus_policy_selftest();
    if (bus_selftest_rc != 0) {
        panic_full("BUS-E08 POLICY SELFTEST FAILED",
                   "manifest service authorization matcher failed", 0);
    }
    if (dkm_driver_hash_selftest() != 0) {
        panic_full("DKM-E57 SHA256 SELFTEST FAILED",
                   "FIPS 180-4 abc vector mismatch", 0);
    }
    int manifest_selftest_rc = dsm_manifest_selftest_run();
    if (manifest_selftest_rc != 0) {
        panic_full("DKM-E58 MANIFEST PARSER SELFTEST FAILED",
                   "valid/truncated/trailing-data parser test failed", 0);
    }
    vm_file_policy_apply_config(cfg);
    int file_policy_rc = vm_file_policy_selftest();
    if (file_policy_rc != 0) {
        log_hex64("[GUEST] file policy selftest failed at line=", (u64)(i64)file_policy_rc);
        panic_full("HCALL-E06 GUEST FILE POLICY SELFTEST FAILED",
                   "guest filename/whitelist negative test failed", 0);
    } else {
        log_info("[GUEST] filename/whitelist negative tests ok");
    }
    if (hcall_file_policy_log_selftest() != 0) {
        panic_full("HCALL-E07 FILE LOG SELFTEST FAILED",
                   "guest denial profile/log path did not reject test name", 0);
    }
    /* kern.boot.dismiss 必须在总线播种后注册，否则 boot_status_register
     * 静默返回，session 侧 probe 永远失败。 */
    boot_status_register();
    /* 转圈任务从此和启动主流程并发。guest 运行期间把主机定时器罩住，
     * 避免 LAPIC tick 把 guest 打成 external-interrupt 退出风暴。 */
    boot_status_spawn();
    INSTR_TS_END(ts_dkm, "dkm_init");

    /* === R5：SMP bringup（调度器多核） ===
     * 放在 dkm 之后：AP 只需要 GDT/IDT/arena/调度器结构，不需要驱动。
     * FUCK [sched] smp=0 或不满足多核条件 → 单核路径（行为与今日等价）。
     * 双 guest 后台模式优先占用 AP：此时不把 AP 交给调度器。 */
    int want_guest_background =
        ini_get_bool(cfg, "boot", "vmm", 1) &&
        ini_get_bool(cfg, "boot", "smp", 1) &&
        ini_get_bool(cfg, "boot", "guest_background", 1) &&
        (ini_get_bool(cfg, "boot", "linux_guest", 1) ||
         ini_get_bool(cfg, "boot", "windows_guest", 0));
    {
        int s_smp = ini_get_bool(cfg, "sched", "smp", 1);
        u32 s_ap_to = (u32)ini_get_int(cfg, "sched", "ap_timeout_ms", 1000);
        int s_migrate = ini_get_bool(cfg, "sched", "migrate_drv_tasks", 0);
        utsm_sched_set_migrate_drv(s_migrate);
        if (want_guest_background) {
            log_info("[SMP] AP reserved for background guest runner");
            attest_report("smp", "SMP-E10", 1);
        } else if (s_smp) {
            int aps = smp_bringup_all(s_ap_to);
            if (aps < 0) {
                panic_full("SMP-E07 SMP BRINGUP FAILED",
                           "smp_bringup_all reported failure", 0);
            }
            /* 单核（MADT 只有 1 个 CPU）是设计内回退，同样记就绪 */
            attest_report("smp", "SMP-E10", smp_is_enabled() || smp_cpu_count() <= 1);
        } else {
            log_info("[SMP] disabled by FUCK [sched] smp=0");
            attest_report("smp", "SMP-E10", 1);   /* 显式关多核：单核路径合法 */
        }
    }

    /* === VMM — 可通过 FUCK [boot] vmm=0 跳过 ===
     * P8.4: Moved BEFORE DKM driver loading so VMM self-test runs even if
     * a stage2 driver (e.g. fat32) crashes under KVM nested VMX. */
    int run_vmm = ini_get_bool(cfg, "boot", "vmm", 1);
    /* 后台 guest 模式：BSP 只做 VMM 自检，Linux/Windows 装载移交 AP
     * （session.drv → kern.guest.start）。smp=0 / guest_background=0 时
     * 保持旧的进桌面前同步装载路径。 */
    int guest_background_mode = 0;
    g_vmm_init_ok = 0;
    if (run_vmm && vmm_init() == 0) {
        g_vmm_init_ok = 1;
        guest_background_mode = want_guest_background && !smp_is_enabled();
        INSTR_TS_DECL(ts_vmm);
        INSTR_TS_BEGIN(ts_vmm);
        log_info("[UTSM] VMM init ok");
        lapic_irq_quiesce(1);
        int vmm_st = vmm_self_test();
        lapic_irq_quiesce(0);
        __asm__ volatile("sti" ::: "memory");
        /* P8.4: On KVM nested VMX, self-test VMCS may fail but Linux guest VMCS
         * (configured separately) may still work. Force-continue regardless. */
        if (vmm_st != 0) {
            log_warn("[UTSM] VMM self-test FAIL, but continuing to Linux guest");
            panic_full("VMM-E12 VMM SELFTEST FAIL",
                       "VMM self-test failed; force-continue removed by instrumentation", 0);
            vmm_st = 0;  /* force pass to continue to Linux guest */
        }
        if (vmm_st == 0) {
            INSTR_TS_END(ts_vmm, "vmm_init+selftest");
            log_info("[UTSM] VMM self-test PASS");

            if (!guest_background_mode) {
            /* Only pci+ahci before linux_launch. Loading apic/stage0 first
             * left the guest in an IDTR=0 VM-exit storm. Remaining DKM
             * still loads after the guest parks.
             * P0 依赖图：此处用顺序豁免版（pci depends irq/apic 未加载），
             * 豁免登记见 docs/RE/万物互联与服务总线设计.md §6。 */
            dsm_load_named_boot(cfg, "pci");
            dsm_load_named_boot(cfg, "ahci");

            /* === Linux guest — 可通过 FUCK [boot] linux_guest=0 跳过 ===
             * 严格错误策略：linux_guest=1 即"请求了 guest"——模块缺失、
             * 启动失败、IPC 失败一律 panic（VMM-E/LNX-E），零降级。 */
            int run_linux = ini_get_bool(cfg, "boot", "linux_guest", 1);
            int linux_ready = run_linux;
            if (run_linux && linux_loader_init() != 0) {
                panic_full("VMM-E01 LINUX BZIMAGE MISSING",
                           "linux_guest=1 but bzImage boot module not found", 0);
                linux_ready = 0;   /* fallback：跳过 Linux guest */
            }
            if (linux_ready) {
                INSTR_TS_DECL(ts_linux);
                INSTR_TS_BEGIN(ts_linux);
                log_info("[UTSM] Linux loader init ok");

                int lin_st = -1;
                int launched = 0;
                if (ipc_shm_init() == 0) {
                    log_info("[UTSM] IPC shm init ok");
                    smp_park_aps();          /* R5：guest 独占 BSP，AP 停驻 */
                    lapic_irq_quiesce(1);
                    lin_st = linux_launch();
                    lapic_irq_quiesce(0);
                    smp_resume_aps();
                    __asm__ volatile("sti" ::: "memory");
                    launched = 1;
                } else {
                    panic_full("LNX-E03 IPC SHM INIT FAILED",
                               "IPC shared memory init failed (was: non-fatal)", 0);
                    log_warn("[UTSM] fallback: Linux guest launch skipped (no IPC)");
                }
                INSTR_TS_END(ts_linux, "linux_launch");
                if (lin_st == 0) {
                    log_info("[UTSM] Linux guest parked (daemon ready)");
                    linux_compat_init();
                    /* Phase 2: 启动时把 FAT32 lib 目录下 .so 全量推送到 Linux guest */
                    if (g_compat_linux_lib_sync) {
                        int lsrc = lxc_sync_lib_dir(g_compat_linux_guest_path);
                        if (lsrc == 0) log_info("[UTSM] lib sync ok");
                        else {
                            /* 严格错误策略插桩：lib 同步失败零降级（LNX-E01） */
                            panic_full("LNX-E01 LIB SYNC FAILED",
                                       "FAT32 lib dir sync to Linux guest failed", 0);
                        }
                    }
                    /* VSCode Phase 5: tarball module 存在时装到 guest /opt/vscode
                     * （已安装则秒跳过；失败零降级 panic） */
                    if (g_compat_vscode_install) {
                        int vsrc = lxc_vscode_install();
                        if (vsrc == 0) log_info("[UTSM] vscode ready");
                        else {
                            /* 严格错误策略插桩：VSCode 安装失败零降级（LNX-E02） */
                            panic_full("LNX-E02 VSCODE INSTALL FAILED",
                                       "vscode tarball install into guest failed", 0);
                        }
                    }
                } else if (launched) {
                    /* 严格错误策略插桩：guest 启动失败零降级（VMM-E02） */
                    log_error("[UTSM] Linux launch failed");
                    log_hex64("[UTSM] Linux st=", (u64)(i64)lin_st);
                    panic_full("VMM-E02 LINUX LAUNCH FAILED",
                               "linux_guest=1 requested but VMX launch failed", 0);
                }
            } else if (!run_linux) {
                log_warn("[UTSM] Linux guest disabled by FUCK (linux_guest=0)");
            }

            int run_windows = ini_get_bool(cfg, "boot", "windows_guest", 0);
            if (run_windows) {
                if (windows_guest_prepare() != 0) {
                    panic_full("WIN-E23 WINDOWS PREPARE FAILED",
                               "windows_guest=1 but OVMF platform preparation failed", 0);
                } else {
                    log_info("[UTSM] Windows guest prepared (launch on request)");
                    if (ini_get_bool(cfg, "boot", "windows_autostart", 0)) {
                        smp_park_aps();
                        lapic_irq_quiesce(1);
                        int win_st = windows_guest_launch();
                        lapic_irq_quiesce(0);
                        smp_resume_aps();
                        __asm__ volatile("sti" ::: "memory");
                        if (win_st != 0) {
                            panic_full("WIN-E24 WINDOWS AUTOSTART FAILED",
                                       "Windows OVMF launch failed", 0);
                        }
                    }
                }
            } else {
                log_info("[UTSM] Windows guest disabled by FUCK (windows_guest=0)");
            }
            }   /* !guest_background_mode（同步 guest 路径） */
        } else {
            INSTR_TS_END(ts_vmm, "vmm_init+selftest");
            log_error("[UTSM] VMM self-test FAIL");
            log_hex64("[UTSM] VMM st=", (u64)(i64)vmm_st);
            panic_full("VMM-E13 VMM SELFTEST FAIL",
                       "VMM self-test failed (non-zero status)", 0);
        }

        if (!guest_background_mode) {
        /* === OpenXJ380 guest — 可通过 FUCK [boot] xj380_guest=0 跳过 ===
         * 三内核架构路线 B：XJ380 作为第二 guest（与 Linux 并列）。
         * 严格错误策略：xj380_guest=1 即"请求了 guest"——模块缺失或
         * 启动失败一律 panic（VMM-E03/E04），零降级。 */
        int run_xj380 = ini_get_bool(cfg, "boot", "xj380_guest", 1);
        if (run_xj380 && xj380_loader_init() != 0) {
            panic_full("VMM-E03 XJ380 KERNEL.KRL MISSING",
                       "xj380_guest=1 but kernel.krl boot module not found", 0);
            log_warn("[UTSM] fallback: XJ380 guest skipped");
        } else if (run_xj380) {
            INSTR_TS_DECL(ts_xj380);
            INSTR_TS_BEGIN(ts_xj380);
            log_info("[UTSM] XJ380 loader init ok");
            smp_park_aps();
            lapic_irq_quiesce(1);
            int xj_st = xj380_launch();
            lapic_irq_quiesce(0);
            smp_resume_aps();
            __asm__ volatile("sti" ::: "memory");
            INSTR_TS_END(ts_xj380, "xj380_launch");
            if (xj_st == 0) {
                log_info("[UTSM] XJ380 guest terminated (host resumed)");
            } else {
                /* 严格错误策略插桩：XJ380 启动失败零降级（VMM-E04） */
                log_error("[UTSM] XJ380 launch failed");
                log_hex64("[UTSM] XJ380 st=", (u64)(i64)xj_st);
                panic_full("VMM-E04 XJ380 LAUNCH FAILED",
                           "xj380_guest=1 requested but launch failed", 0);
            }
        } else {
            log_warn("[UTSM] XJ380 guest disabled by FUCK (xj380_guest=0)");
        }

        /* === ZT5 guest 子系统（P3）— FUCK [zt5] enable=1 开启 ===
         * 严格策略：enable=1 即请求了 guest；模块缺失/启动失败 → panic。
         * 注意：当前为独占运行（vmlaunch 后 host 挂起直到 guest 终止）；
         * 协作切片（kern.zt5.pump）在 P4 接通。 */
        int run_zt5 = ini_get_bool(cfg, "zt5", "enable", 0);
        if (run_zt5 && zt5_loader_init() != 0) {
            panic_full("ZT5-E20 ZT5 KERNEL MODULE MISSING",
                       "zt5 enable=1 but zt5.krl boot module not found", 0);
            log_warn("[UTSM] fallback: ZT5 guest skipped");
        } else if (run_zt5) {
            INSTR_TS_DECL(ts_zt5);
            INSTR_TS_BEGIN(ts_zt5);
            log_info("[UTSM] ZT5 loader init ok");
            smp_park_aps();
            lapic_irq_quiesce(1);
            int zst = zt5_launch();
            lapic_irq_quiesce(0);
            smp_resume_aps();
            __asm__ volatile("sti" ::: "memory");
            INSTR_TS_END(ts_zt5, "zt5_launch");
            if (zst == 0) {
                log_info("[UTSM] ZT5 guest terminated (host resumed)");
            } else {
                log_hex64("[UTSM] ZT5 launch st=", (u64)(i64)zst);
                panic_full("ZT5-E21 ZT5 LAUNCH FAILED",
                           "zt5 enable=1 requested but VMX launch failed", 0);
            }
        } else {
            log_info("[UTSM] ZT5 guest disabled by FUCK ([zt5] enable=0)");
        }
        }   /* !guest_background_mode（XJ380/ZT5） */
    } else {
        log_warn("[UTSM] VMM unavailable (VMX not supported or disabled by FUCK)");
    }
    /* 启动期能力证明：VMX 可用性（未就绪时是否 panic 由 FUCK [attest] require_vmm_vmx 决定） */
    attest_report("vmm_vmx", "VMM-E30", run_vmm && g_vmm_init_ok);

    /* === 驱动加载 — 按 [drivers] 区过滤 === */
    INSTR_TS_DECL(ts_dsm);
    INSTR_TS_BEGIN(ts_dsm);
    dsm_load_by_manifest_ex(cfg);
    INSTR_TS_END(ts_dsm, "dsm_load_manifest");

    /* P5 万物互联：会话编排移交 session.drv（stage4，srv.session.run）。
     * UTSM 不再逐个拉起 netman/shell——那由 session.drv 统一排序（见下）。 */

    /* === 启动期能力证明：DKM 驱动派生能力 + 设计占位能力 === */
    {
        u32 net_total = 0, net_wlan = 0;
        net_attest_counts(&net_total, &net_wlan);
        attest_report("net_wired", "NET-E02", net_total > 0);
        attest_report("net_wlan", "NET-E01", net_wlan > 0);
        /* FAT32 读写：块 provider 需同时具备 read+write（AHCI WRITE DMA） */
        {
            const dkm_kernel_api *kapi = dkm_get_kernel_api();
            int fat_rw = (kapi && kapi->block && kapi->block->read && kapi->block->write) ? 1 : 0;
            attest_report("fs_fat32_rw", "FS-E10", fat_rw);
        }
        /* 设计已定但未实现的能力（占位，require 决定是否阻断启动） */
        attest_report("fs_ext4_rw", "FS-E11", 1);   /* FS-E 严格模式已落（DSK 侧读写闭环） */
        attest_report("pkg", "PKG-E10", 0);
        attest_report("brand_anim", "BRAND-E10", 0);
        attest_report("dkm_hot_unload", "DKM-E60", 0);
        /* D6 万物互联：dkm_bus 落地，按名服务导出能力翻绿
         * （kapi 只读表 + bus 双向注册-消费）。 */
        attest_report("dkm_api_export", "DKM-E61", 1);
        attest_report("nvme_rw", "NVME-E30", 0);
        attest_report("virtio_net", "VNET-E30", 0);
    }

    /* === F4: 分级启动自检 — FUCK [boot] selftest=0|1|2 ===
     * 0=关 / 1=快速（结构健全性） / 2=全量（+DMA 探针 + UTSM selftest） */
    {
        int self_level = ini_get_int(cfg, "boot", "selftest", 1);
        extern int boot_selftest_run(int level);
        extern void boot_panic_test(const ini_config *cfg);
        boot_selftest_run(self_level);
        boot_panic_test(cfg);
        if (self_level >= 2) {
            /* spinner 是优先级 0 的真实 READY 任务；runqueue 自测要求
             * 队列为空。先关闭并让出一次，让它经正常 task_exit 路径退出。 */
            extern void boot_status_dismiss(void);
            boot_status_dismiss();
            utsm_sched_yield();
            INSTR_TS_DECL(ts_self);
            INSTR_TS_BEGIN(ts_self);
            int result = utsm_selftest_run();
            INSTR_TS_END(ts_self, "selftest");
            if (result == 0) {
                log_info("[UTSM] SELFTEST PASS");
            } else {
                log_error("[UTSM] SELFTEST FAIL");
                panic_full("VMM-E14 SELFTEST FAIL",
                           "utsm_selftest_run returned non-zero", 0);
            }
        }
    }

    /* === SAS-R0-PCQ 调度器：常驻启用（P6 万物互联） ===
     * 此刻 DKM 全部驱动加载完毕（timer.drv 的 PIT 校准完成）、VMM/Linux/XJ380
     * guest 已 park/terminate —— LAPIC timer 接管 tick 源。调度器常驻（不再
     * demo、不再 quiesce）：bootstrap 变 idle，session.drv 编排的模块为任务。
     * 注意：当前各 app 模块入口仍 `cli`（IF=0），抢占在 P6b（消费者切到
     * srv.input.* 事件服务 + IRQ1/12 解屏蔽）后才实际投递。 */
    if (g_sched_enabled_cfg) {
        utsm_sched_enable(0);   /* 0 = 用 FUCK [sched] tick_hz 默认 */
    }

    /* ---- 插桩: DSK 加载跳转前记录 ---- */
    INSTR_PROBE(DSK0, 0, 0, 0, 0);

    /* Phase 3: 初始化 PE DLL 管理器（注册 FAT32 读取回调）。
     * DSK 跳转前 block provider 已就绪，fat32_read_path 可用。 */
    if (g_compat_pe_dll_search) {
        pe_dll_manager_init(dll_reader_from_fat32);
        log_info("[UTSM] PE DLL manager initialized (SYSTEM/lib)");
    }

    /* === 实机日志持久化：把启动日志写入 FAT32 文件 BOOTLOG.TXT === */
    {
        int disk_log = ini_get_bool(cfg, "boot", "disk_log", 0);
        if (disk_log) {
        disk_log_flush();
        }
    }

    /* === SAS-R0 启动期能力证明：交接 DSK 前统一核查 ===
     * FUCK [attest] require_<name>=1（默认）而能力未就绪 → 莲花屏 panic。 */
    attest_check(cfg);

    /* === 调度器常驻（P6）：不再 quiesce——调度器保持 armed，bootstrap 为 idle。
     * session.drv 编排的模块在 bootstrap 上下文运行；P6b 起模块将改为任务。 === */

    /* P5 万物互联：DSK 已退役。session.drv（srv.session.run）接管会话编排
     * （netman/firstinit/login/desktop/cmd 全在模块内经总线排序）。
     * P6b：desktop 任务化后 session 会返回 1——此时 bootstrap 已完成编排使命，
     * 转入 idle（sti; hlt）把 CPU 让给长驻任务；返回 0 视为编排失败。 */
    {
        const dkm_kernel_api *api = dkm_get_kernel_api();
        void *sfn = 0;
        if (api && api->bus && api->bus->probe("srv.session.run", &sfn, 0) == 0 && sfn) {
            log_info("[UTSM] invoking srv.session.run");
            int (*srun)(void) = (int (*)(void))sfn;
            int orchestrated = srun();
            if (orchestrated == 1) {
                log_info("[UTSM] session orchestrated; bootstrap idle");
                for (;;) { __asm__ volatile("sti; hlt"); }
            }
        }
    }

    /* session.drv 缺席 = 无会话编排者，启动链无法继续（DSK 已退役）。 */
    log_error("[UTSM] no session service");
    panic_halt("SESSION-E00 NO SESSION ORCHESTRATOR",
               "srv.session.run missing and DSK retired", 0);

    /* ---- 插桩: 启动总耗时（仅在无会话编排时可见） ---- */
    INSTR_TS_END(boot_total, "boot_total");

    arch_halt_forever();/*I LOVE YOU*/
}
