#ifndef SETTINGS_H
#define SETTINGS_H
#include "kstd.h"

/* Persistent user settings, stored as a tiny key/value file on the ext4
 * volume (/home/user/.omerata).  Everything the UI needs at runtime that is
 * not compiled in lives here: accent colour, wallpaper, dock size, screen
 * brightness and the clock format. */
typedef struct {
    int accent;        /* 0 blue, 1 purple, 2 pink, 3 orange, 4 green, 5 graphite */
    int wallpaper;     /* 0 aurora, 1 sunset, 2 graphite, 3 mint                  */
    int dock_size;     /* 0 small, 1 medium, 2 large                              */
    int brightness;    /* 30..100 percent                                         */
    int transparency;  /* 0..100, 100 = full glass                                */
    int clock24;       /* 1 = 24 hour clock                                       */
    int notif_on;      /* 1 = banners on, 0 = history only                         */
    uint32_t dock_hide;/* bit per app index: 1 = hide from the Dock                */
    int install_on;    /* 1 = AppInstaller may install packages                    */
    int lock_on;       /* 1 = show local-account login at startup                  */
    int autolock_min;  /* idle minutes before the lock screen (0 = off)            */
    int tz_min;        /* local timezone offset from UTC RTC, minutes              */
    char acct_user[24];/* local account name                                       */
    char acct_pass[24];/* local account password                                   */
} settings_t;

extern settings_t gset;

/* runtime palette, driven by the accent setting */
extern uint32_t ui_accent, ui_accent_dark, ui_accent_pale;

void settings_init(void);
void settings_apply(void);
void settings_save(void);

/* text helpers shared by the settings / about panes */
const char *accent_name(int i);
const char *wallpaper_name(int i);

#endif
