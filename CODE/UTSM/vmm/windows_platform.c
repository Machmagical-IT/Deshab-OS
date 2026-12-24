#include <utsm/windows_guest.h>
#include "windows_i8042.h"
static struct win_i8042 g_win_kbd;
#include <utsm/vmx.h>
#include <utsm/vmm.h>
#include <utsm/ept.h>
#include <utsm/dma.h>
#include <utsm/block.h>
#include <utsm/log.h>
#include <utsm/panic.h>
#include "../arch/x86_64/limine.h"

extern volatile struct limine_hhdm_request g_hhdm_request;

#define PCI_CFG_ENABLE 0x80000000u

/* ---- Windows 虚拟块设备 ----
 *
 * Guest 只看到一块 legacy virtio-blk 磁盘（PCI 0:3.0，1AF4:1001，IO BAR，
 * OVMF 自带驱动），其 GPT 由本文件合成：
 *
 *   LBA 0..33        protective MBR + GPT 头 + 两个分区表项
 *   LBA 2048..      p1 = boot capsule（内存 FAT32 ESP，Windows Boot Manager）
 *   紧随其后         p2 = DESHABWIN（宿主机 GPT p3 的 NTFS，直通读）
 *
 * 这样既满足"Guest 看不到 Deshab p1/p2"，又只占一个 PCI 设备（两个设备在
 * OVMF 的资源分配里会互相挤掉 IO BAR，实测第二个 1AF4:1001 拿不到基址）。
 * Windows 内核阶段仍需注入 viostor 才能继续读盘。
 */
struct win_disk {
    u8 dev;              /* PCI device number */
    u8 iline;            /* PCI interrupt line = GSI */
    u8 gsi;
    u32 bar;
    u32 cmd;
    u32 pfn;
    u32 driver_feat;
    u16 last_avail;
    u8 status;
    u8 isr;
    u32 reads;
    u32 writes;
    u64 esp_lba;
    u64 esp_sectors;
    u64 os_lba;
    u64 os_sectors;
    u64 total_sectors;
    int laid_out;
    /* PCI MSI 能力（0xA0）：viostor / storport 走 MSI，不需要 ACPI _PRT */
    u32 msi_ctrl;        /* Message Control（16 位） */
    u32 msi_addr_lo;
    u32 msi_addr_hi;
    u32 msi_data;
};

static struct win_disk g_disk;

/* 临时诊断计数：区分 bootstrap 是否真的读到了 DESHABWIN 卷 */
static u32 g_os_io_reads;
static u32 g_os_io_writes;
static u32 g_os_io_errs;
static u32 g_os_trace_logged;

/* 临时诊断：最近 256 个磁盘分段请求的环形缓冲。
 * 心跳发现请求数停滞时整段倒出，用于定位 Windows 启动失败的最后一跳。 */
struct win_req_ent {
    u64 lba;
    u32 len;
    u8 region;   /* 0=META 1=HOLE 2=ESP 3=OS 4=TAIL */
    u8 op;       /* 0=read 1=write */
};
static struct win_req_ent g_req_ring[256];
static u32 g_req_total;
static u32 g_req_dumps;

static void win_req_ring_add(u8 op, u8 region, u64 lba, u32 len) {
    struct win_req_ent *e = &g_req_ring[g_req_total & 255u];
    e->lba = lba;
    e->len = len;
    e->region = region;
    e->op = op;
    g_req_total++;
}

/* DESHABWIN 卷：宿主机 GPT p3（NTFS）在块设备上的位置 */
struct win_os_volume {
    u32 index;      /* UTSM block 设备索引 */
    u64 first_lba;
    u64 sectors;
    int ready;
};

static struct win_os_volume g_os;
#define WIN_ESP_LBA         2048u
/* boot capsule 镜像自身带 MBR：FAT32 分区从镜像内 1MiB 开始。
 * 合成 GPT 时把这一段直接当作 guest 的 ESP 分区，避免双层分区嵌套
 * （OVMF 的 BDS 不会递归解析嵌套分区）。 */
#define WIN_ESP_IMG_OFFSET  1048576ULL
#define WIN_OS_GPT_SECTORS  34u        /* LBA 0..33: protective MBR + GPT */
#define WIN_OS_GPT_ENTRIES  128u
#define WIN_OS_GPT_ENTRY_SZ 128u
#define WIN_OS_DISK_SIG     0x3144A9AAu

static u8 g_os_io[4096];               /* 块层与 Guest 之间的中转缓冲 */
static u8 g_os_sec[512];               /* 非整扇区读写时的单扇区暂存 */
static u8 g_os_meta[WIN_OS_GPT_SECTORS * 512u];
static u8 g_os_tail[WIN_OS_GPT_SECTORS * 512u];  /* 末尾备份 GPT */
static const char g_gpt_sig[8] = { 'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T' };

/* DESHABWIN 分区 / 磁盘 GUID，取自 boot capsule BCD 的 device 元素：
 * 分区 {5df01bee-8b4e-4530-ae20-e06e0848fcf1}
 * 磁盘 {0f0ecf55-a8d8-431e-a18c-6296ea4d422e} */
static const u8 g_os_part_guid[16] = {
    0xee, 0x1b, 0xf0, 0x5d, 0x4e, 0x8b, 0x30, 0x45,
    0xae, 0x20, 0xe0, 0x6e, 0x08, 0x48, 0xfc, 0xf1
};
static const u8 g_os_disk_guid[16] = {
    0x55, 0xcf, 0x0e, 0x0f, 0xd8, 0xa8, 0x1e, 0x43,
    0xa1, 0x8c, 0x62, 0x96, 0xea, 0x4d, 0x42, 0x2e
};
/* EFI System Partition 类型 C12A7328-F81F-11D2-BA4B-00A0C93EC93B */
static const u8 g_esp_type[16] = {
    0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
    0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b
};
/* boot capsule 分区的 unique GUID：{d3530b17-5f2e-4c8a-9a1b-0f1f6c1e2a70} */
static const u8 g_esp_part_guid[16] = {
    0x17, 0x0b, 0x53, 0xd3, 0x2e, 0x5f, 0x8a, 0x4c,
    0x9a, 0x1b, 0x0f, 0x1f, 0x6c, 0x1e, 0x2a, 0x70
};
static const u8 g_os_basic_data_type[16] = {
    /* EBD0A0A2-B9E5-4433-87C0-68B6B72699C7，GUID 前三段按小端存储 */
    0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
    0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7
};
static const u8 g_os_legacy_bad_type[16] = {
    /* 早期 W1 建盘工具把 Data2 的两个字节写反；只允许配合固定分区 GUID。 */
    0xa2, 0xa0, 0xd0, 0xeb, 0xb9, 0xe5, 0x33, 0x44,
    0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7
};

static u32 g_pending_gsi;
static u32 g_win_ps2_status_read;  /* guest 首次读 port 0x64 (bootmgr 等键盘) */

/* ---- Bochs VBE / stdvga（PCI 0:2.0，1234:1111） ----
 * Windows 侧没有真实显卡：OVMF 的 QemuVideoDxe 绑定该设备并通过 VBE
 * 设置线性帧缓冲（GOP），Windows bootmgr/basicdisplay 直接写这段
 * 显存。LFB 在 EPT 中直通映射，desktop 通过 kern.guest.windows.scanout
 * 拿到 host 虚拟地址做 blit。 */
#define WINDOWS_VGA_DEV        2u
#define WINDOWS_VGA_LFB_GPA    0xFD000000ULL
#define WINDOWS_VGA_LFB_SIZE   0x01000000ULL   /* 16 MiB，BAR0 mask 0xFF000000 */
#define WINDOWS_VBE_ID         0xB0C5u

struct win_vga {
    u32 pci_cfg[64];
    u32 cmd;
    u16 vbe_index;
    u16 xres, yres, bpp;
    u16 enable, bank;
    u16 virt_width, virt_height;
    u16 x_offset, y_offset;
    u8 *lfb;
    u64 lfb_phys;
    u64 lfb_gpa;
    u32 lfb_size;
    u32 bar2;            /* Bochs dispi I/O BAR 基址（默认 0xC000） */
    u8 bar0_probe;
    u8 bar2_probe;
};
static struct win_vga g_vga;

/* VBE_DISPI 索引寄存器（Bochs/QEMU stdvga 的 dispi 接口） */
#define VBE_DISPI_INDEX_ID              0x00
#define VBE_DISPI_INDEX_XRES            0x01
#define VBE_DISPI_INDEX_YRES            0x02
#define VBE_DISPI_INDEX_BPP             0x03
#define VBE_DISPI_INDEX_ENABLE          0x04
#define VBE_DISPI_INDEX_BANK            0x05
#define VBE_DISPI_INDEX_VIRT_WIDTH      0x06
#define VBE_DISPI_INDEX_VIRT_HEIGHT     0x07
#define VBE_DISPI_INDEX_X_OFFSET        0x08
#define VBE_DISPI_INDEX_Y_OFFSET        0x09
/* 0x0A：OVMF Qemu.h 里 VBE_DISPI_INDEX_VIDEO_MEMORY_64K 是 0x0A
 * （QEMU 自身把它叫 VIDEO_MEMORY_64K；0x0B 才是索引个数）。 */
#define VBE_DISPI_INDEX_VIDEO_MEMORY_64K 0x0A

#define VBE_DISPI_DISABLED              0x0000u
#define VBE_DISPI_ENABLED               0x0001u
#define VBE_DISPI_LFB_ENABLED           0x0040u
#define VBE_DISPI_NOCLEARMEM            0x0080u

static u32 win_vga_bpp_bytes(void) {
    u32 bpp = g_vga.bpp ? g_vga.bpp : 32;
    return bpp / 8 ? bpp / 8 : 4;
}

/* 线性帧缓冲每行字节数：VBE virt_width 优先，且不得小于当前 XRES。 */
static u32 win_vga_stride(void) {
    u32 w = g_vga.virt_width;
    if (w < g_vga.xres) w = g_vga.xres;
    if (!w) w = 640;
    return w * win_vga_bpp_bytes();
}

static u16 win_vga_reg_read(u16 idx) {
    switch (idx) {
    case VBE_DISPI_INDEX_ID: return WINDOWS_VBE_ID;
    case VBE_DISPI_INDEX_XRES: return g_vga.xres;
    case VBE_DISPI_INDEX_YRES: return g_vga.yres;
    case VBE_DISPI_INDEX_BPP: return g_vga.bpp;
    case VBE_DISPI_INDEX_ENABLE: return g_vga.enable;
    case VBE_DISPI_INDEX_BANK: return g_vga.bank;
    case VBE_DISPI_INDEX_VIRT_WIDTH: return g_vga.virt_width;
    case VBE_DISPI_INDEX_VIRT_HEIGHT: return g_vga.virt_height;
    case VBE_DISPI_INDEX_X_OFFSET: return g_vga.x_offset;
    case VBE_DISPI_INDEX_Y_OFFSET: return g_vga.y_offset;
    case VBE_DISPI_INDEX_VIDEO_MEMORY_64K:
        return (u16)(WINDOWS_VGA_LFB_SIZE >> 16);
    default: return 0;
    }
}

static void win_vga_reg_write(u16 idx, u16 val) {
    switch (idx) {
    case VBE_DISPI_INDEX_XRES:
        g_vga.xres = val;
        if (!(g_vga.enable & VBE_DISPI_ENABLED)) g_vga.virt_width = val;
        break;
    case VBE_DISPI_INDEX_YRES:
        g_vga.yres = val;
        if (!(g_vga.enable & VBE_DISPI_ENABLED)) g_vga.virt_height = val;
        break;
    case VBE_DISPI_INDEX_BPP:
        g_vga.bpp = val;
        break;
    case VBE_DISPI_INDEX_ENABLE:
        g_vga.enable = val;
        if (!(val & VBE_DISPI_ENABLED)) {
            g_vga.bank = 0;
            g_vga.x_offset = 0;
            g_vga.y_offset = 0;
            g_vga.virt_width = g_vga.xres;
            g_vga.virt_height = g_vga.yres;
        } else {
            if (!g_vga.virt_width) g_vga.virt_width = g_vga.xres;
            if (!g_vga.virt_height) g_vga.virt_height = g_vga.yres;
        }
        log_hex64("[WINVGA] enable=", val);
        log_hex64("[WINVGA] mode=",
                  ((u64)g_vga.xres << 32) | ((u64)g_vga.yres << 16) | g_vga.bpp);
        break;
    case VBE_DISPI_INDEX_BANK:
        g_vga.bank = val;
        break;
    case VBE_DISPI_INDEX_VIRT_WIDTH:
        g_vga.virt_width = val;
        break;
    case VBE_DISPI_INDEX_VIRT_HEIGHT:
        g_vga.virt_height = val;
        break;
    case VBE_DISPI_INDEX_X_OFFSET:
        g_vga.x_offset = val;
        break;
    case VBE_DISPI_INDEX_Y_OFFSET:
        g_vga.y_offset = val;
        break;
    default:
        break;
    }
}

/* 帧缓冲按 guest 分配的 BAR0 地址做 EPT 直通映射；枚举阶段 BAR0 会被
 * 重新赋值（先在 0xFFFFFFFF 上探测尺寸，再写真实基址），所以这里在赋值
 * 时重映射，保证 guest 写到的线性帧缓冲确实是那块 16 MiB 内存。 */
static void win_vga_map_lfb(u32 value) {
    u32 base = value & 0xFF000000u;
    if (!base || !g_vga.lfb) return;
    if (base == (u32)g_vga.lfb_gpa) return;
    if (ept_map_range(base, g_vga.lfb_phys, WINDOWS_VGA_LFB_SIZE,
                      EPT_READ | EPT_WRITE) != 0) {
        log_hex64("[WINVGA] lfb map failed gpa=", base);
        return;
    }
    g_vga.lfb_gpa = base;
    log_hex64("[WINVGA] lfb gpa=", base);
}

static u32 win_vga_pci_dword(u8 reg) {
    switch (reg) {
    case 0x00: return 0x11111234u; /* 1234:1111 Bochs VGA */
    /* status bit4 = Capabilities List */
    case 0x04: return (g_vga.cmd & 0xFFFFu) | 0x00100000u;
    /* class 0x030000，revision 0x02：与 QEMU stdvga 一致。OVMF 的
     * QemuVideoDxe 用 revision 区分 BAR2 的两种接法：rev 0 = I/O BAR，
     * rev 2 = 4 KiB MMIO BAR（Bochs dispi 在 BAR2+0x500）。 */
    case 0x08: return 0x03000002u; /* VGA compatible controller, rev 2 */
    case 0x10:
        if (g_vga.bar0_probe) return 0xFF000008u;
        return (u32)(g_vga.lfb_gpa & 0xFF000000u) | 8u;
    case 0x14: return 0;
    case 0x18:
        if (g_vga.bar2_probe) return 0xFFFFF000u; /* 4 KiB memory BAR */
        return g_vga.bar2 & 0xFFFFF000u;
    case 0x1C: return 0;
    case 0x2C: return 0x11001AF4u; /* subsystem 1AF4:1100 */
    case 0x3C: return 0x00000100u; /* INTA, no IRQ line */
    default: return 0;
    }
}

static void win_vga_pci_write(u8 reg, u32 value) {
    {
        static u32 vga_cfg_logs;
        if (vga_cfg_logs < 48) {
            vga_cfg_logs++;
            log_hex64("[WINPCI] wr reg=", reg);
            log_hex64("[WINPCI] value=", value);
        }
    }
    switch (reg) {
    case 0x04:
        g_vga.cmd = value & 0xFFFFu;
        break;
    case 0x10:
        if (value == 0xFFFFFFFFu) {
            g_vga.bar0_probe = 1;
        } else {
            g_vga.bar0_probe = 0;
            win_vga_map_lfb(value);
        }
        break;
    case 0x18:
        if (value == 0xFFFFFFFFu || value == 0xFFFFFFF0u) {
            g_vga.bar2_probe = 1;
        } else {
            g_vga.bar2_probe = 0;
            g_vga.bar2 = value & 0xFFFFF000u;
            log_hex64("[WINVGA] bar2 mmio=", g_vga.bar2);
        }
        break;
    default:
        break;
    }
}

/* legacy dispi 端口：0x1CE = 16 位索引，0x1CF = 16 位数据。VGA BIOS
 * 在 PCI 枚举前只用这一对端口；OVMF 的 QemuVideoDxe 走 BAR2 MMIO。 */
static int win_vga_io(u16 port, int is_in, u32 size, u64 value, u64 *result) {
    int is_index = 0;
    int is_data = 0;
    if (port == 0x1CE) is_index = 1;
    else if (port == 0x1CF) is_data = 1;
    else return 0;

    {
        static u32 vga_io_logs;
        if (vga_io_logs < 48) {
            vga_io_logs++;
            log_hex64("[WINIO] port=", port);
            log_hex64("[WINIO] in=", (u64)is_in);
            log_hex64("[WINIO] size=", size);
            log_hex64("[WINIO] value=", value);
        }
    }

    if (is_index) {
        if (is_in) *result = g_vga.vbe_index;
        else g_vga.vbe_index = (u16)value;
        return 1;
    }
    if (is_in) {
        *result = win_vga_reg_read(g_vga.vbe_index);
    } else {
        win_vga_reg_write(g_vga.vbe_index, (u16)value);
    }
    (void)size;
    return 1;
}

/* BAR2（4 KiB MMIO，QEMU standard-vga 规范）：
 *   0x000-0x3FF  EDID（返回 0 → OVMF EDID magic 校验失败，回退标准模式表）
 *   0x400-0x41F  VGA ioports 0x3C0-0x3DF 的重映射
 *   0x500-0x515  Bochs dispi 寄存器（index << 1，16 位）
 *   0x600-        QEXT
 */
static int win_vga_bar2_offset(u64 gpa, u32 *off) {
    if (!g_vga.bar2) return 0;
    if (gpa < g_vga.bar2 || gpa >= (u64)g_vga.bar2 + 0x1000u) return 0;
    *off = (u32)(gpa - g_vga.bar2);
    return 1;
}

static int win_vga_legacy_io(u16 port, int is_in, u64 *result);

static u64 win_vga_bar2_read(u32 off, u32 width) {
    if (off < 0x400) return 0;                 /* EDID：无 EDID */
    if (off < 0x420) {                         /* 重映射的 VGA ioport */
        u64 result = 0;
        win_vga_legacy_io((u16)(0x3C0u + (off - 0x400u)), 1, &result);
        return result;
    }
    if (off >= 0x500 && off < 0x520) {
        u32 idx = (off - 0x500u) >> 1;
        u64 v = win_vga_reg_read((u16)idx);
        /* 8 位访问高位字节时右移，16/32 位访问直接返回 */
        return width == 1 ? (v >> ((off & 1u) * 8u)) & 0xFFu : v;
    }
    return 0;                                  /* QEXT 等 */
}

static void win_vga_bar2_write(u32 off, u64 value, u32 width) {
    (void)width;
    if (off < 0x400) return;
    if (off < 0x420) return;                   /* ioport 写：忽略 */
    if (off >= 0x500 && off < 0x520) {
        u32 idx = (off - 0x500u) >> 1;
        win_vga_reg_write((u16)idx, (u16)value);
    }
}

/* 0x3C0-0x3DF 传统 VGA 寄存器：只做良性 stub，避免 guest 探测时读到
 * 0xFF 而误判设备不存在。 */
static int win_vga_legacy_io(u16 port, int is_in, u64 *result) {
    if (port < 0x3C0 || port > 0x3DF) return 0;
    /* 0x3DA bit3 = 垂直回扫：常置位让"等回扫"循环立即退出。 */
    if (is_in && port == 0x3DA) *result = 0x08;
    return 1;
}

/* 0xCF9 / port 0x92 的 guest 复位请求。S5 关机不置位：
 * 复位要继续跑 guest（OVMF 重新 POST），关机才结束会话。 */
static int g_win_reset_requested;

struct windows_pc_state {
    u32 pci_addr;
    u8 cmos_index;
    u16 fw_cfg_selector;
    u32 fw_cfg_offset;
    u32 ioapic_select;
    u32 ioapic_id;
    u64 ioapic_redir[24];
    u32 lapic_svr[WINDOWS_VCPU_COUNT];
    u32 lapic_lvt_timer[WINDOWS_VCPU_COUNT];
    u32 lapic_initial_count[WINDOWS_VCPU_COUNT];
    u32 lapic_current_count[WINDOWS_VCPU_COUNT];
    u32 lapic_divide[WINDOWS_VCPU_COUNT];
    u32 lapic_icr_high[WINDOWS_VCPU_COUNT];
    u32 lapic_icr_low[WINDOWS_VCPU_COUNT];
    u32 lapic_ldr[WINDOWS_VCPU_COUNT];
    u32 lapic_dfr[WINDOWS_VCPU_COUNT];
    u32 lapic_lvt_cmci[WINDOWS_VCPU_COUNT];
    u32 lapic_lvt_ext[WINDOWS_VCPU_COUNT][5]; /* 0x330..0x370 */
    u32 lapic_tpr[WINDOWS_VCPU_COUNT];
    u32 lapic_isr[WINDOWS_VCPU_COUNT][8];
    u32 lapic_irr[WINDOWS_VCPU_COUNT][8];
    u64 lapic_last_tsc[WINDOWS_VCPU_COUNT];
    u64 lapic_base[WINDOWS_VCPU_COUNT];
    /* IA32_TSC_DEADLINE：Windows 11 优先用 TSC-deadline 单次定时器；
     * 只有 MMIO initial-count 路径会在该模式下永久等不到中断。 */
    u64 tsc_deadline[WINDOWS_VCPU_COUNT];
    u64 hpet_config;
    u64 hpet_counter_base;
    u64 hpet_tsc_base;
    u64 hpet_t0_config;
    u64 hpet_t0_comparator;
    u64 hpet_t0_last_tsc;
    u32 pci_mch[64];
    u32 pci_lpc[64];
    u8 pm_io[16];
    int initialized;
    int irq_armed;
};

static struct windows_pc_state g_pc;
/* TPR shadow：开启后 CR8（Windows IRQL）读写由硬件转发到该页，
 * 不再每次 HAL 自旋锁进出都产生 VM-exit。硬件只写 0x80 处的 TPR。 */
static u8 g_vapic_page[WINDOWS_VCPU_COUNT][4096]
    __attribute__((aligned(4096)));
static u8 g_vapic_shadow[WINDOWS_VCPU_COUNT];
static u64 g_win_nt_base;
/* guest 复位（0xCF9）后 Windows 会重新加载 ntoskrnl：进程表、EPROCESS
 * 地址和 KeBugCheckEx 探针缓存全部失效。用这个 epoch 计数让各探针
 * 在每次复位后重新学习，而不是握着上一个 boot 的静态状态。 */
static u32 g_win_boot_epoch = 1;
static u32 g_hpet_irq_count;
static u32 g_win_eoi_count;
static u32 g_win_last_eoi_vec;
static u32 g_win_irq_accept_count;
static u8 g_win_last_irq_vec;
extern int windows_acpi_build(void);
extern u64 serial_tsc_per_ms(void);
static void windows_log_sleep_caller(void);
static u64 windows_gva_to_gpa(u64 gva);
static u64 windows_gva_to_gpa_cr3(u64 cr3, u64 gva);
static u64 windows_read_gva(u64 gva, void *dst, u32 size);
static int windows_write_gva_byte(u64 gva, u8 value);
static void windows_dump_devnode_tree(u64 root);
static void windows_log_loaded_modules(u64 culprit);

static u64 rdtsc_local(void) {
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}

static void zero_bytes(void *ptr, u64 size) {
    u8 *p = (u8 *)ptr;
    for (u64 i = 0; i < size; i++) p[i] = 0;
}

u32 windows_platform_tpr(u32 id) {
    if (id >= WINDOWS_VCPU_COUNT) id = 0;
    if (g_vapic_shadow[id]) return g_vapic_page[id][0x80];
    return g_pc.lapic_tpr[id];
}

static u32 windows_platform_ppr(u32 id) {
    u32 ppr = windows_platform_tpr(id) & 0xFF;
    if (id >= WINDOWS_VCPU_COUNT) return ppr;
    for (int reg = 7; reg >= 0; reg--) {
        u32 bits = g_pc.lapic_isr[id][reg];
        if (!bits) continue;
        int bit = 31;
        while (bit >= 0 && !(bits & (1u << bit))) bit--;
        if (bit >= 0) {
            u32 isr_ppr = (u32)(reg * 32 + bit) & 0xF0;
            if (isr_ppr > ppr) ppr = isr_ppr;
        }
        break;
    }
    return ppr;
}

u64 windows_platform_vapic_page_phys(u32 id) {
    if (id >= WINDOWS_VCPU_COUNT) id = 0;
    return vmx_kernel_virt_to_phys(g_vapic_page[id]);
}

void windows_platform_tpr_shadow_init(u32 id) {
    if (id >= WINDOWS_VCPU_COUNT) id = 0;
    zero_bytes(g_vapic_page[id], sizeof(g_vapic_page[id]));
    g_vapic_page[id][0x80] = (u8)(g_pc.lapic_tpr[id] & 0xFF);
    g_vapic_shadow[id] = 1;
}

static u32 *pci_config_slot(u8 dev, u8 fn) {
    if (dev == 0 && fn == 0) return g_pc.pci_mch;
    if (dev == 0x1F && fn == 0) return g_pc.pci_lpc;
    return (u32 *)0;
}

static struct win_disk *win_disk_by_dev(u8 dev) {
    return dev == g_disk.dev ? &g_disk : (struct win_disk *)0;
}

static u32 pci_disk_dword(struct win_disk *d, u8 reg) {
    switch (reg) {
    case 0x00: return 0x10011AF4u; /* virtio-blk legacy */
    /* 状态字 bit4 = Capabilities List，否则 OS 不会去读 0x34/0xA0 */
    case 0x04: return (d->cmd & 0xFFFFu) | 0x00100000u;
    case 0x08: return 0x01000000u; /* mass storage */
    case 0x10: return (d->bar & 0xFFFFFFC0u) | 1u;
    case 0x2C: return 0x00021AF4u; /* subsystem: virtio block */
    case 0x34: return 0x000000A0u; /* capabilities list → 0xA0 */
    case 0x3C: return 0x00000100u | d->iline;
    /* MSI：byte0=Capability ID 0x05，byte1=next(0)，byte2..3=Message Control */
    case 0xA0: return 0x00000005u | ((d->msi_ctrl & 0xFFFFu) << 16);
    case 0xA4: return d->msi_addr_lo;
    case 0xA8: return d->msi_addr_hi;
    case 0xAC: return d->msi_data & 0xFFFFu;
    default: return 0;
    }
}

static u32 pci_config_dword(u8 bus, u8 dev, u8 fn, u8 reg) {
    if (bus == 0 && fn == 0) {
        if (dev == WINDOWS_VGA_DEV) return win_vga_pci_dword(reg);
        struct win_disk *d = win_disk_by_dev(dev);
        if (d) {
            static u32 seen;
            if (seen < 4) {
                seen++;
                log_hex64("[WIN] pci virtio cfg=",
                          ((u64)reg << 32) | ((u64)dev << 8) | seen);
            }
            return pci_disk_dword(d, reg);
        }
    }
    u32 *slot = pci_config_slot(dev, fn);
    if (bus != 0 || !slot) return 0xFFFFFFFFu;
    return slot[reg >> 2];
}

static void pci_config_write(u8 bus, u8 dev, u8 fn, u8 reg, u32 value) {
    if (bus == 0 && fn == 0) {
        if (dev == WINDOWS_VGA_DEV) {
            win_vga_pci_write(reg, value);
            return;
        }
        struct win_disk *d = win_disk_by_dev(dev);
        if (d) {
            if (reg == 0x04) d->cmd = value & 0xFFFFu;
            else if (reg == 0x10) d->bar = value;
            else if (reg == 0x3C) d->iline = (u8)value;
            else if (reg == 0xA0) {
                d->msi_ctrl = (value >> 16) & 0xFFFFu;
                log_hex64("[WIN] msi ctrl=", d->msi_ctrl);
            } else if (reg == 0xA4) {
                d->msi_addr_lo = value & 0xFFFFFFFCu;
                log_hex64("[WIN] msi addr=", d->msi_addr_lo);
            } else if (reg == 0xA8) {
                d->msi_addr_hi = value;
            } else if (reg == 0xAC) {
                d->msi_data = value & 0xFFFFu;
                log_hex64("[WIN] msi data=", d->msi_data);
            }
            return;
        }
    }
    u32 *slot = pci_config_slot(dev, fn);
    if (bus != 0 || !slot) return;
    slot[reg >> 2] = value;
}

#define WIN_VBLK_QSZ 64u

static u32 g_disk_reads;
static u32 g_disk_writes;
static u32 g_vblk_notify;
static u32 g_vblk_complete;
static u32 g_vblk_io_count;
static u32 g_vblk_last_off;
static u32 g_vblk_last_value;
#define VBLK_TRACE_N 128u
static u32 g_vblk_trace_pos;
static u32 g_vblk_trace_count;
static u32 g_vblk_trace_off[VBLK_TRACE_N];
static u32 g_vblk_trace_value[VBLK_TRACE_N];
static u64 g_viostor_base, g_viostor_size;
static u64 g_viostor_drvobj;
static u64 g_storport_base, g_storport_size;
struct win_drv_entry_probe {
    const char *tag;
    u64 va;
    u8 saved;
    u8 state; /* 0=idle, 1=armed, 2=hit, 3=rejected */
};
static struct win_drv_entry_probe g_drv_entry_probes[] = {
    { "viostor", 0, 0, 0 },
    { "disk", 0, 0, 0 },
    { "partmgr", 0, 0, 0 },
    { "storahci", 0, 0, 0 },
    { "stornvme", 0, 0, 0 },
};
static u32 g_vblk_last_type;
static u32 g_vblk_last_status;
static u32 g_vblk_last_why;
static u32 g_vblk_last_len;
static u64 g_vblk_last_lba;

u32 windows_platform_disk_reads(void) {
    return g_disk_reads;
}

u32 windows_platform_disk_writes(void) {
    return g_disk_writes;
}

/* 取 guest 页的 HPA；未映射时按需分配一页（与 EPT violation 处理一致）。
 * 设备 DMA 写 guest 缓冲不经过 EPT violation，所以这里必须自己补映射，
 * 否则 bootmgr 读 BCD 时缓冲区页未建立 → 读失败 → 0xC0000185。 */
static u64 gpa_page_map(u64 gpa_page) {
    u64 hpa = ept_gpa_to_hpa(gpa_page);
    if (hpa) return hpa;
    dkm_dma_buffer buf;
    if (dma_alloc_guest_pages(1, EPT_PAGE_SIZE, &buf) != 0) return 0;
    if (ept_map_range(gpa_page, buf.phys, EPT_PAGE_SIZE, EPT_RWX) != 0)
        return 0;
    return buf.phys;
}

static int gpa_copy(u64 gpa, u8 *host, u32 len, int to_guest) {
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    if (!hhdm || !host) return -1;
    while (len) {
        u32 chunk = (u32)(0x1000u - (gpa & 0xFFFu));
        if (chunk > len) chunk = len;
        u64 hpa = gpa_page_map(gpa & ~0xFFFULL);
        if (!hpa) return -1;
        u8 *page = (u8 *)(hhdm + hpa + (gpa & 0xFFFu));
        for (u32 i = 0; i < chunk; i++) {
            if (to_guest) page[i] = host[i];
            else host[i] = page[i];
        }
        host += chunk;
        gpa += chunk;
        len -= chunk;
    }
    return 0;
}

/* ===== DESHABWIN 卷（宿主机 GPT p3）→ 单分区合成 GPT 视图 =====
 *
 * Guest 只应看到 Windows 系统卷，不能看到 Deshab 的 p1（ESP）/p2（ext4）。
 * 因此这里给出一块"只含一个 NTFS 分区"的虚拟磁盘：
 *   LBA 0..33    合成的 protective MBR + GPT 头 + 分区表（内存中）
 *   LBA 2048 起  直通宿主机块设备上的 p3 起始 LBA
 * 分区/磁盘 GUID 与 boot capsule BCD 中 device 元素记录的 GUID 一致。
 */

static u32 crc32_ieee(const u8 *data, u64 len) {
    u32 crc = 0xFFFFFFFFu;
    for (u64 i = 0; i < len; i++) {
        crc ^= data[i];
        for (u32 b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void put32(u8 *p, u32 v) {
    p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}

static void put64(u8 *p, u64 v) {
    for (u32 i = 0; i < 8; i++) p[i] = (u8)(v >> (i * 8));
}

static const dkm_block_api *win_os_block(void) {
    const dkm_block_api *blk = block_get_api();
    if (!blk || !blk->read || blk->device_count() == 0) return 0;
    return blk;
}

/* 在宿主机某块设备的 GPT 中定位 Microsoft basic data 分区（p3）。
 * 返回 1 = 找到。 */
static int win_os_scan_device(const dkm_block_api *blk, u32 index) {
#define WIN_OS_SCAN_FAIL(reason) do { \
        log_hex64("[WINOS] scan dev=", index); \
        log_hex64("[WINOS] fail=", (reason)); \
        return 0; \
    } while (0)
    if (blk->sector_size && blk->sector_size(index) != 512)
        WIN_OS_SCAN_FAIL(1);
    u8 hdr[512];
    if (blk->read(index, 1, 1, hdr) != 0) WIN_OS_SCAN_FAIL(2);
    for (u32 i = 0; i < 8; i++)
        if (hdr[i] != (u8)g_gpt_sig[i]) WIN_OS_SCAN_FAIL(3);
    u32 hsize = 0;
    for (u32 i = 0; i < 4; i++) hsize |= (u32)hdr[12 + i] << (i * 8);
    if (hsize < 92 || hsize > 512) WIN_OS_SCAN_FAIL(4);
    u32 hcrc = 0;
    for (u32 i = 0; i < 4; i++) hcrc |= (u32)hdr[16 + i] << (i * 8);
    hdr[16] = hdr[17] = hdr[18] = hdr[19] = 0;
    u32 actual_hcrc = crc32_ieee(hdr, hsize);
    hdr[16] = (u8)hcrc; hdr[17] = (u8)(hcrc >> 8);
    hdr[18] = (u8)(hcrc >> 16); hdr[19] = (u8)(hcrc >> 24);
    if (hcrc != actual_hcrc) WIN_OS_SCAN_FAIL(5);

    static u8 ents[WIN_OS_GPT_ENTRIES * WIN_OS_GPT_ENTRY_SZ];
    u32 count = 0, esize = 0;
    for (u32 i = 0; i < 4; i++) count |= (u32)hdr[80 + i] << (i * 8);
    for (u32 i = 0; i < 4; i++) esize |= (u32)hdr[84 + i] << (i * 8);
    if (esize != WIN_OS_GPT_ENTRY_SZ || count == 0 || count > WIN_OS_GPT_ENTRIES)
        WIN_OS_SCAN_FAIL(6);
    u64 entry_lba = 0;
    for (u32 i = 0; i < 8; i++) entry_lba |= (u64)hdr[72 + i] << (i * 8);
    u64 host_sectors = blk->sector_count ? blk->sector_count(index) : 0;
    if (!entry_lba || !host_sectors || entry_lba >= host_sectors)
        WIN_OS_SCAN_FAIL(7);
    u64 bytes = (u64)count * esize;
    if (bytes > sizeof(ents)) WIN_OS_SCAN_FAIL(8);
    u64 entry_sectors = (bytes + 511u) / 512u;
    if (entry_sectors > host_sectors - entry_lba) WIN_OS_SCAN_FAIL(9);

    for (u64 off = 0; off < bytes; off += 4096) {
        u64 chunk = bytes - off;
        if (chunk > 4096) chunk = 4096;
        if (blk->read(index, entry_lba + off / 512, (u32)(chunk / 512),
                      ents + off) != 0)
            WIN_OS_SCAN_FAIL(10);
    }
    u32 entries_crc = 0;
    for (u32 i = 0; i < 4; i++) entries_crc |= (u32)hdr[88 + i] << (i * 8);
    if (entries_crc != crc32_ieee(ents, bytes)) WIN_OS_SCAN_FAIL(11);
    u64 first_usable = 0, last_usable = 0;
    for (u32 i = 0; i < 8; i++) first_usable |= (u64)hdr[40 + i] << (i * 8);
    for (u32 i = 0; i < 8; i++) last_usable |= (u64)hdr[48 + i] << (i * 8);
    if (first_usable < 34 || last_usable < first_usable ||
        last_usable >= host_sectors) WIN_OS_SCAN_FAIL(12);

    int found = 0;
    u64 best = 0, best_first = 0;
    if (index == 1) {
        log_hex64("[WINOS] host_sectors=", host_sectors);
        log_hex64("[WINOS] first_usable=", first_usable);
        log_hex64("[WINOS] last_usable=", last_usable);
        log_hex64("[WINOS] entry_lba=", entry_lba);
        log_hex64("[WINOS] bytes=", bytes);
    }
    for (u32 i = 0; i < count; i++) {
        u8 *e = ents + (u64)i * esize;
        if (index == 1 && i < 2) {
            u64 w0 = 0, w1 = 0, w7 = 0, w8 = 0;
            for (u32 b = 0; b < 8; b++) {
                w0 |= (u64)e[b] << (b * 8);
                w1 |= (u64)e[32 + b] << (b * 8);
                w7 |= (u64)e[56 + b] << (b * 8);
                w8 |= (u64)e[8 + b] << (b * 8);
            }
            log_hex64("[WINOS] entry=", i);
            log_hex64("[WINOS] type0=", w0);
            log_hex64("[WINOS] type1=", w8);
            log_hex64("[WINOS] first=", w1);
            log_hex64("[WINOS] name0=", w7);
        }
        int type_match = 1;
        for (u32 b = 0; b < 16; b++)
            if (e[b] != g_os_basic_data_type[b]) { type_match = 0; break; }
        int legacy_type = 1;
        for (u32 b = 0; b < 16; b++)
            if (e[b] != g_os_legacy_bad_type[b]) { legacy_type = 0; break; }
        if (!type_match && !legacy_type) continue;

        int guid_match = 1;
        for (u32 b = 0; b < 16; b++)
            if (e[16 + b] != g_os_part_guid[b]) { guid_match = 0; break; }
        if (legacy_type && !guid_match) continue;

        static const u16 os_name[9] = {
            'D','E','S','H','A','B','W','I','N'
        };
        int name_match = 1;
        for (u32 n = 0; n < 9; n++) {
            u16 c = (u16)(e[56 + n * 2] | ((u16)e[57 + n * 2] << 8));
            if (c != os_name[n]) { name_match = 0; break; }
        }
        if (!guid_match && !name_match) {
            if (index == 1 && i == 1) {
                log_hex64("[WINOS] reject guid=", guid_match);
                log_hex64("[WINOS] reject name=", name_match);
            }
            continue;
        }

        u64 first = 0, last = 0;
        for (u32 b = 0; b < 8; b++) {
            first |= (u64)e[32 + b] << (b * 8);
            last |= (u64)e[40 + b] << (b * 8);
        }
        if (last < first || last == 0xFFFFFFFFFFFFFFFFULL) {
            if (index == 1 && i == 1) log_hex64("[WINOS] reject range=", 1);
            continue;
        }
        if (first < first_usable || last > last_usable) {
            if (index == 1 && i == 1) {
                log_hex64("[WINOS] reject range=", 2);
                log_hex64("[WINOS] cand first=", first);
                log_hex64("[WINOS] cand last=", last);
            }
            continue;
        }
        u64 sectors = last - first + 1;
        if (first > last || sectors == 0) continue;
        if (first + sectors < first) continue;
        if (first + sectors > host_sectors) {
            if (index == 1 && i == 1) log_hex64("[WINOS] reject range=", 3);
            continue;
        }
        if (index == 1 && i == 1) log_hex64("[WINOS] accepted candidate=", first);
        if (found) WIN_OS_SCAN_FAIL(13); /* 多个匹配系统卷时不得猜测。 */
        best = sectors;
        best_first = first;
        found = 1;
    }
    if (!found) WIN_OS_SCAN_FAIL(14);
#undef WIN_OS_SCAN_FAIL
    g_os.index = index;
    g_os.first_lba = best_first;
    g_os.sectors = best;
    g_os.ready = 1;
    return 1;
}

static int win_os_locate(void) {
    const dkm_block_api *blk = win_os_block();
    if (!blk) return -1;
    u32 count = blk->device_count();
    for (u32 i = 0; i < count; i++) {
        if (win_os_scan_device(blk, i)) {
            log_hex64("[WIN] os block dev=", i);
            return 0;
        }
    }
    return -1;
}

/* 合成 LBA 0..33：protective MBR + GPT 头 + 两个分区表项（ESP / NTFS）。 */
static void disk_build_meta(void) {
    zero_bytes(g_os_meta, sizeof(g_os_meta));
    u64 total = g_disk.total_sectors;

    /* protective MBR */
    u8 *mbr = g_os_meta;
    u8 *pe = mbr + 0x1BE;
    pe[0] = 0x00;
    pe[1] = 0xFE; pe[2] = 0xFF; pe[3] = 0xFF;
    pe[4] = 0xEE;
    pe[5] = 0xFE; pe[6] = 0xFF; pe[7] = 0xFF;
    put32(pe + 8, 1);
    put32(pe + 12, total > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (u32)total);
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
    put32(mbr + 0x1B8, WIN_OS_DISK_SIG);

    /* 分区表（LBA 2..33）：条目 0 = ESP(FAT32)，条目 1 = DESHABWIN(NTFS) */
    u8 *e = g_os_meta + 1024;
    for (u32 i = 0; i < 16; i++) e[i] = g_esp_type[i];
    for (u32 i = 0; i < 16; i++) e[16 + i] = g_esp_part_guid[i];
    put64(e + 32, g_disk.esp_lba);
    put64(e + 40, g_disk.esp_lba + g_disk.esp_sectors - 1);
    static const u16 esp_name[] = { 'D','E','S','H','A','B','B','O','O','T' };
    for (u32 i = 0; i < 10; i++) {
        e[56 + i * 2] = (u8)esp_name[i];
        e[56 + i * 2 + 1] = 0;
    }

    u8 *o = e + WIN_OS_GPT_ENTRY_SZ;
    for (u32 i = 0; i < 16; i++) o[i] = g_os_basic_data_type[i];
    for (u32 i = 0; i < 16; i++) o[16 + i] = g_os_part_guid[i];
    put64(o + 32, g_disk.os_lba);
    put64(o + 40, g_disk.os_lba + g_disk.os_sectors - 1);
    static const u16 os_name[] = { 'D','E','S','H','A','B','W','I','N' };
    for (u32 i = 0; i < 9; i++) {
        o[56 + i * 2] = (u8)os_name[i];
        o[56 + i * 2 + 1] = 0;
    }

    /* GPT 头（LBA 1）：CRC 依赖分区表，必须最后写 */
    u8 *h = g_os_meta + 512;
    for (u32 i = 0; i < 8; i++) h[i] = (u8)g_gpt_sig[i];
    put32(h + 8, 0x00010000u);
    put32(h + 12, 92);
    put32(h + 16, 0);
    put32(h + 20, 0);
    put64(h + 24, 1);                    /* MyLBA */
    put64(h + 32, total - 1);            /* AlternateLBA（不实际写出备份头） */
    put64(h + 40, 34);                   /* FirstUsableLBA */
    put64(h + 48, total - 34);           /* LastUsableLBA */
    for (u32 i = 0; i < 16; i++) h[56 + i] = g_os_disk_guid[i];
    put64(h + 72, 2);                    /* PartitionEntryLBA */
    put32(h + 80, WIN_OS_GPT_ENTRIES);
    put32(h + 84, WIN_OS_GPT_ENTRY_SZ);
    put32(h + 88, crc32_ieee(g_os_meta + 1024, WIN_OS_GPT_ENTRIES *
                             WIN_OS_GPT_ENTRY_SZ));
    put32(h + 16, crc32_ieee(h, 92));

    /* 末尾备份 GPT：LastUsable=total-34，备份分区表在 total-33..total-2，
     * 备份头在 total-1。g_os_tail 从 total-34 开始，因此表项偏移 1 扇区。 */
    zero_bytes(g_os_tail, sizeof(g_os_tail));
    for (u32 i = 0; i < WIN_OS_GPT_ENTRIES * WIN_OS_GPT_ENTRY_SZ; i++)
        g_os_tail[512 + i] = g_os_meta[1024 + i];
    u8 *th = g_os_tail + 33u * 512u;
    for (u32 i = 0; i < 8; i++) th[i] = (u8)g_gpt_sig[i];
    put32(th + 8, 0x00010000u);
    put32(th + 12, 92);
    put32(th + 16, 0);
    put32(th + 20, 0);
    put64(th + 24, total - 1);
    put64(th + 32, 1);
    put64(th + 40, 34);
    put64(th + 48, total - 34);
    for (u32 i = 0; i < 16; i++) th[56 + i] = g_os_disk_guid[i];
    put64(th + 72, total - 33);
    put32(th + 80, WIN_OS_GPT_ENTRIES);
    put32(th + 84, WIN_OS_GPT_ENTRY_SZ);
    put32(th + 88, crc32_ieee(g_os_tail + 512, WIN_OS_GPT_ENTRIES *
                              WIN_OS_GPT_ENTRY_SZ));
    put32(th + 16, crc32_ieee(th, 92));
}

/* 分区布局依赖 boot capsule 大小，而 windows_platform_init 时 loader 还没
 * 置 loaded=1（windows_guest_get_info 返回 NULL），所以推迟到首次访问磁盘
 * （OVMF 读容量）时再合成。 */
static void disk_ensure_layout(void) {
    if (g_disk.laid_out) return;
    const struct windows_guest_info *info = windows_guest_get_info();
    if (!info || !info->esp_image_size || !g_os.sectors) return;
    g_disk.esp_lba = WIN_ESP_LBA;
    g_disk.esp_sectors = (info->esp_image_size - WIN_ESP_IMG_OFFSET) / 512u;
    g_disk.os_lba = g_disk.esp_lba + g_disk.esp_sectors;
    g_disk.os_sectors = g_os.sectors;
    /* 末尾额外 33 扇区只用于备份 GPT，不进入任何分区 */
    g_disk.total_sectors = g_disk.os_lba + g_disk.os_sectors + WIN_OS_GPT_SECTORS;
    disk_build_meta();
    g_disk.laid_out = 1;
    log_hex64("[WIN] disk sectors=", g_disk.total_sectors);
    log_hex64("[WIN] disk esp lba=", g_disk.esp_lba);
    log_hex64("[WIN] disk os lba=", g_disk.os_lba);
}

/* 虚拟磁盘访问：off 字节偏移，buf 为主机缓冲，to_buf=1 读盘，0 写盘。
 * 每个区域独立裁剪；跨区请求由循环拆分，绝不把 NTFS 之后的宿主扇区
 * 当作 DESHABWIN 的延续。 */
static int disk_io(u64 off, u8 *buf, u32 len, int to_buf) {
    const struct windows_guest_info *info = windows_guest_get_info();
    const dkm_block_api *blk = win_os_block();
    if (!g_disk.laid_out || !buf) return -1;
    if (g_disk.os_lba <= g_disk.esp_lba || !g_disk.os_sectors ||
        g_disk.total_sectors <= g_disk.os_lba + g_disk.os_sectors)
        return -1;
    if (off > g_disk.total_sectors * 512u ||
        (u64)len > g_disk.total_sectors * 512u - off)
        return -2;
    while (len) {
        u64 lba = off >> 9;
        u32 rel = (u32)(off & 511u);
        u64 region_start, region_end;
        enum { R_META, R_HOLE, R_ESP, R_OS, R_TAIL } region;

        if (lba < WIN_OS_GPT_SECTORS) {
            region = R_META;
            region_start = 0;
            region_end = WIN_OS_GPT_SECTORS;
        } else if (lba < WIN_ESP_LBA) {
            region = R_HOLE;
            region_start = WIN_OS_GPT_SECTORS;
            region_end = WIN_ESP_LBA;
        } else if (lba < g_disk.os_lba) {
            region = R_ESP;
            region_start = g_disk.esp_lba;
            region_end = g_disk.os_lba;
        } else if (lba < g_disk.os_lba + g_disk.os_sectors) {
            region = R_OS;
            region_start = g_disk.os_lba;
            region_end = g_disk.os_lba + g_disk.os_sectors;
        } else {
            region = R_TAIL;
            region_start = g_disk.os_lba + g_disk.os_sectors;
            region_end = g_disk.total_sectors;
        }

        u64 region_bytes = (region_end - region_start) * 512u;
        u64 within = off - region_start * 512u;
        u32 chunk = (u32)((region_bytes - within) > len
                          ? len : region_bytes - within);
        if (!chunk) return -3;

        win_req_ring_add(to_buf ? 0 : 1, (u8)region, lba, chunk);

        if (region == R_META || region == R_TAIL) {
            u8 *backing = region == R_META ? g_os_meta : g_os_tail;
            u64 bo = within;
            u64 capacity = region == R_META ? sizeof(g_os_meta) : sizeof(g_os_tail);
            if (bo + chunk > capacity) return -4;
            for (u32 i = 0; i < chunk; i++) {
                if (to_buf) buf[i] = backing[bo + i];
                else backing[bo + i] = buf[i];
            }
        } else if (region == R_HOLE) {
            /* 第一个可用 LBA 之前是保留空洞，不是 g_os_meta 的延伸。 */
            if (!to_buf) return -5;
            for (u32 i = 0; i < chunk; i++) buf[i] = 0;
        } else if (region == R_ESP) {
            if (!info || !info->esp_image ||
                info->esp_image_size < WIN_ESP_IMG_OFFSET)
                return -6;
            u64 eo = WIN_ESP_IMG_OFFSET + within;
            if (eo + chunk > info->esp_image_size) return -7;
            u8 *img = (u8 *)info->esp_image + eo;
            for (u32 i = 0; i < chunk; i++) {
                if (to_buf) buf[i] = img[i];
                else img[i] = buf[i];
            }
        } else {
            if (!blk || !g_os.ready) {
                g_os_io_errs++;
                log_hex64("[WINIO] os not-ready lba=", lba);
                return -8;
            }
            u64 host = g_os.first_lba + (lba - g_disk.os_lba);
            u64 os_left = g_disk.os_lba + g_disk.os_sectors - lba;
            if (lba >= g_disk.os_lba + g_disk.os_sectors || !os_left) {
                g_os_io_errs++;
                log_hex64("[WINIO] os past-end lba=", lba);
                return -9;
            }
            u64 trace_val = 0;
            int want_trace = to_buf && g_os_trace_logged < 40;
            if (!rel && !(chunk & 511u) && chunk >= 512) {
                u32 n = chunk / 512;
                if (n > 8) n = 8;
                if ((u64)n > os_left) {
                    g_os_io_errs++;
                    log_hex64("[WINIO] os overlap-end lba=", lba);
                    return -10;
                }
                int rc = to_buf ? blk->read(g_os.index, host, n, buf)
                                : blk->write(g_os.index, host, n, buf);
                if (rc != 0) {
                    g_os_io_errs++;
                    log_hex64("[WINIO] os rw err lba=", lba);
                    log_hex64("[WINIO] os rw err rc=", (u64)(u32)rc);
                    return -11;
                }
                if (to_buf) g_os_io_reads++;
                else g_os_io_writes++;
                if (want_trace) {
                    trace_val = *(u64 *)buf;
                    g_os_trace_logged++;
                    log_hex64("[WINIO] os rd lba=", lba);
                    log_hex64("[WINIO] os rd host=", host);
                    log_hex64("[WINIO] os rd len=", n * 512u);
                    log_hex64("[WINIO] os rd data0=", trace_val);
                }
                chunk = n * 512u;
            } else {
                u32 sector_chunk = 512 - rel;
                if (sector_chunk > chunk) sector_chunk = chunk;
                if (host < g_os.first_lba ||
                    host - g_os.first_lba >= g_os.sectors) {
                    g_os_io_errs++;
                    log_hex64("[WINIO] os host-range lba=", lba);
                    return -12;
                }
                if (blk->read(g_os.index, host, 1, g_os_sec) != 0)
                {
                    g_os_io_errs++;
                    log_hex64("[WINIO] os pread err lba=", lba);
                    return -13;
                }
                if (to_buf) {
                    for (u32 i = 0; i < sector_chunk; i++)
                        buf[i] = g_os_sec[rel + i];
                    g_os_io_reads++;
                    if (want_trace) {
                        g_os_trace_logged++;
                        log_hex64("[WINIO] os prd lba=", lba);
                        log_hex64("[WINIO] os prd host=", host);
                        log_hex64("[WINIO] os prd rel=", rel);
                        log_hex64("[WINIO] os prd len=", sector_chunk);
                    }
                } else {
                    for (u32 i = 0; i < sector_chunk; i++)
                        g_os_sec[rel + i] = buf[i];
                    if (blk->write(g_os.index, host, 1, g_os_sec) != 0) {
                        g_os_io_errs++;
                        log_hex64("[WINIO] os pwrite err lba=", lba);
                        return -14;
                    }
                    g_os_io_writes++;
                }
                chunk = sector_chunk;
            }
        }
        off += chunk;
        buf += chunk;
        len -= chunk;
    }
    return 0;
}

/* 极简 strlen（freestanding 环境无 <string.h>） */
static u32 my_strlen(const char *s) {
    u32 n = 0;
    while (s[n]) n++;
    return n;
}

/* 在 virtio-blk 后端返回的数据里对 BCD 路径做 UTF-16LE patch。
 * 把宿主机绝对路径 "\\Code\\Deshab\\SYSTEM\\WIN\\Windows\\..." 改成
 * guest 设备相对路径 "\\Windows\\..."。 */
static void bcd_patch_u16(u8 *buf, u32 chunk,
                          const char *needle_a, const char *repl_a) {
    u32 na = my_strlen(needle_a);
    u32 ra = my_strlen(repl_a);
    u32 ns = na * 2;
    if (ns > chunk) return;
    for (u32 i = 0; i + ns <= chunk; i++) {
        int match = 1;
        for (u32 k = 0; k < na && match; k++)
            if (buf[i + k*2] != (u8)needle_a[k] || buf[i + k*2 + 1] != 0) match = 0;
        if (!match) continue;
        for (u32 k = 0; k < ra; k++) {
            buf[i + k*2] = (u8)repl_a[k];
            buf[i + k*2 + 1] = 0;
        }
        for (u32 k = ra; k < na; k++) {
            buf[i + k*2] = 0;
            buf[i + k*2 + 1] = 0;
        }
    }
}
/* 对 "Windows\\system32\\winload.efi" 这种前面有 null padding 的情况，
 * 补一个 "\\" 在最前面。 */
static void bcd_patch_leading_slash(u8 *buf, u32 chunk, const char *target_a) {
    u32 tlen = my_strlen(target_a);
    u32 bytes = tlen * 2;
    if (bytes > chunk) return;
    for (u32 i = 0; i + bytes <= chunk; i++) {
        int match = 1;
        for (u32 k = 0; k < tlen && match; k++)
            if (buf[i + k*2] != (u8)target_a[k] || buf[i + k*2 + 1] != 0) match = 0;
        if (!match) continue;
        /* 前面是不是连续 null？补一个 "\\" 在最前面 */
        if (i >= 2 && buf[i-2] == 0 && buf[i-1] == 0) {
            u32 j = i - 2;
            while (j >= 2 && buf[j-2] == 0 && buf[j-1] == 0) j -= 2;
            buf[j] = (u8)'\\';
            buf[j+1] = 0;
        }
    }
}

/* 单个 virtio-blk 设备的后端读写：把 g_os_io 与 Guest GPA 互拷。 */
static int vblk_backing_read(u64 off, u32 len, u64 gpa) {
    while (len) {
        u32 chunk = len > sizeof(g_os_io) ? (u32)sizeof(g_os_io) : len;
        if (disk_io(off, g_os_io, chunk, 1) != 0) return -1;

        /* ESP 区域 BCD path 修正 */
        bcd_patch_u16(g_os_io, chunk,
                      "\\Code\\Deshab\\SYSTEM\\WIN\\Windows\\system32\\winload.efi",
                      "\\Windows\\system32\\winload.efi");
        bcd_patch_u16(g_os_io, chunk,
                      "\\Code\\Deshab\\SYSTEM\\WIN\\Windows\\system32\\winresume.efi",
                      "\\Windows\\system32\\winresume.efi");
        bcd_patch_leading_slash(g_os_io, chunk,
                                "Windows\\system32\\winload.efi");
        bcd_patch_leading_slash(g_os_io, chunk,
                                "Windows\\system32\\winresume.efi");

        u32 done = 0;
        while (done < chunk) {
            u32 c = 0x1000u - (u32)((gpa + done) & 0xFFFu);
            if (c > chunk - done) c = chunk - done;
            if (gpa_copy(gpa + done, g_os_io + done, c, 1) != 0) return -1;
            done += c;
        }
        off += chunk;
        gpa += chunk;
        len -= chunk;
    }
    return 0;
}

static int vblk_backing_write(u64 off, u32 len, u64 gpa) {
    while (len) {
        u32 chunk = len > sizeof(g_os_io) ? (u32)sizeof(g_os_io) : len;
        u32 done = 0;
        while (done < chunk) {
            u32 c = 0x1000u - (u32)((gpa + done) & 0xFFFu);
            if (c > chunk - done) c = chunk - done;
            if (gpa_copy(gpa + done, g_os_io + done, c, 0) != 0) return -1;
            done += c;
        }
        if (disk_io(off, g_os_io, chunk, 0) != 0) return -1;
        off += chunk;
        gpa += chunk;
        len -= chunk;
    }
    return 0;
}

static void virtio_blk_complete(struct win_disk *d);

static u64 vblk_size(struct win_disk *d) {
    return d->total_sectors * 512u;
}

static void virtio_blk_complete(struct win_disk *vb) {
    if (!vb || !vb->pfn) return;
    g_vblk_complete++;
    u64 qbase = (u64)vb->pfn << 12;
    u64 avail = qbase + WIN_VBLK_QSZ * 16u;
    u16 avail_idx = 0;
    if (gpa_copy(avail + 2, (u8 *)&avail_idx, 2, 0) != 0) return;
    while (vb->last_avail != avail_idx) {
        u16 slot = vb->last_avail % WIN_VBLK_QSZ;
        u16 head = 0;
        if (gpa_copy(avail + 4 + (u64)slot * 2, (u8 *)&head, 2, 0) != 0) return;
        u8 hdr[16];
        u32 hdr_len = 0;
        u64 frag_gpa[WIN_VBLK_QSZ];
        u32 frag_len[WIN_VBLK_QSZ];
        u8 frag_wr[WIN_VBLK_QSZ];
        u32 frags = 0;
        u64 status_gpa = 0;
        u16 idx = head;
        for (u32 i = 0; i < 16; i++) hdr[i] = 0;
        u64 seen = 0;
        int complete = 0;
        for (u32 n = 0; n < WIN_VBLK_QSZ; n++) {
            if (idx >= WIN_VBLK_QSZ || (seen & (1ULL << idx))) break;
            seen |= 1ULL << idx;
            u8 raw[16];
            if (gpa_copy(qbase + (u64)idx * 16u, raw, 16, 0) != 0) return;
            u64 addr = 0;
            u32 len = 0;
            u16 flags = 0, next = 0;
            for (u32 b = 0; b < 8; b++) addr |= (u64)raw[b] << (b * 8);
            for (u32 b = 0; b < 4; b++) len |= (u32)raw[8 + b] << (b * 8);
            flags = (u16)(raw[12] | (raw[13] << 8));
            next = (u16)(raw[14] | (raw[15] << 8));
            int wr = (flags & 2) != 0;
            if (!wr && hdr_len < 16 && len) {
                u32 take = 16 - hdr_len;
                if (take > len) take = len;
                if (gpa_copy(addr, hdr + hdr_len, take, 0) != 0) return;
                hdr_len += take;
                if (take != len) break;
            } else if (wr && len == 1 && !(flags & 1)) {
                status_gpa = addr;
                complete = 1;
            } else if (len) {
                frag_gpa[frags] = addr;
                frag_len[frags] = len;
                frag_wr[frags++] = (u8)wr;
            }
            if (!(flags & 1)) break;
            idx = next;
        }
        u8 status = 2;
        u32 type = (u32)hdr[0] | ((u32)hdr[1] << 8) |
                   ((u32)hdr[2] << 16) | ((u32)hdr[3] << 24);
        u64 sector = 0;
        for (u32 b = 0; b < 8; b++) sector |= (u64)hdr[8 + b] << (b * 8);
        u64 off = sector * 512u;
        u32 data_len = 0;
        u32 why = 0;
        int data_write = frags > 0;
        if (data_write) {
            for (u32 f = 0; f < frags; f++) {
                if (frag_len[f] >= 0xffffffffU - data_len) { why = 3; break; }
                data_len += frag_len[f];
                if (type == 0 && !frag_wr[f]) data_write = 0;
                if (type == 1 && frag_wr[f]) data_write = 0;
            }
        }
        u64 cap = vblk_size(vb);
        if (hdr_len < 16) why = 1;
        else if (!complete) why = 2;
        else if (sector > cap / 512 || data_len > cap - off) why = 3;
        if (!why) {
            if (type == 0 && data_write) {
                u64 cursor = off;
                int copied = 1;
                for (u32 f = 0; f < frags; f++) {
                    if (vblk_backing_read(cursor, frag_len[f],
                                          frag_gpa[f]) != 0) {
                        copied = 0;
                        break;
                    }
                    cursor += frag_len[f];
                }
                if (copied) {
                    status = 0;
                    vb->reads++;
                    g_disk_reads = vb->reads;
                    if (vb->reads <= 32 || (vb->reads % 512) == 0) {
                        log_hex64("[WIN] disk n=", vb->reads);
                        log_hex64("[WIN] disk lba=", sector);
                        log_hex64("[WIN] disk len=", data_len);
                    }
                    if (sector == 0 &&
                        frags && frag_len[0] >= 16) {
                        static int sig;
                        if (!sig) {
                            sig = 1;
                            u64 word = 0;
                            for (int i = 0; i < 8; i++)
                                word |= (u64)g_os_io[i] << (i * 8);
                            log_hex64("[WIN] disk sig=", word);
                            u8 bpb[8];
                            if (gpa_copy(frag_gpa[0] + 11, bpb, 8, 0) == 0) {
                                u64 w = 0;
                                for (int b = 0; b < 8; b++)
                                    w |= (u64)bpb[b] << (b * 8);
                                log_hex64("[WIN] disk bpb=", w);
                            }
                        }
                    }
                } else {
                    why = 5;
                }
            } else if (type == 1 && data_write) {
                u64 cursor = off;
                int copied = 1;
                for (u32 f = 0; f < frags; f++) {
                    if (vblk_backing_write(cursor, frag_len[f],
                                           frag_gpa[f]) != 0) {
                        copied = 0;
                        break;
                    }
                    cursor += frag_len[f];
                }
                if (copied) {
                    status = 0;
                    vb->writes++;
                    g_disk_writes = vb->writes;
                    if (vb->writes <= 160 || (vb->writes % 1024) == 0) {
                        log_hex64("[WIN] disk wr n=", vb->writes);
                        log_hex64("[WIN] disk wr lba=", sector);
                        log_hex64("[WIN] disk wr len=", data_len);
                    }
                } else {
                    why = 5;
                }
            } else if ((type == 4 || type == 8) && data_len == 0) {
                status = 0;
            } else if (type == 8 && data_write && frags) {
                static u8 id[20] = "DESHABWIN";
                u32 left = 20;
                for (u32 f = 0; f < frags && left; f++) {
                    u32 n = frag_len[f] < left ? frag_len[f] : left;
                    if (gpa_copy(frag_gpa[f], id + (20 - left), n, 1) != 0)
                        break;
                    left -= n;
                }
                status = 0;
            } else if (type == 4) {
                status = 0;
            } else {
                why = 4;
            }
        }
        g_vblk_last_type = type;
        g_vblk_last_status = status;
        g_vblk_last_why = why;
        g_vblk_last_len = data_len;
        g_vblk_last_lba = sector;
        if (status != 0) {
            static u32 fails;
            if (fails < 64) {
                fails++;
                log_hex64("[WIN] disk fail n=", fails);
                log_hex64("[WIN] disk fail why=", why);
                log_hex64("[WIN] disk fail type=", type);
                log_hex64("[WIN] disk fail lba=", sector);
                log_hex64("[WIN] disk fail meta=",
                          ((u64)hdr_len << 32) | ((u64)frags << 24) | data_len);
            }
        }
        if (status_gpa) gpa_copy(status_gpa, &status, 1, 1);
        u64 used = (avail + 4 + (u64)WIN_VBLK_QSZ * 2 + 4095) & ~4095ULL;
        u16 used_idx = 0;
        gpa_copy(used + 2, (u8 *)&used_idx, 2, 0);
        u8 ent[8];
        for (u32 b = 0; b < 8; b++) ent[b] = 0;
        ent[0] = (u8)head;
        ent[1] = (u8)(head >> 8);
        /* The used length counts bytes written to the guest, including the
         * final status byte. OUT payload bytes were read, not written. */
        u32 wrote = complete ? 1u : 0u;
        if (status == 0 && type == 0) wrote += data_len;
        if (status == 0 && type == 8) wrote += data_len < 20 ? data_len : 20;
        for (u32 b = 0; b < 4; b++) ent[4 + b] = (u8)(wrote >> (b * 8));
        gpa_copy(used + 4 + (u64)(used_idx % WIN_VBLK_QSZ) * 8, ent, 8, 1);
        used_idx++;
        gpa_copy(used + 2, (u8 *)&used_idx, 2, 1);
        vb->last_avail++;
        vb->isr |= 1;
        /* 优先 MSI，若 MSI 已 enable 但 data/address 还没写（bootmgr 启动早期），
         * 则直接 queue INTx vector 绕过 IOAPIC mask——guest 不会永远等不到 completion。 */
        int injected = 0;
        if (vb->msi_ctrl & 1) {
            u8 msi_vec = (u8)(vb->msi_data & 0xFFu);
            u64 msi_addr = ((u64)vb->msi_addr_hi << 32) | vb->msi_addr_lo;
            if (msi_vec >= 0x10 &&
                ((msi_addr & 0xFFFFF000ULL) == 0xFEE00000ULL ||
                 (msi_addr & 0xFEE00000ULL) == 0xFEE00000ULL)) {
                vmx_guest_queue_irq(msi_vec);
                injected = 1;
            }
        }
        if (!injected) {
            /* INTx：直接 queue 到 LAPIC vector，绕过 IOAPIC mask 检查
             * （guest 在 MSI enable 后会 mask IOAPIC，但 virtio-blk
             * completion interrupt 必须送达才能让 bootmgr/winload 继续）。 */
            u8 vec = vb->gsi < 24 ? (u8)(0x20 + vb->gsi) : 0x2B;
            vmx_guest_queue_irq(vec);
        }
    }
}

static int virtio_blk_io(u16 port, int is_in, u32 size, u64 value, u64 *result) {
    struct win_disk *vb = &g_disk;
    u32 base = vb->bar & 0xFFFFFFC0u;
    if (!(vb->cmd & 1) || !base) return 0;
    if (port < base || port >= base + 0x40) return 0;
    u16 off = (u16)(port - base);
    g_vblk_io_count++;
    g_vblk_last_off = off | ((u32)is_in << 16);
    g_vblk_last_value = (u32)value;
    g_vblk_trace_off[g_vblk_trace_pos] = off | ((u32)is_in << 16);
    g_vblk_trace_value[g_vblk_trace_pos] = 0;
    g_vblk_trace_pos = (g_vblk_trace_pos + 1) % VBLK_TRACE_N;
    if (g_vblk_trace_count < VBLK_TRACE_N) g_vblk_trace_count++;
    if ((off == 0x14 || off == 0x18) && is_in) disk_ensure_layout();
    if (off == 0x00 && is_in) *result = 0; /* no optional features */
    else if (off == 0x04 && !is_in) vb->driver_feat = (u32)value;
    else if (off == 0x08 && !is_in) vb->pfn = (u32)value;
    else if (off == 0x0C && is_in) *result = WIN_VBLK_QSZ;
    else if (off == 0x12 && is_in) *result = vb->status;
    else if (off == 0x12 && !is_in) {
        vb->status = (u8)value;
        if (value == 0) vb->last_avail = 0;
        if (value & 4) {
            log_hex64("[WIN] virtio-blk driver ok dev=", vb->dev);
            log_hex64("[WIN] virtio-blk capacity=", vb->total_sectors);
        }
    } else if (off == 0x13 && is_in) {
        *result = vb->isr;
        vb->isr = 0;
    } else if (off == 0x10 && !is_in) {
        g_vblk_notify++;
        virtio_blk_complete(vb);
    } else if (off >= 0x14 && off < 0x1C && is_in) {
        u64 sectors = vb->total_sectors;
        *result = (sectors >> ((off - 0x14) * 8)) &
                  (size == 1 ? 0xFF : size == 2 ? 0xFFFF : 0xFFFFFFFF);
    }
    (void)size;
    g_vblk_trace_value[(g_vblk_trace_pos + VBLK_TRACE_N - 1) %
                       VBLK_TRACE_N] = (u32)(is_in ? *result : value);
    return 1;
}

/* CMOS/RTC 时间寄存器。
 *
 * OVMF 的 gRT->GetTime 走 PC AT RTC（端口 0x70/0x71）。原来这里对
 * 0x00/0x02/0x04/0x07/0x08/0x09/0x32 一律返回 0 → Month=0、Day=0，
 * EDK2 的 PcRtc 判定非法并返回 EFI_DEVICE_ERROR；bootmgr 的
 * BlGetTime 把它一路传成 STATUS_IO_DEVICE_ERROR (0xC0000185)，
 * BlInitializeLibrary 因此失败（实测调用点：bootmgfw RVA 0x5075e）。
 *
 * 这里生成一个合法、单调递增的时间：2026-01-01 12:00:00 起按 TSC 走。
 * 默认 BCD + 24 小时（状态寄存器 B = 0x02，bit2=0 表示 BCD）。
 */
static u8 g_cmos_status_b = 0x02;

static u8 cmos_bcd(u32 v) {
    return (u8)(((v / 10u) << 4) | (v % 10u));
}

static void cmos_now(u32 *year, u32 *mon, u32 *day,
                     u32 *hour, u32 *min, u32 *sec, u32 *wday) {
    /* 基准时间 2026-01-01 12:00:00，按 TSC 真实流逝秒数前进。
     * （固定时间会导致 Windows Boot Manager 的 30 秒倒计时永远走不完，
     * 菜单一直停在 CMOS 轮询循环里。）
     * 注意：从 1970-01-01 起算第 45292 天是 2094-01-01，不是 2026。
     * 2026-01-01 是第 20454 天。 */
    u64 base = 20454ULL * 86400ULL + 12ULL * 3600ULL;
    static u64 tsc_start;
    u64 per_ms = serial_tsc_per_ms();
    if (!per_ms) per_ms = 1000000ULL;
    u64 tsc = rdtsc_local();
    if (!tsc_start) tsc_start = tsc;
    u64 elapsed_s = (tsc - tsc_start) / (per_ms * 1000ULL);
    u64 now = base + elapsed_s;
    u64 days = now / 86400ULL;
    u64 rem = now % 86400ULL;
    *hour = (u32)(rem / 3600ULL);
    *min = (u32)((rem / 60ULL) % 60ULL);
    *sec = (u32)(rem % 60ULL);
    *wday = (u32)((days + 4ULL) % 7ULL);   /* 1970-01-01 是星期四 */
    u64 z = days + 719468ULL;
    u64 era = z / 146097ULL;
    u32 doe = (u32)(z - era * 146097ULL);
    u32 yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    u32 yy = (u32)yoe + (u32)era * 400u;
    u32 doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    u32 mp = (5u * doy + 2u) / 153u;
    u32 dd = doy - (153u * mp + 2u) / 5u + 1u;
    u32 mm = mp < 10u ? mp + 3u : mp - 9u;
    *year = yy + (mm <= 2u ? 1u : 0u);
    *mon = mm;
    *day = dd;
}

static u8 cmos_time_reg(u8 reg) {
    u32 y, mo, d, h, mi, s, wd;
    cmos_now(&y, &mo, &d, &h, &mi, &s, &wd);
    int bcd = (g_cmos_status_b & 0x04) == 0;   /* bit2=0 → BCD */
    u32 v;
    switch (reg & 0x7F) {
    case 0x00: v = s; break;
    case 0x02: v = mi; break;
    case 0x04: v = h; break;
    case 0x06: v = wd + 1; break;              /* 1..7 */
    case 0x07: v = d; break;
    case 0x08: v = mo; break;
    case 0x09: v = y % 100u; break;
    case 0x32: v = y / 100u; break;
    default: v = 0; break;
    }
    if ((reg & 0x7F) == 0x00) {
        static u8 last_s;
        static int s_inited;
        u8 bv = bcd ? cmos_bcd(v) : (u8)v;
        if (!s_inited || bv != last_s) {
            s_inited = 1;
            last_s = bv;
            log_hex64("[CMOS] sec=", v);
        }
    }
    return bcd ? cmos_bcd(v) : (u8)v;
}

static u8 cmos_read(u8 reg) {
    u8 val = 0;
    switch (reg & 0x7F) {
    case 0x00: case 0x02: case 0x04: case 0x06:
    case 0x07: case 0x08: case 0x09: case 0x32:
        val = cmos_time_reg(reg); break;
    case 0x0A: {
        /* 固定 UIP=0（0x26）：EDK2 的 RtcWaitToUpdate 会反复读寄存器 A 等
         * UIP 清零（索引不变 → 值必须稳定）。之前按索引切换翻转 UIP，
         * 奇偶性落到 1 时永远读到 0xA6（UIP=1）→ 超时 →
         * EFI_DEVICE_ERROR → bootmgr BlGetTime 失败 0xC0000185。
         * 时间固定不动时，"两次读 seconds 必须一致" 校验自然通过。 */
        val = 0x26;
        break;
    }
    case 0x0B: val = g_cmos_status_b; break;
    case 0x0C: val = 0; break;
    case 0x0D: val = 0x80; break;
    case 0x15: val = 0x80; break; /* 640 KiB base memory */
    case 0x16: val = 0x02; break;
    case 0x17: val = 0xFF; break; /* extended memory, capped at 65535 KiB */
    case 0x18: val = 0xFF; break;
    case 0x30: val = 0xFF; break;
    case 0x31: val = 0xFF; break;
    case 0x34: {
        u32 extended_64k = (WINDOWS_GUEST_RAM_SIZE >> 16) - 256;
        val = (u8)extended_64k; break;
    }
    case 0x35: {
        u32 extended_64k = (WINDOWS_GUEST_RAM_SIZE >> 16) - 256;
        val = (u8)(extended_64k >> 8); break;
    }
    case 0x5B: val = 0x00; break;
    case 0x5C: val = 0x00; break;
    /* CMOS 0x5D is bits 32..39 of above-4GiB memory in bytes.
     * 0x10 here advertises 64GiB while this platform only demand-maps
     * touched GPA pages; Windows then hot-adds and zeroes that range. */
    case 0x5D: val = 0x00; break;
    default: val = 0; break;
    }
    return val;
}

/* 只保存状态寄存器；时间寄存器保持由 TSC 生成。 */
static void cmos_write(u8 reg, u8 value) {
    if ((reg & 0x7F) == 0x0B) g_cmos_status_b = value & 0x7F;
}

static u8 fw_cfg_byte(u16 selector, u32 offset) {
    static const u8 signature[4] = { 'Q', 'E', 'M', 'U' };
    static const u8 id[4] = { 1, 0, 0, 0 }; /* FW_CFG_VERSION, no DMA */
    static const u8 ram_size[8] = {
        (u8)WINDOWS_GUEST_RAM_SIZE,
        (u8)(WINDOWS_GUEST_RAM_SIZE >> 8),
        (u8)(WINDOWS_GUEST_RAM_SIZE >> 16),
        (u8)(WINDOWS_GUEST_RAM_SIZE >> 24),
        0, 0, 0, 0
    };
    /* OFW path of the legacy virtio-blk at slot 3 function 0. */
    static const u8 bootorder[] =
        "/pci@i0cf8/scsi@3/disk@0,0\n";
    static const u8 shell[] = "no";
    static const u8 dir[] = {
0x00,
        0x00,
        0x00,
        0x02,
        0x00,
        0x00,
        0x00,
        0x1b,
        0x00,
        0x20,
        0x00,
        0x00,
        0x62,
        0x6f,
        0x6f,
        0x74,
        0x6f,
        0x72,
        0x64,
        0x65,
        0x72,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x02,
        0x00,
        0x21,
        0x00,
        0x00,
        0x6f,
        0x70,
        0x74,
        0x2f,
        0x6f,
        0x72,
        0x67,
        0x2e,
        0x74,
        0x69,
        0x61,
        0x6e,
        0x6f,
        0x63,
        0x6f,
        0x72,
        0x65,
        0x2f,
        0x45,
        0x46,
        0x49,
        0x53,
        0x68,
        0x65,
        0x6c,
        0x6c,
        0x53,
        0x75,
        0x70,
        0x70,
        0x6f,
        0x72,
        0x74,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00
    };
    if (selector == 0x0000 && offset < sizeof(signature))
        return signature[offset];
    if (selector == 0x0001 && offset < sizeof(id))
        return id[offset];
    if (selector == 0x0003 && offset < sizeof(ram_size))
        return ram_size[offset];
    if (selector == 0x000E && offset == 0)
        return 0; /* boot menu disabled */
    if (selector == 0x000F && offset < 4)
        return 0; /* maximum CPUs is supplied through ACPI later */
    if (selector == 0x0019 && offset < sizeof(dir))
        return dir[offset];
    if (selector == 0x0020 && offset < sizeof(bootorder) - 1)
        return bootorder[offset];
    if (selector == 0x0021 && offset < sizeof(shell) - 1)
        return shell[offset];
    return 0;
}

int windows_platform_io(u16 port, int is_in, u32 size, u64 value,
                        u64 *result, int *terminate) {
    if (!g_pc.initialized || !result || !terminate) return 0;
    *result = 0;
    *terminate = 0;
    if (win_vga_io(port, is_in, size, value, result)) return 1;
    if (win_vga_legacy_io(port, is_in, result)) return 1;
    if (virtio_blk_io(port, is_in, size, value, result)) return 1;
    if ((port == 0x60 || port == 0x64) && size == 1) {
        if (is_in) {
            *result = wk_in(&g_win_kbd, port);
            if (port == 0x64) {
                g_win_ps2_status_read = 1;
                static u32 ps2_logs;
                if (ps2_logs < 400) {
                    ps2_logs++;
                    log_hex64("[WIN] PS2 status read=", *result);
                }
            } else {
                static u32 ps2_data_logs;
                if (ps2_data_logs < 400) {
                    ps2_data_logs++;
                    log_hex64("[WIN] PS2 data read=", *result);
                }
            }
        } else {
            static u32 ps2_wr_logs;
            if (ps2_wr_logs < 64) {
                ps2_wr_logs++;
                log_hex64("[WIN] PS2 out port=", port);
                log_hex64("[WIN] PS2 out val=", value);
            }
            wk_out(&g_win_kbd, port, (u8)value);
        }
        return 1;
    }

    if (port == 0xCF8 && size == 4) {
        if (is_in) *result = g_pc.pci_addr;
        else g_pc.pci_addr = (u32)value;
        return 1;
    }
    if (port >= 0xCFC && port <= 0xCFF) {
        if (!(g_pc.pci_addr & PCI_CFG_ENABLE)) {
            *result = 0xFFFFFFFFu;
            return 1;
        }
        u8 bus = (u8)((g_pc.pci_addr >> 16) & 0xFF);
        u8 dev = (u8)((g_pc.pci_addr >> 11) & 0x1F);
        u8 fn = (u8)((g_pc.pci_addr >> 8) & 0x07);
        u8 reg = (u8)(g_pc.pci_addr & 0xFC);
        u32 data = pci_config_dword(bus, dev, fn, reg);
        u32 shift = (u32)(port - 0xCFC) * 8;
        if (is_in) {
            if (size == 1) *result = (data >> shift) & 0xFF;
            else if (size == 2) *result = (data >> shift) & 0xFFFF;
            else *result = data;
        } else {
            u32 mask = size == 1 ? 0xFFu << shift :
                       size == 2 ? 0xFFFFu << shift : 0xFFFFFFFFu;
            pci_config_write(bus, dev, fn, reg,
                             (data & ~mask) | (((u32)value << shift) & mask));
        }
        return 1;
    }

    if (port == 0x510) {
        if (is_in) {
            *result = g_pc.fw_cfg_selector;
        } else {
            g_pc.fw_cfg_selector = (u16)value;
            g_pc.fw_cfg_offset = 0;
            static u32 fw_logs;
            if (fw_logs < 16 || value == 0x21) {
                fw_logs++;
                log_hex64("[WIN] fwcfg sel=", value);
            }
        }
        return 1;
    }
    if (port == 0x511) {
        if (is_in) {
            u64 out = 0;
            for (u32 i = 0; i < size; i++) {
                out |= (u64)fw_cfg_byte(g_pc.fw_cfg_selector,
                                       g_pc.fw_cfg_offset++) << (i * 8);
            }
            *result = out;
        }
        return 1;
    }

    if (port == 0x70) {
        if (is_in) *result = g_pc.cmos_index;
        else {
            static u32 cmos_dbg;
            if (cmos_dbg < 512) {
                cmos_dbg++;
                log_hex64("[CMOS] idx=", (u8)value);
                log_hex64("[CMOS] rip=",
                          vmx_vmcs_read(VMCS_GUEST_RIP));
                log_hex64("[CMOS] cr3=",
                          vmx_vmcs_read(VMCS_GUEST_CR3));
            }
            g_pc.cmos_index = (u8)value;
        }
        return 1;
    }
    if (port == 0x71) {
        if (is_in) {
            u8 v = cmos_read(g_pc.cmos_index);
            static u32 cmos_rd_dbg;
            if (cmos_rd_dbg < 512) {
                cmos_rd_dbg++;
                log_hex64("[CMOS] rd idx=", g_pc.cmos_index);
                log_hex64("[CMOS] rd val=", v);
                log_hex64("[CMOS] rip=",
                          vmx_vmcs_read(VMCS_GUEST_RIP));
            }
            {
                static u32 stk_cnt, stk_dumps;
                stk_cnt++;
                if ((stk_cnt % 20000) == 0 && stk_dumps < 4) {
                    stk_dumps++;
                    u64 rsp = vmx_vmcs_read(VMCS_GUEST_RSP);
                    log_hex64("[STKD] rsp=", rsp);
                    for (u32 i = 0; i < 24; i++) {
                        u64 w = 0;
                        if (!windows_read_gva(rsp + (u64)i * 8, &w, 8)) break;
                        log_hex64("[STKD] w=", w);
                    }
                }
            }
            *result = v;
        } else {
            cmos_write(g_pc.cmos_index, (u8)value);
            static u32 cmos_wr_dbg;
            if (cmos_wr_dbg < 128) {
                cmos_wr_dbg++;
                log_hex64("[CMOS] wr idx=", g_pc.cmos_index);
                log_hex64("[CMOS] wr val=", (u8)value);
            }
        }
        return 1;
    }

    if (port >= 0x600 && port < 0x610) {
        u32 index = (u32)(port - 0x600);
        if (port >= 0x608 && port + size <= 0x60C) {
            u64 now = rdtsc_local();
            u64 tpm = serial_tsc_per_ms();
            u64 ticks;
            if (tpm) {
                u64 ms = now / tpm;
                u64 rem = now % tpm;
                ticks = ms * 3579ULL + rem * 3579ULL / tpm;
            } else {
                ticks = now / 559ULL;
            }
            u32 timer = (u32)ticks & 0x00FFFFFFu;
            if (is_in) *result = timer >> ((port - 0x608) * 8);
            return 1;
        }
        if (is_in) {
            u32 data = 0;
            for (u32 i = 0; i < size && index + i < 16; i++)
                data |= (u32)g_pc.pm_io[index + i] << (i * 8);
            *result = data;
        } else {
            if (port == 0x604 && (value & (1u << 13)) &&
                ((value >> 10) & 7) == 5) {
                static int off_logged;
                if (!off_logged) {
                    off_logged = 1;
                    log_hex64("[WINPWR] ACPI S5 shutdown value=", value);
                }
                *terminate = 1;
            }
            for (u32 i = 0; i < size && index + i < 16; i++)
                g_pc.pm_io[index + i] = (u8)(value >> (i * 8));
        }
        return 1;
    }
    if (port == 0x06 && is_in) {
        /* Firmware polls this dword until it changes. A stuck zero
         * livelocks SEC after the LPC PMBASE probe. */
        static int logged;
        if (!logged) {
            logged = 1;
            log_hex64("[WIN] port6 counter rip=", 0);
        }
        *result = (u32)(rdtsc_local() >> 4);
        return 1;
    }
    if (port == 0x92) {
        if (is_in) *result = 0x02; /* A20 enabled */
        else if (value & 1) {
            log_hex64("[WINPWR] port92 reset value=", value);
            g_win_reset_requested = 1;
            *terminate = 1;
        }
        return 1;
    }
    if (port == 0xCF9) {
        if (!is_in && (value & 0x06)) {
            windows_platform_log_power_reset(value);
            g_win_reset_requested = 1;
            *terminate = 1;
        }
        return 1;
    }
    if (port == 0x80 && !is_in) {
        static u8 last = 0xFF;
        static u32 count;
        u8 code = (u8)value;
        if (code != last && count < 96) {
            last = code;
            count++;
            log_hex64("[WIN] POST=", code);
        }
        return 1;
    }
    if (port == 0x402) {
        if (!is_in) {
            char c = (char)value;
            if (c >= 32 || c == '\n' || c == '\r') {
                extern void serial_putc(char c);
                serial_putc(c);
            }
        }
        return 1;
    }
    return 0;
}

int windows_platform_string_io(u16 port, int is_in, u32 size, u64 count,
                               u64 linear, int down) {
    if (size == 0 || size > 4 || count > 65536) return -1;
    for (u64 n = 0; n < count; n++) {
        u64 gpa = windows_gva_to_gpa(linear);
        if (!gpa) return -1;
        u64 value = 0;
        int terminate = 0;
        if (!is_in) {
            u8 raw[4];
            if (gpa_copy(gpa, raw, size, 0) != 0) return -1;
            for (u32 i = 0; i < size; i++) value |= (u64)raw[i] << (i * 8);
        }
        u64 result = 0;
        if (!windows_platform_io(port, is_in, size, value, &result, &terminate))
            result = is_in ? ~0ULL : 0;
        if (is_in) {
            u8 raw[4];
            for (u32 i = 0; i < size; i++) raw[i] = (u8)(result >> (i * 8));
            if (gpa_copy(gpa, raw, size, 1) != 0) return -1;
        }
        if (terminate) return -1;
        linear += down ? -(u64)size : (u64)size;
    }
    return 0;
}

int windows_platform_is_mmio(u64 gpa) {
    return (g_vga.bar2 != 0 &&
            gpa >= g_vga.bar2 && gpa < (u64)g_vga.bar2 + 0x1000u) ||
           (gpa >= WINDOWS_PCIE_ECAM_BASE &&
            gpa < WINDOWS_PCIE_ECAM_BASE + WINDOWS_PCIE_ECAM_SIZE) ||
           (gpa >= WINDOWS_IOAPIC_BASE && gpa < WINDOWS_IOAPIC_BASE + 0x1000) ||
           (gpa >= WINDOWS_HPET_BASE && gpa < WINDOWS_HPET_BASE + 0x1000) ||
           (gpa >= WINDOWS_LAPIC_BASE && gpa < WINDOWS_LAPIC_BASE + 0x1000);
}

static u32 ioapic_read(u32 reg) {
    if (reg == 0x00) return g_pc.ioapic_id << 24;
    if (reg == 0x01) return 0x00170020u; /* version 0x20, 24 entries */
    if (reg == 0x02) return g_pc.ioapic_id << 24;
    if (reg >= 0x10 && reg < 0x40) {
        u32 index = (reg - 0x10) / 2;
        return (reg & 1) ? (u32)(g_pc.ioapic_redir[index] >> 32)
                         : (u32)g_pc.ioapic_redir[index];
    }
    return 0;
}

static void ioapic_write(u32 reg, u32 value) {
    if (reg == 0x00) {
        g_pc.ioapic_id = (value >> 24) & 0x0F;
    } else if (reg >= 0x10 && reg < 0x40) {
        u32 index = (reg - 0x10) / 2;
        if (reg & 1)
            g_pc.ioapic_redir[index] =
                (g_pc.ioapic_redir[index] & 0xFFFFFFFFULL) |
                ((u64)value << 32);
        else
            g_pc.ioapic_redir[index] =
                (g_pc.ioapic_redir[index] & 0xFFFFFFFF00000000ULL) | value;
    }
}

static u32 active_apic_id(void) {
    struct vm_vcpu *vcpu = vm_vcpu_active();
    return vcpu ? vcpu->apic_id : 0;
}

u64 windows_platform_apic_base_read(void) {
    u32 id = active_apic_id();
    if (id >= WINDOWS_VCPU_COUNT) id = 0;
    return g_pc.lapic_base[id];
}

void windows_platform_apic_base_write(u64 value) {
    u32 id = active_apic_id();
    if (id >= WINDOWS_VCPU_COUNT) id = 0;
    /* Bits 8 (BSP), 10 (x2APIC) and 11 (enable), plus the base. */
    value &= 0x000FFFFFFFFFF000ULL | 0xD00ULL;
    if ((value & ~0xFFFULL) == 0)
        value |= 0xFEE00000ULL;
    /* The BSP flag is owned by the CPU. Clearing it makes OVMF park
     * the bootstrap processor in the AP halt loop. */
    if (id == 0) value |= 0x100ULL;
    else value &= ~0x100ULL;
    g_pc.lapic_base[id] = value;
}

u64 windows_platform_tsc_deadline_read(void) {
    u32 id = active_apic_id();
    if (id >= WINDOWS_VCPU_COUNT) id = 0;
    return g_pc.tsc_deadline[id];
}

void windows_platform_tsc_deadline_write(u64 value) {
    u32 id = active_apic_id();
    if (id >= WINDOWS_VCPU_COUNT) id = 0;
    /* 0 = disarm；非 0 = 在 guest TSC 到达该值时投递 LVT timer 向量。 */
    g_pc.tsc_deadline[id] = value;
    static u32 logs;
    if (logs < 6) {
        logs++;
        log_hex64("[WIN] tsc deadline=", value);
        log_hex64("[WIN] tsc now=", rdtsc_local());
        log_hex64("[WIN] tsc lvt=", g_pc.lapic_lvt_timer[id]);
    }
}

int windows_platform_switch_msr(u32 msr, u64 *value, int write) {
    static const u32 list[] = {
        0xC0000081u, 0xC0000082u, 0xC0000083u, 0xC0000084u,
        0xC0000102u, 0xC0000103u
    };
    struct vm_vcpu *vcpu = vm_vcpu_active();
    if (!vcpu || !value) return 0;
    for (u32 i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
        if (list[i] != msr) continue;
        struct vmx_msr_entry_view { u32 index, reserved; u64 value; }
            *area = (struct vmx_msr_entry_view *)vcpu->guest_msr_area;
        if (write) area[i].value = *value;
        else *value = area[i].value;
        return 1;
    }
    return 0;
}

/* SYSCALL/SWAPGS state lives outside the VMCS.  On exit the hardware still
 * holds guest GS_BASE/KERNEL_GS_BASE; save all nine managed MSRs into the
 * active vCPU and restore the Deshab host set.  On the next entry restore
 * that vCPU's guest set.  Without this, BSP/AP and host share KERNEL_GS. */
static u64 local_rdmsr(u32 msr) {
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}
static void local_wrmsr(u32 msr, u64 value) {
    u32 lo = (u32)value, hi = (u32)(value >> 32);
    __asm__ volatile("wrmsr" :: "a"(lo), "d"(hi), "c"(msr) : "memory");
}

void windows_platform_msr_vmexit(void) {
    if (!vm_machine_profile_active(VM_PROFILE_WINDOWS)) return;
    struct vm_vcpu *vcpu = vm_vcpu_active();
    if (!vcpu || !vcpu->msr_guest_live) return;
    struct vmx_msr_entry_view { u32 index, reserved; u64 value; }
        *g = (struct vmx_msr_entry_view *)vcpu->guest_msr_area;
    struct vmx_msr_entry_view *h =
        (struct vmx_msr_entry_view *)vcpu->host_msr_area;
    for (u32 i = 0; i < 6; i++) {
        g[i].value = local_rdmsr(g[i].index);
        local_wrmsr(h[i].index, h[i].value);
    }
    vcpu->msr_guest_live = 0;
}

void windows_platform_msr_vmentry(void) {
    if (!vm_machine_profile_active(VM_PROFILE_WINDOWS)) return;
    struct vm_vcpu *vcpu = vm_vcpu_active();
    if (!vcpu || vcpu->msr_guest_live) return;
    struct vmx_msr_entry_view { u32 index, reserved; u64 value; }
        *g = (struct vmx_msr_entry_view *)vcpu->guest_msr_area;
    for (u32 i = 0; i < 6; i++)
        local_wrmsr(g[i].index, g[i].value);
    vcpu->msr_guest_live = 1;
}

/* Temporary boot diagnosis: breakpoint the first KeBugCheckEx call.
 * LSTAR = nt!KiSystemCall64Shadow, RVA 0xBAC200 for this build;
 * KeBugCheckEx RVA 0x4F9280.  The original byte is restored and RIP is
 * rewound so the untouched function executes normally. */
int windows_platform_bugcheck_probe(u64 rip) {
    static u32 bc_observe_count;
    if (g_win_nt_base && rip == g_win_nt_base + 0x4F9280ULL &&
        bc_observe_count < 4) {
        bc_observe_count++;
        log_hex64("[WINBCRO] n=", bc_observe_count);
        log_hex64("[WINBCRO] code=", (u32)g_guest_regs.rcx);
        log_hex64("[WINBCRO] p1=", g_guest_regs.rdx);
        log_hex64("[WINBCRO] p2=", g_guest_regs.r8);
        log_hex64("[WINBCRO] p3=", g_guest_regs.r9);
        u64 rsp = vmx_vmcs_read(VMCS_GUEST_RSP);
        u64 p4 = 0;
        if (windows_read_gva(rsp + 0x28, &p4, 8))
            log_hex64("[WINBCRO] p4=", p4);
    }
    /* W2 temporary probe: capture KeBugCheckEx arguments before the reset.
     * The AP is currently hidden in the MADT A/B and halted in OVMF. */
    static int armed, fired;
    static u64 bc_va;
    static int boot_ret_armed;
    static u64 boot_ret_va;
    static int vio_add_armed, vio_add_done;
    static u64 vio_add_va;
    static u8 vio_add_saved;
    static int pip_add_armed;
    static u64 pip_add_va;
    static u32 pip_add_count;
    static u64 phase_va[2];
    static u8 phase_saved[2];
    static u8 phase_armed[2];
    static u32 epoch;
    struct vm_vcpu *vcpu = vm_vcpu_active();
    if (epoch != g_win_boot_epoch) {
        epoch = g_win_boot_epoch;
        armed = 0;
        fired = 0;
        bc_va = 0;
        boot_ret_armed = 0;
        boot_ret_va = 0;
        vio_add_armed = 0;
        vio_add_done = 0;
        vio_add_va = 0;
        vio_add_saved = 0;
        pip_add_armed = 0;
        pip_add_va = 0;
        pip_add_count = 0;
        for (u32 pi = 0; pi < 2; pi++) {
            phase_va[pi] = 0;
            phase_saved[pi] = 0;
            phase_armed[pi] = 0;
        }
        log_hex64("[WINBCP] epoch reset=", epoch);
    }
    if (!vcpu || fired) return 0;
    for (u32 pi = 0; pi < sizeof(g_drv_entry_probes) /
                            sizeof(g_drv_entry_probes[0]); pi++) {
        struct win_drv_entry_probe *dp = &g_drv_entry_probes[pi];
        if (dp->state != 1 || (rip != dp->va && rip != dp->va + 1))
            continue;
        log_info("[WINDRV] entry-hit ");
        log_info(dp->tag);
        log_hex64("[WINDRV] DriverObject=", g_guest_regs.rcx);
        if (dp->tag[0] == 'v') g_viostor_drvobj = g_guest_regs.rcx;
        log_hex64("[WINDRV] RegistryPath=", g_guest_regs.rdx);
        u8 uraw[16];
        if (windows_read_gva(g_guest_regs.rdx, uraw, sizeof(uraw))) {
            u16 len = (u16)(uraw[0] | (uraw[1] << 8));
            u64 buf = 0;
            for (u32 i = 0; i < 8; i++) buf |= (u64)uraw[8 + i] << (i * 8);
            log_hex64("[WINDRVUS] len=", len);
            log_hex64("[WINDRVUS] buf=", buf);
            if (len <= 520 && buf) {
                u8 text[520];
                u32 got = windows_read_gva(buf, text, len) ? len : 0;
                for (u32 o = 0; o < got; o += 8) {
                    u64 w = 0;
                    for (u32 i = 0; i < 8 && o + i < got; i++)
                        w |= (u64)text[o + i] << (i * 8);
                    log_hex64("[WINDRVUS] raw=", w);
                }
            }
        }
        if (windows_write_gva_byte(dp->va, dp->saved)) {
            vmx_vmcs_write(VMCS_GUEST_RIP, dp->va);
            dp->state = 2;
            return 1;
        }
        return 0;
    }
    for (u32 pi = 0; pi < 2; pi++) {
        if (!phase_armed[pi] ||
            (rip != phase_va[pi] && rip != phase_va[pi] + 1))
            continue;
        log_hex64("[WINPHASE] entry=", pi);
        if (windows_write_gva_byte(phase_va[pi], phase_saved[pi])) {
            vmx_vmcs_write(VMCS_GUEST_RIP, phase_va[pi]);
            phase_armed[pi] = 0;
            return 1;
        }
    }
    if (pip_add_armed && (rip == pip_add_va || rip == pip_add_va + 1)) {
        u64 rsi = g_guest_regs.rsi;
        u64 driver = 0;
        if (rsi) windows_read_gva(rsi, &driver, 8);
        if (pip_add_count < 256) {
            pip_add_count++;
            log_hex64("[WINPIPADD] n=", pip_add_count);
            log_hex64("[WINPIPADD] status=", (u32)g_guest_regs.rax);
            log_hex64("[WINPIPADD] driver=", driver);
            log_hex64("[WINPIPADD] devnode=", g_guest_regs.rdi);
            if (driver == g_viostor_drvobj)
                log_info("[WINPIPADD] *** VIOSTOR ***");
        }
        g_guest_regs.rcx = driver;
        vmx_vmcs_write(VMCS_GUEST_RIP, pip_add_va + 3);
        return 1;
    }
    if (vio_add_armed && (rip == vio_add_va || rip == vio_add_va + 1)) {
        log_hex64("[WINVIOADD] hit DriverObject=", g_guest_regs.rcx);
        log_hex64("[WINVIOADD] PhysicalDeviceObject=", g_guest_regs.rdx);
        if (windows_write_gva_byte(vio_add_va, vio_add_saved)) {
            vmx_vmcs_write(VMCS_GUEST_RIP, vio_add_va);
            vio_add_armed = 0;
            vio_add_done = 1;
            return 1;
        }
    }
    struct vmx_msr_entry_view { u32 index, reserved; u64 value; }
        *g = (struct vmx_msr_entry_view *)vcpu->guest_msr_area;
    if (!armed) {
        u64 lstar = g[1].value;
        if (lstar < 0xfffff80000000000ULL) return 0;
        u64 base = lstar - 0xBAC200ULL;
        u64 va = base + 0x4F9280ULL;
        u64 gpa = windows_gva_to_gpa(va);
        u64 hpa = gpa ? ept_gpa_to_hpa(gpa) : 0;
        u64 hhdm = g_hhdm_request.response ?
                   g_hhdm_request.response->offset : 0;
        if (!hpa || !hhdm) return 0;
        g_win_nt_base = base;
        fired = 1; /* W2 A/B: no runtime kernel code patching (PatchGuard 0x109). */
        log_hex64("[WINBCP] read-only base=", base);
        return 0;
#if 0 /* W2 A/B: runtime INT3 arming disabled. */
        u8 *p = (u8 *)(hhdm + hpa);
        boot_ret_va = base + 0xC0D8A5ULL;
        if (windows_write_gva_byte(boot_ret_va, 0xCC)) {
            boot_ret_armed = 1;
            log_hex64("[WINBOOTRET] armed=", boot_ret_va);
        }
        pip_add_va = base + 0x9ACE3AULL;
        if (windows_write_gva_byte(pip_add_va, 0xCC)) {
            pip_add_armed = 1;
            log_hex64("[WINPIPADD] armed=", pip_add_va);
        }
        {
            static const u32 phase_rva[2] = { 0xBFB048, 0xC4E7F4 };
            for (u32 pi = 0; pi < 2; pi++) {
                phase_va[pi] = base + phase_rva[pi];
                if (windows_read_gva(phase_va[pi], &phase_saved[pi], 1) &&
                    phase_saved[pi] != 0xCC &&
                    windows_write_gva_byte(phase_va[pi], 0xCC)) {
                    phase_armed[pi] = 1;
                    log_hex64("[WINPHASE] armed=", phase_va[pi]);
                }
            }
        }
#endif
        return 0;
    }
    if (boot_ret_armed && (rip == boot_ret_va || rip == boot_ret_va + 1)) {
        u64 rsp = vmx_vmcs_read(VMCS_GUEST_RSP);
        u64 stack50 = 0, entry = 0;
        windows_read_gva(rsp + 0x50, &stack50, 8);
        windows_read_gva(rsp + 0x48, &entry, 8);
        if (!vio_add_done && !vio_add_armed && stack50) {
            u16 name_len = 0;
            u16 svc[16] = {0};
            u64 name_ptr = 0;
            if (windows_read_gva(stack50 + 0x38, &name_len, 2) &&
                windows_read_gva(stack50 + 0x40, &name_ptr, 8) &&
                name_len == 30 && name_ptr &&
                windows_read_gva(name_ptr, svc, name_len) &&
                svc[0] == '\\' && svc[1] == 'D' && svc[2] == 'r' &&
                svc[3] == 'i' && svc[4] == 'v' && svc[5] == 'e' &&
                svc[6] == 'r' && svc[7] == '\\' && svc[8] == 'v' &&
                svc[9] == 'i' && svc[10] == 'o' && svc[11] == 's' &&
                svc[12] == 't' && svc[13] == 'o' && svc[14] == 'r') {
                g_viostor_drvobj = stack50;
                u64 ext = 0, add = 0;
                windows_read_gva(stack50 + 0x30, &ext, 8);
                if (ext) windows_read_gva(ext + 0x08, &add, 8);
                log_hex64("[WINVIOADD] ext=", ext);
                log_hex64("[WINVIOADD] add=", add);
                if (add >= 0xfffff80000000000ULL) {
                    vio_add_va = add;
                    if (windows_read_gva(add, &vio_add_saved, 1) &&
                        vio_add_saved != 0xCC &&
                        windows_write_gva_byte(add, 0xCC)) {
                        vio_add_armed = 1;
                        log_hex64("[WINVIOADD] armed=", add);
                    }
                }
            }
        }
        log_hex64("[WINBOOTRET] status=", (u32)g_guest_regs.rax);
        log_hex64("[WINBOOTRET] entry=", entry);
        log_hex64("[WINBOOTRET] driver=", stack50);
        if (stack50) {
            u64 name_ptr = 0;
            u16 name[32] = {0};
            u16 name_len = 0;
            if (windows_read_gva(stack50 + 0x38, &name_len, 2) &&
                windows_read_gva(stack50 + 0x40, &name_ptr, 8) &&
                name_len <= sizeof(name) && name_ptr) {
                windows_read_gva(name_ptr, name, name_len);
                for (u32 o = 0; o < name_len; o += 8) {
                    u64 w = 0;
                    for (u32 i = 0; i < 8 && o + i < name_len; i++)
                        w |= (u64)((u8 *)name)[o + i] << (i * 8);
                    log_hex64("[WINBOOTRET] name=", w);
                }
                char ascii[33] = {0};
                for (u32 n = 0; n < 16 && n < name_len / 2; n++)
                    ascii[n] = name[n] >= 0x20 && name[n] < 0x7f ?
                               (char)name[n] : '?';
                log_info("[WINBOOTRET] service=");
                log_info(ascii);
            }
        }
        g_guest_regs.r15 = stack50;
        vmx_vmcs_write(VMCS_GUEST_RIP, boot_ret_va + 5);
        return 1;
    }
    if (rip != bc_va && rip != bc_va + 1) return 0;
    u64 rsp = vmx_vmcs_read(VMCS_GUEST_RSP);
    log_hex64("[WINBCNEW] code=", g_guest_regs.rcx);
    log_hex64("[WINBCNEW] p1=", g_guest_regs.rdx);
    log_hex64("[WINBCNEW] p2=", g_guest_regs.r8);
    log_hex64("[WINBCNEW] p3=", g_guest_regs.r9);
    log_hex64("[WINBCNEW] p4=", g_guest_regs.r10);
    {
        u64 root = 0;
        if (windows_read_gva(g_win_nt_base + 0xF8B0B0ULL, &root, 8)) {
            log_hex64("[WINDEV] root=", root);
            if (root) windows_dump_devnode_tree(root);
        }
    }
    log_hex64("[WINBCNEW] rip=", rip);
    log_hex64("[WINBCNEW] rsp=", rsp);
    {
        u8 raw[16];
        u64 p1 = g_guest_regs.rdx;
        if (windows_read_gva(p1, raw, sizeof(raw))) {
            u16 len = (u16)(raw[0] | (raw[1] << 8));
            u16 max = (u16)(raw[2] | (raw[3] << 8));
            u64 buf = 0;
            for (u32 i = 0; i < 8; i++) buf |= (u64)raw[8 + i] << (i * 8);
            log_hex64("[WINBCUS] len=", len);
            log_hex64("[WINBCUS] max=", max);
            log_hex64("[WINBCUS] buf=", buf);
            if ((len & 1) == 0 && len <= 520 && buf) {
                u8 text[520];
                u32 got = windows_read_gva(buf, text, len) ? len : 0;
                for (u32 o = 0; o < got; o += 8) {
                    u64 w = 0;
                    for (u32 i = 0; i < 8 && o + i < got; i++)
                        w |= (u64)text[o + i] << (i * 8);
                    log_hex64("[WINBCUS] raw=", w);
                }
            } else {
                for (u32 o = 0; o < 128; o += 8) {
                    u64 w = 0;
                    if (!windows_read_gva(p1 + o, &w, 8)) break;
                    log_hex64("[WINBCOBJ] off=", o);
                    log_hex64("[WINBCOBJ] raw=", w);
                }
            }
        }
        for (u32 o = 0; o < 0x80; o += 8) {
            u64 w = 0;
            if (!windows_read_gva(rsp + o, &w, 8)) break;
            log_hex64("[WINBCSTK] off=", o);
            log_hex64("[WINBCSTK] raw=", w);
        }
    }
    for (u32 s = 0; s < 24; s++) {
        u64 ret = 0;
        if (!windows_read_gva(rsp + s * 8, &ret, 8)) break;
        if (ret >= g_win_nt_base && ret < g_win_nt_base + 0x1500000) {
            log_hex64("[WINBCNEW] off=", s * 8);
            log_hex64("[WINBCNEW] ret rva=", ret - g_win_nt_base);
        }
    }
    u64 gpa = windows_gva_to_gpa(bc_va);
    u64 hpa = gpa ? ept_gpa_to_hpa(gpa) : 0;
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    if (hpa && hhdm) {
        u8 *p = (u8 *)(hhdm + hpa);
        p[0] = 0x48;
    }
    vmx_vmcs_write(VMCS_GUEST_RIP, bc_va);
    armed = 0;
    fired = 1;
    return 1;
#if 0
    static int armed;
    static int fired;
    static u64 bc_gpa;
    static u64 bc_va;
    static u64 nt_base;
    static u8 saved;
    static u64 pf_gpa, pf_va, ked_gpa, ked_va;
    static u8 pf_saved, ked_saved;
    static int pf_hit, ked_hit, pf_patched, ked_patched;
    static const u32 init_rva[] = {
        0x544C13, 0x544C79, 0x544CC8, 0x544DF8,
        0x544E36, 0x544E9D, 0x544EA8, 0x544ED0,
        0x54449E, 0x5444E1, 0x5444F8
    };
#define WINTI_N 11
    static u64 init_va[WINTI_N], init_gpa[WINTI_N];
    static u8 init_saved[WINTI_N];
    static u8 init_state[WINTI_N]; /* 0=pending, 1=patched */
    static u32 init_hits[WINTI_N];
    struct vm_vcpu *vcpu = vm_vcpu_active();
    if (!vcpu) return 0;
    struct vmx_msr_entry_view { u32 index, reserved; u64 value; }
        *g = (struct vmx_msr_entry_view *)vcpu->guest_msr_area;
    u64 lstar = g[1].value;
    if (!armed) {
        if (fired || lstar < 0xfffff80000000000ULL) return 0;
        u64 base = lstar - 0xBAC200ULL;
        g_win_nt_base = base;
        nt_base = base;
        bc_va = base + 0x4F9280ULL;
        bc_gpa = windows_gva_to_gpa(bc_va);
        u64 hpa = bc_gpa ? ept_gpa_to_hpa(bc_gpa) : 0;
        u64 hhdm = g_hhdm_request.response ?
                   g_hhdm_request.response->offset : 0;
        if (!hpa || !hhdm) return 0;
        u8 *p = (u8 *)(hhdm + hpa);
        /* KeBugCheckEx: 48 89 4C 24 08 48 89 54 24 10. */
        if (p[0] != 0x48 || p[1] != 0x89 || p[2] != 0x4C ||
            p[3] != 0x24 || p[4] != 0x08) {
            log_hex64("[WINBCP] rejected va=", bc_va);
            log_hex64("[WINBCP] bytes=", (u64)p[0] | ((u64)p[1] << 8) |
                      ((u64)p[2] << 16) | ((u64)p[3] << 24));
            fired = 1; /* never patch a mismatched kernel */
            return 0;
        }
        saved = p[0];
        p[0] = 0xCC;
        armed = 1;
        log_hex64("[WINBCP] armed base=", base);
        pf_va = base + 0xBAA840ULL;
        ked_va = base + 0x6B3A00ULL;
        return 0;
    }
    for (u32 i = 0; i < WINTI_N; i++) {
        if (init_state[i] != 1 ||
            (rip != init_va[i] && rip != init_va[i] + 1)) continue;
        if (++init_hits[i] <= 24 || i >= 8) {
            log_hex64("[WINTI] point=", i);
        log_hex64("[WINTI] vcpu=", vcpu->id);
        log_hex64("[WINTI] cr3=", vmx_vmcs_read(VMCS_GUEST_CR3));
        log_hex64("[WINTI] rsp=", vmx_vmcs_read(VMCS_GUEST_RSP));
            log_hex64("[WINTI] hit=", init_hits[i]);
            log_hex64("[WINTI] status=", (u32)g_guest_regs.rax);
            log_hex64("[WINTI] rdx=", g_guest_regs.rdx);
            log_hex64("[WINTI] r8=", g_guest_regs.r8);
            log_hex64("[WINTI] r10=", g_guest_regs.r10);
            if (i == 9 || i == 10)
                log_hex64("[WINTI] rcx=", g_guest_regs.rcx);
            if (i == 10) {
                u64 sw_va = nt_base + 0xFC2B68ULL;
                u64 sw_gpa = windows_gva_to_gpa(sw_va);
                u64 sw_hpa = sw_gpa ? ept_gpa_to_hpa(sw_gpa) : 0;
                u64 hhdm = g_hhdm_request.response ?
                           g_hhdm_request.response->offset : 0;
                if (sw_hpa && hhdm)
                    log_hex64("[WINTI] second=", *(u64 *)(hhdm + sw_hpa));
                if (g_guest_regs.rbx > 0xFFFF800000000000ULL) {
                    u64 cap_gpa = windows_gva_to_gpa(g_guest_regs.rbx + 0xE0);
                    u64 cap_hpa = cap_gpa ? ept_gpa_to_hpa(cap_gpa) : 0;
                    if (cap_hpa && hhdm) {
                        log_hex64("[WINTI] caps=", *(u32 *)(hhdm + cap_hpa));
                        log_hex64("[WINTI] state=",
                                  *(u32 *)(hhdm + cap_hpa - 0x28));
                        u64 tb_hpa = cap_hpa - 0xE0;
                        log_hex64("[WINTI] isrcount=", *(u32 *)(hhdm + tb_hpa + 0x40));
                        log_hex64("[WINTI] intobj=", *(u64 *)(hhdm + tb_hpa + 0x48));
                        log_hex64("[WINTI] arm=", *(u64 *)(hhdm + tb_hpa + 0x80));
                        log_hex64("[WINTI] ctx48=", *(u64 *)(hhdm + tb_hpa + 0x98));
                    }
                }
                {
                    u64 vg = windows_gva_to_gpa(nt_base + 0xFC0CE0ULL);
                    u64 vh = vg ? ept_gpa_to_hpa(vg) : 0;
                    u64 hhdm = g_hhdm_request.response ?
                               g_hhdm_request.response->offset : 0;
                    if (vh && hhdm) {
                        u64 vppt = *(u64 *)(hhdm + vh);
                        log_hex64("[WINTI] vppt=", vppt);
                        u64 og = windows_gva_to_gpa(vppt);
                        u64 oh = og ? ept_gpa_to_hpa(og) : 0;
                        if (oh) {
                            log_hex64("[WINTI] phys68=", *(u64 *)(hhdm + oh + 0x68));
                            log_hex64("[WINTI] phys70=", *(u64 *)(hhdm + oh + 0x70));
                            log_hex64("[WINTI] phys78=", *(u64 *)(hhdm + oh + 0x78));
                            log_hex64("[WINTI] phys80=", *(u64 *)(hhdm + oh + 0x80));
                            log_hex64("[WINTI] phys88=", *(u64 *)(hhdm + oh + 0x88));
                            log_hex64("[WINTI] physE4=", *(u32 *)(hhdm + oh + 0xE4));
                        }
                    }
                    u64 idtr = vmx_vmcs_read(VMCS_GUEST_IDTR_BASE);
                    u64 dg = windows_gva_to_gpa(idtr + 0xD1 * 16);
                    u64 dh = dg ? ept_gpa_to_hpa(dg) : 0;
                    if (dh && hhdm) {
                        u8 *gate = (u8 *)(hhdm + dh);
                        u64 target = (u64)gate[2] | ((u64)gate[3] << 8) |
                                     ((u64)gate[6] << 16) | ((u64)gate[7] << 24) |
                                     ((u64)gate[8] << 32) | ((u64)gate[9] << 40) |
                                     ((u64)gate[10] << 48) | ((u64)gate[11] << 56);
                        log_hex64("[WINTI] d1 target=", target);
                        log_hex64("[WINTI] d1 access=", gate[5]);
                    }
                    log_hex64("[WINTI] cr8=", windows_platform_tpr(0) >> 4);
                    log_hex64("[WINTI] tpr=", windows_platform_tpr(0));
                }
                {
                    u64 code_gpa = windows_gva_to_gpa(init_va[i]);
                    u64 code_hpa = code_gpa ? ept_gpa_to_hpa(code_gpa) : 0;
                    if (code_hpa && hhdm) {
                        u8 *cp = (u8 *)(hhdm + code_hpa);
                        log_hex64("[WINTI] code0=",
                                  (u64)cp[0] | ((u64)cp[1] << 8) |
                                  ((u64)cp[2] << 16) | ((u64)cp[3] << 24) |
                                  ((u64)cp[4] << 32) | ((u64)cp[5] << 40) |
                                  ((u64)cp[6] << 48));
                    }
                }
            }
        }
        static const u8 mov_len[WINTI_N] = {
            2, 2, 2, 2, 2, 2, 2, 2, 3, 3, 7
        };
        {
            switch (i) {
            case 0: case 1:
                g_guest_regs.rdi = (u32)g_guest_regs.rax;
                break;
            case 2: case 3: case 4: case 5:
                g_guest_regs.rsi = (u32)g_guest_regs.rax;
                break;
            case 6:
                g_guest_regs.rsi = 0;
                break;
            case 7:
                g_guest_regs.rax = (u32)g_guest_regs.rsi;
                break;
            case 8: case 9:
                g_guest_regs.r10 = (u32)g_guest_regs.rax;
                break;
            case 10: {
                u64 hpa = init_gpa[i] ? ept_gpa_to_hpa(init_gpa[i]) : 0;
                u64 hhdm = g_hhdm_request.response ?
                           g_hhdm_request.response->offset : 0;
                if (hpa && hhdm) {
                    u8 *ip = (u8 *)(hhdm + hpa);
                    signed int disp = 0;
                    for (u32 b = 0; b < 4; b++)
                        disp |= (unsigned int)ip[3 + b] << (b * 8);
                    u64 target = init_va[i] + 7 + disp;
                    u64 tgpa = windows_gva_to_gpa(target);
                    u64 thpa = tgpa ? ept_gpa_to_hpa(tgpa) : 0;
                    if (thpa) {
                        signed int value = *(signed int *)(hhdm + thpa);
                        g_guest_regs.r9 = (u64)(signed long long)value;
                    }
                }
                break;
            }
            default:
                break;
            }
        }
        vmx_vmcs_write(VMCS_GUEST_RIP, init_va[i] + mov_len[i]);
        return 1;
    }
    if (rip >= 0xFFFF800000000000ULL) {
        u64 hhdm = g_hhdm_request.response ?
                   g_hhdm_request.response->offset : 0;
        for (u32 i = 0; i < WINTI_N; i++) {
            if (init_state[i]) continue;
            init_va[i] = nt_base + init_rva[i];
            init_gpa[i] = windows_gva_to_gpa(init_va[i]);
            u64 ih = init_gpa[i] ? ept_gpa_to_hpa(init_gpa[i]) : 0;
            if (ih && hhdm) {
                u8 *ip = (u8 *)(hhdm + ih);
                init_saved[i] = ip[0];
                ip[0] = 0xCC;
                init_state[i] = 1;
                log_hex64("[WINTI] armed point=", i);
            }
        }
    }
    if (!pf_patched && rip >= 0xFFFF800000000000ULL) {
        u64 hhdm = g_hhdm_request.response ?
                   g_hhdm_request.response->offset : 0;
        pf_gpa = windows_gva_to_gpa(pf_va);
        ked_gpa = windows_gva_to_gpa(ked_va);
        {
            u64 ph = pf_gpa ? ept_gpa_to_hpa(pf_gpa) : 0;
            u64 kh = ked_gpa ? ept_gpa_to_hpa(ked_gpa) : 0;
            if (ph && hhdm) {
                u8 *pp = (u8 *)(hhdm + ph);
                pf_saved = pp[0];
                if (pf_saved == 0xF6) {
                    pp[0] = 0xCC;
                    pf_patched = 1;
                    log_hex64("[WINPF] patched va=", pf_va);
                } else if (!pf_hit) {
                    log_hex64("[WINPF] bad first=", pf_saved);
                }
            }
            if (kh && hhdm) {
                u8 *kp = (u8 *)(hhdm + kh);
                ked_saved = kp[0];
                if (ked_saved == 0x48) {
                    kp[0] = 0xCC;
                    ked_patched = 1;
                    log_hex64("[WINKED] patched va=", ked_va);
                } else if (!ked_hit) {
                    log_hex64("[WINKED] bad first=", ked_saved);
                }
            }
        }
    }
    if (!pf_hit && (rip == pf_va || rip == pf_va + 1)) {
        pf_hit = 1;
        log_hex64("[WINPF] ENTER rsp=", vmx_vmcs_read(VMCS_GUEST_RSP));
        {
            u64 pf_cr2;
            __asm__ volatile("mov %%cr2, %0" : "=r"(pf_cr2));
            log_hex64("[WINPF] cr2=", pf_cr2);
        }
        u64 hpa = ept_gpa_to_hpa(pf_gpa);
        u64 hhdm = g_hhdm_request.response ?
                   g_hhdm_request.response->offset : 0;
        if (hpa && hhdm)
            ((u8 *)(hhdm + hpa))[0] = pf_saved;
        if (rip == pf_va + 1)
            vmx_vmcs_write(VMCS_GUEST_RIP, rip - 1);
        return 1;
    }
    if (!ked_hit && (rip == ked_va || rip == ked_va + 1)) {
        ked_hit = 1;
        log_hex64("[WINKED] ENTER rsp=", vmx_vmcs_read(VMCS_GUEST_RSP));
        log_hex64("[WINKED] rcx=", g_guest_regs.rcx);
        log_hex64("[WINKED] rdx=", g_guest_regs.rdx);
        log_hex64("[WINKED] r8=", g_guest_regs.r8);
        log_hex64("[WINKED] r9=", g_guest_regs.r9);
        log_hex64("[WINKED] rbp=", g_guest_regs.rbp);
        {
            u64 hhdm = g_hhdm_request.response ?
                       g_hhdm_request.response->offset : 0;
            u64 cr3 = vmx_vmcs_read(VMCS_GUEST_CR3);
            u64 erv = g_guest_regs.r8;
            u64 epa = windows_gva_to_gpa(erv);
            u64 eha = epa ? ept_gpa_to_hpa(epa) : 0;
            log_hex64("[WINKED] exc addr gpa=", epa);
            if (eha && hhdm) {
                u8 *ep = (u8 *)(hhdm + eha);
                u64 bytes = 0;
                for (int b = 0; b < 8; b++)
                    bytes |= (u64)ep[b] << (b * 8);
                log_hex64("[WINKED] exc code=", bytes);
            }
            for (u32 k = 0; k < 32; k++) {
                u64 gpa = windows_gva_to_gpa(g_guest_regs.rbp + k * 8);
                u64 hpa = gpa ? ept_gpa_to_hpa(gpa) : 0;
                u64 val = 0;
                if (hpa && hhdm) {
                    u8 *p = (u8 *)(hhdm + hpa);
                    for (int b = 0; b < 8; b++)
                        val |= (u64)p[b] << (b * 8);
                }
                log_hex64("[WINKED] trap off=", k * 8);
                log_hex64("[WINKED] trap q=", val);
            }
            (void)cr3;
        }
        {
            u64 hhdm = g_hhdm_request.response ?
                       g_hhdm_request.response->offset : 0;
            u64 erv = g_guest_regs.r8;
            for (u32 k = 0; k < 16; k++) {
                u64 gpa = windows_gva_to_gpa(erv + k * 8);
                u64 hpa = gpa ? ept_gpa_to_hpa(gpa) : 0;
                u64 val = 0;
                if (hpa && hhdm) {
                    u8 *p = (u8 *)(hhdm + hpa);
                    for (int b = 0; b < 8; b++)
                        val |= (u64)p[b] << (b * 8);
                }
                log_hex64("[WINKED] exc=", val);
            }
        }
        u64 hpa = ept_gpa_to_hpa(ked_gpa);
        u64 hhdm = g_hhdm_request.response ?
                   g_hhdm_request.response->offset : 0;
        if (hpa && hhdm)
            ((u8 *)(hhdm + hpa))[0] = ked_saved;
        if (rip == ked_va + 1)
            vmx_vmcs_write(VMCS_GUEST_RIP, rip - 1);
        return 1;
    }
    if (!fired && (rip == bc_va || rip == bc_va + 1)) {
        fired = 1;
        log_hex64("[WINBCP] code=", g_guest_regs.rcx);
        log_hex64("[WINBCP] p1=", g_guest_regs.rdx);
        log_hex64("[WINBCP] p2=", g_guest_regs.r8);
        log_hex64("[WINBCP] p3=", g_guest_regs.r9);
        log_hex64("[WINBCP] rsp=", vmx_vmcs_read(VMCS_GUEST_RSP));
        log_hex64("[WINBCP] p4=", g_guest_regs.r10);
        log_hex64("[WINBCP] r11=", g_guest_regs.r11);
        log_hex64("[WINBCP] rbp=", g_guest_regs.rbp);
        {
            u64 cr3 = vmx_vmcs_read(VMCS_GUEST_CR3);
            u64 brsp = vmx_vmcs_read(VMCS_GUEST_RSP);
            u64 hhdm = g_hhdm_request.response ?
                       g_hhdm_request.response->offset : 0;
            for (u32 k = 0; k < 10; k++) {
                u64 gpa = windows_gva_to_gpa(brsp + k * 8);
                u64 hpa = gpa ? ept_gpa_to_hpa(gpa) : 0;
                u64 val = 0;
                if (hpa && hhdm)
                    val = *(u64 *)(hhdm + hpa);
                log_hex64("[WINBCP] stack off=", k * 8);
                log_hex64("[WINBCP] stack q=", val);
            }
            (void)cr3;
        }
        u64 hpa = ept_gpa_to_hpa(bc_gpa);
        u64 hhdm = g_hhdm_request.response ?
                   g_hhdm_request.response->offset : 0;
        if (hpa && hhdm)
            ((u8 *)(hhdm + hpa))[0] = saved;
        /* Exception exits report RIP at the INT3 byte itself; MTF/trap
         * style exits may report RIP+1. */
        if (rip == bc_va + 1)
            vmx_vmcs_write(VMCS_GUEST_RIP, rip - 1);
        return 1;
    }
    return 0;
#endif
}

/* Temporary W2 phase-boundary probes. Each INT3 fires at most once and is
 * restored before re-executing the original first byte. */
#define WIN_PHASE_PROBE_N 54
int windows_platform_phase_probe(u64 rip) {
    /* Temporary INT3 instrumentation is multi-vCPU unsafe: a second CPU can
     * fetch the patched byte while the first restores it. Keep it disabled
     * for native ACPI fault verification. */
    (void)rip;
    return 0;
#if 1
    static const u32 rva[WIN_PHASE_PROBE_N] = {
        0xb3b6c0, 0xbfb3b2, /* HalInitSystem */
        0xbfbade, 0xbfbae3, /* ObInitSystem */
        0xbfbaf6, 0xbfbafb, /* ExInitSystem */
        0xbfbc27, 0xbfbc2c, /* SeInitSystem */
        0xbcd7f8, 0xbfbc71, /* PsInitSystem */
        0xbcd2e8, 0xbfbcb2, /* MmInitSystem */
        0xc33c44, 0xbfbcde, /* CmInitSystem1 */
        0xc07cdc, 0xbfc043, /* FsRtlInitSystem */
        0xc23bf4, /* PspInitPhase1 entry */
        0xc23c2e, 0xc23c33, /* ObInsertObject before/after */
        0xc23c3b, 0xc23c40, /* PspInitializeCpuPartitionsPhase1 */
        0xc23e7e, 0xc23e83, /* PspCreateSecureSystemProcess */
        0xc23ca5, /* PspInitPhase1 normal return */
        0xbfb96c, /* KeStartAllProcessors returned */
        0x547049, /* HalpTscSynchronization common completion */
        0xbfbb23, 0xbfbb28, /* HalReportResourceUsage / IoCreateObjectTypes */
        0xbfbb52, /* KeInitSystem returned */
        0xbfbb7f, /* KdInitSystem returned */
        0xbfbbc5, /* TmInitSystem returned */
        0xbfbbf8, /* DbgkInitialize returned */
        0xbfbc20, /* BcdInitializeBcdSyncMutant returned */
        0xbfc6e0, 0xbfc73d, /* HalReportResourceUsage entry / epilogue */
        0xb3b718, 0xb3b76f, /* HalpInitSystemHelper entry / stage call return */
        0x7d8680, 0xc40560, /* deferred memory worker entry / wait returned */
        0xc405dd, 0x7d869a, /* per-descriptor advance / event set */
        0x7d8b30, /* first MiAddPhysicalMemory returned */
        0x7d8813, 0x7d88cf, 0x7d89a0, 0x7d89cc, 0x7d8a0c,
        0xbfc3fb, 0xbfc41d, /* PoInitSystem done / boot memory event wait done */
        0x6f0b2b, 0x6f0b56, /* IoInitSystem / Phase1InitializationIoReady done */
        0xc098ff, 0xc09914, /* IoInitSystemPreDrivers / IopInitializeSystemDrivers done */
        0x4f9280  /* KeBugCheckEx entry */
    };
    static const u8 first[WIN_PHASE_PROBE_N] = {
        0x48, 0x84, 0x48, 0x45, 0x48, 0x84, 0x48, 0x84,
        0x48, 0xe8, 0x48, 0x33, 0x48, 0x84, 0x48, 0x84,
        0x4c, 0xe8, 0x85, 0xe8, 0x85, 0xe8, 0x84, 0xc3,
        0x33, 0x48,
        0xe8, 0x84, 0x84, 0x84, 0x0f, 0x85, 0x33,
        0x48, 0x48, 0x48, 0x85,
        0x48, 0x48, 0x48, 0x48, 0x8b,
        0x85, 0x85, 0x85, 0x85, 0x85,
        0x84, 0x8a,
        0x85, 0x33,
        0x85, 0x85,
        0x48
    };
    static u64 va[WIN_PHASE_PROBE_N], gpa[WIN_PHASE_PROBE_N];
    static u8 saved[WIN_PHASE_PROBE_N], state[WIN_PHASE_PROBE_N];
    static u32 hits[WIN_PHASE_PROBE_N];
    static u64 base;
    struct vm_vcpu *vcpu = vm_vcpu_active();
    if (!vcpu) return 0;
    if (!base && vcpu->guest_msr_area) {
        struct { u32 index, reserved; u64 value; } *g =
            (void *)vcpu->guest_msr_area;
        if (g[1].index == 0xC0000082u &&
            g[1].value >= 0xfffff80000000000ULL) {
            base = g[1].value - 0xBAC200ULL;
            g_win_nt_base = base;
        }
    }
    if (!base) return 0;
    u64 hhdm = g_hhdm_request.response ?
               g_hhdm_request.response->offset : 0;
    if (!hhdm) return 0;
    for (u32 i = 0; i < WIN_PHASE_PROBE_N; i++) {
        if (state[i] == 1 &&
            (rip == va[i] || rip == va[i] + 1)) {
            hits[i]++;
            log_hex64("[WINPH] point=", i);
            log_hex64("[WINPH] hit=", hits[i]);
            log_hex64("[WINPH] rax=", g_guest_regs.rax);
            log_hex64("[WINPH] rcx=", g_guest_regs.rcx);
            log_hex64("[WINPH] rdx=", g_guest_regs.rdx);
            if (i == 53) {
                u64 bs = vmx_vmcs_read(VMCS_GUEST_RSP);
                log_hex64("[WINBCX] r8=", g_guest_regs.r8);
                log_hex64("[WINBCX] r9=", g_guest_regs.r9);
                log_hex64("[WINBCX] rsp=", bs);
                u64 culprit = 0;
                windows_read_gva(bs, &culprit, 8);
                windows_log_loaded_modules(culprit);
                for (u32 bi = 0; bi < 24; bi++) {
                    u64 bv = 0;
                    if (!windows_read_gva(bs + bi * 8, &bv, 8)) break;
                    log_hex64("[WINBCX] slot=", bi);
                    log_hex64("[WINBCX] value=", bv);
                }
            }
            log_hex64("[WINPH] rsp=", vmx_vmcs_read(VMCS_GUEST_RSP));
            u64 hpa = ept_gpa_to_hpa(gpa[i]);
            if (hpa) ((u8 *)(hhdm + hpa))[0] = saved[i];
            state[i] = 2;
            if (rip == va[i] + 1)
                vmx_vmcs_write(VMCS_GUEST_RIP, va[i]);
            return 1;
        }
        if (state[i]) continue;
        va[i] = base + rva[i];
        gpa[i] = windows_gva_to_gpa(va[i]);
        u64 hpa = gpa[i] ? ept_gpa_to_hpa(gpa[i]) : 0;
        if (!hpa) continue;
        u8 *p = (u8 *)(hhdm + hpa);
        if (p[0] != first[i]) {
            state[i] = 3;
            log_hex64("[WINPH] mismatch point=", i);
            log_hex64("[WINPH] byte=", p[0]);
            continue;
        }
        saved[i] = p[0];
        p[0] = 0xCC;
        state[i] = 1;
        log_hex64("[WINPH] armed point=", i);
    }
    return 0;
#endif
}

int windows_platform_ipi_probe(u64 rip) {
    (void)rip;
    return 0;
#if 1
    static const u32 rva[2] = { 0x4690a0, 0xc164a9 };
    static const u8 first[2] = { 0x48, 0x89 };
    static u64 va[2], gpa[2];
    static u8 saved[2], state[2];
    static u64 base;
    struct vm_vcpu *vcpu = vm_vcpu_active();
    if (!vcpu) return 0;
    if (!base && vcpu->guest_msr_area) {
        struct { u32 index, reserved; u64 value; } *g =
            (void *)vcpu->guest_msr_area;
        if (g[1].index == 0xC0000082u &&
            g[1].value >= 0xfffff80000000000ULL)
            base = g[1].value - 0xBAC200ULL;
    }
    if (!base) return 0;
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    if (!hhdm) return 0;
    for (u32 i = 0; i < 2; i++) {
        if (state[i] == 1 && (rip == va[i] || rip == va[i] + 1)) {
            u64 rsp = vmx_vmcs_read(VMCS_GUEST_RSP);
            u64 retaddr = 0;
            windows_read_gva(rsp, &retaddr, 8);
            log_hex64("[WINIPI] point=", i);
            log_hex64("[WINIPI] ret rva=",
                      retaddr >= base ? retaddr - base : 0);
            log_hex64("[WINIPI] ret va=", retaddr);
            log_hex64("[WINIPI] rflags=", vmx_vmcs_read(VMCS_GUEST_RFLAGS));
            log_hex64("[WINIPI] cs=", vmx_vmcs_read(VMCS_GUEST_CS_SELECTOR));
            u64 hpa = ept_gpa_to_hpa(gpa[i]);
            if (hpa) ((u8 *)(hhdm + hpa))[0] = saved[i];
            state[i] = 2;
            if (rip == va[i] + 1)
                vmx_vmcs_write(VMCS_GUEST_RIP, va[i]);
            return 1;
        }
        if (state[i]) continue;
        va[i] = base + rva[i];
        gpa[i] = windows_gva_to_gpa(va[i]);
        u64 hpa = gpa[i] ? ept_gpa_to_hpa(gpa[i]) : 0;
        if (!hpa) continue;
        u8 *p = (u8 *)(hhdm + hpa);
        if (p[0] != first[i]) { state[i] = 3; continue; }
        saved[i] = p[0];
        p[0] = 0xCC;
        state[i] = 1;
        log_hex64("[WINIPI] armed point=", i);
    }
    return 0;
#endif
}

/* 诊断：Windows TSC advance-sync 自旋点。
 * 两个 vCPU 都可能停在 HalpTscAdvSynchComputeMinimumDeltaAlternate 的
 * pause/mov/cmp/je 内层轮询（nt rva 0x4891C8..0x4891D6），彼此等待对方
 * 写入自己的 TSC 采样槽。按 vCPU 限流记录指针与实际内存值，用来判断：
 *   - 两个 vCPU 是否指向同一/交叉的采样槽；
 *   - 被轮询的 *rbx 是否真的在变化；
 *   - rdtsc 是否在推进（若推进但槽不变，则说明写槽路径有问题）。 */
int windows_platform_tsc_probe(u64 rip) {
    static u64 base;
    static u32 logs[WINDOWS_VCPU_COUNT];
    struct vm_vcpu *vcpu = vm_vcpu_active();
    if (!vcpu) return 0;
    if (!base && vcpu->guest_msr_area) {
        struct { u32 index, reserved; u64 value; } *g =
            (void *)vcpu->guest_msr_area;
        if (g[1].index == 0xC0000082u && g[1].value >= 0xfffff80000000000ULL)
            base = g[1].value - 0xBAC200ULL;
    }
    if (!base) return 0;
    u64 rva = rip - base;
    if (rva < 0x4891c8ULL || rva > 0x4891d6ULL) return 0;
    u32 id = vcpu->id;
    if (id >= WINDOWS_VCPU_COUNT) id = 0;
    if (logs[id] >= 90) return 0;
    logs[id]++;
    log_hex64("[WINTS] vcpu=", id);
    log_hex64("[WINTS] rva=", rva);
    log_hex64("[WINTS] rbx=", g_guest_regs.rbx);   /* 轮询指针 (rdx) */
    log_hex64("[WINTS] rcx=", g_guest_regs.rcx);   /* 采样槽指针 */
    log_hex64("[WINTS] rax=", g_guest_regs.rax);
    log_hex64("[WINTS] r8=", g_guest_regs.r8);
    log_hex64("[WINTS] r9=", g_guest_regs.r9);
    log_hex64("[WINTS] r11=", g_guest_regs.r11);
    log_hex64("[WINTS] tsc=", rdtsc_local());
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    if (hhdm) {
        u64 pg = windows_gva_to_gpa(g_guest_regs.rbx);
        u64 ph = pg ? ept_gpa_to_hpa(pg) : 0;
        log_hex64("[WINTS] poll_gpa=", pg);
        if (ph) log_hex64("[WINTS] poll_val=", *(u64 *)(hhdm + ph));
        u64 sg = windows_gva_to_gpa(g_guest_regs.rcx);
        u64 sh = sg ? ept_gpa_to_hpa(sg) : 0;
        if (sh) log_hex64("[WINTS] store_val=", *(u64 *)(hhdm + sh));
    }
    return 0;
}

/* W2 诊断：winload 调用固件（OVMF）服务 / 卡在固件等待循环时取证。
 * 用 guest 页表判定 winload 阶段：rip 位于 EFI 应用加载区
 * [0x2000000,0x4000000) 且 cr3 不是固件/早期启动页表。此后对首次出现的
 * 每个固件代码地址（0x7e000000-0x7fb00000）打印栈顶 + 代码字节，用于
 * 识别 winload 正在调用哪个 EFI 服务（例如 Stall/GetTime/菜单等待）。 */
void windows_platform_fw_probe(u64 rip) {
    static int in_winload;
    static u32 logged;
    static u64 seen[96];
    static u32 seen_n;
    if (!in_winload) {
        if (rip >= 0x2000000ULL && rip < 0x4000000ULL) {
            u64 cr3 = vmx_vmcs_read(VMCS_GUEST_CR3);
            if (cr3 && cr3 != 0x800000ULL && cr3 != 0x1AE000ULL &&
                cr3 != 0x7FA01000ULL) {
                in_winload = 1;
                log_hex64("[FWCP] winload rip=", rip);
                log_hex64("[FWCP] winload cr3=", cr3);
            }
        }
        return;
    }
    if (rip < 0x7E000000ULL || rip >= 0x7FB00000ULL)
        return;
    for (u32 i = 0; i < seen_n; i++)
        if (seen[i] == rip)
            return;
    if (seen_n >= 96)
        return;
    seen[seen_n++] = rip;
    if (logged >= 48)
        return;
    logged++;
    u64 cr3 = vmx_vmcs_read(VMCS_GUEST_CR3);
    u64 rsp = vmx_vmcs_read(VMCS_GUEST_RSP);
    log_hex64("[FWCP] n=", logged);
    log_hex64("[FWCP] rip=", rip);
    log_hex64("[FWCP] cr3=", cr3);
    log_hex64("[FWCP] rsp=", rsp);
    log_hex64("[FWCP] rcx=", g_guest_regs.rcx);
    log_hex64("[FWCP] rdx=", g_guest_regs.rdx);
    log_hex64("[FWCP] r8=", g_guest_regs.r8);
    for (u32 k = 0; k < 8; k++) {
        u64 w = 0;
        if (!windows_read_gva(rsp + (u64)k * 8, &w, 8)) w = 0;
        log_hex64("[FWCP] stk=", w);
    }
    for (u32 k = 0; k < 4; k++) {
        u64 w = 0;
        if (!windows_read_gva(rip + (u64)k * 8, &w, 8)) w = 0;
        log_hex64("[FWCP] code=", w);
    }
}

/* 在固件内存中回溯包含 rip 的 PE 映像：打印基址/大小与 RSDS PDB 路径，
 * 用来确认卡住的固件函数属于哪个 OVMF 驱动。 */
static void win_dump_fw_image(u64 rip) {
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    if (!hhdm) return;
    for (u64 pg = rip & ~0xFFFULL; pg >= 0x7E000000ULL; pg -= 0x1000) {
        u64 hpa = ept_gpa_to_hpa(pg);
        if (!hpa) break;
        u8 *p = (u8 *)(hhdm + hpa);
        if (p[0] != 'M' || p[1] != 'Z')
            continue;
        u32 lf = *(u32 *)(p + 0x3c);
        if (lf >= 0x1000 || p[lf] != 'P' || p[lf + 1] != 'E')
            continue;
        u32 so = *(u32 *)(p + lf + 0x18 + 56);
        log_hex64("[FWIMG] base=", pg);
        log_hex64("[FWIMG] size=", so);
        /* 导出整个映像的十六进制字，用于离线反汇编/字符串识别。 */
        {
            u64 dump_len = so ? so : 0x4000ULL;
            if (dump_len > 0x4000ULL) dump_len = 0x4000ULL;
            for (u64 off = 0; off + 8 <= dump_len; off += 8) {
                u64 pv = pg + (off & ~0xFFFULL);
                u64 pa = ept_gpa_to_hpa(pv);
                u64 val = 0;
                if (pa) {
                    u8 *q = (u8 *)(hhdm + pa + (off & 0xFFF));
                    for (u32 b = 0; b < 8; b++)
                        val |= (u64)q[b] << (b * 8);
                }
                log_hex64("[FWBY]", val);
            }
        }
        u64 limit = so ? so : 0x400000ULL;
        if (limit > 0x400000ULL) limit = 0x400000ULL;
        for (u64 off = 0; off + 0x1000 <= limit; off += 0x1000) {
            u64 ph = ept_gpa_to_hpa(pg + off);
            if (!ph) continue;
            u8 *q = (u8 *)(hhdm + ph);
            for (u32 i = 0; i + 64 <= 0x1000; i++) {
                if (q[i] == 'R' && q[i + 1] == 'S' &&
                    q[i + 2] == 'D' && q[i + 3] == 'S') {
                    log_hex64("[FWIMG] rsds=", off + i);
                    for (u32 w = 0; w < 6; w++) {
                        u64 val = 0;
                        for (u32 b = 0; b < 8; b++)
                            val |= (u64)q[i + 24 + w * 8 + b] << (b * 8);
                        log_hex64("[FWIMG] pdb=", val);
                    }
                    return;
                }
            }
        }
        return;
    }
    log_hex64("[FWIMG] none rip=", rip);
}

/* 固件轮询环（port 0x608 定时器 + 0x64 PS/2 状态）首次出现时深挖：
 * 栈回溯 + 代码窗口 + 所属 PE 映像/PDB。 */
void windows_platform_fwloop_probe(u64 rip) {
    if (rip != 0x7EA3C1F7ULL)
        return;
    static int done;
    if (done) return;
    u64 rsp = vmx_vmcs_read(VMCS_GUEST_RSP);
    /* 只抓低栈（rsp < 16MB）那一次：这是 winload/上层调用链进入固件等待环的现场；
     * 早期 OVMF 自身初始化用的是 0x7fdxxxxx 高栈。 */
    if (rsp >= 0x1000000ULL)
        return;
    done = 1;
    log_hex64("[FWLP] rip=", rip);
    log_hex64("[FWLP] rsp=", rsp);
    log_hex64("[FWLP] cr3=", vmx_vmcs_read(VMCS_GUEST_CR3));
    log_hex64("[FWLP] rcx=", g_guest_regs.rcx);
    log_hex64("[FWLP] rdx=", g_guest_regs.rdx);
    log_hex64("[FWLP] r8=", g_guest_regs.r8);
    log_hex64("[FWLP] r9=", g_guest_regs.r9);
    log_hex64("[FWLP] rdi=", g_guest_regs.rdi);
    log_hex64("[FWLP] rsi=", g_guest_regs.rsi);
    log_hex64("[FWLP] rbp=", g_guest_regs.rbp);
    log_hex64("[FWLP] kbd count=", (u64)g_win_kbd.count);
    log_hex64("[FWLP] kbd head=", (u64)g_win_kbd.head);
    log_hex64("[FWLP] kbd mode=", (u64)g_win_kbd.mode);
    log_hex64("[FWLP] kbd scan=", (u64)g_win_kbd.scan_set);
    for (u32 k = 0; k < 64; k++) {
        u64 w = 0;
        if (!windows_read_gva(rsp + (u64)k * 8, &w, 8)) break;
        log_hex64("[FWLP] stk=", w);
    }
    for (u32 k = 0; k < 8; k++) {
        u64 w = 0;
        if (!windows_read_gva((rip & ~7ULL) + (u64)k * 8, &w, 8)) break;
        log_hex64("[FWLP] code=", w);
    }
    win_dump_fw_image(rip);
}

u64 windows_platform_x2apic_read(u32 msr) {
    if (msr == 0x830) {
        u64 lo = windows_platform_mmio_read(WINDOWS_LAPIC_BASE + 0x300, 4);
        u64 hi = windows_platform_mmio_read(WINDOWS_LAPIC_BASE + 0x310, 4);
        return lo | (hi << 32);
    }
    return windows_platform_mmio_read(WINDOWS_LAPIC_BASE +
                                      ((u64)(msr - 0x800) << 4), 4);
}

void windows_platform_x2apic_write(u32 msr, u64 value) {
    if (msr == 0x830) {
        windows_platform_mmio_write(WINDOWS_LAPIC_BASE + 0x310, value >> 32, 4);
        windows_platform_mmio_write(WINDOWS_LAPIC_BASE + 0x300,
                                    value & 0xFFFFFFFFULL, 4);
        return;
    }
    windows_platform_mmio_write(WINDOWS_LAPIC_BASE +
                                ((u64)(msr - 0x800) << 4), value, 4);
}

int windows_platform_irq_allowed(u8 vector) {
    u32 id = active_apic_id();
    if (id >= WINDOWS_VCPU_COUNT) id = 0;
    u32 priority = windows_platform_tpr(id) >> 4;
    /* The processor priority is max(TPR, highest in-service vector).
     * Ignoring ISR lets the same D1 interrupt re-enter KiDpcInterrupt
     * before its EOI, starving Phase1 initialization. */
    for (int reg = 7; reg >= 0; reg--) {
        u32 bits = g_pc.lapic_isr[id][reg];
        if (!bits) continue;
        u32 bit = 31;
        while (bit && !(bits & (1u << bit))) bit--;
        u32 isr_priority = (u32)(reg * 2 + (bit >> 4));
        if (isr_priority > priority) priority = isr_priority;
        break;
    }
    return (vector >> 4) > priority;
}

static u64 windows_read_gva(u64 gva, void *dst, u32 size);
static void windows_log_loaded_modules(u64 culprit);

void windows_platform_irq_accepted(u8 vector) {
    u32 id = active_apic_id();
    if (id >= WINDOWS_VCPU_COUNT) id = 0;
    g_pc.lapic_isr[id][vector >> 5] |= 1u << (vector & 31);
    g_pc.lapic_irr[id][vector >> 5] &= ~(1u << (vector & 31));
    g_win_irq_accept_count++;
    g_win_last_irq_vec = vector;
    if (g_win_nt_base && (vector == 0xD1 || vector == 0x2F) &&
        (g_win_irq_accept_count & 0xFFF) == 0) {
        u64 interrupted = vmx_vmcs_read(VMCS_GUEST_RIP);
        log_hex64("[WINIRQ] vec=", vector);
        if (interrupted >= g_win_nt_base &&
            interrupted < g_win_nt_base + 0x1500000)
            log_hex64("[WINIRQ] interrupted nt rva=", interrupted - g_win_nt_base);
        else
            log_hex64("[WINIRQ] interrupted rip=", interrupted);
        u64 gs = vmx_vmcs_read(VMCS_GUEST_GS_BASE);
        u64 thread = 0, kstack = 0, sbase = 0;
        windows_read_gva(gs + 0x188, &thread, 8);
        if (thread) {
            windows_read_gva(thread + 0x58, &kstack, 8);
            windows_read_gva(thread + 0x38, &sbase, 8);
            log_hex64("[WINIRQ] thread=", thread);
            log_hex64("[WINIRQ] kstack=", kstack);
            log_hex64("[WINIRQ] stackbase=", sbase);
        }
        u64 rsp = vmx_vmcs_read(VMCS_GUEST_RSP);
        log_hex64("[WINIRQ] rsp=", rsp);
        log_hex64("[WINIRQ] rflags=", vmx_vmcs_read(VMCS_GUEST_RFLAGS));
        for (u32 k = 0; k < 256; k++) {
            u64 value = 0;
            if (!windows_read_gva(rsp + k * 8, &value, 8)) break;
            if (value < g_win_nt_base + 0x200000 ||
                value >= g_win_nt_base + 0xc70000) continue;
            log_hex64("[WINIRQ] stack off=", k * 8);
            log_hex64("[WINIRQ] code rva=", value - g_win_nt_base);
        }
    }
}

/* W2 IRQ 取证 getter：只读，不改变任何 LAPIC 状态。 */
u32 windows_platform_isr_word(u32 id, u32 reg) {
    if (id >= WINDOWS_VCPU_COUNT || reg >= 8) return 0;
    return g_pc.lapic_isr[id][reg];
}

u32 windows_platform_irr_word(u32 id, u32 reg) {
    if (id >= WINDOWS_VCPU_COUNT || reg >= 8) return 0;
    return g_pc.lapic_irr[id][reg];
}

u32 windows_platform_irq_accept_count(void) { return g_win_irq_accept_count; }
u32 windows_platform_eoi_count(void) { return g_win_eoi_count; }
u32 windows_platform_hpet_irq_count(void) { return g_hpet_irq_count; }

static u64 hpet_counter(void) {
    if (!(g_pc.hpet_config & 1)) return g_pc.hpet_counter_base;
    u64 delta = rdtsc_local() - g_pc.hpet_tsc_base;
    u64 tsc_per_ms = serial_tsc_per_ms();
    if (!tsc_per_ms) return g_pc.hpet_counter_base + delta / 20;
    u64 ms = delta / tsc_per_ms;
    u64 rem = delta % tsc_per_ms;
    /* Advertised period is 10 ns: 100000 HPET ticks per millisecond. */
    return g_pc.hpet_counter_base + ms * 100000ULL +
           rem * 100000ULL / tsc_per_ms;
}

u64 windows_platform_mmio_read(u64 gpa, u32 width) {
    {
        u32 vga_off;
        if (win_vga_bar2_offset(gpa, &vga_off))
            return win_vga_bar2_read(vga_off, width);
    }
    if (gpa >= WINDOWS_PCIE_ECAM_BASE &&
        gpa < WINDOWS_PCIE_ECAM_BASE + WINDOWS_PCIE_ECAM_SIZE) {
        u64 off = gpa - WINDOWS_PCIE_ECAM_BASE;
        u8 bus = (u8)((off >> 20) & 0xFF);
        u8 dev = (u8)((off >> 15) & 0x1F);
        u8 fn = (u8)((off >> 12) & 0x07);
        u8 reg = (u8)(off & 0xFC);
        u32 data = pci_config_dword(bus, dev, fn, reg);
        {
            static u32 ecam_rd_logs;
            if (ecam_rd_logs < 80 && (dev == g_disk.dev || reg == 0x00)) {
                ecam_rd_logs++;
                log_hex64("[WINECAM] rd gpa=", gpa);
                log_hex64("[WINECAM] data=", data);
            }
        }
        return data >> ((off & 3) * 8);
    }
    if (gpa >= WINDOWS_IOAPIC_BASE && gpa < WINDOWS_IOAPIC_BASE + 0x1000) {
        u32 off = (u32)(gpa - WINDOWS_IOAPIC_BASE);
        if (off == 0x00) return g_pc.ioapic_select;
        if (off == 0x10) return ioapic_read(g_pc.ioapic_select);
        return 0;
    }
    if (gpa >= WINDOWS_LAPIC_BASE && gpa < WINDOWS_LAPIC_BASE + 0x1000) {
        u32 off = (u32)(gpa - WINDOWS_LAPIC_BASE);
        u32 id = active_apic_id();
        if (id >= WINDOWS_VCPU_COUNT) id = 0;
        if (g_win_nt_base) {
            static u32 lapic_late_rd_logs;
            if (lapic_late_rd_logs < 80) {
                lapic_late_rd_logs++;
                log_hex64("[WINT] lapic late rd off=", off);
                log_hex64("[WINT] lapic late rd vcpu=", id);
            }
        }
        if (off == 0x20) return id << 24;
        if (off == 0x30) return 0x00060014u;
        if (off == 0x80) return windows_platform_tpr(id);
        if (off == 0xA0) return windows_platform_ppr(id);
        if (off == 0xD0) return g_pc.lapic_ldr[id];
        if (off == 0xE0) return g_pc.lapic_dfr[id];
        if (off == 0x2F0) return g_pc.lapic_lvt_cmci[id];
        if (off >= 0x330 && off <= 0x370 && ((off - 0x330) & 0xF) == 0) {
            if (off == 0x340) {
                static u32 pmc_rd_logs;
                if (pmc_rd_logs < 16) {
                    pmc_rd_logs++;
                    log_hex64("[WINPMC] rd vcpu=", id);
                    log_hex64("[WINPMC] value=",
                              g_pc.lapic_lvt_ext[id][1]);
                    log_hex64("[WINPMC] rip=",
                              vmx_vmcs_read(VMCS_GUEST_RIP));
                }
            }
            return g_pc.lapic_lvt_ext[id][(off - 0x330) >> 4];
        }
        if (off >= 0x100 && off < 0x180 && (off & 0xF) == 0)
            return g_pc.lapic_isr[id][(off - 0x100) >> 4];
        if (off >= 0x200 && off < 0x280 && (off & 0xF) == 0)
            return g_pc.lapic_irr[id][(off - 0x200) >> 4];
        if (off == 0xF0) return g_pc.lapic_svr[id];
        if (off == 0x300) return g_pc.lapic_icr_low[id] & ~(1u << 12);
        if (off == 0x320) return g_pc.lapic_lvt_timer[id];
        if (off == 0x310) return g_pc.lapic_icr_high[id];
        if (off == 0x380) return g_pc.lapic_initial_count[id];
        if (off == 0x390) return g_pc.lapic_current_count[id];
        if (off == 0x3E0) return g_pc.lapic_divide[id];
        {
            static u32 lapic_rd_logs;
            if (lapic_rd_logs < 60) {
                lapic_rd_logs++;
                log_hex64("[WINT] lapic rd off=", off);
                log_hex64("[WINT] lapic rd val=", g_pc.lapic_isr[id][0]);
            }
        }
        return 0;
    }
    if (gpa >= WINDOWS_HPET_BASE && gpa < WINDOWS_HPET_BASE + 0x1000) {
        u32 off = (u32)(gpa - WINDOWS_HPET_BASE);
        /* The capability ID is two 32-bit registers: +0 contains
         * REV_ID/NUM_TIMERS and +4 contains COUNTER_CLK_PERIOD in
         * femtoseconds.  Returning the whole qword only at +0 made
         * Windows read period=0 at +4 and divide by zero in
         * HalpHpetDiscover (#DE), followed by a fatal unwind fault. */
        if (off == 0x000)
            return width == 8 ?
                   0x8086A201ULL | (10000000ULL << 32) :
                   0x8086A201ULL;
        if (off == 0x004) return 10000000ULL; /* 100 MHz, in fs */
        if (off == 0x0F4) return hpet_counter() >> 32;
        if (off == 0x010) return g_pc.hpet_config;
        if (off == 0x100) return g_pc.hpet_t0_config;
        if (off == 0x104) return g_pc.hpet_t0_config >> 32;
        if (off == 0x108) return g_pc.hpet_t0_comparator;
        if (off == 0x10C) return g_pc.hpet_t0_comparator >> 32;
        if (off == 0x0F0) return hpet_counter();
        return 0;
    }
    return 0;
}

void windows_platform_mmio_write(u64 gpa, u64 value, u32 width) {
    {
        u32 vga_off;
        if (win_vga_bar2_offset(gpa, &vga_off)) {
            win_vga_bar2_write(vga_off, value, width);
            return;
        }
    }
    if (gpa >= WINDOWS_PCIE_ECAM_BASE &&
        gpa < WINDOWS_PCIE_ECAM_BASE + WINDOWS_PCIE_ECAM_SIZE) {
        u64 off = gpa - WINDOWS_PCIE_ECAM_BASE;
        u8 bus = (u8)((off >> 20) & 0xFF);
        u8 dev = (u8)((off >> 15) & 0x1F);
        u8 fn = (u8)((off >> 12) & 0x07);
        u8 reg = (u8)(off & 0xFC);
        u32 shift = (u32)(off & 3) * 8;
        u32 mask = width == 1 ? 0xFFu << shift :
                   width == 2 ? 0xFFFFu << shift : 0xFFFFFFFFu;
        u32 data = pci_config_dword(bus, dev, fn, reg);
        pci_config_write(bus, dev, fn, reg,
                         (data & ~mask) | (((u32)value << shift) & mask));
        if (dev == g_disk.dev && (reg == 0x04 || reg == 0x10 || reg == 0x3C)) {
            log_hex64("[WINECAM] wr gpa=", gpa);
            log_hex64("[WINECAM] value=", value);
        }
        return;
    }
    (void)width;
    if (gpa >= WINDOWS_IOAPIC_BASE && gpa < WINDOWS_IOAPIC_BASE + 0x1000) {
        u32 off = (u32)(gpa - WINDOWS_IOAPIC_BASE);
        static u32 ioapic_logs;
        if (ioapic_logs < 24) {
            ioapic_logs++;
            log_hex64("[WIN] ioapic off=", off);
            log_hex64("[WIN] ioapic select=", g_pc.ioapic_select);
            log_hex64("[WIN] ioapic value=", value);
        }
        if (off == 0x00) g_pc.ioapic_select = (u32)value;
        else if (off == 0x10) ioapic_write(g_pc.ioapic_select, (u32)value);
        return;
    }
    if (gpa >= WINDOWS_LAPIC_BASE && gpa < WINDOWS_LAPIC_BASE + 0x1000) {
        u32 off = (u32)(gpa - WINDOWS_LAPIC_BASE);
        u32 id = active_apic_id();
        if (id >= WINDOWS_VCPU_COUNT) id = 0;
        if (off == 0x80) {
            u32 tpr = (u32)value & 0xFF;
            g_pc.lapic_tpr[id] = tpr;
            if (g_vapic_shadow[id]) g_vapic_page[id][0x80] = (u8)tpr;
        }
        else if (off == 0xB0) {
            static u32 eoi_logs;
            if (eoi_logs < 4) {
                eoi_logs++;
                log_hex64("[WIN] lapic eoi=", vmx_vmcs_read(VMCS_GUEST_RIP));
            }
            for (int reg = 7; reg >= 0; reg--) {
                u32 bits = g_pc.lapic_isr[id][reg];
                if (!bits) continue;
                u32 bit = 31;
                while (bit && !(bits & (1u << bit))) bit--;
                g_win_last_eoi_vec = reg * 32 + bit;
                g_pc.lapic_isr[id][reg] = bits & ~(1u << bit);
                g_win_eoi_count++;
                break;
            }
        }
        else if (off == 0xF0) g_pc.lapic_svr[id] = (u32)value;
        else if (off == 0xD0) g_pc.lapic_ldr[id] = (u32)value;
        else if (off == 0xE0) g_pc.lapic_dfr[id] = (u32)value;
        else if (off == 0x280) { /* ESR: any write clears pending errors */ }
        else if (off == 0x2F0) g_pc.lapic_lvt_cmci[id] = (u32)value;
        else if (off >= 0x330 && off <= 0x370 &&
                 ((off - 0x330) & 0xF) == 0) {
            g_pc.lapic_lvt_ext[id][(off - 0x330) >> 4] = (u32)value;
            if (off == 0x340) {
                static u32 pmc_wr_logs;
                if (pmc_wr_logs < 16) {
                    pmc_wr_logs++;
                    log_hex64("[WINPMC] wr vcpu=", id);
                    log_hex64("[WINPMC] value=", value);
                    log_hex64("[WINPMC] rip=",
                              vmx_vmcs_read(VMCS_GUEST_RIP));
                }
            }
        }
        else if (off == 0x3F0) {
            /* x2APIC SELF_IPI MSR maps here in xAPIC space. */
            u8 vec = (u8)value;
            if (vec >= 0x10) {
                g_pc.lapic_irr[id][vec >> 5] |= 1u << (vec & 31);
                g_pc.lapic_icr_low[id] = 0x40000u | vec;
            }
        }
        else if (off == 0x310) g_pc.lapic_icr_high[id] = (u32)value;
        else if (off == 0x300) {
            g_pc.lapic_icr_low[id] = (u32)value;
            static u32 icr_logs;
            if (icr_logs < 8) {
                icr_logs++;
                log_hex64("[WIN] icr low=", value);
                log_hex64("[WIN] icr high=", g_pc.lapic_icr_high[id]);
            }
            u32 delivery = ((u32)value >> 8) & 7;
            u32 shorthand = ((u32)value >> 18) & 3;
            u32 destination = g_pc.lapic_icr_high[id] >> 24;
            u8 vector = (u8)value;
            if (g_win_nt_base) {
                static u32 late_icr_logs;
                if (late_icr_logs < 40) {
                    late_icr_logs++;
                    log_hex64("[WINT] late icr low=", value);
                    log_hex64("[WINT] late icr vcpu=", id);
                }
            }
            /* Local APIC fixed vectors 16..255 are legal; 0..15 are
             * reserved.  Windows uses 0x1F for a self-IPI during early
             * session initialization and HAL spins until its IRR bit
             * becomes visible.  The old >=0x20 check dropped it. */
            if (delivery == 0 && vector >= 0x10) {
                struct vm_machine *ipim =
                    vm_machine_find_profile(VM_PROFILE_WINDOWS);
                u32 target_mask = 0;
                if (shorthand == 0) {
                    if (destination < WINDOWS_VCPU_COUNT)
                        target_mask = 1u << destination;
                } else if (shorthand == 1) {
                    target_mask = 1u << id;
                } else if (shorthand == 2) {
                    target_mask = (1u << WINDOWS_VCPU_COUNT) - 1u;
                } else { /* 3: all excluding self */
                    target_mask = ((1u << WINDOWS_VCPU_COUNT) - 1u) &
                                  ~(1u << id);
                }
                for (u32 t = 0; t < WINDOWS_VCPU_COUNT; t++) {
                    if (!(target_mask & (1u << t))) continue;
                    g_pc.lapic_irr[t][vector >> 5] |=
                        1u << (vector & 31);
                    if (t != id && ipim) {
                        struct vm_vcpu *tv = vm_machine_vcpu(ipim, t);
                        if (tv && tv->state == VM_VCPU_HALTED)
                            tv->state = VM_VCPU_RUNNABLE;
                    }
                }
                if (target_mask & ~(1u << id)) {
                    static u32 remote_ipi_logs;
                    if (remote_ipi_logs < 24) {
                        remote_ipi_logs++;
                        log_hex64("[WINT] remote ipi mask=", target_mask);
                        log_hex64("[WINT] remote ipi vec=", vector);
                        log_hex64("[WINT] remote ipi shorthand=", shorthand);
                        log_hex64("[WINT] remote ipi dest=", destination);
                    }
                }
            }
            if (delivery == 5 && (shorthand == 3 ||
                                  (shorthand == 0 && destination == 1)))
                windows_vcpu_reset_ap();
            if (delivery == 6 && (shorthand == 3 ||
                                  (shorthand == 0 && destination == 1))) {
                if (windows_vcpu_start_ap((u8)value) != 0) {
                    panic_full("WIN-E34 SIPI DELIVERY FAILED",
                               "could not start Windows AP from LAPIC SIPI", 0);
                }
            }
        }
        else if (off == 0x320) {
            g_pc.lapic_lvt_timer[id] = (u32)value;
            static u32 lvt_logs;
            if (lvt_logs < 6) {
                lvt_logs++;
                log_hex64("[WINT] lvt=", value);
            }
        }
        else if (off == 0x380) {
            g_pc.lapic_initial_count[id] = (u32)value;
            g_pc.lapic_current_count[id] = (u32)value;
            g_pc.lapic_last_tsc[id] = rdtsc_local();
            static u32 icr_logs;
            if (icr_logs < 6) {
                icr_logs++;
                log_hex64("[WINT] init count=", value);
                log_hex64("[WINT] divide=", g_pc.lapic_divide[id]);
            }
        }
        else if (off == 0x3E0) g_pc.lapic_divide[id] = (u32)value;
        return;
    }
    if (gpa >= WINDOWS_HPET_BASE && gpa < WINDOWS_HPET_BASE + 0x1000) {
        u32 off = (u32)(gpa - WINDOWS_HPET_BASE);
        static u32 hpet_wr_logs;
        if (hpet_wr_logs < 40 && off >= 0x100) {
            hpet_wr_logs++;
            log_hex64("[WINT] hpet wr off=", off);
            log_hex64("[WINT] hpet wr val=", value);
            log_hex64("[WINT] hpet wr width=", width);
        }
        if (off == 0x010) {
            g_pc.hpet_counter_base = hpet_counter();
            g_pc.hpet_tsc_base = rdtsc_local();
            g_pc.hpet_config = value & 3;
        } else if (off == 0x0F0) {
            g_pc.hpet_counter_base = value;
            g_pc.hpet_tsc_base = rdtsc_local();
        } else if (off == 0x100) {
            g_pc.hpet_t0_config = value;
        } else if (off == 0x108) {
            g_pc.hpet_t0_comparator = value;
            g_pc.hpet_t0_last_tsc = rdtsc_local();
        }
    }
}

int windows_platform_pending_irq(void) {
    u32 id = active_apic_id();
    if (id >= WINDOWS_VCPU_COUNT) return -1;
    if (!(g_pc.lapic_svr[id] & 0x100)) return -1;
    for (int reg = 7; reg >= 0; reg--) {
        u32 bits = g_pc.lapic_irr[id][reg];
        if (!bits) continue;
        int bit = 31;
        while (bit >= 0 && !(bits & (1u << bit))) bit--;
        if (bit >= 0) return reg * 32 + bit;
    }
    return -1;
}

int windows_platform_irq_armed(void) {
    /* Windows calibrates its clock in a busy STI loop before the first
     * HLT.  Gating injection on HLT therefore suppressed every HPET tick
     * and caused HalpTimerInitializeClock to time out with ISR count 0.
     * Actual delivery remains gated by RFLAGS.IF and the virtual TPR. */
    return 1;
}

void windows_platform_arm_irq(void) {
    if (!g_pc.irq_armed) {
        g_pc.irq_armed = 1;
        log_info("[WIN] guest idle with interrupts; timer delivery armed");
        windows_log_sleep_caller();
    }
}

/* Temporary W2 diagnostics: a CF9 write is not sufficient evidence of a
 * bugcheck.  Dump the live bugcheck block and likely return addresses at
 * the moment the guest asks Deshab to terminate it. */
void windows_platform_log_power_reset(u64 value) {
    /* OOBE 会连续复位多次（setup → specialize → OOBE）。每次复位的现场
     * 都有诊断价值，但栈扫描很吵，这里只记录前 4 次。 */
    static u32 seen;
    if (seen >= 4) return;
    seen++;
    log_hex64("[WINPWR] n=", seen);
    log_hex64("[WINPWR] value=", value);
    log_hex64("[WINPWR] nt base=", g_win_nt_base);
    u64 rsp = vmx_vmcs_read(VMCS_GUEST_RSP);
    log_hex64("[WINPWR] rsp=", rsp);
    log_hex64("[WINPWR] rbp=", g_guest_regs.rbp);
    log_hex64("[WINPWR] rcx=", g_guest_regs.rcx);
    log_hex64("[WINPWR] rdx=", g_guest_regs.rdx);
    log_hex64("[WINPWR] r8=", g_guest_regs.r8);
    log_hex64("[WINPWR] r9=", g_guest_regs.r9);
    u64 bcd[5] = {0};
    if (g_win_nt_base) {
        if (windows_read_gva(g_win_nt_base + 0xF46020ULL,
                             bcd, sizeof(bcd))) {
            for (u32 i = 0; i < 5; i++)
                log_hex64("[WINPWR] bc=", bcd[i]);
        } else {
            log_info("[WINPWR] bugcheck block unreadable\n");
        }
    }
    u64 fault_va = 0;
    if (bcd[0] == 0x50) fault_va = bcd[1];
    if (fault_va) {
        u64 cr3 = vmx_vmcs_read(VMCS_GUEST_CR3);
        u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
        u64 table = cr3 & ~0xFFFULL;
        const int shifts[4] = { 39, 30, 21, 12 };
        log_hex64("[WINPWR] fault va=", fault_va);
        for (int level = 0; level < 4; level++) {
            u64 hpa = ept_gpa_to_hpa(table);
            if (!hpa || !hhdm) {
                log_hex64("[WINPWR] walk nohpa level=", level);
                break;
            }
            u64 entry = ((u64 *)(hhdm + hpa))[(fault_va >> shifts[level]) & 0x1FF];
            log_hex64("[WINPWR] walk level=", level);
            log_hex64("[WINPWR] table gpa=", table);
            log_hex64("[WINPWR] pte=", entry);
            if (!(entry & 1)) break;
            table = entry & 0x000FFFFFFFFFF000ULL;
        }
        log_hex64("[WINPWR] gpa=", windows_gva_to_gpa_cr3(cr3, fault_va));
    }
    for (u32 s = 0; s < 96; s++) {
        u64 ret = 0;
        if (!windows_read_gva(rsp + s * 8, &ret, 8)) break;
        if (ret >= g_win_nt_base && ret < g_win_nt_base + 0x1500000) {
            log_hex64("[WINPWR] off=", s * 8);
            log_hex64("[WINPWR] ret rva=", ret - g_win_nt_base);
        }
    }
}

static u64 windows_read_gva(u64 gva, void *dst, u32 size) {
    u8 *out = (u8 *)dst;
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    while (size) {
        u32 chunk = 4096 - (u32)(gva & 0xFFF);
        if (chunk > size) chunk = size;
        u64 gpa = windows_gva_to_gpa(gva);
        u64 hpa = gpa ? ept_gpa_to_hpa(gpa) : 0;
        if (!hpa || !hhdm) return 0;
        for (u32 i = 0; i < chunk; i++) out[i] = *(u8 *)(hhdm + hpa + i);
        gva += chunk;
        out += chunk;
        size -= chunk;
    }
    return 1;
}

static int windows_write_gva_byte(u64 gva, u8 value) {
    u64 gpa = windows_gva_to_gpa(gva);
    u64 hpa = gpa ? ept_gpa_to_hpa(gpa) : 0;
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    if (!hpa || !hhdm) return 0;
    *(volatile u8 *)(hhdm + hpa) = value;
    return 1;
}

static int windows_read_unicode_string(u64 us, char *out, u32 out_cap) {
    u8 raw[16];
    u16 len;
    u64 buf = 0;
    if (!out || out_cap < 2 ||
        !windows_read_gva(us, raw, sizeof(raw))) {
        if (out && out_cap > 8) {
            u8 dbg[16];
            if (windows_read_gva(us, dbg, 16)) {
                for (u32 i = 0; i < 16; i++)
                    log_hex64("[WINDEVUS] raw=", dbg[i]);
            }
        }
        return 0;
    }
    len = (u16)(raw[0] | (raw[1] << 8));
    for (u32 i = 0; i < 8; i++) buf |= (u64)raw[8 + i] << (i * 8);
    if (!buf || (len & 1) || len > 1040) {
        log_hex64("[WINDEVUS] bad len=", len);
        log_hex64("[WINDEVUS] buf=", buf);
        return 0;
    }
    u32 n = len / 2;
    if (n >= out_cap) n = out_cap - 1;
    for (u32 i = 0; i < n; i++) {
        u8 ch[2];
        if (!windows_read_gva(buf + i * 2, ch, 2)) return 0;
        out[i] = ch[0] >= 0x20 && ch[0] < 0x7f && ch[1] == 0 ?
                 (char)ch[0] : '?';
    }
    out[n] = 0;
    return 1;
}

static void windows_dump_resource_bytes(const char *tag, u64 gva) {
    u8 raw[192];
    if (!gva || !windows_read_gva(gva, raw, sizeof(raw))) {
        log_info(tag); log_hex64(" unreadable=", gva); return;
    }
    log_info(tag); log_hex64(" ptr=", gva);
    for (u32 o = 0; o < sizeof(raw); o += 8) {
        u64 v = 0;
        for (u32 i = 0; i < 8; i++) v |= (u64)raw[o + i] << (i * 8);
        log_hex64("[WINRES] ", ((u64)o << 56) | v);
    }
}

static void windows_dump_devnode(u64 node, u32 depth, u32 *count) {
    while (node && depth <= 12 && *count < 256) {
        u64 child = 0, sibling = 0, pdo = 0, pdx = 0, driver = 0;
        char path[160], svc[80];
        u32 state = 0, problem = 0, pstatus = 0, bus = 0;
        u16 vendor = 0, device = 0;
        u32 pcibus = 0, slot = 0, enumfail = 0;
        (*count)++;
        windows_read_gva(node + 8, &child, 8);
        windows_read_gva(node, &sibling, 8);
        windows_read_gva(node + 152, &bus, 4);
        windows_read_gva(node + 300, &state, 4);
        windows_read_gva(node + 404, &problem, 4);
        windows_read_gva(node + 408, &pstatus, 4);
        path[0] = svc[0] = 0;
        windows_read_unicode_string(node + 40, path, sizeof(path));
        windows_read_unicode_string(node + 56, svc, sizeof(svc));
        windows_read_gva(node + 32, &pdo, 8);
        if (pdo) {
            windows_read_gva(pdo + 8, &driver, 8);
            windows_read_gva(pdo + 0x40, &pdx, 8);
        }
        if (pdx) {
            windows_read_gva(pdx + 32, &pcibus, 4);
            windows_read_gva(pdx + 36, &slot, 4);
            windows_read_gva(pdx + 40, &vendor, 2);
            windows_read_gva(pdx + 42, &device, 2);
            windows_read_gva(pdx + 1768, &enumfail, 4);
        }
        int is_pci = path[0] && (path[0] == 'P' || path[0] == 'p') &&
            (path[1] == 'C' || path[1] == 'c') &&
            (path[2] == 'I' || path[2] == 'i');
        if (problem != 0 || depth <= 2 || is_pci) {
            log_info("[WINDEV] path="); log_info(path);
            log_info("[WINDEV] svc="); log_info(svc);
            log_hex64("[WINDEV] node=", node);
            log_hex64("[WINDEV] depth=", depth);
            log_hex64("[WINDEV] bus=", bus);
            log_hex64("[WINDEV] state=", state);
            log_hex64("[WINDEV] problem=", problem);
            log_hex64("[WINDEV] pstatus=", (u32)pstatus);
            log_hex64("[WINDEV] pdo=", pdo);
            log_hex64("[WINDEV] pdo_drv=", driver);
            log_hex64("[WINDEV] pdx=", pdx);
            log_hex64("[WINDEV] pcibus=", pcibus);
            log_hex64("[WINDEV] slot=", slot);
            log_hex64("[WINDEV] vendor=", vendor);
            log_hex64("[WINDEV] device=", device);
            log_hex64("[WINDEV] enumfail=", enumfail);
            if (vendor == 0x1af4 && device == 0x1001) {
                u64 res = 0, resx = 0, req = 0, boot = 0, bootx = 0;
                windows_read_gva(node + 416, &res, 8);
                windows_read_gva(node + 424, &resx, 8);
                windows_read_gva(node + 440, &req, 8);
                windows_read_gva(node + 544, &boot, 8);
                windows_read_gva(node + 552, &bootx, 8);
                windows_dump_resource_bytes("[WINRES] allocated", res);
                windows_dump_resource_bytes("[WINRES] translated", resx);
                windows_dump_resource_bytes("[WINRES] required", req);
                windows_dump_resource_bytes("[WINRES] boot", boot);
                windows_dump_resource_bytes("[WINRES] bootx", bootx);
            }
        }
        if (child) windows_dump_devnode(child, depth + 1, count);
        node = sibling;
    }
}

static void windows_dump_devnode_tree(u64 root) {
    u32 count = 0;
    windows_dump_devnode(root, 0, &count);
    log_hex64("[WINDEV] total=", count);
}

static void windows_try_arm_driver_entry(const u16 *name, u32 name_len,
                                          u64 base, u32 size) {
    (void)name; (void)name_len; (void)base; (void)size;
    return; /* W2 A/B: no driver code patching. */
#if 0
    for (u32 pi = 0; pi < sizeof(g_drv_entry_probes) /
                            sizeof(g_drv_entry_probes[0]); pi++) {
        struct win_drv_entry_probe *p = &g_drv_entry_probes[pi];
        u32 n = 0;
        if (p->state != 0) continue;
        while (p->tag[n]) n++;
        if (name_len != n * 2 + 8) continue; /* include .SYS */
        u32 k = 0;
        for (; k < n; k++)
            if (name[k] != (u16)p->tag[k]) break;
        if (k != n || name[n] != '.' || name[n + 1] != 's' ||
            name[n + 2] != 'y' || name[n + 3] != 's')
            continue;
        u32 pe = 0, entry_rva = 0;
        u8 first = 0;
        if (!windows_read_gva(base + 0x3C, &pe, 4) || pe > 0x1000 ||
            !windows_read_gva(base + pe + 0x28, &entry_rva, 4) ||
            entry_rva >= size ||
            !windows_read_gva(base + entry_rva, &first, 1)) {
            p->state = 3;
            log_info("[WINDRV] rejected ");
            log_info(p->tag);
            return;
        }
        p->va = base + entry_rva;
        p->saved = first;
        if (first == 0xCC ||
            !windows_write_gva_byte(p->va, 0xCC)) {
            p->state = 3;
            log_info("[WINDRV] write-rejected ");
            log_info(p->tag);
            return;
        }
        p->state = 1;
        log_info("[WINDRV] armed ");
        log_info(p->tag);
        log_hex64("[WINDRV] entry=", p->va);
        return;
    }
#endif
}

static void windows_log_loaded_modules(u64 culprit) {
    u64 head = g_win_nt_base + 0xEF4E70ULL;
    u64 link = 0;
    if (!g_win_nt_base || !windows_read_gva(head, &link, 8)) return;
    for (u32 i = 0; i < 128 && link != head; i++) {
        u64 base = 0, next = 0;
        u32 size = 0, name_len = 0;
        u16 name[16] = {0};
        if (!windows_read_gva(link + 0x30, &base, 8) ||
            !windows_read_gva(link + 0x40, &size, 4) ||
            !windows_read_gva(link + 0x58, &name_len, 2) ||
            !windows_read_gva(link, &next, 8))
            return;
        if (name_len > sizeof(name)) name_len = sizeof(name);
        u64 name_ptr = 0;
        windows_read_gva(link + 0x60, &name_ptr, 8);
        if (name_ptr) windows_read_gva(name_ptr, name, name_len);
        windows_try_arm_driver_entry(name, name_len, base, size);
        if (name[0] == 'v' && name[1] == 'i' && name[2] == 'o' &&
            name[3] == 's' && name[4] == 't' && name[5] == 'o' &&
            name[6] == 'r') {
            g_viostor_base = base;
            g_viostor_size = size;
        } else if (name[0] == 's' && name[1] == 't' && name[2] == 'o' &&
                   name[3] == 'r' && name[4] == 'p' && name[5] == 'o' &&
                   name[6] == 'r' && name[7] == 't') {
            g_storport_base = base;
            g_storport_size = size;
        }
        if ((culprit >= base && culprit < base + size) || i < 8 ||
            culprit == 0) {
            char ascii[17] = {0};
            for (u32 n = 0; n < 16 && n < name_len / 2; n++)
                ascii[n] = name[n] >= 0x20 && name[n] < 0x7f ?
                           (char)name[n] : '?';
            log_hex64("[WINMOD] index=", i);
            log_hex64("[WINMOD] base=", base);
            log_hex64("[WINMOD] size=", size);
            log_hex64("[WINMOD] name0=", *(u64 *)name);
            log_hex64("[WINMOD] name1=", *(u64 *)(name + 4));
            log_hex64("[WINMOD] name2=", *(u64 *)(name + 8));
            log_hex64("[WINMOD] name3=", *(u64 *)(name + 12));
            log_info("[WINMOD] ascii=");
            log_info(ascii);
        }
        if (!next) break;
        link = next;
    }
}

static void windows_track_process_births(void) {
    enum { TRACK_MAX = 64 };
    struct track_entry { u64 pid; u64 process; u8 seen; };
    static struct track_entry entries[TRACK_MAX];
    static u32 entry_count;
    static u64 last_scan_tsc;
    static int initialized;
    static u32 epoch;
    u64 tpm = serial_tsc_per_ms();
    u64 now = rdtsc_local();
    if (!g_win_nt_base || !tpm) return;
    /* guest 复位后 EPROCESS 链表整体重建：旧的 pid/地址缓存既不完整也
     * 不再对应新 boot 的进程，必须清空，否则表满后再也不会打印 new/gone。 */
    if (epoch != g_win_boot_epoch) {
        epoch = g_win_boot_epoch;
        entry_count = 0;
        initialized = 0;
        last_scan_tsc = 0;
        log_hex64("[WINBIRTH] epoch reset=", epoch);
    }
    if (now - last_scan_tsc < tpm * 300ULL) return;
    last_scan_tsc = now;

    u64 head = g_win_nt_base + 0xF054D0ULL;
    u64 link = 0;
    if (!windows_read_gva(head, &link, 8) || !link) return;
    for (u32 i = 0; i < entry_count; i++) entries[i].seen = 0;

    u32 scanned = 0;
    int completed = 0;
    for (u32 pi = 0; pi < TRACK_MAX; pi++) {
        if (link == head) { completed = 1; break; }
        u64 process = link - 0x1D8ULL;
        u64 pid = 0;
        if (!windows_read_gva(process + 0x1D0, &pid, 8) || !pid) return;
        u32 slot = TRACK_MAX;
        for (u32 i = 0; i < entry_count; i++) {
            if (entries[i].pid == pid) { slot = i; break; }
        }
        if (slot == TRACK_MAX) {
            if (entry_count >= TRACK_MAX) return;
            slot = entry_count++;
            entries[slot].pid = pid;
            entries[slot].process = process;
            if (initialized) {
                u32 name[4] = {0};
                windows_read_gva(process + 0x338, name, 16);
                log_hex64("[WINBIRTH] new pid=", pid);
                log_hex64("[WINBIRTH] new name0=", name[0]);
                log_hex64("[WINBIRTH] new name1=", name[1]);
            }
        }
        entries[slot].process = process;
        entries[slot].seen = 1;
        scanned++;
        u64 next = 0;
        if (!windows_read_gva(link, &next, 8) || !next) return;
        link = next;
    }
    if (!completed || scanned == 0) return;

    for (u32 i = 0; i < entry_count; ) {
        if (!entries[i].seen) {
            u32 name[4] = {0};
            u32 status = 0;
            windows_read_gva(entries[i].process + 0x338, name, 16);
            windows_read_gva(entries[i].process + 0x554, &status, 4);
            log_hex64("[WINBIRTH] gone pid=", entries[i].pid);
            log_hex64("[WINBIRTH] gone status=", status);
            log_hex64("[WINBIRTH] gone name0=", name[0]);
            log_hex64("[WINBIRTH] gone name1=", name[1]);
            entries[i] = entries[--entry_count];
        } else {
            i++;
        }
    }
    initialized = 1;
}

static void windows_log_process_tree(void) {
    u64 head = g_win_nt_base + 0xF054D0ULL; /* PsActiveProcessHead, nt!data */
    u64 link = 0;
    if (!g_win_nt_base || !windows_read_gva(head, &link, 8)) return;
    log_hex64("[WINPS] head=", head);
    log_hex64("[WINPS] first=", link);
    for (u32 pi = 0; pi < 64 && link != head; pi++) {
        u64 process = link - 0x1D8ULL; /* EPROCESS.ActiveProcessLinks */
        u64 pid = 0, thread_head = process + 0x30, thread_link = 0;
        u64 exit_status = 0;
        u32 name[4] = {0};
        if (!windows_read_gva(process + 0x1D0, &pid, 8)) return;
        windows_read_gva(process + 0x338, name, 16);
        windows_read_gva(process + 0x554, &exit_status, 4);
        log_hex64("[WINPS] proc=", process);
        log_hex64("[WINPS] pid=", pid);
        log_hex64("[WINPS] exit status=", exit_status);
        log_hex64("[WINPS] image0=", name[0]);
        log_hex64("[WINPS] image1=", name[1]);
        log_hex64("[WINPS] image2=", name[2]);
        log_hex64("[WINPS] image3=", name[3]);
        thread_link = thread_head;
        for (u32 ti = 0; ti < 128; ti++) {
            u64 thread = 0, next = 0, block = 0, object = 0, start = 0;
            u64 kstack = 0, stack_base = 0, stack_limit = 0;
            u32 state = 0, wait_time = 0;
            u8 reason = 0;
            if (!windows_read_gva(thread_link, &next, 8) || !next ||
                next == thread_head) break;
            thread = next - 0x2F8ULL; /* KTHREAD.ThreadListEntry */
            windows_read_gva(thread + 0x184, &state, 1);
            windows_read_gva(thread + 0x283, &reason, 1);
            windows_read_gva(thread + 0x1B4, &wait_time, 4);
            windows_read_gva(thread + 0xD0, &block, 8);
            if (block) windows_read_gva(block + 0x20, &object, 8);
            windows_read_gva(thread + 0x4E0, &start, 8);
            windows_read_gva(thread + 0x58, &kstack, 8);
            windows_read_gva(thread + 0x38, &stack_base, 8);
            windows_read_gva(thread + 0x30, &stack_limit, 8);
            if (g_win_nt_base && start == g_win_nt_base + 0x6F0AF0ULL) {
                static u32 phase_wait_dumps;
                if (phase_wait_dumps < 6) {
                    phase_wait_dumps++;
                    log_hex64("[WINPW] dump=", phase_wait_dumps);
                    log_hex64("[WINPW] thread=", thread);
                    log_hex64("[WINPW] block=", block);
                    log_hex64("[WINPW] object=", object);
                    for (u32 q = 0; q < 10; q++) {
                        u64 v = 0;
                        log_hex64("[WINPWB] off=", q * 8);
                        if (block && windows_read_gva(block + q * 8, &v, 8))
                            log_hex64("[WINPWB] value=", v);
                        else
                            log_hex64("[WINPWB] value=", 0xDEADULL);
                    }
                    for (u32 q = 0; q < 20; q++) {
                        u64 v = 0;
                        log_hex64("[WINPWO] off=", q * 8);
                        if (object && windows_read_gva(object + q * 8, &v, 8))
                            log_hex64("[WINPWO] value=", v);
                        else
                            log_hex64("[WINPWO] value=", 0xDEADULL);
                    }
                    for (u32 q = 0; q < 48; q++) {
                        u64 v = 0;
                        log_hex64("[WINPWS] off=", q * 8);
                        if (kstack && windows_read_gva(kstack + q * 8, &v, 8))
                            log_hex64("[WINPWS] value=", v);
                        else
                            log_hex64("[WINPWS] value=", 0xDEADULL);
                    }
                }
            }
            log_hex64("[WINTHR] thread=", thread);
            log_hex64("[WINTHR] state=", state);
            log_hex64("[WINTHR] reason=", reason);
            log_hex64("[WINTHR] wait_ms=", wait_time);
            log_hex64("[WINTHR] object=", object);
            log_hex64("[WINTHR] start=", start);
            log_hex64("[WINTHR] kstack=", kstack);
            log_hex64("[WINTHR] stack_base=", stack_base);
            log_hex64("[WINTHR] stack_limit=", stack_limit);
            if (kstack >= stack_limit && kstack < stack_base &&
                stack_base - kstack <= 0x10000) {
                u64 slots = (stack_base - kstack) / 8;
                if (slots > 2048) slots = 2048;
                for (u64 si = 0; si < slots; si++) {
                    u64 val = 0;
                    if (!windows_read_gva(kstack + si * 8, &val, 8)) {
                        if (((kstack + si * 8) & 0xFFF) == 0xFF8)
                            continue;
                        break;
                    }
                    if (val >= g_win_nt_base &&
                        val < g_win_nt_base + 0x1500000)
                        log_hex64("[WINTHS] nt ret=", val - g_win_nt_base);
                    if (g_viostor_base && val >= g_viostor_base &&
                        val < g_viostor_base + g_viostor_size)
                        log_hex64("[WINTHS] viostor ret=", val - g_viostor_base);
                    if (g_storport_base && val >= g_storport_base &&
                        val < g_storport_base + g_storport_size)
                        log_hex64("[WINTHS] storport ret=", val - g_storport_base);
                }
            }
            thread_link = next;
        }
        if (!windows_read_gva(process + 0x1D8, &link, 8)) return;
    }
}

static void windows_log_current_thread(void) {
    u64 gs = vmx_vmcs_read(VMCS_GUEST_GS_BASE);
    u64 pcrb = 0, thread = 0, process = 0, object = 0, block = 0;
    u64 trap = 0, trap_rip = 0, trap_rsp = 0;
    u64 idle_thread = 0, next_thread = 0, start_addr = 0, win32_start = 0;
    u32 state = 0;
    u8 reason = 0;
    u32 proc_name[4] = {0};
    if (!windows_read_gva(gs + 0x188, &thread, 8) || !thread) return;
    windows_read_gva(thread + 0x184, &state, 1);
    windows_read_gva(thread + 0x283, &reason, 1);
    windows_read_gva(thread + 0x220, &process, 8);
    windows_read_gva(thread + 0xD0, &block, 8);
    if (block) windows_read_gva(block + 0x20, &object, 8);
    if (process) windows_read_gva(process + 0x338, proc_name, 16);
    windows_read_gva(thread + 0x90, &trap, 8);
    windows_read_gva(thread + 0x4E0, &start_addr, 8);
    windows_read_gva(thread + 0x560, &win32_start, 8);
    windows_read_gva(gs + 0x190, &next_thread, 8);
    windows_read_gva(gs + 0x198, &idle_thread, 8);
    if (trap) {
        windows_read_gva(trap + 0x168, &trap_rip, 8);
        windows_read_gva(trap + 0x180, &trap_rsp, 8);
    }
    windows_read_gva(gs + 0x180, &pcrb, 8);
    log_hex64("[WINTH] gs=", gs);
    log_hex64("[WINTH] pcrb=", pcrb);
    log_hex64("[WINTH] thread=", thread);
    log_hex64("[WINTH] state=", state);
    log_hex64("[WINTH] wait_reason=", reason);
    log_hex64("[WINTH] wait_object=", object);
    log_hex64("[WINTH] process=", process);
    if (g_win_nt_base && trap_rip >= g_win_nt_base &&
        trap_rip < g_win_nt_base + 0x1200000)
        log_hex64("[WINTH] trap nt rva=", trap_rip - g_win_nt_base);
    else
        log_hex64("[WINTH] trap rip=", trap_rip);
    log_hex64("[WINTH] trap rsp=", trap_rsp);
    log_hex64("[WINTH] trap ptr=", trap);
    log_hex64("[WINTH] idle_thread=", idle_thread);
    log_hex64("[WINTH] next_thread=", next_thread);
    log_hex64("[WINTH] start=", start_addr);
    log_hex64("[WINTH] win32_start=", win32_start);
    log_hex64("[WINTH] image0=", proc_name[0]);
    log_hex64("[WINTH] image1=", proc_name[1]);
    log_hex64("[WINTH] image2=", proc_name[2]);
    log_hex64("[WINTH] image3=", proc_name[3]);
}

static u64 windows_gva_to_gpa_cr3(u64 cr3, u64 gva) {
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    if (!hhdm || !(cr3 & ~0xFFFULL)) return 0;
    u64 table = cr3 & ~0xFFFULL;
    const int shifts[4] = { 39, 30, 21, 12 };
    for (int level = 0; level < 4; level++) {
        u64 hpa = ept_gpa_to_hpa(table);
        if (!hpa) return 0;
        u64 entry = ((u64 *)(hhdm + hpa))[(gva >> shifts[level]) & 0x1FF];
        if (!(entry & 1)) return 0;
        if (level == 1 && (entry & (1ULL << 7)))
            return (entry & 0x000FFFFFC0000000ULL) +
                   (gva & 0x3FFFFFFFULL);
        if (level == 2 && (entry & (1ULL << 7)))
            return (entry & 0x000FFFFFFFE00000ULL) +
                   (gva & 0x1FFFFFULL);
        table = entry & 0x000FFFFFFFFFF000ULL;
    }
    return table + (gva & 0xFFFULL);
}

static u64 windows_gva_to_gpa(u64 gva) {
    u64 cr0 = vmx_vmcs_read(VMCS_GUEST_CR0);
    u64 cr3 = vmx_vmcs_read(VMCS_GUEST_CR3);
    u64 cr4 = vmx_vmcs_read(VMCS_GUEST_CR4);
    u64 efer = vmx_vmcs_read(VMCS_GUEST_IA32_EFER);
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    if (!(cr0 & CR0_PG)) return gva;
    if (!hhdm) return 0;
    if (!(efer & EFER_LMA)) {
        if (!(cr4 & CR4_PAE)) {
            u64 table = cr3 & ~0xFFFULL;
            u64 hpa = ept_gpa_to_hpa(table);
            if (!hpa) return 0;
            u32 pde = ((u32 *)(hhdm + hpa))[(gva >> 22) & 0x3FF];
            if (!(pde & 1)) return 0;
            if (pde & (1u << 7))
                return (pde & 0xFFC00000u) + (gva & 0x3FFFFFULL);
            table = pde & ~0xFFFULL;
            hpa = ept_gpa_to_hpa(table);
            if (!hpa) return 0;
            u32 pte = ((u32 *)(hhdm + hpa))[(gva >> 12) & 0x3FF];
            if (!(pte & 1)) return 0;
            return (pte & ~0xFFFULL) + (gva & 0xFFFULL);
        }
        u64 pdpt_gpa = cr3 & ~0x1FULL;
        u64 pdpt_hpa = ept_gpa_to_hpa(pdpt_gpa & ~0xFFFULL);
        if (!pdpt_hpa) return 0;
        u64 pdpt = *(u64 *)(hhdm + pdpt_hpa + (pdpt_gpa & 0xFFF) +
                            ((gva >> 30) & 3) * 8);
        if (!(pdpt & 1)) return 0;
        if (pdpt & (1ULL << 7))
            return (pdpt & 0x000FFFFFC0000000ULL) + (gva & 0x3FFFFFFFULL);
        u64 table = pdpt & ~0xFFFULL;
        int shifts[2] = { 21, 12 };
        for (int level = 0; level < 2; level++) {
            u64 hpa = ept_gpa_to_hpa(table);
            if (!hpa) return 0;
            u64 entry = ((u64 *)(hhdm + hpa))[(gva >> shifts[level]) & 0x1FF];
            if (!(entry & 1)) return 0;
            if (level == 0 && (entry & (1ULL << 7)))
                return (entry & 0x000FFFFFFFE00000ULL) + (gva & 0x1FFFFFULL);
            table = entry & ~0xFFFULL;
        }
        return table + (gva & 0xFFFULL);
    }
    u64 table = cr3 & ~0xFFFULL;
    int shifts[4] = { 39, 30, 21, 12 };
    for (int level = 0; level < 4; level++) {
        u64 hpa = ept_gpa_to_hpa(table);
        if (!hpa) return 0;
        u64 entry = ((u64 *)(hhdm + hpa))[(gva >> shifts[level]) & 0x1FF];
        if (!(entry & 1)) return 0;
        if ((level == 1 || level == 2) && (entry & (1ULL << 7))) {
            u64 mask = level == 1 ? 0x3FFFFFFFULL : 0x1FFFFFULL;
            u64 base = level == 1 ? (entry & 0x000FFFFFC0000000ULL)
                                  : (entry & 0x000FFFFFFFE00000ULL);
            return base + (gva & mask);
        }
        table = entry & ~0xFFFULL;
    }
    return table + (gva & 0xFFFULL);
}

static void windows_log_sleep_caller(void) {
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    u64 rsp = vmx_vmcs_read(VMCS_GUEST_RSP);
    u64 rsp_gpa = windows_gva_to_gpa(rsp);
    u64 rsp_hpa = rsp_gpa ? ept_gpa_to_hpa(rsp_gpa) : 0;
    log_hex64("[WIN] sleep rsp=", rsp);
    log_hex64("[WIN] sleep idtr=", vmx_vmcs_read(VMCS_GUEST_IDTR_BASE));
    log_hex64("[WIN] sleep lvt=", g_pc.lapic_lvt_timer[active_apic_id()]);
    log_hex64("[WIN] sleep hpet=", g_pc.hpet_config);
    {
        u64 idtr = vmx_vmcs_read(VMCS_GUEST_IDTR_BASE);
        u64 gate_gpa = windows_gva_to_gpa(idtr + 0x20u * 16u);
        u64 gate_hpa = gate_gpa ? ept_gpa_to_hpa(gate_gpa) : 0;
        if (hhdm && gate_hpa && (gate_gpa & 0xFFF) <= 0xFF0) {
            u8 *g = (u8 *)(hhdm + gate_hpa);
            u64 off = (u64)g[0] | ((u64)g[1] << 8) |
                      ((u64)g[6] << 16) | ((u64)g[7] << 24) |
                      ((u64)*(u32 *)(g + 8) << 32);
            log_hex64("[WIN] sleep timer isr=", off);
            log_hex64("[WIN] sleep gate type=", g[5]);
            u64 isr_gpa = windows_gva_to_gpa(off);
            u64 isr_hpa = isr_gpa ? ept_gpa_to_hpa(isr_gpa) : 0;
            if (isr_hpa && (isr_gpa & 0xFFF) <= 0xFF0) {
                u8 *ip = (u8 *)(hhdm + isr_hpa);
                u64 word = 0;
                for (int i = 0; i < 8; i++) word |= (u64)ip[i] << (i * 8);
                log_hex64("[WIN] sleep isr bytes=", word);
                /* CpuDxe's vector table sits a fixed distance after the
                 * vector-0x20 stub in this firmware build. */
                u64 slot_gpa = windows_gva_to_gpa(off + 0x26D0);
                u64 slot_hpa = slot_gpa ? ept_gpa_to_hpa(slot_gpa) : 0;
                if (slot_hpa && (slot_gpa & 0xFFF) <= 0xFF8) {
                    u64 table = *(u64 *)(hhdm + slot_hpa);
                    log_hex64("[WIN] sleep irq table=", table);
                    u64 ent = table + 0x20u * 0x60u;
                    u64 ent_gpa = windows_gva_to_gpa(ent);
                    u64 ent_hpa = ent_gpa ? ept_gpa_to_hpa(ent_gpa) : 0;
                    if (ent_hpa && (ent_gpa & 0xFFF) <= 0xFE0) {
                        u8 *e = (u8 *)(hhdm + ent_hpa);
                        u32 attr = *(u32 *)(e + 0x0C);
                        u64 fn = *(u64 *)(e + 0x10);
                        log_hex64("[WIN] sleep irq attr=", attr);
                        log_hex64("[WIN] sleep irq fn=", fn);
                    }
                    for (u32 vec = 0; vec < 256; vec++) {
                        u64 ent = table + (u64)vec * 0x60u;
                        u64 eg = windows_gva_to_gpa(ent + 0x0C);
                        u64 eh = eg ? ept_gpa_to_hpa(eg) : 0;
                        if (!eh || (eg & 0xFFF) > 0xFFC) continue;
                        u32 attr = *(u32 *)(hhdm + eh);
                        if (attr == 0xFFFFFFFF) continue;
                        log_hex64("[WIN] sleep vec=", vec);
                        log_hex64("[WIN] sleep vec attr=", attr);
                    }
                    log_hex64("[WIN] sleep ioapic0=", g_pc.ioapic_redir[0]);
                    log_hex64("[WIN] sleep ioapic2=", g_pc.ioapic_redir[2]);
                    /* The next qword is ExternalInterruptHandler[]. */
                    u64 ext_gpa = windows_gva_to_gpa(off + 0x26D8);
                    u64 ext_hpa = ext_gpa ? ept_gpa_to_hpa(ext_gpa) : 0;
                    if (ext_hpa && (ext_gpa & 0xFFF) <= 0xFF8) {
                        u64 handlers = *(u64 *)(hhdm + ext_hpa);
                        log_hex64("[WIN] sleep ext table=", handlers);
                        u64 slot = handlers + 0x20u * 8u;
                        u64 sg = windows_gva_to_gpa(slot);
                        u64 sh = sg ? ept_gpa_to_hpa(sg) : 0;
                        if (sh && (sg & 0xFFF) <= 0xFF8)
                            log_hex64("[WIN] sleep ext32=",
                                      *(u64 *)(hhdm + sh));
                    }
                }
            }
        }
    }
    if (!rsp_hpa || !hhdm) return;
    u64 ret = *(u64 *)(hhdm + rsp_hpa);
    log_hex64("[WIN] sleep ret=", ret);
    for (int back = 64; back >= 0; back -= 8) {
        u64 gpa = windows_gva_to_gpa(ret - (u64)back);
        u64 hpa = gpa ? ept_gpa_to_hpa(gpa) : 0;
        if (!hpa || (gpa & 0xFFF) > 0xFF8) continue;
        u8 *p = (u8 *)(hhdm + hpa);
        u64 word = 0;
        for (int i = 0; i < 8; i++) word |= (u64)p[i] << (i * 8);
        log_hex64("[WIN] sleep code=", word);
    }
    u64 rbp = g_guest_regs.rbp;
    u64 outer = 0;
    for (int frame = 0; frame < 4; frame++) {
        u64 fp_gpa = windows_gva_to_gpa(rbp);
        u64 fp_hpa = fp_gpa ? ept_gpa_to_hpa(fp_gpa) : 0;
        if (!fp_hpa || (fp_gpa & 0xFFF) > 0xFF0) break;
        u64 next = *(u64 *)(hhdm + fp_hpa);
        u64 site = *(u64 *)(hhdm + fp_hpa + 8);
        log_hex64("[WIN] sleep frame=", site);
        outer = site;
        if (!next || next == rbp) break;
        rbp = next;
    }
    if (outer) {
        for (u64 gva = outer & ~0xFFFULL; gva > outer - 0x400000; gva -= 0x1000) {
            u64 gpa = windows_gva_to_gpa(gva);
            u64 hpa = gpa ? ept_gpa_to_hpa(gpa) : 0;
            if (!hpa) continue;
            u8 *page = (u8 *)(hhdm + hpa);
            if (page[0] != 'M' || page[1] != 'Z') continue;
            log_hex64("[WIN] sleep caller image=", gva);
            {
                u32 lfanew = *(u32 *)(page + 0x3C);
                if (lfanew >= 0x40 && lfanew <= 0x200) {
                    u64 pe_gpa = windows_gva_to_gpa(gva + lfanew);
                    u64 pe_hpa = pe_gpa ? ept_gpa_to_hpa(pe_gpa) : 0;
                    if (pe_hpa && (pe_gpa & 0xFFF) < 0xF00 &&
                        *(u32 *)(hhdm + pe_hpa) == 0x00004550) {
                        u8 *pe = (u8 *)(hhdm + pe_hpa);
                        u32 entry = *(u32 *)(pe + 24 + 16);
                        u32 imgsz = *(u32 *)(pe + 24 + 56);
                        log_hex64("[WIN] sleep caller entry=", entry);
                        log_hex64("[WIN] sleep caller size=", imgsz);
                        u64 eg = windows_gva_to_gpa(gva + entry);
                        u64 eh = eg ? ept_gpa_to_hpa(eg) : 0;
                        if (eh && (eg & 0xFFF) <= 0xFF0) {
                            u8 *ep = (u8 *)(hhdm + eh);
                            u64 word = 0;
                            for (int i = 0; i < 8; i++)
                                word |= (u64)ep[i] << (i * 8);
                            log_hex64("[WIN] sleep caller entryb=", word);
                        }
                    }
                }
            }
            break;
        }
    }
    log_hex64("[WIN] sleep r14=", g_guest_regs.r14);
    {
        u64 slot = g_guest_regs.r14 + 0xB8;
        u64 sg = windows_gva_to_gpa(slot);
        u64 sh = sg ? ept_gpa_to_hpa(sg) : 0;
        if (sh && (sg & 0xFFF) <= 0xFE0)
            log_hex64("[WIN] sleep evnt=", *(u64 *)(hhdm + sh));
    }
    for (u64 gva = ret & ~0xFFFULL; gva > ret - 0x200000; gva -= 0x1000) {
        u64 gpa = windows_gva_to_gpa(gva);
        u64 hpa = gpa ? ept_gpa_to_hpa(gpa) : 0;
        if (!hpa) continue;
        u8 *page = (u8 *)(hhdm + hpa);
        if (page[0] != 'M' || page[1] != 'Z') continue;
        log_hex64("[WIN] sleep image=", gva);
        u32 lfanew = *(u32 *)(page + 0x3C);
        if (lfanew < 0x40 || lfanew > 0x400) break;
        u64 pe_gpa = windows_gva_to_gpa(gva + lfanew);
        u64 pe_hpa = pe_gpa ? ept_gpa_to_hpa(pe_gpa) : 0;
        if (!pe_hpa || (pe_gpa & 0xFFF) > 0xF00) break;
        u8 *pe = (u8 *)(hhdm + pe_hpa);
        if (*(u32 *)pe != 0x00004550) break;
        u16 magic = *(u16 *)(pe + 24);
        u32 dir_off = magic == 0x20B ? 24 + 112 + 6 * 8 : 24 + 96 + 6 * 8;
        u32 dbg_rva = *(u32 *)(pe + dir_off);
        u32 dbg_sz = *(u32 *)(pe + dir_off + 4);
        log_hex64("[WIN] sleep dbg rva=", dbg_rva);
        if (!dbg_rva || dbg_sz < 28) break;
        u64 cv_gpa = windows_gva_to_gpa(gva + dbg_rva + 20);
        u64 cv_hpa = cv_gpa ? ept_gpa_to_hpa(cv_gpa) : 0;
        if (!cv_hpa) break;
        u32 cv_rva = *(u32 *)(hhdm + cv_hpa);
        u64 name_gpa = windows_gva_to_gpa(gva + cv_rva + 24);
        u64 name_hpa = name_gpa ? ept_gpa_to_hpa(name_gpa) : 0;
        if (!name_hpa || (name_gpa & 0xFFF) > 0xFE0) break;
        u8 *name = (u8 *)(hhdm + name_hpa);
        u64 n0 = 0, n1 = 0;
        for (int i = 0; i < 8; i++) {
            n0 |= (u64)name[i] << (i * 8);
            n1 |= (u64)name[8 + i] << (i * 8);
        }
        log_hex64("[WIN] sleep pdb0=", n0);
        log_hex64("[WIN] sleep pdb1=", n1);
        break;
    }
    u64 prev_gpa = windows_gva_to_gpa(ret - 16);
    u64 prev_hpa = prev_gpa ? ept_gpa_to_hpa(prev_gpa) : 0;
    if (prev_hpa && (prev_gpa & 0xFFF) <= 0xFF0) {
        u8 *prev = (u8 *)(hhdm + prev_hpa);
        u64 word = 0;
        for (int i = 0; i < 8; i++) word |= (u64)prev[i] << (i * 8);
        log_hex64("[WIN] sleep before-16=", word);
        word = 0;
        for (int i = 0; i < 8; i++) word |= (u64)prev[8 + i] << (i * 8);
        log_hex64("[WIN] sleep before-8=", word);
    }
    u64 ret_gpa = windows_gva_to_gpa(ret);
    u64 ret_hpa = ret_gpa ? ept_gpa_to_hpa(ret_gpa) : 0;
    if (!ret_hpa || (ret_gpa & 0xFFF) > 0xFF0) return;
    u8 *code = (u8 *)(hhdm + ret_hpa);
    u64 word = 0;
    for (int i = 0; i < 8; i++) word |= (u64)code[i] << (i * 8);
    log_hex64("[WIN] sleep caller=", word);
    word = 0;
    for (int i = 0; i < 8; i++) word |= (u64)code[8 + i] << (i * 8);
    log_hex64("[WIN] sleep caller+8=", word);
}

void windows_platform_tick(void) {
    /* 自动注入 Enter 键（scancode 0x1C make, 0x9C break）。
     * bootmgr 初始化完成（BlInitializeLibrary）后会进入 Boot Manager 菜单
     * 界面（读字体 + 轮询 port 0x64 等键）。首次 PS/2 status 读之后的
     * 单次注入太早，会被后续流程吃掉；因此改为周期性注入：
     * 每 ~800ms 在 FIFO 里放一次 make+break，直到有输入被消费。
     * 菜单收到 Enter 后就会继续加载 winload.efi。 */
    {
        static u64 auto_enter_last;
        /* 试验：关闭周期 ENTER 注入。之前每 800ms 往 8042 FIFO 塞扫描码会污染
         * 固件 Ps2KeyboardDxe 的 0xED/0xFA 握手（WaitForValue 读到别的字节→超时
         * →调用方重试→死循环）。 */
        if (0 && g_win_ps2_status_read) {
            u64 now = rdtsc_local();
            u64 period = serial_tsc_per_ms() * 800ULL;
            if (!period) period = 1000000ULL;
            if (!auto_enter_last || now - auto_enter_last >= period) {
                auto_enter_last = now;
                static int ss_logged;
                if (!ss_logged) {
                    ss_logged = 1;
                    log_hex64("[WINAUTO] scan_set=", g_win_kbd.scan_set);
                    log_hex64("[WINAUTO] kbd_mode=", g_win_kbd.mode);
                }
                windows_platform_push_key(0x1C, 1);  /* Enter make */
                windows_platform_push_key(0x1C, 0);  /* Enter break */
                static u32 auto_cnt;
                if ((++auto_cnt & 7) == 1)
                    log_info("[WINAUTO] periodic ENTER injected");
            }
        }
    }

    /* W2 IRQ 冻结取证：0xD1（reg6 bit17）残留在 LAPIC ISR 会让
     * windows_platform_irq_allowed() 永久压住所有同/低优先级中断。
     * 这里每 250ms 采样一次 ISR，残留时每 1s 打一条紧凑快照，
     * 并记录从"清空"到"残留"的跳变时刻，确认是注入丢失还是 guest
     * 未 EOI（entry info 是否仍 valid 是关键判据）。 */
    {
        static u64 isr_sample_last;
        static u64 isr_log_last;
        static u32 isr_was_stuck;
        u64 isr_now = rdtsc_local();
        u64 isr_period = serial_tsc_per_ms() * 250ULL;
        if (!isr_period) isr_period = 500000ULL;
        if (isr_now - isr_sample_last >= isr_period) {
            u32 stuck_any = 0, stuck_isr6 = 0;
            for (u32 pi = 0; pi < WINDOWS_VCPU_COUNT; pi++) {
                stuck_isr6 |= g_pc.lapic_isr[pi][6];
                for (u32 pr = 0; pr < 8; pr++)
                    stuck_any |= g_pc.lapic_isr[pi][pr];
            }
            u64 since_log = isr_now - isr_log_last;
            if (stuck_isr6 &&
                (!isr_was_stuck || since_log >= serial_tsc_per_ms() * 1000ULL)) {
                struct vm_vcpu *sv = vm_vcpu_active();
                u32 sid = sv ? sv->apic_id : 0;
                isr_log_last = isr_now;
                log_hex64("[WINISR] stuck=", isr_was_stuck ? 1 : 0);
                log_hex64("[WINISR] isr6_0=", g_pc.lapic_isr[0][6]);
                log_hex64("[WINISR] isr6_1=", g_pc.lapic_isr[1][6]);
                log_hex64("[WINISR] isr_any=", stuck_any);
                log_hex64("[WINISR] vcpu=", sid);
                log_hex64("[WINISR] accept=", g_win_irq_accept_count);
                log_hex64("[WINISR] eoi=", g_win_eoi_count);
                log_hex64("[WINISR] entry info=",
                          vmx_vmcs_read(VMCS_VM_ENTRY_INTERRUPT_INFO));
                log_hex64("[WINISR] rflags=", vmx_vmcs_read(VMCS_GUEST_RFLAGS));
                log_hex64("[WINISR] intr=",
                          vmx_vmcs_read(VMCS_GUEST_INTERRUPTIBILITY));
                log_hex64("[WINISR] rip=", vmx_vmcs_read(VMCS_GUEST_RIP));
                log_hex64("[WINISR] irr6=", g_pc.lapic_irr[sid < WINDOWS_VCPU_COUNT ? sid : 0][6]);
                log_hex64("[WINISR] hpet irqs=", g_hpet_irq_count);
                log_hex64("[WINISR] hpet cfg=", g_pc.hpet_config);
                log_hex64("[WINISR] hpet t0=", g_pc.hpet_t0_config);
                log_hex64("[WINISR] hpet cmp=", g_pc.hpet_t0_comparator);
                log_hex64("[WINISR] hpet cnt=", hpet_counter());
                log_hex64("[WINISR] tsc dl=", g_pc.tsc_deadline[sid < WINDOWS_VCPU_COUNT ? sid : 0]);
                log_hex64("[WINISR] lapic cur=", g_pc.lapic_current_count[sid < WINDOWS_VCPU_COUNT ? sid : 0]);
                log_hex64("[WINISR] pending gsi=", g_pending_gsi);
            }
            if (!stuck_isr6 && isr_was_stuck)
                log_hex64("[WINISR] cleared accept=", g_win_irq_accept_count);
            isr_was_stuck = stuck_isr6 ? 1 : 0;
            isr_sample_last = isr_now;
        }
    }
    windows_track_process_births();
    {
        /* 限流心跳：无退出自旋时也要能看到 guest 位置与磁盘累计量。 */
        static u64 hb_last;
        static u32 hb_count;
        u64 hb_now = rdtsc_local();
        u64 period = serial_tsc_per_ms() * 5000ULL;
        if (!period) period = 2000000ULL * 5000ULL;
        if (period && hb_now - hb_last >= period) {
            hb_last = hb_now;
            {
                /* 请求数停滞（guest 进入错误页/等待输入）时倒出环形缓冲。
                 * 允许最多 4 次，避免中途等待误判后丢掉真正的尾部。 */
                static u32 hb_req_mark;
                u32 tot = g_req_total;
                if (tot == hb_req_mark && tot > 200 && g_req_dumps < 4) {
                    u32 n = tot < 256u ? tot : 256u;
                    log_hex64("[RING] dump total=", tot);
                    for (u32 ri = 0; ri < n; ri++) {
                        struct win_req_ent *e =
                            &g_req_ring[(tot - n + ri) & 255u];
                        log_hex64("[RING]",
                                  (e->lba << 32) |
                                  ((u64)(e->len & 0xFFFFu) << 8) |
                                  ((u64)e->region << 1) | (u64)e->op);
                    }
                    g_req_dumps++;
                }
                hb_req_mark = tot;
            }
            {
                struct vm_machine *hbm =
                    vm_machine_find_profile(VM_PROFILE_WINDOWS);
                for (u32 hv = 0; hv < WINDOWS_VCPU_COUNT; hv++) {
                    struct vm_vcpu *vv = hbm ? vm_machine_vcpu(hbm, hv) : 0;
                    if (!vv) continue;
                    log_hex64("[WINHB2] vcpu=", hv);
                    log_hex64("[WINHB2] state=", vv->state);
                    log_hex64("[WINHB2] exits=", vv->exit_count);
                    log_hex64("[WINHB2] disk notify=", g_vblk_notify);
                    log_hex64("[WINHB2] disk complete=", g_vblk_complete);
                    log_hex64("[WINHB2] disk reads=", g_disk_reads);
                    log_hex64("[WINHB2] disk writes=", g_disk_writes);
                    log_hex64("[WINHB2] os reads=", g_os_io_reads);
                    log_hex64("[WINHB2] os writes=", g_os_io_writes);
                    log_hex64("[WINHB2] os errs=", g_os_io_errs);
                    log_hex64("[WINHB2] last reason=", vv->last_exit_reason);
                    log_hex64("[WINHB2] tpr=", windows_platform_tpr(vv->apic_id));
                    log_hex64("[WINHB2] isr0=", g_pc.lapic_isr[vv->apic_id][0]);
                    log_hex64("[WINHB2] irr0=", g_pc.lapic_irr[vv->apic_id][0]);
                    log_hex64("[WINHB2] isr6=", g_pc.lapic_isr[vv->apic_id][6]);
                    log_hex64("[WINHB2] irr6=", g_pc.lapic_irr[vv->apic_id][6]);
                    log_hex64("[WINHB2] isr7=", g_pc.lapic_isr[vv->apic_id][7]);
                    log_hex64("[WINHB2] irr7=", g_pc.lapic_irr[vv->apic_id][7]);
                    log_hex64("[WINHB2] eoi count=", g_win_eoi_count);
                    log_hex64("[WINHB2] last eoi vec=", g_win_last_eoi_vec);
                    u64 hv_rip = vv->last_guest_rip;
                    if (vv == vm_vcpu_active() &&
                        vv->state != VM_VCPU_HALTED)
                        hv_rip = vmx_vmcs_read(VMCS_GUEST_RIP);
                    if (g_win_nt_base && hv_rip >= g_win_nt_base &&
                        hv_rip < g_win_nt_base + 0x1200000)
                        log_hex64("[WINHB2] nt rva=", hv_rip - g_win_nt_base);
                    else
                        log_hex64("[WINHB2] rip=", hv_rip);
                    u64 hv_rva = hv_rip - g_win_nt_base;
                    if (g_win_nt_base &&
                        (hv_rva == 0x25370c || hv_rva == 0x25370f ||
                         hv_rva == 0x32bc5c || hv_rva == 0x32bc5a)) {
                        u64 lock_va = vv->regs.rdi, lock_val = 0, ret = 0;
                        u64 hrsp = vv->last_guest_rsp;
                        windows_read_gva(lock_va, &lock_val, 8);
                        windows_read_gva(hrsp + 0x28, &ret, 8);
                        log_hex64("[WINLOCK] vcpu=", hv);
                        log_hex64("[WINLOCK] rip=", hv_rva);
                        log_hex64("[WINLOCK] lock=", lock_va);
                        log_hex64("[WINLOCK] value=", lock_val);
                        log_hex64("[WINLOCK] ret rva=",
                                  ret >= g_win_nt_base &&
                                  ret < g_win_nt_base + 0x1200000 ?
                                  ret - g_win_nt_base : 0);
                        log_hex64("[WINLOCK] cr3=", vv->last_guest_cr3);
                    }
                    if (hv == 0) {
                        u64 yc, yo, yl, sr, ss;
                        windows_vcpu_sched_stats(&yc, &yo, &yl, &sr, &ss);
                        log_hex64("[WINSCH] yield calls=", yc);
                        log_hex64("[WINSCH] yield offline=", yo);
                        log_hex64("[WINSCH] yield lowrip=", yl);
                        log_hex64("[WINSCH] refused total=", sr);
                        log_hex64("[WINSCH] switched total=", ss);
                    }
                    if (g_win_nt_base && vv->regs.r11 == 500) {
                        log_hex64("[WINTSH] vcpu=", hv);
                        log_hex64("[WINTSH] r9=", vv->regs.r9);
                        log_hex64("[WINTSH] r11=", vv->regs.r11);
                        log_hex64("[WINTSH] rbx=", vv->regs.rbx);
                        log_hex64("[WINTSH] rcx=", vv->regs.rcx);
                    }
                }
            }
            if (hb_count < 160) {
                hb_count++;
                /* 临时探针：确认 OVMF/Windows 是否真的往线性帧缓冲里写像素。
                 * 抽样统计非零像素数与前几个像素值（诊断完成后移除）。 */
                if (g_vga.lfb) {
                    u32 fw = g_vga.xres ? g_vga.xres : 640;
                    u32 fh = g_vga.yres ? g_vga.yres : 480;
                    u32 fstride = win_vga_stride();
                    u64 fnz = 0, fsum = 0;
                    for (u32 fy = 0; fy < fh; fy += 36) {
                        u32 *frow = (u32 *)(g_vga.lfb + (u64)fy * fstride);
                        for (u32 fx = 0; fx < fw; fx += 9) {
                            if (frow[fx]) { fnz++; fsum += frow[fx]; }
                        }
                    }
                    log_hex64("[WINFB] hb=", hb_count);
                    log_hex64("[WINFB] enable=", g_vga.enable);
                    log_hex64("[WINFB] nz=", fnz);
                    log_hex64("[WINFB] sum=", fsum);
                    log_hex64("[WINFB] px0=", ((u32 *)g_vga.lfb)[0]);
                    log_hex64("[WINFB] pxc=", ((u32 *)g_vga.lfb)[fw / 2]);
                    if (0) { /* FB dump disabled */
                        /* 256x160 二值缩略图（亮像素 = 文字，蓝底不算） */
                        u32 fw2 = fw, fh2 = fh, fstr2 = fstride;
                        for (u32 row = 0; row < 160; row++) {
                            u32 rb[4] = {0, 0, 0, 0};
                            for (u32 col = 0; col < 256; col++) {
                                u32 sx = col * fw2 / 256;
                                u32 sy = row * fh2 / 160;
                                u32 px = *(u32 *)(g_vga.lfb + (u64)sy * fstr2 + sx * 4);
                                u32 r = (px >> 16) & 0xFF, gg = (px >> 8) & 0xFF, b = px & 0xFF;
                                if (r + gg + b > 450)
                                    rb[col >> 6] |= 1u << (col & 63);
                            }
                            log_hex64("[FBROW]", (u64)row);
                            for (int w = 0; w < 4; w++) log_hex64("[FBRW]", rb[w]);
                        }
                    }
                    if (hb_count == 150 || hb_count == 158) {
                        /* 全分辨率二值 dump（1280x800，每像素一位，20 words/row） */
                        u32 fw2 = fw, fh2 = fh, fstr2 = fstride;
                        for (u32 row = 0; row < fh2 && row < 800; row++) {
                            u64 wb[20];
                            for (int w = 0; w < 20; w++) wb[w] = 0;
                            for (u32 col = 0; col < fw2 && col < 1280; col++) {
                                u32 px = *(u32 *)(g_vga.lfb + (u64)row * fstr2 + col * 4);
                                u32 r = (px >> 16) & 0xFF, gg = (px >> 8) & 0xFF, b = px & 0xFF;
                                if (r + gg + b > 450)
                                    wb[col >> 6] |= 1ULL << (col & 63);
                            }
                            log_hex64("[FBR2]", (u64)row);
                            for (int w = 0; w < 20; w++) log_hex64("[FBW2]", wb[w]);
                        }
                    }
                }
                u64 hb_lstar = 0;
                struct vm_vcpu *lstar_vcpu = vm_vcpu_active();
                if (lstar_vcpu && lstar_vcpu->guest_msr_area) {
                    const struct { u32 index, reserved; u64 value; } *msrs =
                        (const void *)lstar_vcpu->guest_msr_area;
                    if (msrs[1].index == 0xC0000082u)
                        hb_lstar = msrs[1].value;
                }
                if (!g_win_nt_base && hb_lstar >= 0xfffff80000000000ULL)
                    g_win_nt_base = hb_lstar - 0xBAC200ULL;
                if (g_win_nt_base) {
                    windows_acpi_dump_roots(vmx_vmcs_read(VMCS_GUEST_CR3));
                    static u32 nt_hb;
                    nt_hb++;
                    if (nt_hb == 30 || nt_hb == 90 || nt_hb == 150 ||
                        (nt_hb > 150 && (nt_hb % 60) == 0))
                        windows_log_process_tree();
                }
                if ((hb_count % 6) == 0) windows_log_current_thread();
                struct vm_vcpu *hbv = vm_vcpu_active();
                log_hex64("[WINHB] vcpu=", hbv ? hbv->id : 0);
                log_hex64("[WINHB] rip=", vmx_vmcs_read(VMCS_GUEST_RIP));
                log_hex64("[WINHB] rcx=", g_guest_regs.rcx);
                log_hex64("[WINHB] rdx=", g_guest_regs.rdx);
                log_hex64("[WINHB] rsi=", g_guest_regs.rsi);
                log_hex64("[WINHB] rdi=", g_guest_regs.rdi);
                log_hex64("[WINHB] rsp=", vmx_vmcs_read(VMCS_GUEST_RSP));
                if (g_win_nt_base)
                    log_hex64("[WINHB] nt rva=", vmx_vmcs_read(VMCS_GUEST_RIP) - g_win_nt_base);
                log_hex64("[WINHB] cr3=", vmx_vmcs_read(VMCS_GUEST_CR3));
                if (g_win_nt_base && (hb_count % 6) == 0) {
                    u8 tsc_fallback = 0;
                    u32 tsc_max_spread = 0;
                    u32 tsc_waves[2] = {0, 0};
                    u32 tsc_skew[2] = {0, 0};
                    u8 tsc_adjust = 0;
                    windows_read_gva(g_win_nt_base + 0xFC0CA8ULL,
                                     &tsc_fallback, 1);
                    windows_read_gva(g_win_nt_base + 0xFC0CACULL,
                                     &tsc_max_spread, 4);
                    windows_read_gva(g_win_nt_base + 0xFC0CA0ULL,
                                     tsc_waves, 8);
                    windows_read_gva(g_win_nt_base + 0xFC0C98ULL,
                                     tsc_skew, 8);
                    windows_read_gva(g_win_nt_base + 0xFC0CD8ULL,
                                     &tsc_adjust, 1);
                    log_hex64("[WINTSG] fallback=", tsc_fallback);
                    log_hex64("[WINTSG] max_spread=", tsc_max_spread);
                    log_hex64("[WINTSG] waves01=",
                              (u64)tsc_waves[0] | ((u64)tsc_waves[1] << 32));
                    log_hex64("[WINTSG] skew01=",
                              (u64)tsc_skew[0] | ((u64)tsc_skew[1] << 32));
                    log_hex64("[WINTSG] adjust=", tsc_adjust);
                }
                if (g_win_nt_base && (hb_count % 6) == 0) {
                    u64 barrier_va = g_win_nt_base + 0xFC5C4CULL;
                    u64 barrier_cr3 = vmx_vmcs_read(VMCS_GUEST_CR3);
                    u64 barrier_gpa = windows_gva_to_gpa_cr3(barrier_cr3, barrier_va);
                    u64 barrier_hpa = barrier_gpa ? ept_gpa_to_hpa(barrier_gpa) : 0;
                    u64 hhdm_bar = g_hhdm_request.response ?
                                   g_hhdm_request.response->offset : 0;
                    log_hex64("[WINBAR] gpa=", barrier_gpa);
                    if (barrier_hpa && hhdm_bar)
                        log_hex64("[WINBAR] value=",
                                  *(u32 *)(hhdm_bar + barrier_hpa));
                    log_hex64("[WINBAR] cr3=", barrier_cr3);
                }
                log_hex64("[WINHB] rflags=", vmx_vmcs_read(VMCS_GUEST_RFLAGS));
                log_hex64("[WINHB] disk rd=", g_disk_reads);
                log_hex64("[WINHB] disk wr=", g_disk_writes);
                log_hex64("[WINHB] pending irq=", g_pending_gsi);
                log_hex64("[WINHB] msi ctrl=", g_disk.msi_ctrl);
                log_hex64("[WINHB] msi data=", g_disk.msi_data);
                log_hex64("[WINHB] pci bar=", g_disk.bar);
                log_hex64("[WINHB] pci cmd=", g_disk.cmd);
                log_hex64("[WINHB] vblk status=", g_disk.status);
                log_hex64("[WINHB] vblk io count=", g_vblk_io_count);
                log_hex64("[WINHB] vblk last off=", g_vblk_last_off);
                log_hex64("[WINHB] vblk last value=", g_vblk_last_value);
                log_hex64("[WINHB] ioapic11=", g_pc.ioapic_redir[11]);
                log_hex64("[WINHB] tpr=",
                          windows_platform_tpr(hbv ? hbv->apic_id : 0));
                if ((hb_count % 6) == 0 && hbv &&
                    hbv->id < WINDOWS_VCPU_COUNT) {
                    u32 ai = hbv->id;
                    log_hex64("[WINAPIC] vcpu=", ai);
                    log_hex64("[WINAPIC] icr low=",
                              g_pc.lapic_icr_low[ai]);
                    log_hex64("[WINAPIC] rflags=",
                              vmx_vmcs_read(VMCS_GUEST_RFLAGS));
                    log_hex64("[WINAPIC] intr state=",
                              vmx_vmcs_read(VMCS_GUEST_INTERRUPTIBILITY));
                    for (u32 ar = 0; ar < 8; ar++) {
                        log_hex64("[WINAPIC] isr irr reg=", ar);
                        log_hex64("[WINAPIC] isr=",
                                  g_pc.lapic_isr[ai][ar]);
                        log_hex64("[WINAPIC] irr=",
                                  g_pc.lapic_irr[ai][ar]);
                    }
                }
                log_hex64("[WINHB] apic rd ecx=", g_guest_regs.rcx);
                log_hex64("[WINHB] apic rd eax=", g_guest_regs.rax);
                log_hex64("[WINHB] hpet irqs=", g_hpet_irq_count);
                log_hex64("[WINHB] irq accepts=", g_win_irq_accept_count);
                log_hex64("[WINHB] irq eois=", g_win_eoi_count);
                log_hex64("[WINHB] last irq vec=", g_win_last_irq_vec);
                log_hex64("[WINHB] entry info=",
                          vmx_vmcs_read(VMCS_VM_ENTRY_INTERRUPT_INFO));
                log_hex64("[WINHB] hpet t0=", g_pc.hpet_t0_config);
                log_hex64("[WINHB] hpet cmp=", g_pc.hpet_t0_comparator);
                log_hex64("[WINHB] hpet cnt=", hpet_counter());
                log_hex64("[WINHB] tsc deadline=",
                          g_pc.tsc_deadline[hbv && hbv->id < WINDOWS_VCPU_COUNT ?
                                            hbv->apic_id : 0]);
                log_hex64("[WINHB] lapic cur=",
                          g_pc.lapic_current_count[hbv && hbv->id < WINDOWS_VCPU_COUNT ?
                                                   hbv->apic_id : 0]);
                if (g_guest_regs.rcx == 0x210 && hbv) {
                    u64 sp = vmx_vmcs_read(VMCS_GUEST_RSP);
                    u64 hd = g_hhdm_request.response ?
                             g_hhdm_request.response->offset : 0;
                    for (u32 s = 0; s < 10; s++) {
                        u64 sg = windows_gva_to_gpa(sp + s * 8);
                        u64 sh = sg ? ept_gpa_to_hpa(sg) : 0;
                        u64 w = sh && hd ? *(u64 *)(hd + sh) : 0;
                        if (w >= g_win_nt_base && w < g_win_nt_base + 0x1200000)
                            log_hex64("[WINHB] irr stack ret=", w);
                    }
                }
                if (g_win_nt_base) {
                    static u32 module_dump_count;
                    if ((hb_count == 1 || hb_count % 30 == 0) &&
                        module_dump_count < 5) {
                        module_dump_count++;
                        log_hex64("[WINMOD] dump=", module_dump_count);
                        windows_log_loaded_modules(0);
                        for (u32 ti = 0; ti < 48 && ti < g_vblk_trace_count; ti++) {
                            u32 idx = (g_vblk_trace_pos + VBLK_TRACE_N -
                                       g_vblk_trace_count + ti) % VBLK_TRACE_N;
                            log_hex64("[WINVIOT] seq=", ti);
                            log_hex64("[WINVIOT] off=", g_vblk_trace_off[idx]);
                            log_hex64("[WINVIOT] value=", g_vblk_trace_value[idx]);
                        }
                    }
                    u64 hrsp = vmx_vmcs_read(VMCS_GUEST_RSP);
                    u64 hhdm_stack = g_hhdm_request.response ?
                                     g_hhdm_request.response->offset : 0;
                    if (hhdm_stack && (hb_count % 6) == 0) {
                        for (u32 s = 0; s < 32; s++) {
                            u64 sg = windows_gva_to_gpa(hrsp + s * 8);
                            u64 sh = sg ? ept_gpa_to_hpa(sg) : 0;
                            u64 w = sh ? *(u64 *)(hhdm_stack + sh) : 0;
                            if (w >= g_win_nt_base &&
                                w < g_win_nt_base + 0x1200000)
                                log_hex64("[WINHB2] stack rva=",
                                          w - g_win_nt_base);
                        }
                    }
                    u64 bcva = g_win_nt_base + 0xF46020ULL;
                    if ((hb_count % 30) == 0) {
                        static const u32 event_rvas[2] = { 0xE2FC68, 0xE3CBF8 };
                        for (u32 ei = 0; ei < 2; ei++) {
                            u8 eh[0x40];
                            if (windows_read_gva(g_win_nt_base + event_rvas[ei],
                                                 eh, sizeof(eh))) {
                                log_hex64("[WINEV] rva=", event_rvas[ei]);
                                log_hex64("[WINEV] type=", eh[0]);
                                log_hex64("[WINEV] signal=", *(u32 *)(eh + 4));
                                if (ei == 1) {
                                    u32 remaining = 0;
                                    windows_read_gva(g_win_nt_base + 0xE3CBF4,
                                                     &remaining, 4);
                                    log_hex64("[WINEV] zero remaining=",
                                              remaining);
                                }
                                log_hex64("[WINEV] wait flink=",
                                          *(u64 *)(eh + 8));
                                log_hex64("[WINEV] wait blink=",
                                          *(u64 *)(eh + 16));
                                if (ei == 0) {
                                    u64 desc[4] = {0};
                                    windows_read_gva(g_win_nt_base + 0x100B9E8,
                                                     desc, sizeof(desc));
                                    log_hex64("[WINEV] desc type=", desc[0]);
                                    log_hex64("[WINEV] desc start pfn=", desc[1]);
                                    log_hex64("[WINEV] desc pages=", desc[2]);
                                }
                            } else {
                                log_hex64("[WINEV] unreadable=", event_rvas[ei]);
                            }
                        }
                    }
                    u64 bcg = windows_gva_to_gpa(bcva);
                    u64 bch = bcg ? ept_gpa_to_hpa(bcg) : 0;
                    if (bch && g_hhdm_request.response) {
                        u64 hhdm = g_hhdm_request.response->offset;
                        u64 *bcd = (u64 *)(hhdm + bch);
                        log_hex64("[WINHB] bugcheck code=", bcd[0]);
                        log_hex64("[WINHB] bugcheck p1=", bcd[1]);
                        log_hex64("[WINHB] bugcheck p2=", bcd[2]);
                        log_hex64("[WINHB] bugcheck p3=", bcd[3]);
                        log_hex64("[WINHB] bugcheck p4=", bcd[4]);
                        if (bcd[0] && bcd[0] < 0x100000000ULL) {
                            static u64 last_bc;
                            if (last_bc != bcd[0]) {
                                u64 bc_rsp = vmx_vmcs_read(VMCS_GUEST_RSP);
                                last_bc = bcd[0];
                                log_hex64("[WINBCNEW] code=", bcd[0]);
                                log_hex64("[WINBCNEW] rsp=", bc_rsp);
                                if (bcd[0] == 0xEF && bcd[1]) {
                                    u32 dying_name[4] = {0};
                                    u32 dying_status = 0;
                                    windows_read_gva(bcd[1] + 0x338,
                                                     dying_name, 16);
                                    windows_read_gva(bcd[1] + 0x554,
                                                     &dying_status, 4);
                                    log_hex64("[WINBCNEW] dying status=",
                                              dying_status);
                                    log_hex64("[WINBCNEW] dying name0=",
                                              dying_name[0]);
                                    log_hex64("[WINBCNEW] dying name1=",
                                              dying_name[1]);
                                }
                                for (u32 bs = 0; bs < 96; bs++) {
                                    u64 ret = 0;
                                    if (!windows_read_gva(bc_rsp + bs * 8,
                                                         &ret, 8))
                                        break;
                                    if (ret >= g_win_nt_base &&
                                        ret < g_win_nt_base + 0x1500000) {
                                        log_hex64("[WINBCNEW] off=", bs * 8);
                                        log_hex64("[WINBCNEW] ret rva=",
                                                  ret - g_win_nt_base);
                                    }
                                }
                            }
                        }
                    }
                }
                log_hex64("[WINHB] notify=", g_vblk_notify);
                log_hex64("[WINHB] comp=", g_vblk_complete);
                log_hex64("[WINHB] last req type=", g_vblk_last_type);
                log_hex64("[WINHB] last req status=", g_vblk_last_status);
                log_hex64("[WINHB] last req why=", g_vblk_last_why);
                log_hex64("[WINHB] last req lba=", g_vblk_last_lba);
                log_hex64("[WINHB] last req len=", g_vblk_last_len);
                {
                    static u32 ker_samples;
                    u64 hrip = vmx_vmcs_read(VMCS_GUEST_RIP);
                    if (ker_samples < 12) {
                        ker_samples++;
                        u64 hhdm2 = g_hhdm_request.response ?
                                    g_hhdm_request.response->offset : 0;
                        u64 pg = windows_gva_to_gpa(hrip - 16);
                        u64 hp = pg ? ept_gpa_to_hpa(pg) : 0;
                        log_hex64("[WINHB] hhdm=", hhdm2);
                        log_hex64("[WINHB] rip gpa=", pg);
                        log_hex64("[WINHB] rip hpa=", hp);
                        /* IA32_LSTAR is switched by the VM-entry/exit MSR
                         * lists; unlike SYSENTER_EIP it has no VMCS field. */
                        struct vm_vcpu *sample_vcpu = vm_vcpu_active();
                        if (sample_vcpu && sample_vcpu->guest_msr_area) {
                            const struct { u32 index, reserved; u64 value; }
                                *msrs = (const void *)sample_vcpu->guest_msr_area;
                            if (msrs[1].index == 0xc0000082u)
                                log_hex64("[WINHB] lstar=", msrs[1].value);
                        }
                        log_hex64("[WINHB] idtr base=", vmx_vmcs_read(VMCS_GUEST_IDTR_BASE));
                        if (hp && hhdm2) {
                            u8 *code = (u8 *)(hhdm2 + hp);
                            for (u32 b = 0; b < 32; b += 8) {
                                u64 w = 0;
                                for (u32 i = 0; i < 8; i++)
                                    w |= (u64)code[b + i] << (i * 8);
                                log_hex64("[WINHB] code=", w);
                            }
                            /* 该构建的 nt!jmp $ 桩 RVA=0x57EBE2；据此取模块基址，
                             * 再读导出 KiBugCheckData（RVA=0xF46020）确认是否蓝屏。 */
                            if (code[16] == 0xEB && code[17] == 0xFE) {
                                u64 base = hrip - 0x57EBE2ULL;
                                u64 data_va = base + 0xF46020ULL;
                                u64 dg = windows_gva_to_gpa(data_va);
                                u64 dh = dg ? ept_gpa_to_hpa(dg) : 0;
                                log_hex64("[WINBC] base=", base);
                                if (dh && hhdm2) {
                                    u64 *bc = (u64 *)(hhdm2 + dh);
                                    for (u32 k = 0; k < 5; k++)
                                        log_hex64("[WINBC] val=", bc[k]);
                                    /* param3=CONTEXT, param4=EXCEPTION_RECORD */
                                    u64 eg = windows_gva_to_gpa(bc[4]);
                                    u64 eh = eg ? ept_gpa_to_hpa(eg) : 0;
                                    if (eh) {
                                        u64 *er = (u64 *)(hhdm2 + eh);
                                        for (u32 k = 0; k < 6; k++)
                                            log_hex64("[WINBC] exc=", er[k]);
                                    }
                                    u64 cg2 = windows_gva_to_gpa(bc[3]);
                                    u64 ch2 = cg2 ? ept_gpa_to_hpa(cg2) : 0;
                                    if (ch2) {
                                        u8 *cr = (u8 *)(hhdm2 + ch2);
                                        u64 rsp = 0, rip = 0;
                                        for (u32 i = 0; i < 8; i++) {
                                            rsp |= (u64)cr[0x98 + i] << (i * 8);
                                            rip |= (u64)cr[0xF8 + i] << (i * 8);
                                        }
                                        log_hex64("[WINBC] ctx rip=", rip);
                                        log_hex64("[WINBC] ctx rsp=", rsp);
                                    }
                                }
                            }
                            /* KeBugCheck2 → HaliHaltSystem 的等待循环。
                             * 本构建 RVA 0x5420E2:
                             *   66 89 7C 24 40 75 09 (cmp KiBugCheckData 后)
                             * 命中时按该 RVA 反推 ntoskrnl 基址并读停止码。 */
                            if (code[16] == 0x66 && code[17] == 0x89 &&
                                code[18] == 0x7C && code[19] == 0x24 &&
                                code[20] == 0x40 && code[21] == 0x75 &&
                                code[22] == 0x09) {
                                u64 base = hrip - 0x5420E2ULL;
                                u64 data_va = base + 0xF46020ULL;
                                log_hex64("[WINHALT] nt base=", base);
                                for (u32 k = 0; k < 5; k++) {
                                    u64 va = data_va + k * 8;
                                    u64 gpa = windows_gva_to_gpa(va);
                                    u64 hpa = gpa ? ept_gpa_to_hpa(gpa) : 0;
                                    u64 val = 0;
                                    if (hpa && hhdm2) {
                                        u8 *p = (u8 *)(hhdm2 + hpa + (va & 7));
                                        for (u32 b = 0; b < 8; b++)
                                            val |= (u64)p[b] << (b * 8);
                                    }
                                    log_hex64("[WINHALT] bc=", val);
                                }
                            }
                        }
                        u64 hrsp = vmx_vmcs_read(VMCS_GUEST_RSP);
                        for (u32 s = 0; s < 12; s++) {
                            u64 spg = windows_gva_to_gpa(hrsp + s * 8);
                            u64 shp = spg ? ept_gpa_to_hpa(spg) : 0;
                            u64 w = shp && hhdm2 ? *(u64 *)(hhdm2 + shp) : 0;
                            log_hex64("[WINHB] stk=", w);
                            if ((s == 0 || s == 3) && w >= 0xFFFF800000000000ULL) {
                                u64 cg = windows_gva_to_gpa(w - 16);
                                u64 ch = cg ? ept_gpa_to_hpa(cg) : 0;
                                if (ch && hhdm2) {
                                    u8 *cb = (u8 *)(hhdm2 + ch);
                                    for (u32 q = 0; q < 32; q += 8) {
                                        u64 cw = 0;
                                        for (u32 i = 0; i < 8; i++)
                                            cw |= (u64)cb[q + i] << (i * 8);
                                        log_hex64("[WINHB] caller=", cw);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    /* 设备中断（DESHABWIN 盘完成）：按 IOAPIC 重定向表向量注入。
     * 这一步与 LAPIC timer 无关，不能放在 timer 早退之后。 */
    /* HPET timer0 is the VPPT physical clock selected by this Windows
     * build.  Its comparator is a 32-bit absolute counter value. */
    if ((g_pc.hpet_config & 1) && (g_pc.hpet_t0_config & 4)) {
        u64 cnt = hpet_counter();
        u64 cmp = g_pc.hpet_t0_comparator & 0xFFFFFFFFULL;
        if ((u32)cnt >= (u32)cmp && (u32)(cnt - cmp) < 0x80000000ULL) {
            static u32 hpet_irq_logs;
            u32 gsi = (u32)((g_pc.hpet_t0_config >> 9) & 0x1F);
            /* Windows leaves T0_ROUTE=0 in the observed boot path and
             * relies on the standard PC/AT IRQ0 override.  The OS programs
             * GSI2 with the clock vector; GSI0 is masked. */
            if (gsi == 0 && (g_pc.ioapic_redir[0] & (1ULL << 16)) &&
                !(g_pc.ioapic_redir[2] & (1ULL << 16)))
                gsi = 2;
            g_pc.hpet_t0_config &= ~4ULL;
            g_hpet_irq_count++;
            if (hpet_irq_logs < 12) {
                hpet_irq_logs++;
                log_hex64("[WINT] hpet expire gsi=", gsi);
                log_hex64("[WINT] hpet expire cnt=", cnt);
                log_hex64("[WINT] hpet redir0=", g_pc.ioapic_redir[0]);
                log_hex64("[WINT] hpet redir2=", g_pc.ioapic_redir[2]);
            }
            if (!(g_pc.ioapic_redir[gsi] & (1ULL << 16))) {
                u8 vec = (u8)(g_pc.ioapic_redir[gsi] & 0xFF);
                if (vec >= 0x20) vmx_guest_queue_irq(vec);
            } else {
                g_pending_gsi |= 1u << gsi;
            }
        }
    }
    if (g_pending_gsi) {
        for (u32 gsi = 0; gsi < 24; gsi++) {
            if (!(g_pending_gsi & (1u << gsi))) continue;
            u64 redir = g_pc.ioapic_redir[gsi];
            if (redir & (1ull << 16)) continue;   /* masked：保持 pending */
            u8 vec = (u8)(redir & 0xFF);
            if (vec < 0x20) vec = (u8)(0x20 + gsi);
            g_pending_gsi &= ~(1u << gsi);
            static u32 gsi_drain_logs;
            if (gsi_drain_logs < 8) {
                gsi_drain_logs++;
                log_hex64("[WING] drain gsi=", gsi);
                log_hex64("[WING] drain vec=", vec);
                log_hex64("[WING] drain tpr=",
                          windows_platform_tpr(active_apic_id()));
            }
            vmx_guest_queue_irq(vec);
        }
    }
    u32 id = active_apic_id();
    if (id >= WINDOWS_VCPU_COUNT) id = 0;
    u32 lvt = g_pc.lapic_lvt_timer[id];
    int expired = 0;
    u64 now = rdtsc_local();

    /* TSC-deadline（LVT bit18）：一次到期后硬件清 0，需要重新编程。 */
    if (g_pc.tsc_deadline[id] && now >= g_pc.tsc_deadline[id]) {
        g_pc.tsc_deadline[id] = 0;
        expired = 1;
    }
    if (g_pc.lapic_current_count[id]) {
        u64 delta = now - g_pc.lapic_last_tsc[id];
        g_pc.lapic_last_tsc[id] = now;
        u64 elapsed = delta / 20; /* nominal 100 MHz LAPIC timer clock */
        if (elapsed < g_pc.lapic_current_count[id]) {
            g_pc.lapic_current_count[id] -= (u32)elapsed;
        } else {
            g_pc.lapic_current_count[id] =
                (lvt & (1u << 17)) ? g_pc.lapic_initial_count[id] : 0;
            expired = 1;
        }
    }
    if (!expired) return;
    if (lvt & (1u << 16)) return;   /* LVT masked：不注入 */
    u8 vec = (u8)(lvt & 0xFF);
    if (vec < 0x20) vec = 0x20;
    u64 efer = vmx_vmcs_read(VMCS_GUEST_IA32_EFER);
    u64 cs = vmx_vmcs_read(VMCS_GUEST_CS_ACCESS);
    /* Compatibility mode keeps CS.L clear, but a long-mode IDT is 16 bytes. */
    u32 stride = (efer & EFER_LMA) ? 16u : 8u;
    u64 idtr = vmx_vmcs_read(VMCS_GUEST_IDTR_BASE);
    u64 idt_limit = vmx_vmcs_read(VMCS_GUEST_IDTR_LIMIT);
    static int logged;
    if ((u64)vec * stride + stride - 1 > idt_limit) {
        if (!logged) {
            logged = 1;
            log_hex64("[WIN] timer idt limit=", idt_limit);
        }
        return;
    }
    u64 gate_gpa = windows_gva_to_gpa(idtr + (u64)vec * stride);
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    /* ept_gpa_to_hpa already includes the page offset. */
    if (!gate_gpa || !hhdm || (gate_gpa & 0xFFF) > 0x1000 - stride) {
        if (!logged) {
            logged = 1;
            log_hex64("[WIN] timer gate gpa=", gate_gpa);
            log_hex64("[WIN] timer cr3=", vmx_vmcs_read(VMCS_GUEST_CR3));
        }
        return;
    }
    u64 gate_hpa = ept_gpa_to_hpa(gate_gpa);
    if (!gate_hpa) {
        if (!logged) {
            logged = 1;
            log_hex64("[WIN] timer gate gpa=", gate_gpa);
            log_hex64("[WIN] timer cr3=", vmx_vmcs_read(VMCS_GUEST_CR3));
        }
        return;
    }
    u8 *gate = (u8 *)(hhdm + gate_hpa);
    {
        static u32 samples;
        if ((samples++ % 64u) == 0 && samples < 4096u) {
            log_hex64("[WINT] sample vec=", vec);
            log_hex64("[WINT] sample type=", gate[5]);
            log_hex64("[WINT] sample idtr=", idtr);
            log_hex64("[WINT] sample cr3=", vmx_vmcs_read(VMCS_GUEST_CR3));
            log_hex64("[WINT] sample rflags=", vmx_vmcs_read(VMCS_GUEST_RFLAGS));
        }
    }
    if (gate[5] != 0x8E && gate[5] != 0x8F) {
        if (!logged) {
            logged = 1;
            u64 word = 0;
            for (u32 i = 0; i < 8 && i < stride; i++)
                word |= (u64)gate[i] << (i * 8);
            u64 zero_gpa = windows_gva_to_gpa(idtr);
            u8 zero_type = 0;
            if (zero_gpa) {
                u64 zh = ept_gpa_to_hpa(zero_gpa);
                if (zh)
                    zero_type = *(u8 *)(hhdm + zh + 5);
            }
            log_hex64("[WIN] timer gate type=", gate[5]);
            log_hex64("[WIN] timer gate bytes=", word);
            log_hex64("[WIN] timer gate gpa=", gate_gpa);
            log_hex64("[WIN] timer idt0 type=", zero_type);
            log_hex64("[WIN] timer cr3=", vmx_vmcs_read(VMCS_GUEST_CR3));
            log_hex64("[WIN] timer cr4=", vmx_vmcs_read(VMCS_GUEST_CR4));
            log_hex64("[WIN] timer efer=", efer);
            log_hex64("[WIN] timer idt limit=", idt_limit);
            {
                u64 cr3 = vmx_vmcs_read(VMCS_GUEST_CR3) & ~0xFFFULL;
                u64 cr3_hpa = ept_gpa_to_hpa(cr3);
                u64 pml4 = 0;
                if (cr3_hpa && hhdm)
                    pml4 = *(u64 *)(hhdm + cr3_hpa);
                log_hex64("[WIN] timer pml4[0]=", pml4);
                u64 found = 0;
                u32 hits = 0;
                u64 rsp = vmx_vmcs_read(VMCS_GUEST_RSP);
                u64 rsp_gpa = windows_gva_to_gpa(rsp);
                u64 rsp_hpa = rsp_gpa ? ept_gpa_to_hpa(rsp_gpa) : 0;
                log_hex64("[WIN] timer rsp=", rsp);
                if (rsp_hpa)
                    log_hex64("[WIN] timer ret=", *(u64 *)(hhdm + rsp_hpa));
                for (u64 gpa = 0x3E000000ULL;
                     gpa < 0x42000000ULL && hits < 4; gpa += 0x1000) {
                    u64 hp = ept_gpa_to_hpa(gpa);
                    if (!hp) continue;
                    u8 *page = (u8 *)(hhdm + hp);
                    u32 present = 0;
                    for (u32 slot = 0; slot < 32; slot++) {
                        u8 kind = page[slot * 16 + 5];
                        if (kind == 0x8E || kind == 0x8F) present++;
                    }
                    if (present >= 8) {
                        hits++;
                        if (!found) found = gpa;
                    }
                }
                log_hex64("[WIN] timer idt candidate=", found);
                log_hex64("[WIN] timer idt hits=", hits);
            }
            (void)cs;
        }
        return;
    }
    static u32 queued_logs;
    if (queued_logs < 8) {
        queued_logs++;
        log_hex64("[WINT] queue vec=", vec);
        log_hex64("[WINT] queue lvt=", lvt);
        log_hex64("[WINT] queue gate type=", gate[5]);
        log_hex64("[WINT] queue rip=", vmx_vmcs_read(VMCS_GUEST_RIP));
    }
    vmx_guest_queue_irq(vec);
}

int windows_platform_reset_requested(void) {
    int r = g_win_reset_requested;
    g_win_reset_requested = 0;
    return r;
}

int windows_platform_scanout(struct windows_scanout_info *out) {
    if (!out) return -1;
    zero_bytes(out, sizeof(*out));
    if (!g_vga.lfb) return -2;
    out->enabled = (g_vga.enable & VBE_DISPI_ENABLED) != 0 &&
                   g_vga.xres != 0 && g_vga.yres != 0;
    out->width = g_vga.xres;
    out->height = g_vga.yres;
    out->stride = win_vga_stride();
    out->bpp = g_vga.bpp ? g_vga.bpp : 32;
    out->gpa = g_vga.lfb_gpa;
    out->host_vaddr = (u64)(usize)g_vga.lfb;
    out->size = g_vga.lfb_size;
    return 0;
}

/* set-1 扫描码 → set-2 扫描码（make）。0 表示无对应。 */
static const u8 win_set1_to_set2[128] = {
    [0x01] = 0x76, [0x02] = 0x16, [0x03] = 0x1E, [0x04] = 0x26,
    [0x05] = 0x25, [0x06] = 0x2E, [0x07] = 0x36, [0x08] = 0x3D,
    [0x09] = 0x3E, [0x0A] = 0x46, [0x0B] = 0x45, [0x0C] = 0x4E,
    [0x0D] = 0x55, [0x0E] = 0x66, [0x0F] = 0x0D,
    [0x10] = 0x15, [0x11] = 0x1D, [0x12] = 0x24, [0x13] = 0x2D,
    [0x14] = 0x2C, [0x15] = 0x35, [0x16] = 0x3C, [0x17] = 0x43,
    [0x18] = 0x44, [0x19] = 0x4D, [0x1A] = 0x54, [0x1B] = 0x5B,
    [0x1C] = 0x5A, [0x1D] = 0x14,
    [0x1E] = 0x1C, [0x1F] = 0x1B, [0x20] = 0x23, [0x21] = 0x2B,
    [0x22] = 0x34, [0x23] = 0x33, [0x24] = 0x3B, [0x25] = 0x42,
    [0x26] = 0x4B, [0x27] = 0x4C, [0x28] = 0x52, [0x29] = 0x0E,
    [0x2A] = 0x12, [0x2B] = 0x5D,
    [0x2C] = 0x1A, [0x2D] = 0x22, [0x2E] = 0x21, [0x2F] = 0x2A,
    [0x30] = 0x32, [0x31] = 0x31, [0x32] = 0x3A, [0x33] = 0x41,
    [0x34] = 0x49, [0x35] = 0x4A, [0x36] = 0x59, [0x37] = 0x7C,
    [0x38] = 0x11, [0x39] = 0x29, [0x3A] = 0x58,
    [0x3B] = 0x05, [0x3C] = 0x06, [0x3D] = 0x04, [0x3E] = 0x0C,
    [0x3F] = 0x03, [0x40] = 0x0B, [0x41] = 0x83, [0x42] = 0x0A,
    [0x43] = 0x01, [0x44] = 0x09, [0x45] = 0x77, [0x46] = 0x7E,
    [0x47] = 0x6C, [0x48] = 0x75, [0x49] = 0x7D, [0x4A] = 0x7B,
    [0x4B] = 0x6B, [0x4C] = 0x73, [0x4D] = 0x74, [0x4E] = 0x79,
    [0x4F] = 0x69, [0x50] = 0x72, [0x51] = 0x7A, [0x52] = 0x70,
    [0x53] = 0x71, [0x56] = 0x61, [0x57] = 0x78, [0x58] = 0x07
};

static u8 win_ext_set1_to_set2(u8 base) {
    switch (base) {
    case 0x1C: return 0x5A; /* keypad enter */
    case 0x1D: return 0x14; /* right ctrl */
    case 0x35: return 0x4A; /* keypad slash */
    case 0x38: return 0x11; /* right alt */
    case 0x47: return 0x6C; /* home */
    case 0x48: return 0x75; /* up */
    case 0x49: return 0x7D; /* page up */
    case 0x4B: return 0x6B; /* left */
    case 0x4D: return 0x74; /* right */
    case 0x4F: return 0x69; /* end */
    case 0x50: return 0x72; /* down */
    case 0x51: return 0x7A; /* page down */
    case 0x52: return 0x70; /* insert */
    case 0x53: return 0x71; /* delete */
    default: return 0;
    }
}

int windows_platform_push_key_raw(const u8 *bytes, u32 count) {
    if (!bytes || count > 8) return -1;
    for (u32 i = 0; i < count; i++) wk_push(&g_win_kbd, bytes[i]);
    if (count) g_pending_gsi |= 1u << 1; /* IRQ1 */
    return 0;
}

/* sc 的 bit7 表示 0xE0 扩展键（例如 0x9D = 扩展右 Ctrl 的 break）。 */
int windows_platform_push_key(u8 sc, int pressed) {
    u8 base = (u8)(sc & 0x7F);
    int ext = (sc & 0x80) != 0;
    if (!base) return -1;
    /* 8042 控制器 mode bit6 (0x40) = XLAT：控制器把键盘的 set-2 码翻译成
     * set-1 再给 0x60。OVMF 的 PS/2 驱动写了 mode=0x67（XLAT 开）并让键盘
     * 0xF0 0x02 处于 set-2 —— 所以驱动从 0x60 读到的应是 set-1 码。
     * 我们的 FIFO 直接绕过控制器，因此 XLAT 打开时按 set-1 入队即可。 */
    if (g_win_kbd.scan_set == 1 || (g_win_kbd.mode & 0x40)) {
        if (ext) wk_push(&g_win_kbd, 0xE0);
        wk_push(&g_win_kbd, pressed ? base : (u8)(base | 0x80));
    } else {
        if (ext) {
            if (base == 0x37) { /* PrintScreen */
                static const u8 prt_make[4] = {0xE0, 0x12, 0xE0, 0x7C};
                static const u8 prt_break[5] = {0xE0, 0x7C, 0xE0, 0xF0, 0x12};
                if (pressed) windows_platform_push_key_raw(prt_make, 4);
                else windows_platform_push_key_raw(prt_break, 5);
                return 0;
            }
            u8 make = win_ext_set1_to_set2(base);
            if (!make) return -1;
            wk_push(&g_win_kbd, 0xE0);
            if (!pressed) wk_push(&g_win_kbd, 0xF0);
            wk_push(&g_win_kbd, make);
        } else {
            u8 make = win_set1_to_set2[base];
            if (!make) return -1;
            if (!pressed) wk_push(&g_win_kbd, 0xF0);
            wk_push(&g_win_kbd, make);
        }
    }
    g_pending_gsi |= 1u << 1; /* IRQ1 */
    return 0;
}

int windows_platform_push_mouse(int dx, int dy, u8 buttons) {
    if (dx < -255) dx = -255;
    if (dx > 255) dx = 255;
    if (dy < -255) dy = -255;
    if (dy > 255) dy = 255;
    u8 b0 = (u8)(0x08 | (buttons & 0x07));
    if (dx < 0) b0 |= 0x10;
    if (dy < 0) b0 |= 0x20;
    wk_push_aux(&g_win_kbd, b0);
    wk_push_aux(&g_win_kbd, (u8)(dx & 0xFF));
    wk_push_aux(&g_win_kbd, (u8)(dy & 0xFF));
    g_pending_gsi |= 1u << 12; /* IRQ12 */
    return 0;
}

/* 把芯片组/APIC/HPET/PIC 的软件状态恢复到复位后的默认值。
 * 只清"复位会清掉"的东西：DRAM、合成 GPT 与 NTFS 直通、ACPI 表（在 guest
 * RAM 里）、OVMF pflash(NVRAM) 一律保留。OVMF 重新 POST 时会重新枚举 PCI、
 * 重配 BAR 和 IOAPIC，所以这里给回声明的初始值即可。 */
void windows_platform_reset_core_state(void) {
    for (u32 i = 0; i < 24; i++)
        g_pc.ioapic_redir[i] = (1ULL << 16) | (0x20 + i);
    g_pc.ioapic_select = 0;
    for (u32 i = 0; i < WINDOWS_VCPU_COUNT; i++) {
        g_pc.lapic_svr[i] = 0x1FF;
        g_pc.lapic_lvt_timer[i] = 1u << 16;
        g_pc.lapic_lvt_cmci[i] = 1u << 16;
        for (u32 li = 0; li < 5; li++)
            g_pc.lapic_lvt_ext[i][li] = 1u << 16;
        g_pc.lapic_initial_count[i] = 0;
        g_pc.lapic_current_count[i] = 0;
        g_pc.lapic_divide[i] = 3;
        g_pc.lapic_icr_high[i] = 0;
        g_pc.lapic_icr_low[i] = 0;
        g_pc.lapic_ldr[i] = 0;
        g_pc.lapic_dfr[i] = 0xF0000000u;
        g_pc.lapic_tpr[i] = 0;
        for (u32 w = 0; w < 8; w++) {
            g_pc.lapic_isr[i][w] = 0;
            g_pc.lapic_irr[i][w] = 0;
        }
        g_pc.lapic_last_tsc[i] = rdtsc_local();
        g_pc.lapic_base[i] = 0xFEE00800ULL | (i == 0 ? 0x100ULL : 0);
        g_pc.tsc_deadline[i] = 0;
        zero_bytes(g_vapic_page[i], sizeof(g_vapic_page[i]));
        g_vapic_shadow[i] = 0;
        windows_platform_tpr_shadow_init(i);
    }
    g_pc.hpet_config = 0;
    g_pc.hpet_counter_base = 0;
    g_pc.hpet_tsc_base = rdtsc_local();
    g_pc.hpet_t0_config = 0;
    g_pc.hpet_t0_comparator = 0;
    g_pc.hpet_t0_last_tsc = 0;
    g_pc.pci_addr = 0;
    g_pc.cmos_index = 0;
    g_pc.fw_cfg_selector = 0;
    g_pc.fw_cfg_offset = 0;
    zero_bytes(g_pc.pm_io, sizeof(g_pc.pm_io));
    /* PCI 归属：只把 MCH/LPC 的两个受 guest 影响的低位声明恢复成初始值，
     * 其余 BAR 由 OVMF 重新枚举时覆盖。 */
    g_pc.pci_mch[0] = 0x29C08086u;
    g_pc.pci_mch[1] = 0x00100006u;
    g_pc.pci_mch[2] = 0x06000002u;
    g_pc.pci_lpc[0] = 0x29188086u;
    g_pc.pci_lpc[1] = 0x00100007u;
    g_pc.pci_lpc[2] = 0x06010002u;
    g_pc.pci_lpc[3] = 0x00800000u;
    g_pc.pci_lpc[0x40 / 4] = 0x00000601u;
    g_pc.pci_lpc[0x44 / 4] = 0x00000080u;
    /* virtio-blk：设备复位（status=0）由驱动重新初始化；BAR 与 MSI 声明保留。 */
    g_disk.status = 0;
    g_disk.isr = 0;
    g_disk.last_avail = 0;
    g_disk.driver_feat = 0;
    /* VBE 模式回到默认值；LFB 物理页与 EPT 映射保留，OVMF 重新枚举
     * 时按新的 BAR0 基址重映射。 */
    g_vga.cmd = 0;
    g_vga.bar0_probe = 0;
    g_vga.bar2_probe = 0;
    g_vga.vbe_index = 0;
    g_vga.enable = 0;
    g_vga.bank = 0;
    g_vga.xres = 640;
    g_vga.yres = 480;
    g_vga.bpp = 32;
    g_vga.virt_width = 640;
    g_vga.virt_height = 480;
    g_vga.x_offset = 0;
    g_vga.y_offset = 0;
    wk_init(&g_win_kbd);
    g_pending_gsi = 0;
    g_win_ps2_status_read = 0;
    g_pc.irq_armed = 0;
    /* NT 基址探测在重新引导后失效，等新的 ntoskrnl 加载再重新学习。 */
    g_win_nt_base = 0;
    /* 探针/进程跟踪缓存同样属于上一个 boot：推进 epoch 让它们重建。 */
    g_win_boot_epoch++;
    log_hex64("[WINRST] boot epoch=", g_win_boot_epoch);
}

int windows_platform_init(struct vm_machine *machine) {
    if (!machine || machine->profile != VM_PROFILE_WINDOWS ||
        machine->vcpu_count != WINDOWS_VCPU_COUNT) {
        panic_full("WIN-E17 INVALID WINDOWS PLATFORM CONTRACT",
                   "Windows platform requires a two-vcpu Windows machine", 0);
        return -1;
    }
    zero_bytes(&g_pc, sizeof(g_pc));
    wk_init(&g_win_kbd);
    g_pc.ioapic_id = 2;
    for (u32 i = 0; i < 24; i++)
        g_pc.ioapic_redir[i] = (1ULL << 16) | (0x20 + i);
    for (u32 i = 0; i < WINDOWS_VCPU_COUNT; i++) {
        g_pc.lapic_svr[i] = 0x1FF;
        g_pc.lapic_lvt_timer[i] = 1u << 16;
        g_pc.lapic_lvt_cmci[i] = 1u << 16;
        for (u32 li = 0; li < 5; li++)
            g_pc.lapic_lvt_ext[i][li] = 1u << 16;
        g_pc.lapic_dfr[i] = 0xF0000000u;
        g_pc.lapic_divide[i] = 3;
        g_pc.lapic_last_tsc[i] = rdtsc_local();
        /* EN, base 0xFEE00000. Only vCPU 0 is the BSP. */
        g_pc.lapic_base[i] = 0xFEE00800ULL | (i == 0 ? 0x100ULL : 0);
    }
    g_pc.hpet_tsc_base = rdtsc_local();
    g_pc.pci_mch[0] = 0x29C08086u;
    g_pc.pci_mch[1] = 0x00100006u;
    g_pc.pci_mch[2] = 0x06000002u;
    g_pc.pci_lpc[0] = 0x29188086u;
    g_pc.pci_lpc[1] = 0x00100007u;
    g_pc.pci_lpc[2] = 0x06010002u;
    g_pc.pci_lpc[3] = 0x00800000u;
    g_pc.pci_lpc[0x40 / 4] = 0x00000601u; /* PMBASE 0x600, IO space enabled */
    g_pc.pci_lpc[0x44 / 4] = 0x00000080u; /* ACPI_EN */

    /* ---- 单一 legacy virtio-blk（0:3.0） ----
     * 合成 GPT：p1 = boot capsule（内存 FAT ESP）+ p2 = DESHABWIN（p3 NTFS）。 */
    {
        zero_bytes(&g_disk, sizeof(g_disk));
        zero_bytes(&g_os, sizeof(g_os));
        g_disk.dev = 3;
        g_disk.iline = 11;      /* INTA → GSI 11 */
        g_disk.gsi = 11;
        g_disk.msi_ctrl = 0x0080u;  /* 64-bit capable，1 条 message */
        if (win_os_locate() != 0) {
            panic_full("WIN-E40 WINDOWS OS VOLUME MISSING",
                       "no Microsoft basic data partition found for DESHABWIN",
                       0);
            return -3;
        }
        g_os.ready = 1;
        log_hex64("[WIN] os volume lba=", g_os.first_lba);
        log_hex64("[WIN] os volume sectors=", g_os.sectors);
    }
    if (windows_acpi_build() != 0) return -2;

    /* ---- Bochs VBE 线性帧缓冲（PCI 0:2.0，1234:1111） ----
     * OVMF 的 QemuVideoDxe 用 VBE 设置 GOP 模式，Windows bootmgr 与
     * 基本显示驱动直接写这段线性帧缓冲。16 MiB 由 EPT 直通映射，
     * desktop 通过 kern.guest.windows.scanout 拿到 HHDM 地址做 blit。 */
    {
        dkm_dma_buffer lfb;
        zero_bytes(&g_vga, sizeof(g_vga));
        /* BAR2 只有在 guest 枚举时才会被赋值；默认 0 表示不 trap，
         * 避免把低端 RAM（0xC0000 附近）误当成 VGA 寄存器。 */
        g_vga.bar2 = 0;
        g_vga.xres = 640;
        g_vga.yres = 480;
        g_vga.bpp = 32;
        g_vga.virt_width = 640;
        g_vga.virt_height = 480;
        g_vga.lfb_gpa = WINDOWS_VGA_LFB_GPA;
        g_vga.lfb_size = (u32)WINDOWS_VGA_LFB_SIZE;
        if (dma_alloc_guest_pages(WINDOWS_VGA_LFB_SIZE / 4096,
                                  2ULL * 1024ULL * 1024ULL, &lfb) != 0) {
            panic_full("WIN-E41 VGA LFB ALLOC FAILED",
                       "cannot allocate 16 MiB framebuffer", 0);
            return -4;
        }
        zero_bytes(lfb.virt, WINDOWS_VGA_LFB_SIZE);
        if (ept_map_range(WINDOWS_VGA_LFB_GPA, lfb.phys,
                          WINDOWS_VGA_LFB_SIZE, EPT_READ | EPT_WRITE) != 0) {
            panic_full("WIN-E42 VGA LFB MAP FAILED",
                       "cannot map Bochs VBE framebuffer into EPT", 0);
            return -5;
        }
        g_vga.lfb = (u8 *)lfb.virt;
        g_vga.lfb_phys = lfb.phys;
        log_hex64("[WINVGA] lfb phys=", lfb.phys);
        log_hex64("[WINVGA] lfb gpa=", g_vga.lfb_gpa);
    }

    g_pc.initialized = 1;
    log_info("[WIN] q35-like PCI/APIC/HPET platform ready");
    return 0;
}
