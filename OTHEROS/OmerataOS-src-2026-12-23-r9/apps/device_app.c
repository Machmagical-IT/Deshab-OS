#include "appapi.h"

/* Device Manager — a ring-3 application that only uses the public API 9
   surface: mem_info, cpu_info, display_info, disk_info, pci_* and audio_*. */
static appapi_t *A;
#define fill  A->gfx_fill
#define text  A->gfx_text
#define rrect A->gfx_rrect
#define hline A->gfx_hline
#define invalidate A->gui_invalidate_after

#define C_BG     0x00F5F7FB
#define C_CARD   0x00FFFFFF
#define C_LINE   0x00E3E8F0
#define C_TEXT   0x001E2633
#define C_DIM    0x00717C8C
#define C_FAINT  0x009AA5B4
#define C_BLUE   0x002F6BFF

static int page;
static os_meminfo_t   mem;
static os_cpuinfo_t   cpu;
static os_displayinfo_t disp;
static os_diskinfo_t  disk;
static os_audio_t     snd;
static os_rtc_t       rtc;
static os_pciinfo_t   pci[16];
static int pci_n;
static char msg[48];

static int u2s(char *o, uint32_t v)
{
    char t[12]; int n = 0;
    if (!v) { o[0] = '0'; return 1; }
    while (v) { t[n++] = (char)('0' + (char)(v % 10u)); v /= 10u; }
    int i = 0; while (n) o[i++] = t[--n];
    return i;
}
static int h2s(char *o, uint32_t v)
{
    char t[9]; int n = 0;
    if (!v) { o[0] = '0'; return 1; }
    while (v) { uint32_t d = v & 15u; t[n++] = (char)(d < 10 ? '0' + d : 'A' + d - 10); v >>= 4; }
    int i = 0; while (n) o[i++] = t[--n];
    return i;
}
static int app(char *o, int n, const char *s)
{
    int i = 0; while (s[i] && i < n) { o[i] = s[i]; i++; } o[i] = 0; return i;
}

static void refresh(void)
{
    if (A->mem_info)     A->mem_info(&mem);
    if (A->cpu_info)     A->cpu_info(&cpu);
    if (A->display_info) A->display_info(&disp);
    if (A->disk_info)    A->disk_info(&disk);
    if (A->rtc_info)     A->rtc_info(&rtc);
    if (A->audio_info)   A->audio_info(&snd);
    pci_n = A->pci_count ? A->pci_count() : 0;
    if (pci_n > 16) pci_n = 16;
    for (int i = 0; i < pci_n; i++) A->pci_info(i, &pci[i]);
}

static void dm_init(void) { page = 0; msg[0] = 0; refresh(); }

static void card(int x, int y, int w, int h)
{
    rrect(x, y, w, h, 12, C_CARD);
    hline(x + 1, y + 1, w - 2, C_LINE);
    hline(x + 1, y + h - 2, w - 2, C_LINE);
    fill(x, y, 1, h, C_LINE); fill(x + w - 1, y, 1, h, C_LINE);
    fill(x + 1, y, w - 2, 1, C_CARD); fill(x + 1, y + h - 1, w - 2, 1, C_CARD);
}

static void kv(int x, int y, int w, const char *k, const char *v)
{
    text(x, y, k, C_DIM, 1);
    text(x + 118, y, v, C_TEXT, 1);
    (void)w;
}

static void section(int x, int y, int w, const char *s)
{
    text(x, y, s, C_DIM, 1);
    hline(x, y + 18, w, C_LINE);
}

static void draw_nav(int x, int y)
{
    static const char *names[6] = { "总览", "处理器", "显示", "存储", "PCI 总线", "音频" };
    rrect(x + 10, y + 10, 154, 6 * 38 + 16, 14, 0x00EDF1F7);
    for (int i = 0; i < 6; i++) {
        int iy = y + 18 + i * 38;
        if (page == i) rrect(x + 18, iy, 138, 32, 8, C_BLUE);
        text(x + 32, iy + 8, names[i], page == i ? 0x00FFFFFF : C_DIM, 1);
    }
}

static void draw_overview(int x, int y, int w, int h)
{
    char b[64], v[40];
    int cw = (w - 12) / 2, top = y + 8;

    card(x, top, cw, 112);
    text(x + 16, top + 14, "处理器", C_DIM, 1);
    app(b, 63, cpu.brand[0] ? cpu.brand : "Unknown CPU");
    text(x + 16, top + 40, b, C_TEXT, 1);
    { int n = u2s(v, cpu.cores); n += app(v + n, 8, " 核 · ");
      n += app(v + n, 20, cpu.vendor); v[n] = 0; }
    text(x + 16, top + 66, v, C_DIM, 1);
    { int n = app(v, 16, "F/M/S "); n += u2s(v + n, cpu.family); v[n++] = '/';
      n += u2s(v + n, cpu.model); v[n++] = '/'; n += u2s(v + n, cpu.stepping); v[n] = 0; }
    text(x + 16, top + 88, v, C_FAINT, 1);

    card(x + cw + 12, top, w - cw - 12, 112);
    text(x + cw + 28, top + 14, "内存", C_DIM, 1);
    { int n = u2s(v, mem.ram_kb / 1024); n += app(v + n, 12, " MiB"); v[n] = 0; }
    text(x + cw + 28, top + 40, v, C_TEXT, 1);
    { int n = u2s(v, mem.heap_used_kb); v[n++] = ' '; v[n++] = '/'; v[n++] = ' ';
      n += u2s(v + n, mem.heap_cap_kb); n += app(v + n, 12, " KiB 堆"); v[n] = 0; }
    text(x + cw + 28, top + 68, v, C_DIM, 1);
    { int n = app(v, 32, "页目录 "); n += h2s(v + n, mem.pgdir); v[n] = 0; }
    text(x + cw + 28, top + 88, v, C_FAINT, 1);

    int my = top + 128;
    card(x, my, w, h - (my - y) - 8);
    section(x + 18, my + 14, w - 36, "系统");
    { int n = u2s(v, disp.width); v[n++] = ' '; v[n++] = 'x'; v[n++] = ' ';
      n += u2s(v + n, disp.height); n += app(v + n, 10, " · 32-bit"); v[n] = 0; }
    kv(x + 18, my + 42, w - 36, "显示", v);
    { int n = app(v, 40, disk.controller); n += app(v + n, 12, "  ·  ");
      int mb = disk.sectors / 2048u;
      if (mb >= 1024) {
        int t10 = (mb * 10) / 1024u;            /* tenths of a GiB */
        n += u2s(v + n, t10 / 10); n += app(v + n, 2, ".");
        n += u2s(v + n, t10 % 10); n += app(v + n, 8, " GiB");
      }
      else { n += u2s(v + n, mb); n += app(v + n, 8, " MiB"); }
      v[n] = 0; }
    kv(x + 18, my + 68, w - 36, "存储", v);
    { int n = 0;
      if (snd.present) { n += app(v + n, 16, snd.backend); n += app(v + n, 12, " · ");
        n += u2s(v + n, snd.rate ? snd.rate : 48000); n += app(v + n, 8, " Hz"); }
      else n += app(v + n, 24, "未检测到音频设备");
      v[n] = 0; }
    kv(x + 18, my + 94, w - 36, "音频", v);
    { int n = u2s(v, rtc.year); v[n++] = '-'; if (rtc.month < 10) v[n++] = '0';
      n += u2s(v + n, (uint32_t)rtc.month); v[n++] = '-'; if (rtc.day < 10) v[n++] = '0';
      n += u2s(v + n, (uint32_t)rtc.day); n += app(v + n, 8, "  ");
      if (rtc.hour < 10) v[n++] = '0'; n += u2s(v + n, (uint32_t)rtc.hour); v[n++] = ':';
      if (rtc.minute < 10) v[n++] = '0'; n += u2s(v + n, (uint32_t)rtc.minute); v[n] = 0; }
    kv(x + 18, my + 120, w - 36, "本地时间", v);
}

static void draw_cpu(int x, int y, int w, int h)
{
    char b[64], v[48];
    card(x, y + 8, w, h - 16);
    section(x + 18, y + 22, w - 36, "处理器");
    app(b, 63, cpu.brand[0] ? cpu.brand : "Unknown CPU");
    text(x + 18, y + 48, b, C_TEXT, 1);
    { int n = app(v, 40, "厂商 "); n += app(v + n, 16, cpu.vendor); v[n] = 0; }
    text(x + 18, y + 70, v, C_DIM, 1);

    { int n = 0;
      n += app(v + n, 16, "Family "); n += u2s(v + n, cpu.family);
      n += app(v + n, 12, "   Model "); n += u2s(v + n, cpu.model);
      n += app(v + n, 12, "   Step "); n += u2s(v + n, cpu.stepping);
      n += app(v + n, 12, "   逻辑核 "); n += u2s(v + n, cpu.cores); v[n] = 0; }
    text(x + 18, y + 100, v, C_TEXT, 1);

    section(x + 18, y + 132, w - 36, "特性");
    { int n = 0;
      n += app(v + n, 16, cpu.feat_edx & (1u << 26) ? "SSE2 " : "");
      n += app(v + n, 12, cpu.feat_edx & (1u << 25) ? "SSE " : "");
      n += app(v + n, 12, cpu.feat_edx & (1u << 24) ? "FXSR " : "");
      n += app(v + n, 12, cpu.feat_edx & (1u << 9) ? "APIC " : "");
      n += app(v + n, 12, cpu.feat_edx & (1u << 28) ? "HTT " : "");
      n += app(v + n, 12, cpu.feat_ecx & (1u << 0) ? "SSE3 " : "");
      n += app(v + n, 12, cpu.feat_ecx & (1u << 25) ? "AES " : "");
      v[n] = 0; }
    text(x + 18, y + 158, v, C_BLUE, 1);

    section(x + 18, y + 190, w - 36, "CPUID");
    { int n = app(v, 12, "EDX "); n += h2s(v + n, cpu.feat_edx); v[n] = 0; }
    text(x + 18, y + 216, v, C_DIM, 1);
    { int n = app(v, 12, "ECX "); n += h2s(v + n, cpu.feat_ecx); v[n] = 0; }
    text(x + 18, y + 238, v, C_DIM, 1);
    { int n = app(v, 20, "内核映像 "); n += h2s(v + n, mem.image_end - mem.image_base);
      n += app(v + n, 8, " B"); v[n] = 0; }
    text(x + 18, y + 266, v, C_DIM, 1);
    { int n = app(v, 16, "BSS 结束 "); n += h2s(v + n, mem.bss_end); v[n] = 0; }
    text(x + 18, y + 288, v, C_DIM, 1);
}

static void draw_display(int x, int y, int w, int h)
{
    char v[48];
    card(x, y + 8, w, 184);
    section(x + 18, y + 22, w - 36, "显示输出");
    { int n = u2s(v, disp.width); v[n++] = ' '; v[n++] = 'x'; v[n++] = ' ';
      n += u2s(v + n, disp.height); v[n] = 0; }
    text(x + 18, y + 50, v, C_TEXT, 2);
    { int n = u2s(v, disp.bpp); n += app(v + n, 12, " bpp"); v[n] = 0; }
    kv(x + 18, y + 82, w - 36, "色深", v);
    { int n = u2s(v, disp.pitch_px); n += app(v + n, 16, " px / 行"); v[n] = 0; }
    kv(x + 18, y + 108, w - 36, "扫描行宽", v);
    { int n = app(v, 4, "0x"); n += h2s(v + n, disp.lfb); v[n] = 0; }
    kv(x + 18, y + 134, w - 36, "帧缓冲", v);
    { int n = app(v, 8, disp.wc ? "WC 写合并" : "UC 非缓存"); v[n] = 0; }
    kv(x + 18, y + 160, w - 36, "缓存策略", v);
    text(x + 18, y + 200, "VBE 线性帧缓冲 · 由 gfx 子系统直接扫描输出", C_FAINT, 1);
}

static void draw_storage(int x, int y, int w, int h)
{
    char v[128];
    card(x, y + 8, w, 230);
    section(x + 18, y + 22, w - 36, "块设备");
    app(v, 40, disk.controller);
    text(x + 18, y + 50, v, C_TEXT, 2);
    { int n = u2s(v, disk.sectors); n += app(v + n, 16, " 扇区"); v[n] = 0; }
    kv(x + 18, y + 82, w - 36, "容量", v);
    {
        uint64_t mib = ((uint64_t)disk.sectors * 512u) >> 20;
        if (mib >= 1024u) {
            uint64_t tenths = ((uint64_t)disk.sectors * 10u) / 2097152u;
            int n = u2s(v, (uint32_t)(tenths / 10u));
            v[n++] = '.'; v[n++] = (char)('0' + (int)(tenths % 10u));
            n += app(v + n, 8, " GiB"); v[n] = 0;
        } else {
            int n = u2s(v, (uint32_t)mib); n += app(v + n, 12, " MiB"); v[n] = 0;
        }
    }
    kv(x + 18, y + 108, w - 36, "折算", v);
    { int n = u2s(v, disk.sector_size); n += app(v + n, 8, " B"); v[n] = 0; }
    kv(x + 18, y + 134, w - 36, "扇区大小", v);
    { int n = u2s(v, disk.parts); n += app(v + n, 16, " 个主分区"); v[n] = 0; }
    kv(x + 18, y + 160, w - 36, "分区表", v);
    { int n = app(v, 12, "source "); n += u2s(v + n, disk.source); v[n] = 0; }
    kv(x + 18, y + 186, w - 36, "控制器 ID", v);
    text(x + 18, y + 216, "ext4 分区 LBA 8256 - 98303，ESP 98304 - 131071", C_FAINT, 1);

    /* API 9: directory enumeration + stat, exercised from ring 3. */
    section(x + 18, y + 248, w - 36, "文件系统");
    os_dirent_t de[16];
    int n = A->fs_listdir("/bin", de, 16);
    if (n < 0) n = 0;
    { int k = app(v, 16, "/bin 应用 "); k += u2s(v + k, (uint32_t)n); k += app(v + k, 8, " 个"); v[k] = 0; }
    text(x + 18, y + 274, v, C_TEXT, 1);
    uint32_t sz = 0; int ty = 0;
    (void)A->fstat("/bin/device.app", &sz, &ty);   /* API 9 stat is exercised */
}

static const char *cls_name(uint32_t c)
{
    if (c == 0x01) return "存储控制器";
    if (c == 0x02) return "网络控制器";
    if (c == 0x03) return "显示控制器";
    if (c == 0x04) return "多媒体";
    if (c == 0x06) return "桥设备";
    if (c == 0x0C) return "串行总线";
    return "其他";
}

static void draw_pci(int x, int y, int w, int h)
{
    char b[64], v[48];
    card(x, y + 8, w, h - 16);
    { int n = app(v, 16, "PCI 设备 "); n += u2s(v + n, pci_n); 
      n += app(v + n, 8, " 个"); v[n] = 0; }
    text(x + 18, y + 22, v, C_TEXT, 1);
    text(x + w - 150, y + 22, "bus:slot.func", C_FAINT, 1);
    hline(x + 18, y + 42, w - 36, C_LINE);
    for (int i = 0; i < pci_n; i++) {
        int ry = y + 50 + i * 30;
        if (ry + 24 > y + h) break;
        { int n = u2s(b, pci[i].bus); b[n++] = ':'; n += u2s(b + n, pci[i].slot);
          b[n++] = '.'; n += u2s(b + n, pci[i].func); b[n] = 0; }
        text(x + 18, ry, b, C_FAINT, 1);
        { int n = app(v, 4, "0x"); n += h2s(v + n, pci[i].vendor); v[n++] = ':';
          n += h2s(v + n, pci[i].device); v[n] = 0; }
        text(x + 92, ry, v, C_TEXT, 1);
        app(v, 32, cls_name(pci[i].class_code));
        text(x + 230, ry, v, C_DIM, 1);
        if (pci[i].irq) { int n = app(v, 8, "IRQ "); n += u2s(v + n, pci[i].irq); v[n] = 0;
            text(x + w - 74, ry, v, C_DIM, 1); }
        if (i < pci_n - 1) hline(x + 18, ry + 21, w - 36, 0x00F0F3F8);
    }
}

static void draw_audio(int x, int y, int w, int h)
{
    char v[56];
    card(x, y + 8, w, 250);
    section(x + 18, y + 22, w - 36, "音频设备");
    if (!snd.present) {
        text(x + 18, y + 58, "未检测到 AC'97 兼容音频设备", C_TEXT, 1);
        text(x + 18, y + 84, "QEMU 启动时加上 -device AC97 即可启用。", C_FAINT, 1);
        return;
    }
    app(v, 40, snd.backend);
    text(x + 18, y + 50, v, C_TEXT, 2);
    { int n = u2s(v, snd.rate); n += app(v + n, 8, " Hz"); v[n] = 0; }
    kv(x + 18, y + 82, w - 36, "采样率", v);
    { int n = u2s(v, snd.channels); n += app(v + n, 8, " 声道"); v[n] = 0; }
    kv(x + 18, y + 108, w - 36, "通道", v);
    { int n = u2s(v, snd.bits); n += app(v + n, 8, " bit"); v[n] = 0; }
    kv(x + 18, y + 134, w - 36, "位深", v);
    { int n = u2s(v, snd.volume); n += app(v + n, 8, " %"); v[n] = 0; }
    kv(x + 18, y + 160, w - 36, "音量", v);
    { int n = u2s(v, (uint32_t)snd.state); v[n] = 0; }
    kv(x + 18, y + 186, w - 36, "运行状态", snd.state ? "播放中" : "空闲");
    { int n = u2s(v, (uint32_t)snd.position_ms); n += app(v + n, 8, " ms"); v[n] = 0; }
    kv(x + 18, y + 212, w - 36, "播放位置", v);
    rrect(x + 18, y + 248, 180, 30, 8, C_BLUE);
    text(x + 40, y + 254, "播放 440Hz 测试音", 0x00FFFFFF, 1);
    if (msg[0]) text(x + 216, y + 254, msg, C_DIM, 1);
}

static void draw_page(int x, int y, int w, int h)
{
    if (page == 0) draw_overview(x, y, w, h);
    else if (page == 1) draw_cpu(x, y, w, h);
    else if (page == 2) draw_display(x, y, w, h);
    else if (page == 3) draw_storage(x, y, w, h);
    else if (page == 4) draw_pci(x, y, w, h);
    else draw_audio(x, y, w, h);
}

static void dm_draw(int x, int y, int w, int h)
{
    refresh();
    fill(x, y, w, h, C_BG);
    text(x + 18, y + 14, "硬件概览", C_TEXT, 2);
    text(x + 18 + 170, y + 20, "Device Manager · API 9", C_FAINT, 1);
    { char v[32]; int n = u2s(v, (uint32_t)rtc.hour); v[n++] = ':';
      if (rtc.minute < 10) v[n++] = '0'; n += u2s(v + n, (uint32_t)rtc.minute); v[n] = 0;
      int tw = A->text_width ? A->text_width(v, 1) : 34;
      text(x + w - 18 - tw, y + 20, v, C_DIM, 1); }
    hline(x, y + 52, w, C_LINE);
    draw_nav(x, y + 52);
    draw_page(x + 180, y + 60, w - 192, h - 68);
}

static void dm_click(int x, int y)
{
    if (y >= 60 && y < 60 + 6 * 38) {
        int idx = (y - 70) / 38;
        if (x >= 18 && x < 170 && idx >= 0 && idx < 6 && (y - 70) % 38 < 32) {
            page = idx; msg[0] = 0; invalidate(); return;
        }
    }
    if (page == 5 && snd.present && x >= 198 && x < 378 && y >= 308 && y < 338) {
        static uint16_t pcm[8000];
        int percent = 0;
        for (int i = 0; i < 8000; i++) {
            percent += 440 * 2 * 160;
            if (percent >= 8000 * 100) percent -= 8000 * 100;
            pcm[i] = (uint16_t)(percent < 8000 * 50 ? 12000 : 0);
        }
        int ok = A->audio_open(8000, 1);
        if (ok == 0) ok = A->audio_write(pcm, 16000);
        A->audio_close();
        app(msg, 40, ok == 0 ? "已播放 1 秒测试音" : "音频写入失败");
        invalidate();
    }
}

static void dm_key(char c) { if (c == 27) msg[0] = 0; }

static const app_t device_app_def = {
    "devices", "设备管理器", "硬", 4, "设备", 820, 520, 108, 82,
    dm_init, dm_draw, dm_key, dm_click, 0, 0, 0, 0, 0
};

__attribute__((section(".text.entry")))
app_t *app_entry(appapi_t *api)
{
    A = api;
    return (app_t *)&device_app_def;
}
