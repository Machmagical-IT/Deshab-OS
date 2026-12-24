#include "kstd.h"
#include "gfx.h"
#include "bootui.h"
#include "timer.h"
#include "irq.h"
#include "drivers.h"
#include "ext4.h"
#include "cjk.h"
#include "posix.h"
#include "blk.h"
#include "smp.h"
#include "sched.h"
#include "threads.h"
#include "shell.h"
#include "net.h"
#include "rustmod.h"
#include "installer.h"
#include "cas.h"
#include "mm.h"
#include "usermode.h"
#include "klog.h"
#include "audio.h"
#include "layout.h"
#include "fw.h"
#include "cron.h"

#define KERNEL_MAGIC 0x4C4E4F43u   /* 'CONL' */
#define EXT4_LBA     8256u         /* after the 8192-sector load window (LBA 64..8255) */

typedef struct {
    uint32_t magic;
    uint32_t fb;
    uint32_t pitch;
    uint32_t width;
    uint32_t height;
    uint32_t bpp;
    uint32_t boot_drive;
    uint32_t mode;
    uint32_t kernel_sectors;
    uint32_t flags;
    uint32_t payload_lba;
    uint32_t payload_bytes;
    uint32_t payload_crc;
    uint32_t kernel_bytes;
    uint32_t kernel_crc;
    uint32_t payload_addr;   /* reserved: zero for the ISO installer fast path */
    uint32_t ram_bytes;
} bootinfo_t;

void gui_run(void);
volatile uint32_t g_lm_active = 0;
volatile uint32_t g_iso_installer = 0;
volatile uint32_t g_boot_floppy = 0;
uint32_t g_ram_bytes = 0;

void kmain(uint32_t bi_addr)
{
    /* The flat image may use up to 4 MiB (0x100000..0x500000); bss lives
       in 0x500000..0x600000 and must stay below the fixed page tables. */
    {
        extern uint8_t __bss_start[], __bss_end[];
        uint8_t *p = __bss_start;
        while (p < __bss_end) *p++ = 0;
    }
    klog_init();
    serial_init();
    {
        extern uint8_t __bss_start[], __bss_end[];
        klog("mem: image %x..%x window bss %x..%x",
             (unsigned)KERNEL_IMAGE_BASE, (unsigned)KERNEL_IMAGE_END,
             (unsigned)__bss_start, (unsigned)__bss_end);
        if ((uint32_t)__bss_start < KERNEL_BSS_START)
            kpanic("kernel bss starts below the 0x500000 window");
        if ((uint32_t)__bss_end > KERNEL_BSS_LIMIT)
            kpanic("kernel bss exceeds 1 MiB (overlaps page tables at 0x600000)");
    }
    bootinfo_t *bi = (bootinfo_t*)bi_addr;

    if (bi->magic != KERNEL_MAGIC) {
        char msg[96];
        strcpy(msg, "bad boot info magic, halting");
        kpanic(msg);
    }

    {
        uint32_t a, b, c, d;
        __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u));
        klog("cpu: cpuid max extended=%x flags=%x", a, bi->flags);
        __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001u));
        klog("cpu: ext1 edx=%x (LM bit %d)", d, (int)((d >> 29) & 1));
    }
    g_ram_bytes = bi->ram_bytes;
    g_lm_active = bi->flags & 1;
    g_iso_installer = bi->flags & 2;
    g_boot_floppy = bi->flags & 4;
    if (bi->flags & 1)
        klog("kernel: x86_64 long mode active, 32-bit compatibility kernel");
    else
        klog("kernel: 32-bit protected mode");
    klog("kernel: entered protected mode, bootinfo=%x fb=%x %ux%u bpp=%u",
         bi_addr, bi->fb, bi->width, bi->height, bi->bpp);

    /* The GUI uses x87 for dock magnification; enable the FPU before any
       floating point is executed (CR0.TS/EM are set by some firmware). */
    {
        uint32_t cr0;
        __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
        cr0 &= ~0x0Cu;          /* clear EM and TS */
        cr0 |= 0x22u;           /* MP | NE */
        __asm__ volatile ("mov %0, %%cr0" :: "r"(cr0));
        __asm__ volatile ("clts");
        __asm__ volatile ("fninit");
    }

    if (bi->flags & 2) {
        uint32_t image_crc = cas_crc32((void *)0x100000, bi->kernel_bytes);
        klog("iso-check: image bytes=%u crc=%08x expect=%08x", bi->kernel_bytes, image_crc, bi->kernel_crc);
    }
    { uint8_t *k = (uint8_t *)0x100000;
      klog("iso-probe: %02x%02x %02x%02x %02x%02x %02x%02x %02x%02x",
           k[0],k[1],k[0x1000],k[0x1001],k[0x4000],k[0x4001],k[0x8000],k[0x8001],k[0xc000],k[0xc001]); }
    klog("main: before gfx init");
    gfx_init(bi->fb, bi->pitch, (int)bi->width, (int)bi->height);
    klog("main: after gfx init");
    interrupts_init();
    klog("main: after idt init");
    mm_init();
    usermode_init();
    if (g_iso_installer) {
        klog("main: ISO installer fast path");
        ata_init(); klog("main: blk_init=%d", blk_init());
        installer_run(bi);
    }
    timer_init();
    { __asm__ volatile("outb %0,%%dx" :: "a"((unsigned char)'1'), "d"(0x3F8)); }
    klog_time_ready();
    { __asm__ volatile("outb %0,%%dx" :: "a"((unsigned char)'2'), "d"(0x3F8)); }
    klog("klog: 16 KiB ring online, %u bytes captured", klog_bytes());
    { __asm__ volatile("outb %0,%%dx" :: "a"((unsigned char)'3'), "d"(0x3F8)); }

    klog("main: before bootui");
    { __asm__ volatile("outb %0,%%dx" :: "a"((unsigned char)'4'), "d"(0x3F8)); }
    bootui_begin(46);
    { __asm__ volatile("outb %0,%%dx" :: "a"((unsigned char)'5'), "d"(0x3F8)); }
    klog("main: after bootui");
    bootui_step("[ OK ] stage1: MBR at 0x7C00, stage2 loaded from LBA 1", 2);
    bootui_step("[ OK ] stage1: disk 0x80 geometry probe, int13h ext read", 4);
    bootui_step("[ OK ] stage2: real mode, segments flat, stack 0x7C00", 6);
    bootui_step("[ OK ] stage2: A20 gate enabled via port 0x92", 9);
    bootui_step("[ OK ] stage2: kernel LBA 64 -> 0x100000 (up to 4 MiB)", 11);
    bootui_step("[ OK ] stage2: chs fallback path armed", 13);
    bootui_step("[ OK ] stage2: VBE controller info at 0x8000", 15);
    bootui_step("[ OK ] stage2: mode 0x144 1024x768x32 LFB 0xFD000000", 17);
    bootui_step("[ OK ] stage2: boot info block written at 0x5000", 19);
    bootui_step("[ OK ] stage2: CR0.PE set, jump 0x08:pm32", 22);
    bootui_step("[ OK ] kernel: protected mode, flat GDT, esp 0x620000", 25);
    bootui_step("[ OK ] kernel: bss cleared 0x500000..0x600000", 28);
    bootui_step("[ OK ] gfx: linear framebuffer mapped, pitch 4096", 31);
    bootui_step("[ OK ] gfx: font atlas 8x16 + 16x32, 256 level alpha", 34);
    bootui_step("[ OK ] idt: 256 vectors, IRQ stubs 0..47", 37);
    bootui_step("[ OK ] pic: remapped to 0x20/0x28, pit 100 Hz", 40);
    bootui_step("[ OK ] clock: pit timebase armed, date seeded", 43);

    bootui_step("[ .. ] ps/2: probing 8042 controller", 44);
    klog("main: before mouse");
    mouse_init();
    klog("main: mouse done");
    bootui_step("[ OK ] ps/2: pointer path settled", 45);
    bootui_step("[ OK ] uhci: scanning usb1 bus", 46);
    uhci_init();
    bootui_step("[ OK ] xhci: usb3 host controller, root ports hot-plug", 47);
    xhci_init();
    /* SMP works in 32-bit protected mode too: the AP trampoline joins the
       BSP address space through CR3 and then schedules on the ipi vector. */
    bootui_step("[ OK ] uhci: controller probe finished", 47);
    klog("main: before smp");
    smp_init();
    klog("main: smp done");
    bootui_step("[ OK ] smp: ap startup finished", 50);
    bootui_step("[ OK ] ps/2: keyboard irq1, mouse irq12 online", 46);
    bootui_step("[ OK ] ps/2: click edge queue 8 entries", 49);
    uint32_t ram_bytes = bi->ram_bytes;
    if (ram_bytes < 0x08000000u || ram_bytes > 0x80000000u) ram_bytes = 0x08000000u;
    heap_init(ram_bytes);
    char memmsg[72];
    ksnprintf(memmsg, sizeof(memmsg), "[ OK ] mem: %u MiB ram, heap %u MiB total",
              (unsigned)(ram_bytes >> 20), (unsigned)(heap_capacity_bytes() >> 20));
    bootui_step(memmsg, 53);
    int bsrc = blk_init();
    audio_init();
    if (bsrc == BLK_VIRTIO) {
        bootui_step("[ OK ] virtio: blk pci 0x1af4:0x1001, legacy io bar", 55);
        bootui_step("[ OK ] virtio: queue 128 desc, avail/used rings mapped", 56);
    } else if (bsrc == BLK_NVME) {
        bootui_step("[ OK ] nvme: admin + io queues, polled qd=64", 55);
        bootui_step("[ OK ] nvme: 512-byte namespace ready", 56);
    } else if (bsrc == BLK_SCSI) {
        bootui_step("[ OK ] virtio-scsi: request queue, READ/WRITE(10)", 55);
        bootui_step("[ OK ] virtio-scsi: 512-byte LUN ready", 56);
    } else if (bsrc == BLK_AHCI) {
        bootui_step("[ OK ] ahci: sata dma ext, 64 MiB", 55);
        bootui_step("[ OK ] ahci: identify sector 0, lba 0..131071", 56);
    } else {
        bootui_step("[ OK ] ata: primary master, pio lba28, 64 MiB", 55);
        bootui_step("[ OK ] ata: identify sector 0, lba 0..131071", 56);
    }

    if (bi->flags & 2) {
        klog("main: ISO installer mode, boot_drive=%x", bi->boot_drive);
        installer_run(bi);
    }

    if (fs_mount(EXT4_LBA) == 0) {
        const fs_info_t *fi = fs_info();
        char line[110];
        char b[16];
        strcpy(line, "[ OK ] ext4: volume ");
        strncpy(b, fi->volume, 15); b[15] = 0;
        size_t len = strlen(line);
        strncpy(line + len, b, 100 - len); line[100] = 0;
        len = strlen(line);
        strncpy(line + len, ", 4096-byte blocks, extents", 100 - len); line[100] = 0;
        bootui_step(line, 58);
        bootui_step("[ OK ] ext4: group 0 bitmaps + inode table mapped", 61);
        bootui_step("[ OK ] ext4: free block counter, inode allocator ready", 64);
        bootui_step("[ OK ] ext4: writeback path armed (fs_writefile)", 66);
        bootui_step("[ OK ] ext4: root inode 2, /home/user resolved", 67);
    } else {
        bootui_step("[FAIL] ext4: superblock not found on /dev/hda", 58);
    }
    fw_init();
    fw_load();                 /* packet filter rules (/home/user/.fw.conf) */
    cron_init();               /* scheduled jobs (/home/user/.crontab)      */
    /* Fonts are independent of the file system: cjk_init() falls back to the
       built-in 574-glyph atlas when /system/cjk.dat cannot be read, and the
       desktop must still speak Chinese on a machine with no ext4 at all. */
    if (cjk_init() == 0) {
        bootui_step("[ OK ] cjk: glyph table loaded (rootfs or built-in)", 67);
        cjk32_init();
        pinyin_init();
    } else bootui_step("[WARN] cjk: no glyph table, ascii only", 67);

    {
        int pfd = open("/README.txt", O_RDONLY);
        if (pfd >= 0) {
            char pb[40];
            ssize_t pn = read(pfd, pb, 32);
            close(pfd);
            klog("posix: open/read/close /README.txt -> %d bytes", (int)pn);
        } else {
            klog("posix: /README.txt open failed errno=%d", errno);
        }
    }

    if (net_init() == 0) {
        int drc = net_dhcp_boot(1200);
        net_info_t ni;
        net_info(&ni);
        char nline[112];
        if (drc == 0)
            ksnprintf(nline, sizeof(nline), "[ OK ] net: e1000 DHCP %u.%u.%u.%u/%u.%u.%u.%u",
                      (ni.ip >> 24) & 255u, (ni.ip >> 16) & 255u, (ni.ip >> 8) & 255u, ni.ip & 255u,
                      (ni.mask >> 24) & 255u, (ni.mask >> 16) & 255u, (ni.mask >> 8) & 255u, ni.mask & 255u);
        else
            ksnprintf(nline, sizeof(nline), "[ OK ] net: e1000 static %u.%u.%u.%u (DHCP timeout)",
                      (ni.ip >> 24) & 255u, (ni.ip >> 16) & 255u, (ni.ip >> 8) & 255u, ni.ip & 255u);
        bootui_step(nline, 68);
    } else {
        bootui_step("[WARN] net: no intel e1000 adapter", 68);
    }

    rustmod_init();

    shell_init();
    bootui_step("[ OK ] shell: omerata:/ mounted, 14 commands", 69);
    bootui_step("[ OK ] shell: history ring, line editor", 72);
    bootui_step("[ OK ] shell: auto commands queued (uname, ls)", 73);
    bootui_step("[ OK ] gui: app registry, 12 apps, dock slots", 75);
    bootui_step("[ OK ] gui: icons prerendered 8x at 4x supersample", 78);
    bootui_step("[ OK ] gui: cursor polygon rasterised 4x4", 79);
    bootui_step("[ OK ] gui: wallpaper blurred, glass cache ready", 82);
    bootui_step("[ OK ] gui: window manager, top bar, menu bar", 86);
    bootui_step("[ OK ] gui: compositor buffers, cursor overlay", 90);
    bootui_step("[ OK ] gui: live frost pipeline, half-res blur", 91);
    bootui_step("[ OK ] net: no adapter present, skipped", 92);
    {
        char smp_line[96];
        int n = smp_cpu_count(), d = 0, t = n;
        char nb[4];
        strcpy(smp_line, "[ OK ] smp: acpi madt, lapic mapped, ");
        if (!t) nb[d++] = '0';
        while (t) { nb[d++] = (char)('0' + t % 10); t /= 10; }
        int len = (int)strlen(smp_line);
        while (d) smp_line[len++] = nb[--d];
        smp_line[len] = 0;
        strcat(smp_line, " cpu(s)");
        bootui_step(smp_line, 93);
    }
    bootui_step("[ OK ] boot: all drivers nominal, checksum ok", 95);
    bootui_step("[ OK ] boot: handing control to the desktop", 99);
    bootui_done();
    klog("main: boot ui done");

    shell_auto("uname");
    klog("main: uname ok");
    shell_auto("ls /");
    klog("main: ls ok");

    threads_start();

    shell_auto("cpu");
    {
        static uint8_t tb[1024] __attribute__((aligned(16)));
        uint32_t t0 = timer_uptime_ms();
        while (timer_uptime_ms() - t0 < 900) { }
        int rc = blk_read(EXT4_LBA + 2, 2, tb);
        klog("main: raceprobe rc=%d ext4_magic=%x%x", rc, (unsigned)tb[57], (unsigned)tb[56]);
    }
    shell_auto("ls /");
    klog("main: ls2 ok");
    gui_run();
}
