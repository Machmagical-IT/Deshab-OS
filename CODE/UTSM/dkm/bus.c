/* ===================================================================
 *  D6 万物互联：dkm_bus 双向服务总线
 *
 *  "没有主内核，每个模块都是内核——总线就是万物的神经。"
 *
 *  kapi（kernel_api.c）是内核→模块的单向只读导出表；本文件把它双向化：
 *  任何 .drv 模块在 driver_init 里注册 srv.* 服务，任何模块按名消费。
 *  kern.* 仅内核可注册（provider==NULL 时），srv.* 仅模块可注册。
 *
 *  失败策略（铁律映射）：
 *    register 名字非法/身份不符 → BUS-E01 panic（编程错误）
 *    register 重名             → BUS-E02 panic
 *    register 表满             → BUS-E03 panic
 *    lookup  未命中            → BUS-E04 panic（硬依赖未满足=编程错误）
 *    unregister 违规           → BUS-E05 panic
 *    probe   未命中            → 返回 -1（能力缺席=设计内双路径，白名单）
 *
 *  设计定稿：docs/RE/万物互联与服务总线设计.md §1。
 * =================================================================== */

#include <utsm/dkm.h>
#include <utsm/log.h>
#include <utsm/panic.h>
#include <utsm/idt.h>
#include <utsm/mm.h>
#include <utsm/dma.h>
#include <utsm/drr.h>
#include <utsm/utrw.h>
#include <utsm/block.h>
#include <utsm/pe.h>
#include <utsm/linux_compat.h>
#include <utsm/guest_runner.h>
#include <utsm/guest_progress.h>
#include <utsm/zt5_loader.h>
#include "../kernel/ini_parser.h"

/* manifest.c 提供；签名见 dkm.h 头注释（避免头依赖） */
void dsm_load_named(const ini_config *cfg, const char *name);
/* kernel/main.c 提供：FUCK 启动配置只读访问（g_boot_cfg） */
const ini_config *utsm_boot_cfg_get(void);
/* kernel/dsk_loader.c 提供：probe 缓冲描述 getter（P4b kern.probe.info 后端） */
const void *utsm_probe_info_get(void);

typedef struct {
    char name[32];
    u64 image_start;
    u64 image_end;
    u32 rule_count;
    u32 trusted;
    const struct dkm_driver_desc *desc;
    char rules[DKM_BUS_MAX_RULES][DKM_BUS_RULE_LEN];
    dkm_bus_api api;
    dkm_kernel_api kernel_api;
} bus_caller;

static dkm_bus_service g_services[DKM_BUS_MAX_SERVICES];
static u32 g_service_count;
static struct dkm_driver_handle *g_current_provider; /* NULL = 内核 */
static volatile int g_bus_frozen;   /* guest_runner 启动后总线只读 */
static bus_caller g_callers[DKM_BUS_MAX_CALLERS];
static u32 g_caller_count;
static dkm_bus_api g_unknown_api;
static dkm_kernel_api g_unknown_kernel_api;
static u32 g_policy_mode = DKM_BUS_POLICY_AUDIT;
static int g_policy_selftest_no_panic;

/* 冻结总线：之后 register/unregister 一律 BUS-E06 panic。
 * probe 仍可被 AP/BSP 并发调用（只读）。 */
void dkm_bus_freeze(void) {
    g_bus_frozen = 1;
    log_info("[BUS] frozen (read-only for guest runner)");
}

/* ---- 名字工具 ---- */

static int bus_streq(const char *a, const char *b) {
    usize i = 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == b[i];
}

static int bus_prefix_of(const char *s, const char *prefix) {
    usize i = 0;
    while (prefix[i]) {
        if (s[i] != prefix[i]) return 0;
        i++;
    }
    return 1;
}

static int bus_find(const char *name) {
    for (u32 i = 0; i < g_service_count; i++) {
        if (bus_streq(g_services[i].name, name)) return (int)i;
    }
    return -1;
}

static bus_caller *bus_caller_by_name(const char *name) {
    if (!name) return 0;
    for (u32 i = 0; i < g_caller_count; i++) {
        if (bus_streq(g_callers[i].name, name)) return &g_callers[i];
    }
    return 0;
}

static bus_caller *bus_caller_by_pc(u64 pc) {
    for (u32 i = 0; i < g_caller_count; i++) {
        if (pc >= g_callers[i].image_start && pc < g_callers[i].image_end)
            return &g_callers[i];
    }
    return 0;
}

static int bus_rule_match(const char *service, const char *rule) {
    usize len = 0;
    while (rule[len]) len++;
    if (len && rule[len - 1] == '*') {
        usize prefix_len = len - 1;
        for (usize i = 0; i < prefix_len; i++)
            if (service[i] != rule[i]) return 0;
        return 1;
    }
    return bus_streq(service, rule);
}

static int bus_unregister_for(bus_caller *caller, int kernel_view,
                              const char *name);

/* 仅检查 manifest 规则，不产生审计日志或 panic。 */
static int bus_rule_allows(const bus_caller *caller, const char *service) {
    if (!caller || !service || !service[0]) return 0;
    if (caller->trusted) return 1;
    for (u32 i = 0; i < caller->rule_count; i++) {
        if (bus_rule_match(service, caller->rules[i])) return 1;
    }
    return 0;
}

/* count/at 是只读枚举，不得通过“序号 + fn”绕过 lookup/probe 授权。
 * 审计模式只对显式 lookup/probe 放行；枚举始终只列白名单内服务。 */
static int bus_service_visible(bus_caller *caller, int kernel_view,
                               const char *service) {
    if (kernel_view) return 1;
    return bus_rule_allows(caller, service);
}

static int bus_authorize(bus_caller *caller, int kernel_view,
                         const char *service, int probe) {
    (void)probe;
    if (!service || !service[0]) return 0;
    /* 内核显式视图不受 manifest 限制；外部默认视图找不到返回地址时
     * 必须按 unknown 处理，否则未登记驱动/跨模块跳板可绕过规则。 */
    if (!caller && kernel_view) return 1;
    if (!caller) {
        if (g_policy_mode != DKM_BUS_POLICY_ENFORCE) {
            log_warn("[BUS-AUDIT] unknown caller allowed in audit mode");
            return 1;
        }
        log_error("[BUS-AUDIT] caller=<unknown>");
        log_error("[BUS-AUDIT] service=");
        log_info(service ? service : "(null)");
        if (!g_policy_selftest_no_panic) {
            panic_full("BUS-E07 UNKNOWN CALLER",
                       "dkm_bus: external caller image is not registered", 0);
        }
        return 0;
    }
    if (bus_rule_allows(caller, service)) return 1;

    log_error("[BUS-AUDIT] caller=");
    log_info(caller->name);
    log_error("[BUS-AUDIT] service=");
    log_info(service ? service : "(null)");
    if (g_policy_mode == DKM_BUS_POLICY_ENFORCE) {
        if (!g_policy_selftest_no_panic) {
            panic_full("BUS-E07 SERVICE ACCESS DENIED",
                       "dkm_bus: caller not authorized by manifest allowed_services", 0);
        }
        return 0;
    }
    log_warn("[BUS-AUDIT] dev audit mode: allowed; add manifest rule before release");
    return 1;
}

int dkm_bus_selftest_check(const char *caller_name, const char *service, int probe) {
    bus_caller *c = bus_caller_by_name(caller_name);
    return bus_authorize(c, 0, service, probe) ? 0 : -1;
}

static void bus_selftest_service_fn(void) {
}

int dkm_bus_policy_selftest(void) {
    static const char *rules[] = { "kern.log.info", "kern.guest.*" };
    int saved_mode = (int)g_policy_mode;
    int saved_no_panic = g_policy_selftest_no_panic;
    g_policy_selftest_no_panic = 1;
    int fail_line = 0;
    bus_caller *test_ca = 0;
    bus_caller *test_cb = 0;
    u32 services_before = g_service_count;
    if (dkm_bus_register_caller("selftest-limited", (const void *)0x700000, 0x1000,
                                rules, 2, 0) < 0 ||
        dkm_bus_register_caller("selftest-trusted", (const void *)0x701000, 0x1000,
                                0, 0, 1) < 0) return __LINE__;
    g_policy_mode = DKM_BUS_POLICY_ENFORCE;
    if (dkm_bus_selftest_check("selftest-limited", "kern.log.info", 1) != 0) {
        fail_line = __LINE__; goto out;
    }
    if (dkm_bus_selftest_check("selftest-limited", "kern.guest.start", 1) != 0) {
        fail_line = __LINE__; goto out;
    }
    if (dkm_bus_selftest_check("selftest-limited", "srv.fs.fat32.write_root_file", 1) == 0) {
        fail_line = __LINE__; goto out;
    }
    if (dkm_bus_selftest_check("selftest-trusted", "srv.any.service", 1) != 0) {
        fail_line = __LINE__; goto out;
    }
    /* unknown 名称不会命中临时 caller；直接验证 enforce 下空规则拒绝。 */
    if (dkm_bus_register_caller("selftest-empty", (const void *)0x702000, 0x1000,
                                0, 0, 0) < 0 ||
        dkm_bus_selftest_check("selftest-empty", "srv.fs.fat32.read_path", 1) == 0) {
        fail_line = __LINE__; goto out;
    }
    /* NULL caller 模拟未登记镜像/无法识别的返回地址，不得享受内核豁免。 */
    if (dkm_bus_selftest_check(0, "srv.fs.fat32.read_path", 1) == 0) {
        fail_line = __LINE__; goto out;
    }
    {
        const dkm_bus_api *limited = dkm_bus_api_for_caller("selftest-limited");
        const dkm_bus_api *unknown = dkm_bus_api_for_caller("selftest-missing");
        const dkm_bus_api *kernel = dkm_bus_get_api();
        bus_caller *limited_caller = bus_caller_by_name("selftest-limited");
        u32 visible = limited->count();
        int saw_guest_start = 0;
        int saw_log_info = 0;
        int saw_denied = 0;
        if (!limited_caller || visible != 3 || kernel->count() <= visible ||
            limited->at(3) != 0 || unknown->count() != 0 || unknown->at(0) != 0) {
            fail_line = __LINE__; goto out;
        }
        for (u32 i = 0; i < visible; i++) {
            const dkm_bus_service *s = limited->at(i);
            if (!s || !s->name[0]) { fail_line = __LINE__; goto out; }
            if (bus_streq(s->name, "kern.guest.start")) saw_guest_start = 1;
            if (bus_streq(s->name, "kern.log.info")) saw_log_info = 1;
            if (!bus_rule_allows(limited_caller, s->name)) saw_denied = 1;
        }
        if (!saw_guest_start || !saw_log_info || saw_denied) {
            fail_line = __LINE__; goto out;
        }
        {
            void *fn = 0;
            u32 ver = 0;
            if (limited->probe("kern.log.info", &fn, &ver) != 0 || !fn ||
                limited->probe("kern.log.warn", &fn, &ver) == 0) {
                fail_line = __LINE__; goto out;
            }
        }
        g_policy_mode = DKM_BUS_POLICY_AUDIT;
        if (limited->count() != 3 || limited->at(3) != 0) {
            fail_line = __LINE__; goto out;
        }
        g_policy_mode = DKM_BUS_POLICY_ENFORCE;
        /* 重名登记必须失败，且不能通过第二次声明把原 caller 改成 trusted。 */
        if (dkm_bus_register_caller("selftest-limited", (const void *)0x700000,
                                    0x1000, 0, 0, 1) >= 0) {
            fail_line = __LINE__; goto out;
        }
        if (dkm_bus_selftest_check("selftest-limited", "kern.log.warn", 1) == 0 ||
            limited->count() != 3) {
            fail_line = __LINE__; goto out;
        }
    }
    /* 非 init 期注册/注销：g_current_provider 必须为空，身份只能来自持久 caller。 */
    {
        static dkm_driver_desc test_desc_a;
        static dkm_driver_desc test_desc_b;
        const dkm_bus_api *a = dkm_bus_api_for_caller("selftest-limited");
        const dkm_bus_api *b = dkm_bus_api_for_caller("selftest-empty");
        const dkm_bus_api *unknown = dkm_bus_api_for_caller("selftest-missing");
        test_ca = bus_caller_by_name("selftest-limited");
        test_cb = bus_caller_by_name("selftest-empty");
        if (!test_ca || !test_cb || !a || !b || !unknown) { fail_line = __LINE__; goto out; }
        test_ca->desc = &test_desc_a;
        test_cb->desc = &test_desc_b;
        g_current_provider = 0;
        if (a->register_service("kern.illegal", 1, (void *)bus_selftest_service_fn) == 0) {
            fail_line = __LINE__; goto out;
        }
        if (a->register_service("srv.selftest.provider", 1, (void *)bus_selftest_service_fn) != 0) {
            fail_line = __LINE__; goto out;
        }
        if (b->unregister_service("srv.selftest.provider") == 0) {
            fail_line = __LINE__; goto out;
        }
        if (a->unregister_service("srv.selftest.provider") != 0) {
            fail_line = __LINE__; goto out;
        }
        test_desc_a.flags = DKM_F_NO_UNLOAD;
        if (a->register_service("srv.selftest.permanent", 1, (void *)bus_selftest_service_fn) != 0 ||
            a->unregister_service("srv.selftest.permanent") == 0) {
            fail_line = __LINE__; goto out;
        }
        test_desc_a.flags = 0;
        test_ca->desc = 0;
        test_cb->desc = 0;
        if (unknown->register_service("srv.unknown", 1, (void *)bus_selftest_service_fn) == 0 ||
            unknown->unregister_service("srv.unknown") == 0) {
            fail_line = __LINE__; goto out;
        }
    }
out:
    /* 失败分支也不能留下测试服务或栈/静态 desc 悬垂引用。 */
    if (bus_find("srv.selftest.provider") >= 0)
        bus_unregister_for(0, 1, "srv.selftest.provider");
    if (bus_find("srv.selftest.permanent") >= 0) {
        int idx = bus_find("srv.selftest.permanent");
        if (idx >= 0) {
            /* 仅清理本轮自测项：解除 permanent 与测试 desc 归属后由 kernel 移除。 */
            g_services[idx].flags = 0;
            g_services[idx].provider = 0;
        }
        bus_unregister_for(0, 1, "srv.selftest.permanent");
    }
    if (test_ca) test_ca->desc = 0;
    if (test_cb) test_cb->desc = 0;
    g_current_provider = 0;
    if (fail_line == 0 &&
        (g_service_count != services_before ||
         bus_find("srv.selftest.provider") >= 0 ||
         bus_find("srv.selftest.permanent") >= 0)) {
        fail_line = __LINE__;
    }
    g_policy_selftest_no_panic = saved_no_panic;
    g_policy_mode = (u32)saved_mode;
    log_hex64("[BUS] policy selftest fail_line=", (u64)(i64)fail_line);
    return fail_line;
}

/* ---- 总线原语（BUS-E 全部 panic，零降级；仅策略自测可收集错误） ---- */

static int bus_violation(const char *symbol, const char *msg) {
    if (!g_policy_selftest_no_panic) panic_full(symbol, msg, 0);
    return -1;
}

static int bus_register_for(bus_caller *caller, int kernel_view,
                            const char *name, u32 version, void *fn) {
    const dkm_driver_desc *provider_desc = kernel_view ? 0
        : (caller ? caller->desc : 0);
    if (!kernel_view && !provider_desc) {
        return bus_violation("BUS-E09 UNIDENTIFIED CALLER",
                             "dkm_bus: external register requires a registered active caller");
    }
    if (g_bus_frozen) {
        panic_full("BUS-E06 BUS FROZEN",
                   "dkm_bus: service registration after the bus was frozen for the AP guest runner", 0);
        return -1;
    }
    if (!name || !fn || !name[0]) {
        panic_full("BUS-E01 INVALID SERVICE NAME",
                   "dkm_bus: null/empty service name or fn", 0);
        return -1;
    }
    usize len = 0;
    while (name[len]) {
        if (len >= DKM_BUS_MAX_NAME) {
            log_error("[BUS] name too long: ");
            log_info(name);
            panic_full("BUS-E01 INVALID SERVICE NAME",
                       "dkm_bus: service name exceeds DKM_BUS_MAX_NAME", 0);
            return -1;
        }
        len++;
    }
    int is_kern = bus_prefix_of(name, "kern.");
    int is_srv  = bus_prefix_of(name, "srv.");
    if (!is_kern && !is_srv) {
        log_error("[BUS] name without namespace prefix: ");
        log_info(name);
        panic_full("BUS-E01 INVALID SERVICE NAME",
                   "dkm_bus: service name must start with kern. or srv.", 0);
        return -1;
    }
    if (is_kern && !kernel_view) {
        log_error("[BUS] module tried to register kern.*: ");
        log_info(name);
        return bus_violation("BUS-E01 INVALID SERVICE NAME",
                             "dkm_bus: only the kernel may register kern.* services");
    }
    if (is_srv && kernel_view) {
        log_error("[BUS] kernel tried to register srv.*: ");
        log_info(name);
        panic_full("BUS-E01 INVALID SERVICE NAME",
                   "dkm_bus: kernel services must use the kern.* namespace", 0);
        return -1;
    }
    if (bus_find(name) >= 0) {
        log_error("[BUS] duplicate service: ");
        log_info(name);
        panic_full("BUS-E02 DUPLICATE SERVICE",
                   "dkm_bus: service name already registered", 0);
        return -1;
    }
    if (g_service_count >= DKM_BUS_MAX_SERVICES) {
        panic_full("BUS-E03 SERVICE TABLE FULL",
                   "dkm_bus: g_services overflow (DKM_BUS_MAX_SERVICES)", 0);
        return -1;
    }

    dkm_bus_service *s = &g_services[g_service_count];
    for (usize i = 0; i < len; i++) s->name[i] = name[i];
    s->name[len] = 0;
    s->version = version;
    s->fn = fn;
    /* 存 desc 而非 handle：loader 的 handle 是栈局部（init 返回即悬垂），
     * desc 在驱动镜像内存里持久；注销校验按 desc 指针判身份。 */
    s->provider = provider_desc;
    if (is_kern) {
        s->flags = DKM_BUS_F_KERNEL;
    } else if (provider_desc && (provider_desc->flags & DKM_F_NO_UNLOAD)) {
        s->flags = DKM_BUS_F_NO_UNLOAD;
    } else {
        s->flags = 0;
    }
    g_service_count++;

    log_info("[BUS] service registered: ");
    log_info(name);
    return 0;
}

static int bus_unregister_for(bus_caller *caller, int kernel_view,
                              const char *name) {
    const dkm_driver_desc *provider_desc = kernel_view ? 0
        : (caller ? caller->desc : 0);
    if (!kernel_view && !provider_desc) {
        return bus_violation("BUS-E09 UNIDENTIFIED CALLER",
                             "dkm_bus: external unregister requires a registered active caller");
    }
    int idx = name ? bus_find(name) : -1;
    if (idx < 0) {
        log_error("[BUS] unregister unknown service: ");
        log_info(name ? name : "(null)");
        return bus_violation("BUS-E05 UNREGISTER VIOLATION",
                             "dkm_bus: unregister of unknown service");
    }
    dkm_bus_service *s = &g_services[idx];
    if (s->flags & (DKM_BUS_F_KERNEL | DKM_BUS_F_NO_UNLOAD)) {
        log_error("[BUS] unregister of permanent service: ");
        log_info(name);
        return bus_violation("BUS-E05 UNREGISTER VIOLATION",
                             "dkm_bus: F_KERNEL/F_NO_UNLOAD service cannot be unregistered");
    }
    if (s->provider != provider_desc) {
        log_error("[BUS] unregister by non-provider: ");
        log_info(name);
        return bus_violation("BUS-E05 UNREGISTER VIOLATION",
                             "dkm_bus: only the provider may unregister its service");
    }
    /* 紧缩（顺序无关紧要，表小） */
    for (u32 i = (u32)idx; i + 1 < g_service_count; i++) {
        g_services[i] = g_services[i + 1];
    }
    g_service_count--;
    log_info("[BUS] service unregistered: ");
    log_info(name);
    return 0;
}

static int bus_lookup_for(bus_caller *caller, int kernel_view,
                          const char *name, void **out_fn, u32 *out_version) {
    if (!bus_authorize(caller, kernel_view, name, 0)) return -1;
    int idx = name ? bus_find(name) : -1;
    if (idx < 0) {
        log_error("[BUS] lookup miss: ");
        log_info(name ? name : "(null)");
        panic_full("BUS-E04 LOOKUP MISS",
                   "dkm_bus: required service not registered (hard dependency)", 0);
        return -1;
    }
    if (out_fn) *out_fn = g_services[idx].fn;
    if (out_version) *out_version = g_services[idx].version;
    return 0;
}

static int bus_probe_for(bus_caller *caller, int kernel_view,
                         const char *name, void **out_fn, u32 *out_version) {
    if (!bus_authorize(caller, kernel_view, name, 1)) return -1;
    int idx = name ? bus_find(name) : -1;
    if (idx < 0) return -1;
    if (out_fn) *out_fn = g_services[idx].fn;
    if (out_version) *out_version = g_services[idx].version;
    return 0;
}

static u32 bus_count_for(bus_caller *caller, int kernel_view) {
    u32 visible = 0;
    for (u32 i = 0; i < g_service_count; i++) {
        if (bus_service_visible(caller, kernel_view, g_services[i].name))
            visible++;
    }
    return visible;
}

static const dkm_bus_service *bus_at_for(bus_caller *caller, int kernel_view,
                                         u32 index) {
    for (u32 i = 0; i < g_service_count; i++) {
        if (!bus_service_visible(caller, kernel_view, g_services[i].name))
            continue;
        if (index == 0) return &g_services[i];
        index--;
    }
    return 0;
}

static int bus_lookup_impl(const char *name, void **out_fn, u32 *out_version) {
    bus_caller *caller = bus_caller_by_pc((u64)__builtin_return_address(0));
    if (!caller && g_current_provider) caller = bus_caller_by_name(g_current_provider->desc->name);
    return bus_lookup_for(caller, 0, name, out_fn, out_version);
}

static int bus_probe_impl(const char *name, void **out_fn, u32 *out_version) {
    bus_caller *caller = bus_caller_by_pc((u64)__builtin_return_address(0));
    if (!caller && g_current_provider) caller = bus_caller_by_name(g_current_provider->desc->name);
    return bus_probe_for(caller, 0, name, out_fn, out_version);
}

/* 每个 caller 一组无 cookie thunk，保持 dkm_bus_api 的函数指针 ABI。 */
#define BUS_CALLER_THUNK(n) \
    static int bus_lookup_##n(const char *name, void **fn, u32 *ver) { \
        return bus_lookup_for(&g_callers[n], 0, name, fn, ver); \
    } \
    static int bus_probe_##n(const char *name, void **fn, u32 *ver) { \
        return bus_probe_for(&g_callers[n], 0, name, fn, ver); \
    } \
    static int bus_register_##n(const char *name, u32 ver, void *fn) { \
        return bus_register_for(&g_callers[n], 0, name, ver, fn); \
    } \
    static int bus_unregister_##n(const char *name) { \
        return bus_unregister_for(&g_callers[n], 0, name); \
    } \
    static u32 bus_count_##n(void) { \
        return bus_count_for(&g_callers[n], 0); \
    } \
    static const dkm_bus_service *bus_at_##n(u32 index) { \
        return bus_at_for(&g_callers[n], 0, index); \
    }
BUS_CALLER_THUNK(0)  BUS_CALLER_THUNK(1)  BUS_CALLER_THUNK(2)  BUS_CALLER_THUNK(3)
BUS_CALLER_THUNK(4)  BUS_CALLER_THUNK(5)  BUS_CALLER_THUNK(6)  BUS_CALLER_THUNK(7)
BUS_CALLER_THUNK(8)  BUS_CALLER_THUNK(9)  BUS_CALLER_THUNK(10) BUS_CALLER_THUNK(11)
BUS_CALLER_THUNK(12) BUS_CALLER_THUNK(13) BUS_CALLER_THUNK(14) BUS_CALLER_THUNK(15)
BUS_CALLER_THUNK(16) BUS_CALLER_THUNK(17) BUS_CALLER_THUNK(18) BUS_CALLER_THUNK(19)
BUS_CALLER_THUNK(20) BUS_CALLER_THUNK(21) BUS_CALLER_THUNK(22) BUS_CALLER_THUNK(23)
BUS_CALLER_THUNK(24) BUS_CALLER_THUNK(25) BUS_CALLER_THUNK(26) BUS_CALLER_THUNK(27)
BUS_CALLER_THUNK(28) BUS_CALLER_THUNK(29) BUS_CALLER_THUNK(30) BUS_CALLER_THUNK(31)
BUS_CALLER_THUNK(32) BUS_CALLER_THUNK(33) BUS_CALLER_THUNK(34) BUS_CALLER_THUNK(35)
BUS_CALLER_THUNK(36) BUS_CALLER_THUNK(37) BUS_CALLER_THUNK(38) BUS_CALLER_THUNK(39)
BUS_CALLER_THUNK(40) BUS_CALLER_THUNK(41) BUS_CALLER_THUNK(42) BUS_CALLER_THUNK(43)
BUS_CALLER_THUNK(44) BUS_CALLER_THUNK(45) BUS_CALLER_THUNK(46) BUS_CALLER_THUNK(47)
#undef BUS_CALLER_THUNK

typedef int (*bus_lookup_fn)(const char *, void **, u32 *);
static const bus_lookup_fn g_lookup_thunks[DKM_BUS_MAX_CALLERS] = {
    bus_lookup_0,bus_lookup_1,bus_lookup_2,bus_lookup_3,bus_lookup_4,bus_lookup_5,bus_lookup_6,bus_lookup_7,
    bus_lookup_8,bus_lookup_9,bus_lookup_10,bus_lookup_11,bus_lookup_12,bus_lookup_13,bus_lookup_14,bus_lookup_15,
    bus_lookup_16,bus_lookup_17,bus_lookup_18,bus_lookup_19,bus_lookup_20,bus_lookup_21,bus_lookup_22,bus_lookup_23,
    bus_lookup_24,bus_lookup_25,bus_lookup_26,bus_lookup_27,bus_lookup_28,bus_lookup_29,bus_lookup_30,bus_lookup_31,
    bus_lookup_32,bus_lookup_33,bus_lookup_34,bus_lookup_35,bus_lookup_36,bus_lookup_37,bus_lookup_38,bus_lookup_39,
    bus_lookup_40,bus_lookup_41,bus_lookup_42,bus_lookup_43,bus_lookup_44,bus_lookup_45,bus_lookup_46,bus_lookup_47
};
typedef int (*bus_register_fn)(const char *, u32, void *);
typedef int (*bus_unregister_fn)(const char *);
#define BUS_REGISTER_THUNK(n) bus_register_##n,
static const bus_register_fn g_register_thunks[DKM_BUS_MAX_CALLERS] = {
    BUS_REGISTER_THUNK(0)  BUS_REGISTER_THUNK(1)  BUS_REGISTER_THUNK(2)  BUS_REGISTER_THUNK(3)
    BUS_REGISTER_THUNK(4)  BUS_REGISTER_THUNK(5)  BUS_REGISTER_THUNK(6)  BUS_REGISTER_THUNK(7)
    BUS_REGISTER_THUNK(8)  BUS_REGISTER_THUNK(9)  BUS_REGISTER_THUNK(10) BUS_REGISTER_THUNK(11)
    BUS_REGISTER_THUNK(12) BUS_REGISTER_THUNK(13) BUS_REGISTER_THUNK(14) BUS_REGISTER_THUNK(15)
    BUS_REGISTER_THUNK(16) BUS_REGISTER_THUNK(17) BUS_REGISTER_THUNK(18) BUS_REGISTER_THUNK(19)
    BUS_REGISTER_THUNK(20) BUS_REGISTER_THUNK(21) BUS_REGISTER_THUNK(22) BUS_REGISTER_THUNK(23)
    BUS_REGISTER_THUNK(24) BUS_REGISTER_THUNK(25) BUS_REGISTER_THUNK(26) BUS_REGISTER_THUNK(27)
    BUS_REGISTER_THUNK(28) BUS_REGISTER_THUNK(29) BUS_REGISTER_THUNK(30) BUS_REGISTER_THUNK(31)
    BUS_REGISTER_THUNK(32) BUS_REGISTER_THUNK(33) BUS_REGISTER_THUNK(34) BUS_REGISTER_THUNK(35)
    BUS_REGISTER_THUNK(36) BUS_REGISTER_THUNK(37) BUS_REGISTER_THUNK(38) BUS_REGISTER_THUNK(39)
    BUS_REGISTER_THUNK(40) BUS_REGISTER_THUNK(41) BUS_REGISTER_THUNK(42) BUS_REGISTER_THUNK(43)
    BUS_REGISTER_THUNK(44) BUS_REGISTER_THUNK(45) BUS_REGISTER_THUNK(46) BUS_REGISTER_THUNK(47)
};
#undef BUS_REGISTER_THUNK
#define BUS_UNREGISTER_THUNK(n) bus_unregister_##n,
static const bus_unregister_fn g_unregister_thunks[DKM_BUS_MAX_CALLERS] = {
    BUS_UNREGISTER_THUNK(0)  BUS_UNREGISTER_THUNK(1)  BUS_UNREGISTER_THUNK(2)  BUS_UNREGISTER_THUNK(3)
    BUS_UNREGISTER_THUNK(4)  BUS_UNREGISTER_THUNK(5)  BUS_UNREGISTER_THUNK(6)  BUS_UNREGISTER_THUNK(7)
    BUS_UNREGISTER_THUNK(8)  BUS_UNREGISTER_THUNK(9)  BUS_UNREGISTER_THUNK(10) BUS_UNREGISTER_THUNK(11)
    BUS_UNREGISTER_THUNK(12) BUS_UNREGISTER_THUNK(13) BUS_UNREGISTER_THUNK(14) BUS_UNREGISTER_THUNK(15)
    BUS_UNREGISTER_THUNK(16) BUS_UNREGISTER_THUNK(17) BUS_UNREGISTER_THUNK(18) BUS_UNREGISTER_THUNK(19)
    BUS_UNREGISTER_THUNK(20) BUS_UNREGISTER_THUNK(21) BUS_UNREGISTER_THUNK(22) BUS_UNREGISTER_THUNK(23)
    BUS_UNREGISTER_THUNK(24) BUS_UNREGISTER_THUNK(25) BUS_UNREGISTER_THUNK(26) BUS_UNREGISTER_THUNK(27)
    BUS_UNREGISTER_THUNK(28) BUS_UNREGISTER_THUNK(29) BUS_UNREGISTER_THUNK(30) BUS_UNREGISTER_THUNK(31)
    BUS_UNREGISTER_THUNK(32) BUS_UNREGISTER_THUNK(33) BUS_UNREGISTER_THUNK(34) BUS_UNREGISTER_THUNK(35)
    BUS_UNREGISTER_THUNK(36) BUS_UNREGISTER_THUNK(37) BUS_UNREGISTER_THUNK(38) BUS_UNREGISTER_THUNK(39)
    BUS_UNREGISTER_THUNK(40) BUS_UNREGISTER_THUNK(41) BUS_UNREGISTER_THUNK(42) BUS_UNREGISTER_THUNK(43)
    BUS_UNREGISTER_THUNK(44) BUS_UNREGISTER_THUNK(45) BUS_UNREGISTER_THUNK(46) BUS_UNREGISTER_THUNK(47)
};
#undef BUS_UNREGISTER_THUNK
static const bus_lookup_fn g_probe_thunks[DKM_BUS_MAX_CALLERS] = {
    bus_probe_0,bus_probe_1,bus_probe_2,bus_probe_3,bus_probe_4,bus_probe_5,bus_probe_6,bus_probe_7,
    bus_probe_8,bus_probe_9,bus_probe_10,bus_probe_11,bus_probe_12,bus_probe_13,bus_probe_14,bus_probe_15,
    bus_probe_16,bus_probe_17,bus_probe_18,bus_probe_19,bus_probe_20,bus_probe_21,bus_probe_22,bus_probe_23,
    bus_probe_24,bus_probe_25,bus_probe_26,bus_probe_27,bus_probe_28,bus_probe_29,bus_probe_30,bus_probe_31,
    bus_probe_32,bus_probe_33,bus_probe_34,bus_probe_35,bus_probe_36,bus_probe_37,bus_probe_38,bus_probe_39,
    bus_probe_40,bus_probe_41,bus_probe_42,bus_probe_43,bus_probe_44,bus_probe_45,bus_probe_46,bus_probe_47
};
typedef u32 (*bus_count_fn)(void);
typedef const dkm_bus_service *(*bus_at_fn)(u32 index);
#define BUS_COUNT_THUNK(n) bus_count_##n,
static const bus_count_fn g_count_thunks[DKM_BUS_MAX_CALLERS] = {
    BUS_COUNT_THUNK(0)  BUS_COUNT_THUNK(1)  BUS_COUNT_THUNK(2)  BUS_COUNT_THUNK(3)
    BUS_COUNT_THUNK(4)  BUS_COUNT_THUNK(5)  BUS_COUNT_THUNK(6)  BUS_COUNT_THUNK(7)
    BUS_COUNT_THUNK(8)  BUS_COUNT_THUNK(9)  BUS_COUNT_THUNK(10) BUS_COUNT_THUNK(11)
    BUS_COUNT_THUNK(12) BUS_COUNT_THUNK(13) BUS_COUNT_THUNK(14) BUS_COUNT_THUNK(15)
    BUS_COUNT_THUNK(16) BUS_COUNT_THUNK(17) BUS_COUNT_THUNK(18) BUS_COUNT_THUNK(19)
    BUS_COUNT_THUNK(20) BUS_COUNT_THUNK(21) BUS_COUNT_THUNK(22) BUS_COUNT_THUNK(23)
    BUS_COUNT_THUNK(24) BUS_COUNT_THUNK(25) BUS_COUNT_THUNK(26) BUS_COUNT_THUNK(27)
    BUS_COUNT_THUNK(28) BUS_COUNT_THUNK(29) BUS_COUNT_THUNK(30) BUS_COUNT_THUNK(31)
    BUS_COUNT_THUNK(32) BUS_COUNT_THUNK(33) BUS_COUNT_THUNK(34) BUS_COUNT_THUNK(35)
    BUS_COUNT_THUNK(36) BUS_COUNT_THUNK(37) BUS_COUNT_THUNK(38) BUS_COUNT_THUNK(39)
    BUS_COUNT_THUNK(40) BUS_COUNT_THUNK(41) BUS_COUNT_THUNK(42) BUS_COUNT_THUNK(43)
    BUS_COUNT_THUNK(44) BUS_COUNT_THUNK(45) BUS_COUNT_THUNK(46) BUS_COUNT_THUNK(47)
};
#undef BUS_COUNT_THUNK
#define BUS_AT_THUNK(n) bus_at_##n,
static const bus_at_fn g_at_thunks[DKM_BUS_MAX_CALLERS] = {
    BUS_AT_THUNK(0)  BUS_AT_THUNK(1)  BUS_AT_THUNK(2)  BUS_AT_THUNK(3)
    BUS_AT_THUNK(4)  BUS_AT_THUNK(5)  BUS_AT_THUNK(6)  BUS_AT_THUNK(7)
    BUS_AT_THUNK(8)  BUS_AT_THUNK(9)  BUS_AT_THUNK(10) BUS_AT_THUNK(11)
    BUS_AT_THUNK(12) BUS_AT_THUNK(13) BUS_AT_THUNK(14) BUS_AT_THUNK(15)
    BUS_AT_THUNK(16) BUS_AT_THUNK(17) BUS_AT_THUNK(18) BUS_AT_THUNK(19)
    BUS_AT_THUNK(20) BUS_AT_THUNK(21) BUS_AT_THUNK(22) BUS_AT_THUNK(23)
    BUS_AT_THUNK(24) BUS_AT_THUNK(25) BUS_AT_THUNK(26) BUS_AT_THUNK(27)
    BUS_AT_THUNK(28) BUS_AT_THUNK(29) BUS_AT_THUNK(30) BUS_AT_THUNK(31)
    BUS_AT_THUNK(32) BUS_AT_THUNK(33) BUS_AT_THUNK(34) BUS_AT_THUNK(35)
    BUS_AT_THUNK(36) BUS_AT_THUNK(37) BUS_AT_THUNK(38) BUS_AT_THUNK(39)
    BUS_AT_THUNK(40) BUS_AT_THUNK(41) BUS_AT_THUNK(42) BUS_AT_THUNK(43)
    BUS_AT_THUNK(44) BUS_AT_THUNK(45) BUS_AT_THUNK(46) BUS_AT_THUNK(47)
};
#undef BUS_AT_THUNK

static u32 bus_count_kernel(void) {
    return bus_count_for(0, 1);
}

static const dkm_bus_service *bus_at_kernel(u32 index) {
    return bus_at_for(0, 1, index);
}

static u32 bus_count_unknown(void) {
    return 0;
}

static const dkm_bus_service *bus_at_unknown(u32 index) {
    (void)index;
    return 0;
}

static int bus_lookup_kernel(const char *name, void **fn, u32 *ver) {
    return bus_lookup_for(0, 1, name, fn, ver);
}

static int bus_probe_kernel(const char *name, void **fn, u32 *ver) {
    return bus_probe_for(0, 1, name, fn, ver);
}

static int bus_register_kernel(const char *name, u32 version, void *fn) {
    return bus_register_for(0, 1, name, version, fn);
}

static int bus_unregister_kernel(const char *name) {
    return bus_unregister_for(0, 1, name);
}

static int bus_register_unknown(const char *name, u32 version, void *fn) {
    (void)name; (void)version; (void)fn;
    return bus_register_for(0, 0, name, version, fn);
}

static int bus_unregister_unknown(const char *name) {
    return bus_unregister_for(0, 0, name);
}

static const dkm_bus_api g_bus_api = {
    .magic = DKM_BUS_MAGIC,
    .version = DKM_BUS_VERSION,
    .register_service = bus_register_kernel,
    .unregister_service = bus_unregister_kernel,
    .lookup = bus_lookup_kernel,
    .probe = bus_probe_kernel,
    .count = bus_count_kernel,
    .at = bus_at_kernel,
};

const dkm_bus_api *dkm_bus_get_api(void) {
    return &g_bus_api;
}

static void bus_init_unknown_api(void) {
    g_unknown_api.magic = DKM_BUS_MAGIC;
    g_unknown_api.version = DKM_BUS_VERSION;
    g_unknown_api.register_service = bus_register_unknown;
    g_unknown_api.unregister_service = bus_unregister_unknown;
    g_unknown_api.lookup = bus_lookup_impl;
    g_unknown_api.probe = bus_probe_impl;
    g_unknown_api.count = bus_count_unknown;
    g_unknown_api.at = bus_at_unknown;
}

void dkm_bus_set_policy_mode(u32 mode) {
    if (mode == DKM_BUS_POLICY_AUDIT || mode == DKM_BUS_POLICY_ENFORCE)
        g_policy_mode = mode;
}

int dkm_bus_register_caller(const char *name, const void *image, u64 image_size,
                           const char *const *rules, u32 rule_count, int trusted) {
    if (!name || !name[0] || g_caller_count >= DKM_BUS_MAX_CALLERS) return -1;
    /* 重名镜像不得复用首个 caller 的 trusted/rules/私有 API。 */
    if (bus_caller_by_name(name)) return -2;
    u32 idx = g_caller_count++;
    bus_caller *c = &g_callers[idx];
    for (u32 i = 0; i + 1 < sizeof(c->name) && name[i]; i++) c->name[i] = name[i];
    c->image_start = (u64)image;
    c->image_end = (u64)image + image_size;
    c->trusted = trusted ? 1u : 0u;
    c->desc = 0;
    c->rule_count = 0;
    for (u32 i = 0; i < rule_count && i < DKM_BUS_MAX_RULES && rules && rules[i]; i++) {
        u32 j = 0;
        while (j + 1 < DKM_BUS_RULE_LEN && rules[i][j]) {
            c->rules[i][j] = rules[i][j];
            j++;
        }
        c->rules[i][j] = 0;
        c->rule_count++;
    }

    c->api.magic = DKM_BUS_MAGIC;
    c->api.version = DKM_BUS_VERSION;
    c->api.register_service = g_register_thunks[idx];
    c->api.unregister_service = g_unregister_thunks[idx];
    c->api.lookup = g_lookup_thunks[idx];
    c->api.probe = g_probe_thunks[idx];
    c->api.count = g_count_thunks[idx];
    c->api.at = g_at_thunks[idx];
    return (int)idx;
}

const dkm_bus_api *dkm_bus_api_for_caller(const char *name) {
    bus_caller *c = bus_caller_by_name(name);
    /* 未登记调用者绝不能拿到无身份的内核全局视图；其所有 lookup/probe
     * 都走 unknown 拒绝路径（审计模式仍可观察）。 */
    return c ? &c->api : &g_unknown_api;
}

const dkm_kernel_api *dkm_kernel_api_for_caller(const char *name, const dkm_kernel_api *base) {
    bus_caller *c = bus_caller_by_name(name);
    if (!base) return base;
    if (!c) {
        g_unknown_kernel_api = *base;
        g_unknown_kernel_api.bus = &g_unknown_api;
        return &g_unknown_kernel_api;
    }
    c->kernel_api = *base;
    c->kernel_api.bus = &c->api;
    return &c->kernel_api;
}

void dkm_bus_set_current_provider(struct dkm_driver_handle *h) {
    g_current_provider = h;
    if (h && h->desc) {
        bus_caller *c = bus_caller_by_name(h->desc->name);
        if (c) c->desc = h->desc;
    }
}

int dkm_bus_prefix_registered(const char *prefix) {
    if (!prefix) return 0;
    usize len = 0;
    while (prefix[len]) len++;
    for (u32 i = 0; i < g_service_count; i++) {
        const char *n = g_services[i].name;
        if (bus_streq(n, prefix)) return 1;
        /* 前缀命中：n == "prefix.xxx" */
        if (bus_prefix_of(n, prefix) && n[len] == '.') return 1;
    }
    return 0;
}

/* ===================================================================
 *  kern.* 播种
 *
 *  kapi 14 条（log.* dma/irq/mm/apic/drr/utrw）以 kern. 前缀重新播种
 *  （旧无前缀 kapi 名冻结不动，兼容层）；另加 block/pe/lxc/probe/config/
 *  load_by_name。dsk_boot_context.reserved[] 的逐槽替代服务（srv.*）随
 *  P2-P4 各模块落地注册，本表不抢跑。
 *  kern.probe.info 随 P4b（shell 消费方）落地；kern.bootlog.milestone
 *  随 P2（fat32.drv 实装）落地。
 * =================================================================== */

static void bus_kern_panic(const char *msg) {
    panic_full("DKM-PANIC", msg, 0);
}

static int bus_kern_load_by_name(const char *name) {
    /* P3 接线后带 FUCK cfg 过滤；当前调用方（内部）走 manifest 语义。 */
    dsm_load_named(0, name);
    return 0;
}

static const char *bus_kern_config_get(const char *section, const char *key) {
    const ini_config *cfg = utsm_boot_cfg_get();
    if (!cfg) return 0;
    return ini_get(cfg, section, key);
}

static int bus_seed(const char *name, void *fn) {
    return bus_register_kernel(name, 1u, fn);
}

void dkm_bus_init(void) {
    static int s_inited = 0;
    if (s_inited) return;
    s_inited = 1;

    g_service_count = 0;
    g_current_provider = 0;
    bus_init_unknown_api();

    /* log（kapi 4 条迁移） */
    bus_seed("kern.log.info",  (void *)log_info);
    bus_seed("kern.log.warn",  (void *)log_warn);
    bus_seed("kern.log.error", (void *)log_error);
    bus_seed("kern.log.panic", (void *)bus_kern_panic);
    /* dma / irq / mm / apic（kapi 迁移 + P6 真 IRQ 输入新增 unmask/mask） */
    bus_seed("kern.dma.alloc_pages", (void *)dma_alloc_pages);
    bus_seed("kern.irq.register",    (void *)irq_register);
    bus_seed("kern.irq.vector_alloc", (void *)irq_vector_alloc);
    bus_seed("kern.irq.vector_free",  (void *)irq_vector_free);
    bus_seed("kern.irq.unmask", (void *)pic_irq_unmask);
    bus_seed("kern.irq.mask",   (void *)pic_irq_mask);
    bus_seed("kern.mm.map_mmio",   (void *)mm_map_mmio);
    bus_seed("kern.mm.unmap_mmio", (void *)mm_unmap_mmio);
    bus_seed("kern.apic.register_eoi", (void *)idt_register_apic_eoi);
    /* drr / utrw（kapi 迁移） */
    bus_seed("kern.drr.snapshot_dirty", (void *)drr_ckpt_snapshot_dirty);
    bus_seed("kern.drr.rollback_pages", (void *)drr_rollback_pages);
    bus_seed("kern.drr.rollback_segment", (void *)drr_rollback_segment);  /* R4 */
    bus_seed("kern.drr.rollback_system",  (void *)drr_rollback_system);   /* R4 */
    bus_seed("kern.utrw.debug_dump",    (void *)utrw_debug_dump_page);
    /* block registry 前端（替代 desktop 的 api+0xA8 裸偏移读） */
    {
        const dkm_block_api *b = block_get_api();
        bus_seed("kern.block.read",  (void *)b->read);
        bus_seed("kern.block.write", (void *)b->write);
    }
    /* PE / Linux 兼容层服务（替代 reserved[4]/reserved[5]） */
    bus_seed("kern.pe.service",  (void *)pe_get_service);
    bus_seed("kern.lxc.service", (void *)linux_compat_get_service);
    /* 双 guest 后台装载：AP 运行器 + 桌面进度横幅 */
    bus_seed("kern.guest.start",    (void *)guest_runner_start);
    bus_seed("kern.guest.progress", (void *)guest_progress_get);
    /* Probe 缓冲描述（替代 reserved[6]；P4b shell $probe 消费） */
    bus_seed("kern.probe.info",  (void *)utsm_probe_info_get);
    /* 按名加载（session.drv 的排序拉手，P3 接 FUCK 过滤） */
    bus_seed("kern.dkm.load_by_name", (void *)bus_kern_load_by_name);
    /* FUCK 配置只读访问（替代 reserved[] 内散落的配置回传） */
    bus_seed("kern.config.get", (void *)bus_kern_config_get);
    /* ZT5 guest 子系统状态（srv.zts.guest.status / shell zts guest 消费） */
    bus_seed("kern.zt5.status", (void *)zt5_status_text);

    log_info("[BUS] ready services=");
    log_hex64("[BUS] count=", g_service_count);
}
