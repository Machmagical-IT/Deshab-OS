#include <utsm/vm_machine.h>
#include <utsm/panic.h>
#include <utsm/log.h>
#include <utsm/smp.h>
#include <utsm/vmx.h>
#include <ipc_proto.h>

static struct vm_machine g_machines[VM_MACHINE_MAX];
static u32 g_machine_count;
static struct vm_machine *g_active_machine;
static struct vm_vcpu *g_active_vcpu;
static u32 g_machine_owner_cpu;
static int g_machine_owner_set;
static struct vmexit_guest_regs g_fallback_regs;
static u64 g_fallback_u64;
static int g_fallback_int;
volatile struct vmexit_guest_regs *g_active_guest_regs = &g_fallback_regs;
volatile u64 *g_active_saved_host_rsp = &g_fallback_u64;
volatile u64 *g_active_saved_return_rip = &g_fallback_u64;
volatile u64 *g_active_last_exit_reason = &g_fallback_u64;
volatile int *g_active_guest_terminated = &g_fallback_int;
volatile int *g_active_launch_pending = &g_fallback_int;

static void zero_bytes(void *ptr, usize size) {
    u8 *p = (u8 *)ptr;
    for (usize i = 0; i < size; i++) p[i] = 0;
}

/* ===== Guest 文件 hypercall 的每 VM 8.3 白名单 ===== */

static int vm_file_char_valid(u8 c) {
    if (c >= 'a' && c <= 'z') return 1;
    if (c >= 'A' && c <= 'Z') return 1;
    if (c >= '0' && c <= '9') return 1;
    /* FAT 短名允许的标点；不含 '.'、空格、斜杠、反斜杠、冒号和通配符。 */
    switch (c) {
    case '!': case '#': case '$': case '%': case '&': case '\'':
    case '(': case ')': case '-': case '@': case '^': case '_':
    case '`': case '{': case '}': case '~':
        return 1;
    default:
        return 0;
    }
}

static char vm_file_upper(char c) {
    if (c >= 'a' && c <= 'z') return (char)(c - ('a' - 'A'));
    return c;
}

int vm_file_name_normalize(const char *name, char out11[VM_FILE_NAME_11]) {
    if (!name || !out11) return -1;

    int len = 0;
    int dot = -1;
    while (len < 13 && name[len] != '\0') {
        char c = name[len];
        if (c == '.') {
            if (dot >= 0) return -1;   /* 多点、"."、".." 均拒绝 */
            dot = len;
        } else if (!vm_file_char_valid((u8)c)) {
            return -1;                /* 分隔符、控制字符、空格、非 ASCII 等 */
        }
        len++;
    }
    if (len == 0 || len >= 13 || name[len] != '\0') return -1;

    int base_len = (dot >= 0) ? dot : len;
    int ext_len = (dot >= 0) ? len - dot - 1 : 0;
    if (base_len < 1 || base_len > 8 || ext_len > 3) return -1;
    if (dot == 0 || (dot >= 0 && ext_len == 0)) return -1;

    char normalized[VM_FILE_NAME_11];
    for (int i = 0; i < VM_FILE_NAME_11; i++) normalized[i] = ' ';
    for (int i = 0; i < base_len; i++) {
        if (i == dot) return -1;
        normalized[i] = vm_file_upper(name[i]);
    }
    if (dot >= 0) {
        for (int i = 0; i < ext_len; i++)
            normalized[8 + i] = vm_file_upper(name[dot + 1 + i]);
    }
    for (int i = 0; i < VM_FILE_NAME_11; i++) out11[i] = normalized[i];
    return 0;
}

int vm_file_name_normalize_buffer(const char *buf, u32 buf_len,
                                  char out11[VM_FILE_NAME_11]) {
    if (!buf || !out11 || buf_len != 64) return -1;

    u32 nul = buf_len;
    for (u32 i = 0; i < buf_len; i++) {
        if (buf[i] == '\0') {
            nul = i;
            break;
        }
    }
    if (nul == buf_len) return -1;
    /* 定长 guest 缓冲中首个 NUL 后不得藏有非零路径分量。 */
    for (u32 i = nul + 1; i < buf_len; i++) {
        if (buf[i] != '\0') return -1;
    }
    return vm_file_name_normalize(buf, out11);
}

static int vm_file_policy_valid(const struct vm_file_policy *policy) {
    return policy && (policy->enforce == 0 || policy->enforce == 1) &&
           (policy->allow_write == 0 || policy->allow_write == 1) &&
           policy->count <= VM_FILE_MAX_NAMES;
}

int vm_file_policy_check_norm(const struct vm_file_policy *policy, u64 op,
                              const char norm11[VM_FILE_NAME_11], int *reason) {
    int local_reason = VM_FILE_REASON_OK;
    if (!reason) reason = &local_reason;
    *reason = VM_FILE_REASON_OK;

    if (!policy) {
        *reason = VM_FILE_REASON_NO_MACHINE;
        return VM_FILE_DECISION_DENY;
    }
    if (!vm_file_policy_valid(policy) || !norm11) {
        *reason = VM_FILE_REASON_BAD_POLICY;
        return VM_FILE_DECISION_DENY;
    }
    if (op != UTSM_HCALL_FILE_READ && op != UTSM_HCALL_FILE_WRITE) {
        *reason = VM_FILE_REASON_BAD_OP;
        return VM_FILE_DECISION_DENY;
    }

    int listed = 0;
    for (u8 i = 0; i < policy->count; i++) {
        int equal = 1;
        for (int j = 0; j < VM_FILE_NAME_11; j++) {
            if (policy->names[i][j] != norm11[j]) {
                equal = 0;
                break;
            }
        }
        if (equal) {
            listed = 1;
            break;
        }
    }

    if (!listed) {
        *reason = VM_FILE_REASON_NOT_LISTED;
        return policy->enforce ? VM_FILE_DECISION_DENY : VM_FILE_DECISION_AUDIT;
    }
    if (op == UTSM_HCALL_FILE_WRITE && !policy->allow_write) {
        *reason = VM_FILE_REASON_WRITE_DISABLED;
        return policy->enforce ? VM_FILE_DECISION_DENY : VM_FILE_DECISION_AUDIT;
    }
    return VM_FILE_DECISION_ALLOW;
}

int vm_file_policy_check(const struct vm_file_policy *policy, u64 op,
                         const char *name, char norm11[VM_FILE_NAME_11],
                         int *reason) {
    int local_reason = VM_FILE_REASON_OK;
    if (!reason) reason = &local_reason;
    if (vm_file_name_normalize(name, norm11) != 0) {
        *reason = VM_FILE_REASON_BAD_NAME;
        return VM_FILE_DECISION_DENY;
    }
    return vm_file_policy_check_norm(policy, op, norm11, reason);
}

int vm_machine_configure_files(u32 vm_id, int enforce, int allow_write,
                               const char *const *names, u32 count) {
    if (vm_id >= g_machine_count || vm_id >= VM_MACHINE_MAX ||
        g_machines[vm_id].state == VM_MACHINE_EMPTY ||
        (enforce != 0 && enforce != 1) ||
        (allow_write != 0 && allow_write != 1) ||
        count > VM_FILE_MAX_NAMES || (count != 0 && !names)) {
        return -1;
    }

    char validated[VM_FILE_MAX_NAMES][VM_FILE_NAME_11];
    zero_bytes(validated, sizeof(validated));
    for (u32 i = 0; i < count; i++) {
        if (!names[i] ||
            vm_file_name_normalize(names[i], validated[i]) != 0)
            return -1;
    }

    /* 全部输入有效后才提交，失败不会留下半套策略。 */
    struct vm_file_policy *policy = &g_machines[vm_id].file_policy;
    policy->enforce = (u8)enforce;
    policy->allow_write = (u8)allow_write;
    policy->count = (u8)count;
    policy->reserved = 0;
    zero_bytes(policy->names, sizeof(policy->names));
    for (u32 i = 0; i < count; i++) {
        for (int j = 0; j < VM_FILE_NAME_11; j++)
            policy->names[i][j] = validated[i][j];
    }
    return 0;
}

int vm_machine_configure_files_profile(enum vm_profile profile, int enforce,
                                       int allow_write,
                                       const char *const *names, u32 count) {
    struct vm_machine *machine = vm_machine_find_profile(profile);
    if (!machine) return -2;
    return vm_machine_configure_files(machine->id, enforce, allow_write,
                                      names, count);
}

#define VM_ST_REQUIRE(cond) do { if (!(cond)) return __LINE__; } while (0)

int vm_file_policy_selftest(void) {
    struct vm_file_policy p;
    zero_bytes(&p, sizeof(p));
    p.enforce = 1;
    p.allow_write = 0;
    p.count = 1;
    VM_ST_REQUIRE(vm_file_name_normalize("read.txt", p.names[0]) == 0);

    char n[VM_FILE_NAME_11];
    int reason = VM_FILE_REASON_OK;
    VM_ST_REQUIRE(vm_file_name_normalize("READ.TXT", n) == 0);
    VM_ST_REQUIRE(vm_file_policy_check_norm(&p, UTSM_HCALL_FILE_READ,
                                            n, &reason) ==
                  VM_FILE_DECISION_ALLOW);
    VM_ST_REQUIRE(reason == VM_FILE_REASON_OK);
    VM_ST_REQUIRE(vm_file_policy_check_norm(&p, UTSM_HCALL_FILE_WRITE,
                                            n, &reason) ==
                  VM_FILE_DECISION_DENY);
    VM_ST_REQUIRE(reason == VM_FILE_REASON_WRITE_DISABLED);

    const char *bad[] = {
        "", ".", "..", "../FUCK", "/FUCK", "\\FUCK", "DIR/FUCK",
        "FUCK\\X", "FUCK\n", "FUCK\t", "FUCK TXT", " FUCK", "FUCK ",
        ".FUCK", "FUCK.", "FUCK..TXT", "FUCK.TXT.BAK", "LONGBASENAME.TXT",
        "FUCK.TOOLONG", "123456789", "C:FUCK", "FUCK*", "FUCK?", "FUCK.\x80"
    };
    for (u32 i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        VM_ST_REQUIRE(vm_file_name_normalize(bad[i], n) != 0);
        VM_ST_REQUIRE(vm_file_policy_check(&p, UTSM_HCALL_FILE_READ, bad[i],
                                           n, &reason) ==
                      VM_FILE_DECISION_DENY);
        VM_ST_REQUIRE(reason == VM_FILE_REASON_BAD_NAME);
    }

    char raw[64];
    zero_bytes(raw, sizeof(raw));
    raw[0] = 'F'; raw[1] = 'U'; raw[2] = 'C'; raw[3] = 'K';
    raw[4] = '\0'; raw[5] = '.'; raw[6] = '.'; raw[7] = '/';
    VM_ST_REQUIRE(vm_file_name_normalize_buffer(raw, sizeof(raw), n) != 0);
    for (u32 i = 0; i < sizeof(raw); i++) raw[i] = 'A';
    VM_ST_REQUIRE(vm_file_name_normalize_buffer(raw, sizeof(raw), n) != 0);
    zero_bytes(raw, sizeof(raw));
    raw[0] = 'R'; raw[1] = 'E'; raw[2] = 'A'; raw[3] = 'D';
    raw[4] = '.'; raw[5] = 'T'; raw[6] = 'X'; raw[7] = 'T';
    VM_ST_REQUIRE(vm_file_name_normalize_buffer(raw, sizeof(raw), n) == 0);

    struct vm_file_policy other;
    zero_bytes(&other, sizeof(other));
    other.enforce = 1;
    other.count = 1;
    VM_ST_REQUIRE(vm_file_name_normalize("OTHER.DAT", other.names[0]) == 0);
    VM_ST_REQUIRE(vm_file_policy_check_norm(&other, UTSM_HCALL_FILE_READ,
                                            n, &reason) ==
                  VM_FILE_DECISION_DENY);
    VM_ST_REQUIRE(reason == VM_FILE_REASON_NOT_LISTED);
    VM_ST_REQUIRE(vm_file_policy_check_norm(&p, UTSM_HCALL_FILE_READ,
                                            other.names[0], &reason) ==
                  VM_FILE_DECISION_DENY);

    p.allow_write = 1;
    VM_ST_REQUIRE(vm_file_policy_check_norm(&p, UTSM_HCALL_FILE_WRITE,
                                            n, &reason) ==
                  VM_FILE_DECISION_ALLOW);
    VM_ST_REQUIRE(vm_file_policy_check_norm(&other, UTSM_HCALL_FILE_WRITE,
                                            n, &reason) ==
                  VM_FILE_DECISION_DENY);

    p.enforce = 0;
    p.allow_write = 0;
    VM_ST_REQUIRE(vm_file_policy_check_norm(&p, UTSM_HCALL_FILE_READ,
                                            other.names[0], &reason) ==
                  VM_FILE_DECISION_AUDIT);
    VM_ST_REQUIRE(reason == VM_FILE_REASON_NOT_LISTED);
    VM_ST_REQUIRE(vm_file_policy_check_norm(&p, UTSM_HCALL_FILE_WRITE,
                                            n, &reason) ==
                  VM_FILE_DECISION_AUDIT);
    VM_ST_REQUIRE(vm_file_policy_check(&p, UTSM_HCALL_FILE_READ,
                                       "../FUCK", n, &reason) ==
                  VM_FILE_DECISION_DENY);

    p.enforce = 1;
    p.allow_write = 0;
    p.count = 0;
    VM_ST_REQUIRE(vm_file_policy_check_norm(&p, UTSM_HCALL_FILE_READ,
                                            n, &reason) ==
                  VM_FILE_DECISION_DENY);
    VM_ST_REQUIRE(vm_file_policy_check_norm(0, UTSM_HCALL_FILE_READ,
                                            n, &reason) ==
                  VM_FILE_DECISION_DENY);
    VM_ST_REQUIRE(reason == VM_FILE_REASON_NO_MACHINE);
    VM_ST_REQUIRE(vm_file_policy_check_norm(&p, UTSM_HCALL_PING,
                                            n, &reason) ==
                  VM_FILE_DECISION_DENY);
    VM_ST_REQUIRE(reason == VM_FILE_REASON_BAD_OP);
    p.count = VM_FILE_MAX_NAMES + 1;
    VM_ST_REQUIRE(vm_file_policy_check_norm(&p, UTSM_HCALL_FILE_READ,
                                            n, &reason) ==
                  VM_FILE_DECISION_DENY);
    VM_ST_REQUIRE(reason == VM_FILE_REASON_BAD_POLICY);

    return 0;
}

#undef VM_ST_REQUIRE

void vm_machine_registry_init(void) {
    zero_bytes(g_machines, sizeof(g_machines));
    g_machine_count = 0;
    g_active_machine = (struct vm_machine *)0;
    g_active_vcpu = (struct vm_vcpu *)0;
    zero_bytes(&g_fallback_regs, sizeof(g_fallback_regs));
    g_fallback_u64 = 0;
    g_fallback_int = 0;
    g_active_guest_regs = &g_fallback_regs;
    g_active_saved_host_rsp = &g_fallback_u64;
    g_active_saved_return_rip = &g_fallback_u64;
    g_active_last_exit_reason = &g_fallback_u64;
    g_active_guest_terminated = &g_fallback_int;
    g_active_launch_pending = &g_fallback_int;
}

struct vm_machine *vm_machine_create(const char *name, enum vm_profile profile,
                                     u32 vcpu_count) {
    if (!name || vcpu_count == 0 || vcpu_count > VM_MACHINE_MAX_VCPUS) {
        panic_full("VMM-E30 INVALID MACHINE CONTRACT",
                   "vm_machine_create received an invalid name or vcpu count", 0);
        return (struct vm_machine *)0;
    }
    if (g_machine_count >= VM_MACHINE_MAX) {
        panic_full("VMM-E31 MACHINE TABLE FULL",
                   "the static vm machine registry has no free slot", 0);
        return (struct vm_machine *)0;
    }

    struct vm_machine *machine = &g_machines[g_machine_count];
    zero_bytes(machine, sizeof(*machine));
    machine->id = g_machine_count;
    machine->name = name;
    machine->profile = profile;
    machine->state = VM_MACHINE_CREATED;
    machine->vcpu_count = vcpu_count;
    /* 安全默认值：强制模式、只读、空白名单；主内核可随后显式配置。 */
    machine->file_policy.enforce = 1;
    machine->file_policy.allow_write = 0;
    machine->file_policy.count = 0;
    for (u32 i = 0; i < vcpu_count; i++) {
        machine->vcpus[i].id = i;
        machine->vcpus[i].vpid = (u16)(1 + machine->id * VM_MACHINE_MAX_VCPUS + i);
        machine->vcpus[i].apic_id = (u16)i;
        machine->vcpus[i].state = VM_VCPU_RESET;
        machine->vcpus[i].xcr0 = 1;
        machine->vcpus[i].last_exit_reason = ~0ULL;
    }
    g_machine_count++;
    log_info("[VMM] machine created");
    log_hex64("[VMM] machine id=", machine->id);
    log_hex64("[VMM] machine vcpus=", machine->vcpu_count);
    return machine;
}

void vm_machine_release_cpu(void) {
    /* VMPTRLD 不允许同一 VMCS 同时在两颗 CPU 上 current。
     * BSP 自检后 VMCS 仍是 current，必须先 VMCLEAR 再交给 AP。 */
    if (g_active_vcpu && g_active_vcpu->vmcs_phys) {
        (void)vmx_vmcs_clear(g_active_vcpu->vmcs_phys);
    }
    g_machine_owner_set = 0;
}

int vm_machine_activate(struct vm_machine *machine, u32 vcpu_id) {
    if (!machine || machine->state == VM_MACHINE_EMPTY ||
        vcpu_id >= machine->vcpu_count) {
        panic_full("VMM-E32 INVALID VCPU ACTIVATION",
                   "vm_machine_activate received an invalid machine or vcpu", 0);
        return -1;
    }
    /* VMCS 是 CPU 局部状态：同一时刻只允许一颗 CPU 激活 machine。
     * BSP 自检后由 guest_runner 调 vm_machine_release_cpu() 移交 AP。 */
    u32 cpu = smp_current_cpu();
    if (g_machine_owner_set && g_machine_owner_cpu != cpu) {
        panic_full("VMM-E42 VMCS CPU OWNERSHIP VIOLATION",
                   "a CPU tried to activate a VMCS owned by another CPU", 0);
        return -3;
    }
    g_machine_owner_cpu = cpu;
    g_machine_owner_set = 1;
    g_active_machine = machine;
    g_active_vcpu = &machine->vcpus[vcpu_id];
    g_active_guest_regs = &g_active_vcpu->regs;
    g_active_saved_host_rsp = &g_active_vcpu->saved_host_rsp;
    g_active_saved_return_rip = &g_active_vcpu->saved_return_rip;
    g_active_last_exit_reason = &g_active_vcpu->last_exit_reason;
    g_active_guest_terminated = &g_active_vcpu->terminated;
    g_active_launch_pending = &g_active_vcpu->launch_pending;
    if (machine->ept.ready && ept_context_activate(&machine->ept) != 0) {
        return -2;
    }
    /* 把该 vCPU 的 VMCS 挂到本 CPU。AP 交接后若不做这一步，后续
     * VMWRITE 全部落到"无当前 VMCS"而静默丢弃，VMLAUNCH 会跑旧
     * self-test VMCS（RIP=0x1003/IDTR=0x5000）。 */
    if (g_active_vcpu->vmcs_phys && vmx_vmcs_load(g_active_vcpu->vmcs_phys) != 0) {
        return -3;
    }
    return 0;
}

struct vm_machine *vm_machine_active(void) {
    return g_active_machine;
}

struct vm_machine *vm_machine_find_profile(enum vm_profile profile) {
    for (u32 i = 0; i < g_machine_count; i++) {
        if (g_machines[i].state != VM_MACHINE_EMPTY &&
            g_machines[i].profile == profile)
            return &g_machines[i];
    }
    return (struct vm_machine *)0;
}

struct vm_vcpu *vm_vcpu_active(void) {
    return g_active_vcpu;
}

struct vm_vcpu *vm_machine_vcpu(struct vm_machine *machine, u32 vcpu_id) {
    if (!machine || vcpu_id >= machine->vcpu_count) return (struct vm_vcpu *)0;
    return &machine->vcpus[vcpu_id];
}

int vm_machine_profile_active(enum vm_profile profile) {
    return g_active_machine && g_active_machine->profile == profile;
}

enum vm_machine_state vm_machine_active_state(void) {
    return g_active_machine ? g_active_machine->state : VM_MACHINE_EMPTY;
}

void vm_machine_set_active_state(enum vm_machine_state state) {
    if (!g_active_machine) {
        panic_full("VMM-E41 NO ACTIVE MACHINE STATE",
                   "attempted to change machine state without an active machine", 0);
        return;
    }
    g_active_machine->state = state;
    if (g_active_vcpu) {
        if (state == VM_MACHINE_RUNNING)
            g_active_vcpu->state = VM_VCPU_RUNNING;
        else if (state == VM_MACHINE_PARKED)
            g_active_vcpu->state = VM_VCPU_HALTED;
        else if (state == VM_MACHINE_READY)
            g_active_vcpu->state = VM_VCPU_RUNNABLE;
        else if (state == VM_MACHINE_STOPPED)
            g_active_vcpu->state = VM_VCPU_OFFLINE;
    }
}
