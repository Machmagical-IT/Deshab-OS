#include <utsm/windows_guest.h>
#include <utsm/vmx.h>
#include <utsm/ept.h>
#include <utsm/dma.h>
#include <utsm/log.h>
#include <utsm/panic.h>
#include "../arch/x86_64/limine.h"

extern volatile struct limine_hhdm_request g_hhdm_request;

#define ACPI_GPA_BASE 0x000E0000ULL
#define ACPI_BYTES    0x00010000ULL

static void zero_bytes(void *ptr, u64 size) {
    u8 *p = (u8 *)ptr;
    for (u64 i = 0; i < size; i++) p[i] = 0;
}

static void put16(u8 *p, u16 value) {
    p[0] = (u8)value;
    p[1] = (u8)(value >> 8);
}

static void put32(u8 *p, u32 value) {
    for (u32 i = 0; i < 4; i++) p[i] = (u8)(value >> (i * 8));
}

static void put64(u8 *p, u64 value) {
    for (u32 i = 0; i < 8; i++) p[i] = (u8)(value >> (i * 8));
}

static void copy_ascii(u8 *p, const char *text, u32 size) {
    for (u32 i = 0; i < size; i++) p[i] = text[i] ? (u8)text[i] : (u8)' ';
}

static u8 checksum(const u8 *p, u32 size) {
    u8 sum = 0;
    for (u32 i = 0; i < size; i++) sum = (u8)(sum + p[i]);
    return (u8)(0 - sum);
}

static void acpi_header(u8 *table, const char *signature, u32 length,
                        u8 revision) {
    copy_ascii(table, signature, 4);
    put32(table + 4, length);
    table[8] = revision;
    table[9] = 0;
    copy_ascii(table + 10, "DESHAB", 6);
    copy_ascii(table + 16, "WIN11VM ", 8);
    put32(table + 24, 1);
    copy_ascii(table + 28, "DSHB", 4);
    put32(table + 32, 1);
}

static void finish_table(u8 *table) {
    u32 length = (u32)table[4] | ((u32)table[5] << 8) |
                 ((u32)table[6] << 16) | ((u32)table[7] << 24);
    table[9] = checksum(table, length);
}

static void gas(u8 *p, u8 space, u8 width, u8 access, u64 address) {
    p[0] = space;
    p[1] = width;
    p[2] = 0;
    p[3] = access;
    put64(p + 4, address);
}

static u32 build_dsdt(u8 *table) {
    /* iasl 20251212 output from the temporary W2 PCI0 definition:
     * _HID/_CID/_UID/_BBN plus a fixed bus/IO/MMIO _CRS.  The _CRS is
     * required by Windows (A5 0x02,0x01 when the root PCI resource list
     * cannot be converted). */
    static const u8 aml[] = {
        0x10, 0x44, 0x0A, 0x5F, 0x53, 0x42, 0x5F, 0x5B, 0x82, 0x4C, 0x09, 0x50,
        0x43, 0x49, 0x30, 0x08, 0x5F, 0x48, 0x49, 0x44, 0x0C, 0x41, 0xD0, 0x0A,
        0x08, 0x08, 0x5F, 0x43, 0x49, 0x44, 0x0C, 0x41, 0xD0, 0x0A, 0x03, 0x08,
        0x5F, 0x55, 0x49, 0x44, 0x00, 0x08, 0x5F, 0x42, 0x42, 0x4E, 0x00, 0x08,
        0x5F, 0x43, 0x52, 0x53, 0x11, 0x4C, 0x05, 0x0A, 0x58, 0x88, 0x0D, 0x00,
        0x02, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x88, 0x0D, 0x00, 0x01, 0x0C, 0x03, 0x00, 0x00, 0x00, 0x00, 0xF7,
        0x0C, 0x00, 0x00, 0xF8, 0x0C, 0x88, 0x0D, 0x00, 0x01, 0x0C, 0x03, 0x00,
        0x00, 0x00, 0x0D, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0xF3, 0x86, 0x09, 0x00,
        0x01, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x02, 0x00, 0x87, 0x17, 0x00,
        0x00, 0x0C, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0xFF,
        0xFF, 0xFF, 0xDF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x79,
        0x00, 0x08, 0x5F, 0x50, 0x52, 0x54, 0x12, 0x0E, 0x01, 0x12, 0x0B, 0x04,
        0x0C, 0xFF, 0xFF, 0x03, 0x00, 0x00, 0x00, 0x0A, 0x0B
    };
    u32 length = 36 + sizeof(aml);
    acpi_header(table, "DSDT", length, 2);
    for (u32 i = 0; i < sizeof(aml); i++) table[36 + i] = aml[i];
    finish_table(table);
    return length;
}

int windows_acpi_build(void) {
    dkm_dma_buffer buffer;
    if (dma_alloc_pages(ACPI_BYTES / 4096, 4096,
                        0x100000000ULL, &buffer) != 0) {
        panic_full("WIN-E29 ACPI MEMORY ALLOC FAILED",
                   "could not allocate the fixed low-memory ACPI arena", 0);
        return -1;
    }
    zero_bytes(buffer.virt, ACPI_BYTES);
    u8 *base = (u8 *)buffer.virt;

    u8 *rsdp = base + 0x0000;
    u8 *xsdt = base + 0x0100;
    u8 *rsdt = base + 0x0180;
    u8 *fadt = base + 0x0200;
    u8 *madt = base + 0x0400;
    u8 *mcfg = base + 0x0600;
    u8 *hpet = base + 0x0700;
    u8 *dsdt = base + 0x0800;
    u8 *facs = base + 0x0900;
    build_dsdt(dsdt);

    /* FADT describes full ACPI hardware, so both firmware-control pointers
     * must reference a valid FACS. */
    copy_ascii(facs, "FACS", 4);
    put32(facs + 4, 64);
    put32(facs + 8, 0x44534842);

    acpi_header(fadt, "FACP", 276, 6);
    put32(fadt + 36, (u32)(ACPI_GPA_BASE + 0x0900));/* FIRMWARE_CTRL */
    put64(fadt + 132, ACPI_GPA_BASE + 0x0900);      /* X_FIRMWARE_CTRL */
    put32(fadt + 40, (u32)(ACPI_GPA_BASE + 0x0800));/* DSDT */
    put64(fadt + 140, ACPI_GPA_BASE + 0x0800);      /* X_DSDT */
    fadt[45] = 1;                                   /* Preferred_PM_Profile: desktop */
    put16(fadt + 46, 9);                            /* SCI_INT */
    put32(fadt + 56, 0x600);                        /* PM1a_EVT_BLK */
    put32(fadt + 64, 0x604);                        /* PM1a_CNT_BLK */
    put32(fadt + 76, 0x608);                        /* PM_TMR_BLK */
    fadt[88] = 4;                                   /* PM1_EVT_LEN */
    fadt[89] = 2;                                   /* PM1_CNT_LEN */
    fadt[91] = 4;                                   /* PM_TMR_LEN */
    fadt[109] = 0;                                  /* IAPC_BOOT_ARCH */
    put32(fadt + 112, (1u << 10));                  /* FLAGS: RESET_REG_SUP */
    gas(fadt + 116, 1, 8, 1, 0xCF9);                /* RESET_REG (IO 0xCF9) */
    fadt[128] = 6;                                  /* RESET_VALUE */
    fadt[131] = 2;                                  /* MINOR_VERSION */
    gas(fadt + 148, 1, 32, 3, 0x600);               /* X_PM1a_EVT_BLK */
    gas(fadt + 172, 1, 16, 2, 0x604);               /* X_PM1a_CNT_BLK */
    gas(fadt + 208, 1, 32, 3, 0x608);               /* X_PM_TMR_BLK */
    finish_table(fadt);

    acpi_header(madt, "APIC", 82, 5);
    put32(madt + 36, (u32)WINDOWS_LAPIC_BASE);
    put32(madt + 40, 1);
    for (u32 cpu = 0; cpu < WINDOWS_VCPU_COUNT; cpu++) {
        u8 *entry = madt + 44 + cpu * 8;
        entry[0] = 0;
        entry[1] = 8;
        entry[2] = (u8)cpu;
        entry[3] = (u8)cpu;
        /* W2 A/B: hide the AP from Windows while retaining the vCPU and
         * firmware SIPI path.  Restore to 1 during W3 SMP work. */
        put32(entry + 4, cpu == 0 ? 1 : 0);
    }
    u8 *io = madt + 60;
    io[0] = 1; io[1] = 12; io[2] = 2;
    put32(io + 4, (u32)WINDOWS_IOAPIC_BASE);
    put32(io + 8, 0);
    u8 *iso = madt + 72;
    iso[0] = 2; iso[1] = 10; iso[2] = 0; iso[3] = 0;
    put32(iso + 4, 2);
    put16(iso + 8, 0);
    finish_table(madt);

    acpi_header(mcfg, "MCFG", 60, 1);
    put64(mcfg + 44, WINDOWS_PCIE_ECAM_BASE);
    put16(mcfg + 52, 0);
    mcfg[54] = 0;
    mcfg[55] = 0xFF;
    finish_table(mcfg);

    acpi_header(hpet, "HPET", 56, 1);
    put32(hpet + 36, 0x8086A201u);
    gas(hpet + 40, 0, 64, 4, WINDOWS_HPET_BASE);
    hpet[52] = 0;
    put16(hpet + 53, 0x0080);
    hpet[55] = 0;
    finish_table(hpet);

    acpi_header(xsdt, "XSDT", 36 + 4 * 8, 1);
    put64(xsdt + 36, ACPI_GPA_BASE + 0x0200);
    put64(xsdt + 44, ACPI_GPA_BASE + 0x0400);
    put64(xsdt + 52, ACPI_GPA_BASE + 0x0600);
    put64(xsdt + 60, ACPI_GPA_BASE + 0x0700);
    finish_table(xsdt);

    /* Windows' ACPI mode initialization still loads the 32-bit RSDT and
     * bugchecks 0xA5 (0x11,3) when RSDP.RsdtAddress is zero. */
    acpi_header(rsdt, "RSDT", 36 + 4 * 4, 1);
    put32(rsdt + 36, ACPI_GPA_BASE + 0x0200);
    put32(rsdt + 40, ACPI_GPA_BASE + 0x0400);
    put32(rsdt + 44, ACPI_GPA_BASE + 0x0600);
    put32(rsdt + 48, ACPI_GPA_BASE + 0x0700);
    finish_table(rsdt);

    copy_ascii(rsdp, "RSD PTR ", 8);
    copy_ascii(rsdp + 9, "DESHAB", 6);
    rsdp[15] = 2;
    put32(rsdp + 16, ACPI_GPA_BASE + 0x0180);
    put32(rsdp + 20, 36);
    put64(rsdp + 24, ACPI_GPA_BASE + 0x0100);
    rsdp[8] = checksum(rsdp, 20);
    rsdp[32] = checksum(rsdp, 36);

    if (ept_map_range(ACPI_GPA_BASE, buffer.phys, ACPI_BYTES,
                      EPT_READ | EPT_WRITE) != 0) {
        panic_full("WIN-E30 ACPI MEMORY MAP FAILED",
                   "could not map ACPI tables into Windows guest memory", 0);
        return -2;
    }
    log_info("[WIN] ACPI RSDP/XSDT/FADT/MADT/MCFG/HPET ready");
    return 0;
}

static u64 acpi_gva_to_gpa(u64 cr3, u64 gva) {
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    if (!hhdm || !(cr3 & ~0xFFFULL) || gva < 0x10000) return gva;
    u64 table = cr3 & ~0xFFFULL;
    static const u32 shifts[4] = { 39, 30, 21, 12 };
    for (int level = 0; level < 4; level++) {
        u64 hpa = ept_gpa_to_hpa(table);
        if (!hpa) return 0;
        u64 entry = *(u64 *)(hhdm + hpa +
                            ((gva >> shifts[level]) & 0x1FF) * 8);
        if (!(entry & 1)) return 0;
        if ((level == 1 || level == 2) && (entry & 0x80)) {
            u64 mask = level == 1 ? 0x3FFFFFFFULL : 0x1FFFFFULL;
            u64 base = level == 1 ? (entry & 0x000FFFFFC0000000ULL)
                                  : (entry & 0x000FFFFFFFE00000ULL);
            return base + (gva & mask);
        }
        table = entry & 0x000FFFFFFFFFF000ULL;
    }
    return table + (gva & 0xFFF);
}

static u64 acpi_phys_read(u64 gpa, void *dst, u32 size) {
    u8 *out = (u8 *)dst;
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    while (size) {
        u32 chunk = 4096 - (u32)(gpa & 0xFFF);
        if (chunk > size) chunk = size;
        u64 hpa = ept_gpa_to_hpa(gpa);
        if (!hpa || !hhdm) return 0;
        for (u32 i = 0; i < chunk; i++) out[i] = *(u8 *)(hhdm + hpa + i);
        gpa += chunk;
        out += chunk;
        size -= chunk;
    }
    return 1;
}

static void acpi_dump_table(u64 gpa, const char *label) {
    static u8 table[65536];
    u8 hdr[36];
    if (!acpi_phys_read(gpa, hdr, sizeof(hdr))) return;
    u32 len = (u32)hdr[4] | ((u32)hdr[5] << 8) |
              ((u32)hdr[6] << 16) | ((u32)hdr[7] << 24);
    log_hex64("[WINACPI] kind=", (u64)(u8)label[0]);
    log_hex64("[WINACPI] table gpa=", gpa);
    log_hex64("[WINACPI] sig=", (u64)*(u32 *)hdr);
    log_hex64("[WINACPI] len=", len);
    if (len >= 36 && len <= sizeof(table) &&
        acpi_phys_read(gpa, table, len))
        log_hex64("[WINACPI] sum=", checksum(table, len));
}

void windows_acpi_dump_roots(u64 cr3) {
    static int done;
    if (done) return;
    done = 1;
    static const u64 ranges[][2] = {
        { 0xE0000, 0x100000 },
        { 0x22000000, 0x22400000 },
        { 0x7E000000, 0x80000000 }
    };
    static const u8 guid20[16] = {
        0x71,0xe8,0x68,0x88,0xf1,0xe4,0xd3,0x11,
        0xbc,0x22,0x00,0x80,0xc7,0x3c,0x88,0x81 };
    static const u8 guid10[16] = {
        0x30,0x2d,0x9d,0xeb,0x88,0x2d,0xd3,0x11,
        0x9a,0x16,0x00,0x90,0x27,0x3f,0xc1,0x4d };
    u64 hhdm = g_hhdm_request.response ? g_hhdm_request.response->offset : 0;
    if (!hhdm) return;
    for (u32 ri = 0; ri < 3; ri++) {
        u32 mapped = 0;
        for (u64 page = ranges[ri][0]; page < ranges[ri][1]; page += 4096) {
            u64 hpa = ept_gpa_to_hpa(page);
            if (!hpa) continue;
            mapped++;
            const u8 *p = (const u8 *)(hhdm + hpa);
            for (u32 off = 0; off + 36 <= 4096; off += 8) {
                if (*(const u64 *)(p + off) == 0x5453595320494249ULL &&
                    off + 0x78 <= 4096) {
                    u64 nent = *(const u64 *)(p + off + 0x68);
                    u64 cfg = *(const u64 *)(p + off + 0x70);
                    log_hex64("[WINACPI] EFI SYST gpa=", page + off);
                    log_hex64("[WINACPI] EFI nent=", nent);
                    log_hex64("[WINACPI] EFI cfg=", cfg);
                    if (nent && nent < 128 && cfg) {
                        cfg = acpi_gva_to_gpa(cr3, cfg);
                        log_hex64("[WINACPI] EFI cfg gpa=", cfg);
                        for (u64 ci = 0; ci < nent; ci++) {
                            u8 ent[24];
                            if (!acpi_phys_read(cfg + ci * 24, ent, 24)) break;
                            int a20 = 1, a10 = 1;
                            for (u32 gi = 0; gi < 16; gi++) {
                                if (ent[gi] != guid20[gi]) a20 = 0;
                                if (ent[gi] != guid10[gi]) a10 = 0;
                            }
                            if (a20 || a10) {
                                log_hex64("[WINACPI] EFI ACTUAL rev=", a20 ? 20 : 10);
                                log_hex64("[WINACPI] EFI ACTUAL ptr=",
                                          *(u64 *)(ent + 16));
                            }
                        }
                    }
                }
                int is20 = 1, is10 = 1;
                for (u32 gi = 0; gi < 16; gi++) {
                    if (p[off + gi] != guid20[gi]) is20 = 0;
                    if (p[off + gi] != guid10[gi]) is10 = 0;
                }
                if (off + 24 <= 4096 && (is20 || is10)) {
                    u64 ptr = *(const u64 *)(p + off + 16);
                    log_hex64("[WINACPI] EFI cfg gpa=", page + off);
                    log_hex64("[WINACPI] EFI cfg rev=", is20 ? 20 : 10);
                    log_hex64("[WINACPI] EFI RSDP ptr=", ptr);
                }
                if (*(const u32 *)(p + off) != 0x20445352 ||
                    *(const u32 *)(p + off + 4) != 0x20525450)
                    continue;
                u64 rsdp = page + off;
                u8 root[36];
                for (u32 i = 0; i < 36; i++) root[i] = p[off + i];
                log_hex64("[WINACPI] RSDP gpa=", rsdp);
                log_hex64("[WINACPI] rsdp sum20=", checksum(root, 20));
                log_hex64("[WINACPI] rsdp sum36=", checksum(root, 36));
                log_hex64("[WINACPI] rev=", root[15]);
                log_hex64("[WINACPI] rsdt=", *(u32 *)(root + 16));
                log_hex64("[WINACPI] xsdt=", *(u64 *)(root + 24));
                u32 rsdt = *(u32 *)(root + 16);
                u64 xsdt = *(u64 *)(root + 24);
                if (rsdt) {
                    u8 rh[36];
                    if (acpi_phys_read(rsdt, rh, sizeof(rh))) {
                        u32 len = *(u32 *)(rh + 4);
                        log_hex64("[WINACPI] RSDT len=", len);
                        for (u32 qi = 0; qi < 10; qi++) {
                            u64 qv = 0;
                            if (acpi_phys_read(rsdt + qi * 8, &qv, 8)) {
                                log_hex64("[WINACPI] RSDT q", qi);
                                log_hex64("[WINACPI] RSDT v=", qv);
                            }
                        }
                        u32 count = len > 36 && len < 4096 ? (len - 36) / 4 : 0;
                        for (u32 ti = 0; ti < count && ti < 32; ti++) {
                            u32 tab = 0;
                            if (acpi_phys_read(rsdt + 36 + ti * 4, &tab, 4))
                                acpi_dump_table(tab, "R");
                        }
                    }
                }
                if (xsdt) {
                    u8 xh[36];
                    if (acpi_phys_read(xsdt, xh, sizeof(xh))) {
                        u32 len = *(u32 *)(xh + 4);
                        log_hex64("[WINACPI] XSDT len=", len);
                        u32 count = len > 36 && len < 8192 ? (len - 36) / 8 : 0;
                        for (u32 ti = 0; ti < count && ti < 32; ti++) {
                            u64 tab = 0;
                            if (acpi_phys_read(xsdt + 36 + ti * 8, &tab, 8))
                                acpi_dump_table(tab, "X");
                        }
                    }
                }
            }
        }
        log_hex64("[WINACPI] range=", ri);
        log_hex64("[WINACPI] mapped pages=", mapped);
    }
    log_hex64("[WINACPI] e0000 hpa=", ept_gpa_to_hpa(0xE0000));
}
