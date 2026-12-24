#ifndef APPAPI_H
#define APPAPI_H
#include "kstd.h"
#include "app.h"

/* --- API 9: hardware and media platform ------------------------------- */
typedef struct {
    uint32_t ram_kb, heap_used_kb, heap_cap_kb;
    uint32_t image_base, image_end, bss_start, bss_end;
    uint32_t pgdir, bsp_stack, heap1_base, heap1_end;
    uint32_t heap2_base, heap2_end;
    uint32_t cpu_count, uptime_s;
} os_meminfo_t;

typedef struct {
    char     vendor[16];
    char     brand[48];
    uint32_t family, model, stepping, cores;
    uint32_t feat_edx, feat_ecx;
} os_cpuinfo_t;

typedef struct {
    uint32_t width, height, bpp, pitch_px, lfb, wc;
} os_displayinfo_t;

typedef struct {
    uint32_t sectors, source, parts, sector_size;
    char     controller[32];
} os_diskinfo_t;

typedef struct {
    uint32_t bus, slot, func;
    uint32_t vendor, device, class_code, subclass, prog_if, revision;
    uint32_t bar0, irq;
} os_pciinfo_t;

typedef struct {
    int year, month, day, hour, minute, second, weekday, tz_min;
} os_rtc_t;

typedef struct {
    char     name[48];
    uint32_t type, size, inode;
} os_dirent_t;

typedef struct {
    uint32_t present, rate, channels, bits, volume, state, position_ms;
    char     backend[32];
} os_audio_t;

/* Stable ABI handed to loadable applications (ring-0 modules today, ring-3
   ready).  Apps live in /bin/*.app on the ext4 volume and are loaded by the
   kernel at boot; they never link against kernel symbols directly. */
typedef struct appapi {
    void (*gfx_fill)(int, int, int, int, uint32_t);
    void (*gfx_text)(int, int, const char *, uint32_t, int);
    void (*gfx_rrect)(int, int, int, int, int, uint32_t);
    void (*gfx_border_aa)(int, int, int, int, int, uint32_t, uint8_t);
    void (*gfx_hline)(int, int, int, uint32_t);
    void (*gfx_set_clip)(int, int, int, int);
    void (*gfx_reset_clip)(void);
    void (*gfx_char)(int, int, char, uint32_t);
    void (*gfx_mask_blit)(int, int, int, int, const uint8_t *, uint32_t);
    void (*gui_invalidate_after)(void);
    void (*ksnprintf)(char *, size_t, const char *, ...);
    size_t (*strlen)(const char *);
    char *(*strcpy)(char *, const char *);
    int (*strcmp)(const char *, const char *);
    int (*strncmp)(const char *, const char *, size_t);
    int (*fs_readfile)(const char *, void *, uint32_t, uint32_t *);
    int (*net_http_get)(const char *, char *, int, char *, int);
    const char *(*net_last_error)(void);
    void (*gfx_blit_rgb565)(const uint16_t *, int, int, int, int);
    /* Notification API: title is 16px, body may wrap over two lines,
       icon is an icons.h id.  Returns 1 when a live banner was queued. */
    int  (*notify_post)(const char *title, const char *body, int icon);
    /* --- API 2: installs are installer-only, plus AA/lock helpers --- */
    int  (*install_request)(const char *source_path); /* opens AppInstaller   */
    int  (*install_allowed)(void);
    int  (*writefile)(const char *, const void *, uint32_t); /* never /bin */
    void (*gfx_text_aa)(int, int, const char *, uint32_t);
    void (*gfx_frost_live)(int, int, int, int, int, int, uint32_t, uint8_t);
    void (*lock_now)(void);
    int  (*is_locked)(void);
    int  (*dock_visible)(const char *app_id);
    int  (*dock_set_visible)(const char *app_id, int visible);
    /* --- API 3: system services --- */
    void (*clip_set)(const char *text);            /* system pasteboard      */
    int  (*clip_get)(char *out, int max);          /* newest entry           */
    int  (*clip_history)(int index, char *out, int max);
    int  (*trash_put)(const char *path);           /* reversible delete      */
    int  (*trash_restore)(const char *name, const char *dest);
    int  (*snap_create)(char *name_out, int cap);  /* /home snapshot         */
    int  (*snap_restore)(const char *name);
    /* --- API 4: package security --- */
    int  (*pkg_verify)(const char *path, char *report, int cap);
    int  (*sha256)(const void *data, uint32_t len, uint8_t out[32]);
    /* --- API 5: window control / macOS-style desktop --- */
    int  (*win_minimize)(const char *app_id);  /* 0 ok, -1 not found     */
    int  (*win_close)(const char *app_id);     /* close, keep app alive  */
    int  (*win_zoom)(const char *app_id);      /* fullscreen / restore   */
    int  (*win_state)(const char *app_id);     /* 1 visible, 0 hidden    */
    int  (*show_desktop)(int on);              /* hide/restore all wins  */
    int  (*mission_control)(void);             /* open Mission Control   */
    /* --- API 6: window geometry / Stage Manager --- */
    int  (*win_activate)(const char *app_id);  /* show and bring to front */
    int  (*win_move)(const char *app_id, int x, int y);
    int  (*win_resize)(const char *app_id, int w, int h);
    int  (*win_center)(const char *app_id);
    int  (*stage_manager)(int on);             /* toggle Stage Manager    */
    int  (*stage_state)(void);                 /* 1 on, 0 off             */
    /* --- API 7: read-only storage topology --- */
    int  (*disk_sectors)(void);                /* sectors, 32-bit         */
    int  (*disk_source)(void);                 /* BLK_* controller id     */
    int  (*disk_name)(char *out, int cap);     /* copies controller name  */
    int  (*part_count)(void);                  /* MBR primary partitions  */
    int  (*part_lba)(int index);               /* -1 when out of range    */
    int  (*part_sectors)(int index);
    int  (*part_type)(int index);              /* MBR type byte           */
    /* --- API 8: runtime identity / health --- */
    int  (*api_version)(void);                 /* always 9 on this build  */
    int  (*uptime_ms)(void);                   /* since timer start       */
    int  (*cpu_count)(void);                   /* online logical cores    */
    int  (*heap_total_kb)(void);               /* kernel heap capacity    */
    int  (*boot_flags)(void);                  /* bit0 = ISO installer    */
    int  (*os_name)(char *out, int cap);       /* \"OmerataOS\"           */
    int  (*mem_info)(os_meminfo_t *out);
    int  (*cpu_info)(os_cpuinfo_t *out);
    int  (*display_info)(os_displayinfo_t *out);
    int  (*disk_info)(os_diskinfo_t *out);
    int  (*pci_count)(void);
    int  (*pci_info)(int index, os_pciinfo_t *out);
    int  (*rtc_info)(os_rtc_t *out);
    int  (*fs_listdir)(const char *path, os_dirent_t *out, int max);
    int  (*fstat)(const char *path, uint32_t *size, int *type);
    int  (*text_width)(const char *s, int scale);
    int  (*audio_info)(os_audio_t *out);
    int  (*audio_open)(int rate, int channels);
    int  (*audio_write)(const void *pcm, uint32_t bytes);
    int  (*audio_close)(void);
    int  (*audio_volume)(int volume_0_100);
    int  (*audio_position)(void);
    /* --- API 9 addendum: per-request Cookie header (browser session jar) --- */
    void (*net_set_cookie)(const char *header_value);   /* "" clears        */
} appapi_t;

#define OMERATA_API_VERSION 9
#define OMERATA_API_SIGNATURE "OMERATA-API-9"

typedef app_t *(*app_entry_t)(appapi_t *);

#define APP_LOAD_BASE 0x02000000u
#define APP_LOAD_MAX  0x00C00000u

int app_load_external(const char *path);

#endif
