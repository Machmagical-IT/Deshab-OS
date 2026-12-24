#ifndef UTSM_VM_MACHINE_H
#define UTSM_VM_MACHINE_H

#include <utsm/types.h>
#include <utsm/ept.h>
#include "../../kernel/ini_parser.h"

#define VM_MACHINE_MAX       4
#define VM_MACHINE_MAX_VCPUS 8
#define VM_VCPU_HOST_STACK_SIZE 8192

/* Guest 文件 hypercall 只开放 FAT32 根目录短名；每个 VM 独立保存白名单。 */
#define VM_FILE_MAX_NAMES    8
#define VM_FILE_NAME_11      11

enum vm_file_decision {
    VM_FILE_DECISION_DENY  = 0,
    VM_FILE_DECISION_ALLOW = 1,
    VM_FILE_DECISION_AUDIT = 2
};

enum vm_file_reason {
    VM_FILE_REASON_OK = 0,
    VM_FILE_REASON_BAD_NAME,
    VM_FILE_REASON_NOT_LISTED,
    VM_FILE_REASON_WRITE_DISABLED,
    VM_FILE_REASON_NO_MACHINE,
    VM_FILE_REASON_BAD_POLICY,
    VM_FILE_REASON_BAD_OP
};

struct vm_file_policy {
    u8 enforce;       /* 1 = 拒绝；0 = 审计后放行（非法名称仍拒绝） */
    u8 allow_write;
    u8 count;
    u8 reserved;
    char names[VM_FILE_MAX_NAMES][VM_FILE_NAME_11]; /* 大写、空格填充的 8.3 */
};

enum vm_profile {
    VM_PROFILE_SELFTEST = 0,
    VM_PROFILE_LINUX,
    VM_PROFILE_XJ380,
    VM_PROFILE_ZT5,
    VM_PROFILE_WINDOWS
};

enum vm_machine_state {
    VM_MACHINE_EMPTY = 0,
    VM_MACHINE_CREATED,
    VM_MACHINE_READY,
    VM_MACHINE_RUNNING,
    VM_MACHINE_PARKED,
    VM_MACHINE_STOPPED
};

enum vm_vcpu_state {
    VM_VCPU_OFFLINE = 0,
    VM_VCPU_RESET,
    VM_VCPU_RUNNABLE,
    VM_VCPU_RUNNING,
    VM_VCPU_HALTED
};

struct vmexit_guest_regs {
    u64 rax;
    u64 rbx;
    u64 rcx;
    u64 rdx;
    u64 rsi;
    u64 rdi;
    u64 rbp;
    u64 r8;
    u64 r9;
    u64 r10;
    u64 r11;
    u64 r12;
    u64 r13;
    u64 r14;
    u64 r15;
};

struct vm_vcpu {
    u32 id;
    u16 vpid;
    u16 apic_id;
    enum vm_vcpu_state state;
    u64 vmcs_phys;
    struct vmexit_guest_regs regs;
    u64 xcr0;
    u8 xsave_area[4096] __attribute__((aligned(64)));
    u8 host_stack[VM_VCPU_HOST_STACK_SIZE] __attribute__((aligned(16)));
    /* VMX MSR auto-load/store entries: {index,reserved,value}.
     * guest area is both VM-entry load and VM-exit store; host area is
     * loaded on every VM-exit so SYSCALL/SWAPGS MSRs never leak. */
    u8 guest_msr_area[16 * 16] __attribute__((aligned(16)));
    u8 host_msr_area[16 * 16] __attribute__((aligned(16)));
    u64 saved_host_rsp;
    u64 saved_return_rip;
    u64 last_exit_reason;
    u64 last_guest_rip;
    u64 last_guest_rsp;
    u64 last_guest_cr3;
    u64 guest_cr2;
    u64 exit_count;
    int terminated;
    int launch_pending;
    int msr_guest_live;
};

struct vm_machine {
    u32 id;
    enum vm_profile profile;
    enum vm_machine_state state;
    const char *name;
    u32 vcpu_count;
    struct ept_context ept;
    struct vm_file_policy file_policy;
    struct vm_vcpu vcpus[VM_MACHINE_MAX_VCPUS];
};

void vm_machine_registry_init(void);
struct vm_machine *vm_machine_create(const char *name, enum vm_profile profile,
                                     u32 vcpu_count);
int vm_machine_activate(struct vm_machine *machine, u32 vcpu_id);
/* 放弃当前 CPU 对 VMCS 的所有权（BSP → AP 交接前调用）。 */
void vm_machine_release_cpu(void);
struct vm_machine *vm_machine_active(void);
struct vm_machine *vm_machine_find_profile(enum vm_profile profile);
struct vm_vcpu *vm_vcpu_active(void);
struct vm_vcpu *vm_machine_vcpu(struct vm_machine *machine, u32 vcpu_id);
int vm_machine_profile_active(enum vm_profile profile);
enum vm_machine_state vm_machine_active_state(void);
void vm_machine_set_active_state(enum vm_machine_state state);

/* 供主内核在创建/发现 VM 后下发 FUCK [guest] 策略。成功返回 0；
 * vm_id 无效、参数组合非法或任一名称非严格 8.3 时返回 -1，且不改旧策略。
 * names 为普通 NUL 结尾文件名；count 上限 8，重复项允许但无额外权限。 */
int vm_machine_configure_files(u32 vm_id, int enforce, int allow_write,
                               const char *const *names, u32 count);
/* 等价配置入口：按 profile 找到第一台非 EMPTY VM；未找到返回 -2。 */
int vm_machine_configure_files_profile(enum vm_profile profile, int enforce,
                                       int allow_write,
                                       const char *const *names, u32 count);

/* 严格校验 NUL 结尾的根目录 8.3 名，并规范化为 11 字节。
 * 仅允许 A-Z/a-z/0-9 与 !#$%&'()-@^_`{}~（FAT 短名字符集）；
 * 拒绝路径分隔符、前导点、多点、空格、控制字符、非 ASCII 与超长名。 */
int vm_file_name_normalize(const char *name, char out11[VM_FILE_NAME_11]);

/* guest 定长名称缓冲版本：首 NUL 之后的所有字节必须为 0，
 * 因而 "FUCK\0../X" 这类嵌入 NUL 伪装会被拒绝。buf_len 必须为 64。 */
int vm_file_name_normalize_buffer(const char *buf, u32 buf_len,
                                  char out11[VM_FILE_NAME_11]);

/* 已规范化 11 字节名称的纯策略判定。 */
int vm_file_policy_check_norm(const struct vm_file_policy *policy, u64 op,
                              const char norm11[VM_FILE_NAME_11], int *reason);

/* 普通 NUL 结尾名称的规范化 + 纯策略判定；语义同 check_norm。 */
int vm_file_policy_check(const struct vm_file_policy *policy, u64 op,
                         const char *name, char norm11[VM_FILE_NAME_11],
                         int *reason);

/* freestanding 纯策略自测，返回 0 = 全部通过，非 0 = 首个失败用例编号。 */
int vm_file_policy_selftest(void);
/* 启动早期用临时纯策略 VM 走一次真实拒绝日志（不启动 vCPU/EPT/VMCS）。 */
int hcall_file_policy_log_selftest(void);

/* 保存 FUCK [guest] 策略，在每台 VM 创建时应用。cfg 可为 NULL。 */
void vm_file_policy_apply_config(const ini_config *cfg);

#endif
