#ifndef UTSM_WINDOWS_GUEST_H
#define UTSM_WINDOWS_GUEST_H

#include <utsm/types.h>
#include <utsm/vm_machine.h>

#define WINDOWS_VCPU_COUNT       2u
#define WINDOWS_GUEST_RAM_SIZE   0x80000000ULL /* 2 GiB below the q35 PCI hole */
#define WINDOWS_PFLASH_BASE      0xFFC00000ULL
#define WINDOWS_PFLASH_SIZE      0x00400000ULL
#define WINDOWS_PCIE_ECAM_BASE   0xE0000000ULL
#define WINDOWS_PCIE_ECAM_SIZE   0x10000000ULL
#define WINDOWS_IOAPIC_BASE      0xFEC00000ULL
#define WINDOWS_HPET_BASE        0xFED00000ULL
#define WINDOWS_LAPIC_BASE       0xFEE00000ULL

struct windows_guest_info {
    int loaded;
    struct vm_machine *machine;
    u64 ovmf_code_gpa;
    u64 ovmf_code_size;
    u64 ovmf_vars_gpa;
    u64 ovmf_vars_size;
    const void *esp_image;
    u64 esp_image_size;
};

/* Bochs VBE 线性帧缓冲的扫描输出描述。host_vaddr 是 HHDM 虚拟地址，
 * 由 desktop 直接 blit；width/height 为当前 VBE 模式，stride 为字节跨度。 */
struct windows_scanout_info {
    int enabled;
    u32 width;
    u32 height;
    u32 stride;
    u32 bpp;
    u64 gpa;
    u64 host_vaddr;
    u32 size;
};

int windows_guest_prepare(void);
const struct windows_guest_info *windows_guest_get_info(void);
int windows_guest_launch(void);

int windows_platform_init(struct vm_machine *machine);
int windows_platform_scanout(struct windows_scanout_info *out);
/* 前台输入注入：scancode 为 set-1 扫描码（不含 0xE0 前缀时按普通键处理）。 */
int windows_platform_push_key(u8 scancode, int pressed);
int windows_platform_push_key_raw(const u8 *bytes, u32 count);
int windows_platform_push_mouse(int dx, int dy, u8 buttons);
void windows_acpi_dump_roots(u64 cr3);
u32 windows_platform_disk_reads(void);
u32 windows_platform_disk_writes(void);
int windows_platform_string_io(u16 port, int is_in, u32 size, u64 count,
                                u64 linear, int down);
int windows_platform_io(u16 port, int is_in, u32 size, u64 value,
                        u64 *result, int *terminate);
int windows_platform_is_mmio(u64 gpa);
u64 windows_platform_mmio_read(u64 gpa, u32 width);
void windows_platform_mmio_write(u64 gpa, u64 value, u32 width);
u32 windows_platform_tpr(u32 id);
u64 windows_platform_vapic_page_phys(u32 id);
void windows_platform_tpr_shadow_init(u32 id);
void windows_platform_tick(void);
void windows_platform_log_power_reset(u64 value);
void windows_platform_arm_irq(void);
int windows_platform_irq_armed(void);
int windows_platform_irq_allowed(u8 vector);
int windows_platform_pending_irq(void);
void windows_platform_irq_accepted(u8 vector);
/* W2 IRQ 注入取证探针：把 LAPIC ISR/IRR、注入/EOI 计数暴露给 vmexit.c，
 * 用于确认"注入被 accept 但 guest 未 EOI"还是"注入被门卫挡住"。 */
u32 windows_platform_isr_word(u32 id, u32 reg);
u32 windows_platform_irr_word(u32 id, u32 reg);
u32 windows_platform_irq_accept_count(void);
u32 windows_platform_eoi_count(void);
u32 windows_platform_hpet_irq_count(void);
u64 windows_platform_apic_base_read(void);
void windows_platform_apic_base_write(u64 value);
u64 windows_platform_x2apic_read(u32 msr);
void windows_platform_x2apic_write(u32 msr, u64 value);
u64 windows_platform_tsc_deadline_read(void);
void windows_platform_tsc_deadline_write(u64 value);
/* MSRs switched through the per-vCPU VMX load/store area. */
int windows_platform_switch_msr(u32 msr, u64 *value, int write);
void windows_platform_msr_vmexit(void);
void windows_platform_msr_vmentry(void);
int windows_platform_bugcheck_probe(u64 rip);
int windows_platform_phase_probe(u64 rip);
int windows_platform_ipi_probe(u64 rip);
int windows_platform_tsc_probe(u64 rip);
void windows_platform_fw_probe(u64 rip);
void windows_platform_fwloop_probe(u64 rip);
int windows_vcpu_start_ap(u8 startup_vector);
int windows_vcpu_schedule_next(void);
int windows_vcpu_on_resume(int from_hlt);
int windows_vcpu_yield(void);
void windows_vcpu_sched_stats(u64 *calls, u64 *offline, u64 *lowrip,
                              u64 *refused, u64 *switched);
void windows_vcpu_reset_ap(void);

/* guest 复位请求（0xCF9 / port 0x92）与冷复位等价的 CPU 复位。
 * Windows OOBE 初始化完成后会主动重启；真机上这只是芯片组/CPU 复位，
 * DRAM、磁盘与 pflash(NVRAM) 全部保留。windows_guest_reset_cpu() 把当前
 * vCPU 的 VMCS 重编程为复位向量状态并复位 LAPIC/IOAPIC/HPET/PIC 软件状态，
 * 使 guest 继续运行（OVMF 重新 POST），而不是结束 guest 会话。
 * 返回 0 = 已复位，调用方应以 out_resume=1 继续 VMRESUME。 */
int windows_guest_reset_cpu(void);
/* 读取并清除"pending 复位"标志（仅 0xCF9/0x92 复位置位，S5 关机不置位）。 */
int windows_platform_reset_requested(void);
/* 复位芯片组/APIC/HPET/PIC 的软件状态（保留 DRAM、磁盘、ACPI 表与 PCI 归属）。 */
void windows_platform_reset_core_state(void);

#endif
