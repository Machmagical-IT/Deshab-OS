/* splash.c — Deshab 引导器静态图片开机画面（由 main.c 直接 #include）
 *
 * 根目录 ohMyLogo.png 由构建脚本转换为 SYSTEM/ESP/system/boot-logo.rgba。
 * 文件头为 24 字节："DESHLOGO" + 宽 + 高 + 背景 RGB + 保留字段，
 * 后续像素为自上而下的 R,G,B,A 字节流。UEFI 引导器不依赖 PNG 解码器。
 *
 * 开机画面只负责读取并居中绘制这张图片；不再用代码绘制齿轮、仪表、
 * 百分比、进度条或转圈。装载计数与计时变量保留给 main.c 的既有统计。
 */

#define SPLASH_IMAGE_PATH "/system/boot-logo.rgba"
#define SPLASH_HEADER_SIZE 24

static inline u64 spl_rdtsc(void) {
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}

static u32 *g_spl_back;
static int g_sw, g_sh;
static int g_spl_on, g_spl_failed;
static u64 g_tsc_ms, g_tsc0;

static u64 g_bytes_loaded, g_bytes_total;
static u32 g_files_done, g_files_total;
static int g_plan;
static const char *g_stage = "INITIALIZING";

static u32 g_image_w, g_image_h;
static const u8 *g_image_rgba;
static u32 g_image_bg;
static void *g_image_data;
static u64 g_image_pages;

/* fs_read 定义在 main.c 的 splash include 之后，这里提前声明。 */
static int fs_read(const char *path, void **out, u64 *out_size, int need);

static u64 spl_ms(void) {
    if (!g_tsc_ms) return 0;
    return (spl_rdtsc() - g_tsc0) / g_tsc_ms;
}

/* TSC 频率：PIT 通道 2 单次计数 10ms。部分固件的 BS->Stall 在虚拟机里
 * 偏慢数倍，不能拿来定标；无 PIT 的平台（OUT2 永不置位）才退回 Stall。 */
static u64 spl_tsc_calibrate(void) {
    u8 p61 = inb(0x61);
    outb(0x61, (u8)((p61 & ~0x02) | 0x01));
    outb(0x43, 0xB0);
    outb(0x42, 0x9C);                         /* 11932 = 10ms @ 1.193182MHz */
    outb(0x42, 0x2E);
    u64 t0 = spl_rdtsc();
    u64 t1 = t0;
    int ok = 0;
    while ((t1 = spl_rdtsc()) - t0 < 20000000000ULL) {
        if (inb(0x61) & 0x20) { ok = 1; break; }
    }
    outb(0x61, p61);
    if (ok && t1 - t0 > 100000) return (t1 - t0) / 10u;
    t0 = spl_rdtsc();
    BS->Stall(20000);
    return (spl_rdtsc() - t0) / 20u;
}

static u32 spl_read_u32_le(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) |
           ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static int spl_parse_image(void *data, u64 size) {
    const u8 *p = (const u8 *)data;
    static const char magic[8] = { 'D', 'E', 'S', 'H', 'L', 'O', 'G', 'O' };
    if (!p || size < SPLASH_HEADER_SIZE) return -1;
    for (int i = 0; i < 8; i++) {
        if (p[i] != (u8)magic[i]) return -2;
    }

    u32 w = spl_read_u32_le(p + 8);
    u32 h = spl_read_u32_le(p + 12);
    if (!w || !h || w > 4096 || h > 4096) return -3;

    u64 pixels = (u64)w * (u64)h * 4u;
    if (size != (u64)SPLASH_HEADER_SIZE + pixels) return -4;

    g_image_w = w;
    g_image_h = h;
    g_image_bg = spl_read_u32_le(p + 16) & 0x00FFFFFFu;
    g_image_rgba = p + SPLASH_HEADER_SIZE;
    return 0;
}

static void spl_blit(int x0, int y0, int x1, int y1) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g_sw) x1 = g_sw;
    if (y1 > g_sh) y1 = g_sh;
    int direct = g_fb_rsh == 16 && g_fb_gsh == 8 && g_fb_bsh == 0;
    for (int y = y0; y < y1; y++) {
        u32 *dst = (u32 *)(g_fb + (u64)y * g_fb_pitch);
        const u32 *src = g_spl_back + (u64)y * g_sw;
        if (direct) {
            for (int x = x0; x < x1; x++) dst[x] = src[x];
        } else {
            for (int x = x0; x < x1; x++) {
                u32 c = src[x];
                dst[x] = (((c >> 16) & 0xFF) << g_fb_rsh) |
                         (((c >> 8) & 0xFF) << g_fb_gsh) |
                         ((c & 0xFF) << g_fb_bsh);
            }
        }
    }
}

static void spl_draw_image(void) {
    u32 bg = g_image_bg & 0x00FFFFFFu;
    usize screen_pixels = (usize)g_sw * (usize)g_sh;
    for (usize i = 0; i < screen_pixels; i++) g_spl_back[i] = 0xFF000000u | bg;

    /* 等比完整显示；小图不强行放大，避免模糊。 */
    u64 sx = (u64)g_sw * 256u / g_image_w;
    u64 sy = (u64)g_sh * 256u / g_image_h;
    u64 scale = sx < sy ? sx : sy;
    if (scale > 256u) scale = 256u;
    int dw = (int)((g_image_w * scale) >> 8);
    int dh = (int)((g_image_h * scale) >> 8);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if (dw > g_sw) dw = g_sw;
    if (dh > g_sh) dh = g_sh;
    int ox = (g_sw - dw) / 2;
    int oy = (g_sh - dh) / 2;

    for (int dy = 0; dy < dh; dy++) {
        u32 fy = (u32)(((u64)dy * g_image_h << 8) / (u32)dh);
        u32 sy0 = fy >> 8;
        u32 fyy = fy & 0xFF;
        u32 sy1 = sy0 + 1 < g_image_h ? sy0 + 1 : sy0;
        if (sy0 >= g_image_h) sy0 = sy1 = g_image_h - 1;

        for (int dx = 0; dx < dw; dx++) {
            u32 fx = (u32)(((u64)dx * g_image_w << 8) / (u32)dw);
            u32 sx0 = fx >> 8;
            u32 fxx = fx & 0xFF;
            if (sx0 >= g_image_w) sx0 = g_image_w - 1;
            u32 sx1 = sx0 + 1 < g_image_w ? sx0 + 1 : sx0;

            const u8 *p00 = g_image_rgba + (((u64)sy0 * g_image_w + sx0) * 4u);
            const u8 *p10 = g_image_rgba + (((u64)sy0 * g_image_w + sx1) * 4u);
            const u8 *p01 = g_image_rgba + (((u64)sy1 * g_image_w + sx0) * 4u);
            const u8 *p11 = g_image_rgba + (((u64)sy1 * g_image_w + sx1) * 4u);

            u32 rtop = ((u32)p00[0] * (256 - fxx) + (u32)p10[0] * fxx) >> 8;
            u32 rbot = ((u32)p01[0] * (256 - fxx) + (u32)p11[0] * fxx) >> 8;
            u32 gtop = ((u32)p00[1] * (256 - fxx) + (u32)p10[1] * fxx) >> 8;
            u32 gbot = ((u32)p01[1] * (256 - fxx) + (u32)p11[1] * fxx) >> 8;
            u32 btop = ((u32)p00[2] * (256 - fxx) + (u32)p10[2] * fxx) >> 8;
            u32 bbot = ((u32)p01[2] * (256 - fxx) + (u32)p11[2] * fxx) >> 8;
            u32 atop = ((u32)p00[3] * (256 - fxx) + (u32)p10[3] * fxx) >> 8;
            u32 abot = ((u32)p01[3] * (256 - fxx) + (u32)p11[3] * fxx) >> 8;
            u32 r = (rtop * (256 - fyy) + rbot * fyy) >> 8;
            u32 g = (gtop * (256 - fyy) + gbot * fyy) >> 8;
            u32 b = (btop * (256 - fyy) + bbot * fyy) >> 8;
            u32 a = (atop * (256 - fyy) + abot * fyy) >> 8;

            int x = ox + dx;
            int y = oy + dy;
            u32 *dst = g_spl_back + (u64)y * g_sw + x;
            if (a < 255) {
                u32 old = *dst;
                u32 dr = (old >> 16) & 0xFF;
                u32 dg = (old >> 8) & 0xFF;
                u32 db = old & 0xFF;
                u32 na = 256 - a;
                r = (r * a + dr * na) >> 8;
                g = (g * a + dg * na) >> 8;
                b = (b * a + db * na) >> 8;
            }
            *dst = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
}

/* fs 读取分块时仍保留回调入口；静态图片不需要逐帧重绘。 */
static void anim_pump(void) {
}

static void splash_stage(const char *label) {
    g_stage = label;
}

static void splash_phase(u32 q, const char *label) {
    (void)q;
    splash_stage(label);
}

static void spl_release_image(void) {
    if (g_image_data && g_image_pages) {
        BS->FreePages((EFI_PHYSICAL_ADDRESS)(usize)g_image_data, (usize)g_image_pages);
    }
    g_image_data = 0;
    g_image_pages = 0;
    g_image_rgba = 0;
    g_image_w = g_image_h = 0;
}

static void splash_begin(void) {
    g_spl_on = 0;
    g_spl_failed = 0;
    g_spl_back = 0;
    g_image_data = 0;
    g_image_pages = 0;
    if (!g_fb || !g_fb_w || !g_fb_h) {
        log2("[boot] WARN: GOP unavailable; skip boot logo and continue", 0);
        return;
    }
    g_sw = (int)g_fb_w;
    g_sh = (int)g_fb_h;
    g_tsc_ms = spl_tsc_calibrate();
    if (!g_tsc_ms) g_tsc_ms = 1;
    g_tsc0 = spl_rdtsc();

    void *raw = 0;
    u64 raw_size = 0;
    if (fs_read(SPLASH_IMAGE_PATH, &raw, &raw_size, 1) != 0) {
        log2("[boot] WARN: boot logo unavailable; continue without splash", 0);
        g_spl_failed = 1;
        spl_release_image();
        return;
    }
    g_image_data = raw;
    g_image_pages = (raw_size + EFI_PAGE_SIZE - 1) / EFI_PAGE_SIZE;
    if (!g_image_pages) g_image_pages = 1;

    int rc = spl_parse_image(raw, raw_size);
    if (rc != 0) {
        log_hex2("[boot] WARN: invalid boot logo; continue without splash rc=",
                 (u64)(usize)rc);
        g_spl_failed = 1;
        spl_release_image();
        return;
    }

    usize bytes = (usize)g_sw * (usize)g_sh * 4u;
    g_spl_back = (u32 *)alloc_pages(bytes);
    if (!g_spl_back) {
        log2("[boot] WARN: splash buffer unavailable; continue without logo", 0);
        spl_release_image();
        return;
    }

    spl_draw_image();
    spl_blit(0, 0, g_sw, g_sh);
    spl_release_image();
    g_spl_on = 1;
}

static void splash_finish(void) {
    /* 保留同一张图片直到 ExitBootServices 和内核接管，不做代码绘制动画。 */
    g_spl_on = 0;
}

static void splash_fail(void) {
    g_spl_failed = 1;
    g_stage = "BOOT FAILURE";
}
