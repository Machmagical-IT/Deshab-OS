#include "kstd.h"

extern volatile uint32_t g_boot_floppy;
#include "gfx.h"
#include "theme.h"
#include "icons.h"
#include "ata.h"
#include "blk.h"
#include "timer.h"
#include "drivers.h"
#include "cjk.h"

#define SYSTEM_BYTES 67108864u
#define EXT4_LBA     8256u

/* The installer image uses an MBR with two entries: an Omerata data partition
   and the EFI system partition.  BIOS ignores both (it reads absolute LBAs),
   UEFI uses entry 2 to find \EFI\BOOT\BOOTX64.EFI. */
#define DATA_LBA     8256u
#define DATA_SECTORS 90048u
#define ESP_LBA      98304u
#define ESP_SECTORS  32768u
#define IMAGE_SECTORS (ESP_LBA + ESP_SECTORS)

typedef struct {
    uint32_t magic, fb, pitch, width, height, bpp, boot_drive, mode;
    uint32_t kernel_sectors, flags;
    uint32_t payload_lba, payload_bytes, payload_crc;
    uint32_t kernel_bytes, kernel_crc, payload_addr;
} iboot_t;

enum {
    PH_WELCOME = 0,
    PH_DISK,
    PH_CONFIRM,
    PH_COPY,
    PH_DONE,
    PH_ERROR
};

static int phase;
static int state;              /* 0 idle, 1 copying, 3 verified, -1 error */
static uint32_t pct, crc_calc;
static char status[128];
static uint32_t total_bytes, payload_lba, payload_crc, payload_addr;

typedef struct { int x, y, w, h; } rect_t;
static rect_t b_primary, b_secondary;

static void do_copy(void);

static uint32_t crc_step(uint32_t crc, const uint8_t *p, int n)
{
    for (int i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc;
}

static void line(int x, int y, int w, uint32_t c) { gfx_fill(x, y, w, 1, c); }

static int in_rect(const rect_t *r, int x, int y)
{
    return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

/* One function, two buttons: the first is blue, the second is a quiet
   secondary action.  Text is measured with the real font, so the Chinese
   labels stay centred instead of using an 8-pixel ASCII estimate. */
static void draw_button(const char *label, const rect_t *r, int primary, int enabled)
{
    int hov = enabled && in_rect(r, mouse_x(), mouse_y());
    if (primary) {
        uint32_t bg = !enabled ? RGB(196,201,209) : (hov ? RGB(24, 92, 220) : RGB(30, 108, 240));
        gfx_rrect(r->x, r->y, r->w, r->h, 8, bg);
        int tw = gfx_text_width(label, 1);
        gfx_text(r->x + (r->w - tw) / 2, r->y + (r->h - 16) / 2, label, RGB(255,255,255), 1);
    } else {
        gfx_rrect(r->x, r->y, r->w, r->h, 8, hov ? RGB(232,236,243) : RGB(246,247,249));
        int tw = gfx_text_width(label, 1);
        gfx_text(r->x + (r->w - tw) / 2, r->y + (r->h - 16) / 2, label, RGB(44,46,52), 1);
    }
}

static void draw_topbar(void)
{
    int W = gfx_width();
    gfx_fill(0, 0, W, 30, RGB(26, 31, 42));
    gfx_blend(0, 0, W, 30, RGB(255, 255, 255), 10);
    draw_logo_mark(12, 5, 20, 1);
    gfx_text(40, 8, "安装器", RGB(245,246,250), 1);
    gfx_text(98, 8, "文件", RGB(205,210,220), 1);
    gfx_text(142, 8, "窗口", RGB(205,210,220), 1);
    gfx_text(186, 8, "帮助", RGB(205,210,220), 1);
    int tw = gfx_text_width("OmerataOS 安装程序", 1);
    gfx_text((W - tw) / 2, 8, "OmerataOS 安装程序", RGB(245,246,250), 1);
        gfx_text(W - 176, 8, g_boot_floppy ? "软盘  /  安装模式" : "CD-ROM  /  安装模式", RGB(205,210,220), 1);
    gfx_fill(0, 29, W, 1, RGB(12, 15, 22));
}

static void draw_page_header(void)
{
    int W = gfx_width();
    gfx_fill(0, 30, W, 58, RGB(242, 243, 245));
    draw_logo_mark(64, 44, 36, 0);
    gfx_text_aa(112, 42, "OmerataOS", RGB(20,20,22));
    gfx_text(112, 66, "Installer  /  Preview Build Flow  /  API 9", RGB(105,108,116), 1);
    gfx_text(W - 208, 54, "MBR  /  仅写入本地磁盘", RGB(120,124,132), 1);
    line(48, 102, W - 96, RGB(210,213,219));
}

/* 0..1 decimal MiB string without floating point. */
static void fmt_mib(uint32_t sectors, char *out)
{
    uint32_t tenths = (uint32_t)(((uint64_t)sectors * 10u) / 2048u);
    uint32_t whole = tenths / 10u, frac = tenths % 10u;
    char rev[12]; int r = 0, d = 0;
    if (!whole) rev[r++] = '0';
    while (whole) { rev[r++] = (char)('0' + whole % 10u); whole /= 10u; }
    while (r) out[d++] = rev[--r];
    out[d++] = '.'; out[d++] = (char)('0' + frac);
    out[d++] = ' '; out[d++] = 'M'; out[d++] = 'i'; out[d++] = 'B'; out[d] = 0;
}

/* Human size for any disk: MiB below 1 GiB, one decimal GiB above. */
static void fmt_size(uint32_t sectors, char *out)
{
    uint64_t mib = ((uint64_t)sectors * 512u) >> 20;
    if (mib < 1024u) { fmt_mib(sectors, out); return; }
    uint64_t tenths = ((uint64_t)sectors * 10u) / 2097152u;   /* GiB * 10 */
    uint64_t whole = tenths / 10u, frac = tenths % 10u;
    char rev[16]; int r = 0, d = 0;
    if (!whole) rev[r++] = '0';
    while (whole) { rev[r++] = (char)('0' + (int)(whole % 10u)); whole /= 10u; }
    while (r) out[d++] = rev[--r];
    out[d++] = '.'; out[d++] = (char)('0' + (int)frac);
    out[d++] = ' '; out[d++] = 'G'; out[d++] = 'i'; out[d++] = 'B'; out[d] = 0;
}

static void draw_label_row(int x, int y, int label_w, const char *k, const char *v,
                           uint32_t vc)
{
    gfx_text(x, y, k, RGB(104,108,116), 1);
    gfx_text(x + label_w, y, v, vc, 1);
}

static void draw_warning_strip(int x, int y, int w, const char *title, const char *body)
{
    gfx_rrect(x, y, w, 66, 10, RGB(255, 246, 236));
    gfx_rrect(x, y, 4, 66, 2, RGB(232, 146, 32));
    gfx_text(x + 18, y + 12, title, RGB(150, 88, 16), 1);
    gfx_text(x + 18, y + 36, body, RGB(112, 72, 30), 1);
}

static void paint_welcome(int cx, int cy, int cw, int ch)
{
    gfx_text_aa(cx + 34, cy + 32, "欢迎使用 OmerataOS", RGB(20,20,22));
    gfx_text(cx + 34, cy + 78, "安装程序会先确认磁盘和分区，确认之后才会写入。现在还没有修改任何文件。",
             RGB(110,114,122), 1);

    int y = cy + 122;
    gfx_text(cx + 34, y, "安装流程", RGB(28,28,30), 1); y += 30;
    gfx_text(cx + 34, y, "1  确认安装，并选择目标磁盘", RGB(70,74,82), 1); y += 26;
    gfx_text(cx + 34, y, "2  查看 MBR 分区方案：Omerata 文件分区 + EFI 系统分区", RGB(70,74,82), 1); y += 26;
    gfx_text(cx + 34, y, "3  再次确认目标盘，然后写入并逐块校验", RGB(70,74,82), 1); y += 34;

    draw_warning_strip(cx + 34, y, cw - 68, "安装会清除整块目标磁盘",
                       "现有分区和文件都会被清除。请先保存重要文件，或换一块空盘再开始。");

    gfx_text(cx + 34, cy + ch - 24, "目标磁盘在下面显示；此时点重新启动按钮不会写入任何内容。",
             RGB(130,134,142), 1);
}

static void paint_disk(int cx, int cy, int cw, int ch)
{
    uint32_t sectors = blk_sectors();
    char size[24]; fmt_size(sectors ? sectors : IMAGE_SECTORS, size);

    gfx_text_aa(cx + 34, cy + 32, "选择安装磁盘与分区", RGB(20,20,22));
    gfx_text(cx + 34, cy + 78, "安装文件会按下面的方案重建分区表；请核对设备名和大小。",
             RGB(110,114,122), 1);

    int dy = cy + 108;
    gfx_rrect(cx + 34, dy, cw - 68, 92, 10, RGB(247,249,252));
    gfx_rrect(cx + 34, dy, 4, 92, 2, RGB(30,108,240));
    gfx_rrect(cx + 58, dy + 24, 46, 34, 6, RGB(214,219,228));
    gfx_fill(cx + 66, dy + 32, 30, 3, RGB(30,108,240));
    gfx_fill(cx + 66, dy + 41, 20, 2, RGB(140,146,158));
    gfx_text(cx + 120, dy + 18, "检测到的目标磁盘", RGB(100,104,112), 1);
    gfx_text(cx + 120, dy + 44, blk_name()[0] ? blk_name() : "未检测到块设备", RGB(24,24,26), 1);
    gfx_text(cx + 120, dy + 66, "大小", RGB(100,104,112), 1);
    gfx_text(cx + 166, dy + 66, size, RGB(24,24,26), 1);
    gfx_text(cx + cw - 136, dy + 20, "目标盘", RGB(30,108,240), 1);

    int py = dy + 116;
    gfx_text(cx + 34, py, "分区方案  /  MBR", RGB(28,28,30), 1);
    if (sectors > IMAGE_SECTORS) {
        char rest[24];
        fmt_size(sectors - IMAGE_SECTORS, rest);
        char msg[80];
        ksnprintf(msg, sizeof(msg), "系统占用前 64 MiB，其余 %s 保持未分配", rest);
        gfx_text(cx + cw - 360, py, msg, RGB(120,124,132), 1);
    } else {
        gfx_text(cx + cw - 276, py, "安装会使用磁盘前 64 MiB", RGB(120,124,132), 1);
    }
    py += 26;

    char ranges[3][64];
    strcpy(ranges[0], "LBA 0 - 8255  /  4128 KiB");
    char s1[24]; fmt_mib(DATA_SECTORS, s1);
    ksnprintf(ranges[1], sizeof(ranges[1]), "LBA 8256 - 98303  /  %s", s1);
    char s2[24]; fmt_mib(ESP_SECTORS, s2);
    ksnprintf(ranges[2], sizeof(ranges[2]), "LBA 98304 - 131071  /  %s", s2);

    const char *names[3] = { "引导与内核", "Omerata 文件分区  (ext4)", "EFI 系统分区  (FAT)" };
    uint32_t cols[3] = { RGB(120,124,132), RGB(30,108,240), RGB(48,160,104) };

    for (int i = 0; i < 3; i++) {
        gfx_rrect(cx + 34, py, cw - 68, 46, 8, i == 1 ? RGB(244,248,255) : RGB(250,251,253));
        gfx_fill(cx + 48, py + 15, 16, 16, cols[i]);
        gfx_fill(cx + 51, py + 18, 10, 10, RGB(255,255,255));
        gfx_text(cx + 78, py + 8, names[i], RGB(32,34,40), 1);
        gfx_text(cx + 78, py + 26, ranges[i], RGB(112,116,124), 1);
        if (i == 2) gfx_text(cx + cw - 140, py + 15, "UEFI 可启动", RGB(48,160,104), 1);
        py += 54;
    }

    gfx_text(cx + 34, cy + ch - 24, "文件分区保留 ext4 文件系统，EFI 分区由 UEFI 固件读取启动文件。",
             RGB(130,134,142), 1);
}

static void paint_confirm(int cx, int cy, int cw, int ch)
{
    uint32_t sectors = blk_sectors();
    char size[24]; fmt_size(sectors ? sectors : IMAGE_SECTORS, size);
    char target[96];
    strcpy(target, blk_name()[0] ? blk_name() : "未检测到磁盘");
    strcat(target, "  /  "); strcat(target, size);

    gfx_text_aa(cx + 34, cy + 32, "确认安装盘", RGB(20,20,22));
    gfx_text(cx + 34, cy + 78, "这是最后一次确认。点击蓝色按钮后，目标盘会立即开始写入。",
             RGB(110,114,122), 1);

    draw_warning_strip(cx + 34, cy + 112, cw - 68, "即将清除整块磁盘",
                       "目标盘上的分区表、系统区和全部文件都会被覆盖，无法还原。");

    int y = cy + 196;
    draw_label_row(cx + 34, y, 150, "目标磁盘", target, RGB(28,28,30)); y += 30;
    draw_label_row(cx + 34, y, 150, "分区表", "MBR  /  两个主分区", RGB(28,28,30)); y += 30;
    char plan[128];
    char s1[24], s2[24];
    fmt_mib(DATA_SECTORS, s1); fmt_mib(ESP_SECTORS, s2);
    ksnprintf(plan, sizeof(plan), "Omerata ext4 %s  +  EFI FAT %s", s1, s2);
    draw_label_row(cx + 34, y, 150, "分区方案", plan, RGB(28,28,30)); y += 30;
    draw_label_row(cx + 34, y, 150, "引导方式", "BIOS MBR  /  UEFI ESP", RGB(28,28,30)); y += 30;
    draw_label_row(cx + 34, y, 150, "完整性", "逐块 CRC32 + 写后回读校验", RGB(28,28,30));

    gfx_text(cx + 34, cy + ch - 24, "点击蓝色按钮开始；第二个按钮重新选择分区方案，不会写入。",
             RGB(130,134,142), 1);
}

static void paint_copy(int cx, int cy, int cw, int ch)
{
    gfx_text_aa(cx + 34, cy + 32, state == 3 ? "安装完成" : "正在安装 OmerataOS", RGB(20,20,22));
    gfx_text(cx + 34, cy + 78, state == 3
             ? "系统文件已经写入，并通过 CRC32 整盘回读校验。"
             : "正在写入系统文件。请勿关闭电源或移除安装 CD；写入完成后会自动校验整盘。",
             RGB(110,114,122), 1);

    int y = cy + 132;
    gfx_text(cx + 34, y, "TARGET", RGB(100,104,112), 1);
    char t[96]; strcpy(t, blk_name()[0] ? blk_name() : "local disk");
    uint32_t sectors = blk_sectors();
    if (sectors) {
        char size[24]; fmt_size(sectors, size);
        strcat(t, "  /  "); strcat(t, size);
    }
    gfx_text(cx + 190, y, t, RGB(28,28,30), 1); y += 32;
    gfx_text(cx + 34, y, "SOURCE", RGB(100,104,112), 1);
    gfx_text(cx + 190, y, payload_addr ? "boot RAM payload  /  uncompressed 64 MiB"
                                       : "omerata-system.img on CD  /  uncompressed 64 MiB",
             RGB(28,28,30), 1); y += 44;

    gfx_rrect(cx + 34, y, cw - 68, 16, 8, RGB(228,231,237));
    int fw = (cw - 68) * (int)pct / 100;
    if (fw > 0) gfx_rrect(cx + 34, y, fw, 16, 8, RGB(30,108,240));
    char pp[16]; int v = (int)pct, d = 0, rev[8], r = 0;
    if (!v) pp[d++] = '0';
    while (v) { rev[r++] = (char)('0' + v % 10); v /= 10; }
    while (r) pp[d++] = rev[--r];
    pp[d++] = '%'; pp[d] = 0;
    gfx_text(cx + cw - 82, y - 3, pp, RGB(60,64,72), 1);

    if (state == 3) {
        gfx_circle_aa(cx + 54, y + 68, 17, RGB(30,140,80), 255);
        gfx_text(cx + 46, y + 60, "OK", RGB(255,255,255), 1);
        gfx_text(cx + 86, y + 52, "已安装并校验完成", RGB(30,140,80), 1);
        gfx_text(cx + 86, y + 76, "移除安装 CD 后按 R 从磁盘启动。", RGB(90,94,102), 1);
    } else if (status[0]) {
        gfx_text_clipped(cx + 34, y + 40, cw - 68, status,
                         state == -1 ? RGB(190,55,55) : RGB(100,104,112), 1);
    }
    gfx_text(cx + 34, cy + ch - 24, state == 3
             ? "安装已完成；移除安装 CD，按 R 或点击重新启动。"
             : "安装期间分区表和系统区持续写入，不允许取消。",
             RGB(130,134,142), 1);
}

static void install_buttons(int cx, int cy, int cw, int ch)
{
    int by = cy + ch - 82;
    b_primary.x = cx + 34; b_primary.y = by; b_primary.w = 238; b_primary.h = 46;
    b_secondary.x = cx + 286; b_secondary.y = by; b_secondary.w = 154; b_secondary.h = 46;

    switch (phase) {
    case PH_WELCOME:
        draw_button("开始安装", &b_primary, 1, 1);
        draw_button("重新启动", &b_secondary, 0, 1);
        break;
    case PH_DISK:
        draw_button("确认安装盘", &b_primary, 1, blk_sectors() >= IMAGE_SECTORS);
        draw_button("重新选择", &b_secondary, 0, 1);
        if (blk_sectors() && blk_sectors() < IMAGE_SECTORS)
            gfx_text(b_secondary.x + b_secondary.w + 20, by + 15,
                     "磁盘小于 64 MiB，无法安装", RGB(190,55,55), 1);
        break;
    case PH_CONFIRM:
        draw_button("清除并安装", &b_primary, 1, 1);
        draw_button("重新选择", &b_secondary, 0, 1);
        break;
    case PH_COPY:
        draw_button("正在写入...", &b_primary, 1, 0);
        break;
    case PH_DONE:
        draw_button("重新开始", &b_primary, 1, 1);
        draw_button("重新启动", &b_secondary, 0, 1);
        break;
    case PH_ERROR:
        draw_button("重试安装", &b_primary, 1, 1);
        draw_button("重新启动", &b_secondary, 0, 1);
        break;
    }
}

static void installer_paint(void)
{
    int W = gfx_width(), H = gfx_height();
    gfx_reset_clip();
    gfx_fill(0, 0, W, H, RGB(242, 243, 245));
    draw_topbar();          /* macOS-style menu bar: installer only, no Dock */
    draw_page_header();

    int cx = (W - 820) / 2, cy = 138, cw = 820, ch = 496;
    gfx_rrect(cx, cy, cw, ch, 14, RGB(255,255,255));
    gfx_rrect(cx, cy, cw, 6, 12, RGB(30,108,240));

    switch (phase) {
    case PH_WELCOME: paint_welcome(cx, cy, cw, ch); break;
    case PH_DISK:    paint_disk(cx, cy, cw, ch); break;
    case PH_CONFIRM: paint_confirm(cx, cy, cw, ch); break;
    case PH_COPY:
    case PH_DONE:
    case PH_ERROR:   paint_copy(cx, cy, cw, ch); break;
    }
    install_buttons(cx, cy, cw, ch);

    gfx_text(48, H - 28, g_boot_floppy ? "BIOS 软盘启动  /  无需网络" : "UEFI/BIOS CD 启动  /  无需网络", RGB(120,124,132), 1);
    gfx_text(W - 250, H - 28, phase == PH_DONE
             ? "Enter 重新开始  /  R 重启"
             : "Enter 开始  /  Esc 重新选择  /  R 重启", RGB(120,124,132), 1);
}

static void begin_install(void)
{
    phase = PH_COPY;
    state = 1; pct = 0; status[0] = 0;
    installer_paint();
    do_copy();
}

static void do_copy(void)
{
    static uint8_t buf[65536];
    atapi_init();
    klog("atapi probe: 170=%x 177=%x 1f0=%x 1f7=%x", inb(0x170), inb(0x177), inb(0x1F0), inb(0x1F7));

    uint32_t crc = 0xFFFFFFFFu;
    uint32_t done = 0;
    int rc = 0;
    while (done < total_bytes) {
        uint32_t left = total_bytes - done;
        uint32_t chunk = left > 65536 ? 65536 : left;
        uint32_t blocks = (chunk + 2047) / 2048;
        if (payload_addr) {
            memcpy(buf, (const void *)(payload_addr + done), chunk);
        } else if (atapi_read_blocks(payload_lba + done / 2048, blocks, buf) != 0) { rc = -2; break; }
        crc = crc_step(crc, buf, (int)(blocks * 2048));
        uint32_t lba = done / 512;
        if (blk_write(lba, (uint8_t)(blocks * 4), buf) != 0) rc = -2;
        if (rc) break;
        done += blocks * 2048;
        pct = (done >= total_bytes) ? 99 : (uint32_t)(done / (total_bytes / 98 ? total_bytes / 98 : 1));
        installer_paint();
    }
    crc_calc = crc ^ 0xFFFFFFFFu;
    if (rc) { klog("installer: copy failed rc=%d done=%u", rc, done); state = -1; phase = PH_ERROR;
              strcpy(status, "write/read error on target disk"); installer_paint(); return; }
    if (crc_calc != payload_crc) { state = -1; phase = PH_ERROR;
              strcpy(status, "CRC32 mismatch: source image damaged"); installer_paint(); return; }

    if (blk_flush() != 0) klog("installer: target flush reported an error");

    strcpy(status, "正在回读整盘并校验 CRC32...");
    installer_paint();
    uint32_t target_crc = 0xFFFFFFFFu;
    uint32_t vdone = 0;
    while (vdone < total_bytes) {
        uint32_t left = total_bytes - vdone;
        uint32_t bytes = left > 65536 ? 65536 : left;
        uint32_t sectors = (bytes + 511) / 512;
        if (blk_read(vdone / 512, (uint8_t)sectors, buf) != 0) break;
        target_crc = crc_step(target_crc, buf, (int)bytes);
        vdone += bytes;
    }
    target_crc ^= 0xFFFFFFFFu;
    if (vdone != total_bytes || target_crc != payload_crc) {
        state = -1; phase = PH_ERROR; strcpy(status, "written image CRC mismatch"); installer_paint(); return;
    }

    static uint8_t v[4096];
    int ok = 1;
    if (blk_read(0, 1, v) != 0 || v[510] != 0x55 || v[511] != 0xAA) ok = 0;
    if (blk_read(EXT4_LBA + 2, 2, v) != 0 || v[0x38] != 0x53 || v[0x39] != 0xEF) ok = 0;
    if (!ok) { state = -1; phase = PH_ERROR; strcpy(status, "post-write verification failed"); installer_paint(); return; }
    pct = 100;
    state = 3;
    phase = PH_DONE;
    strcpy(status, "Installed and verified. System is complete.");
    installer_paint();
}

static void reboot_now(void)
{
    outb(0x64, 0xFE);
    for (;;) hlt();
}

static void go_back(void)
{
    if (phase == PH_DISK) phase = PH_WELCOME;
    else if (phase == PH_CONFIRM) phase = PH_DISK;
    else if (phase == PH_ERROR) phase = PH_CONFIRM;
    else return;
    installer_paint();
}

static void primary_action(void)
{
    switch (phase) {
    case PH_WELCOME: phase = PH_DISK; installer_paint(); break;
    case PH_DISK:
        if (blk_sectors() >= IMAGE_SECTORS) { phase = PH_CONFIRM; installer_paint(); }
        break;
    case PH_CONFIRM: begin_install(); break;
    case PH_DONE:
        phase = PH_WELCOME; state = 0; pct = 0; status[0] = 0;
        installer_paint(); break;
    case PH_ERROR:
        begin_install(); break;
    }
}

void installer_run(void *bi_void)
{
    iboot_t *bi = (iboot_t *)bi_void;
    payload_lba = bi->payload_lba;
    payload_crc = bi->payload_crc;
    payload_addr = bi->payload_addr;
    total_bytes = bi->payload_bytes ? bi->payload_bytes : SYSTEM_BYTES;
    klog("installer: iso payload lba=%u bytes=%u crc=%08x ram=%x", payload_lba, total_bytes, payload_crc, payload_addr);

    /* The ISO fast path used to start copying before PS/2 existed, so a
       confirmation page could never receive a click.  Bring the pointer
       and keyboard IRQs up first; the loop stays polled and timer-free. */
    cjk_init();             /* embedded 574-glyph atlas, no ext4 required */
    mouse_init();
    /* The desktop glues xHCI/UHCI HID on top of 8042; the installer used to
       stop at PS/2, so a QEMU usb-tablet (absolute pointer) never moved the
       cursor here.  Bring both USB stacks up before painting. */
    uhci_init();
    xhci_init();
    state = 0; pct = 0; status[0] = 0;
    phase = PH_WELCOME;
    installer_paint();

    for (;;) {
        int mx, my;
        while (mouse_pop_click(&mx, &my)) {
            if (state == 1) continue;
            if (in_rect(&b_primary, mx, my)) primary_action();
            else if (in_rect(&b_secondary, mx, my) && phase != PH_COPY) {
                if (phase == PH_WELCOME || phase == PH_DONE) reboot_now();
                else go_back();
            }
        }
        while (kbd_has_char()) {
            int c = kbd_pop_char();
            if (c == 'r' || c == 'R') reboot_now();
            else if (c == '\n' || c == '\r') {
                if (state != 1) primary_action();
            } else if (c == 27) {          /* Esc */
                if (phase == PH_WELCOME || phase == PH_DONE) reboot_now();
                else go_back();
            }
        }
        __asm__ volatile ("pause");
    }
}
