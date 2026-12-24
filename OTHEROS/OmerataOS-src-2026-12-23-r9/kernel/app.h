#ifndef APP_H
#define APP_H
#include "kstd.h"

/* OmerataOS application API ---------------------------------------------- *
 * Any subsystem can publish an app by filling in one app_t and registering
 * it.  The desktop asks each app to draw its client area and forwards
 * keyboard / click events to the focused app, so apps never touch the window
 * manager, the dock or the pointer themselves.
 */

typedef struct app {
    const char *id;       /* stable identifier, also used by app_find()      */
    const char *title;    /* window title                                    */
    const char *glyph;    /* one letter, fallback when no icon is given      */
    int  icon;            /* icons.h id used in dock / menu / title bar      */
    const char *dock_name;/* short label for tooltips                        */
    int  w, h;            /* preferred window size                           */
    int  x, y;            /* preferred window position                       */
    void (*init)(void);                  /* once, before the first draw        */
    void (*draw)(int x, int y, int w, int h);  /* client rect, clipped        */
    void (*key)(char c);                 /* key while the window is focused    */
    void (*click)(int x, int y);         /* left click inside the client area  */
    void (*close)(void);                 /* optional cleanup                   */
    void (*focus)(int on);               /* window gained / lost focus         */
    void (*wheel)(int dy);               /* mouse wheel over the client area   */
    void *priv;                           /* optional per-app context          */
    const char *(*drag)(int x, int y);    /* file dragged from this app, or 0  */
} app_t;

#define APP_MAX 28

void app_register(const app_t *a);
int  app_count(void);
const app_t *app_at(int index);
int  app_index(const char *id);
int  app_unregister(const char *id);
void app_launch(const char *id);          /* implemented by the desktop      */
void app_editor_open(const char *path);
void installer_request(const char *path); /* only path to install apps */
void installer_drop(const char *path);    /* drag/drop entry into AppInstaller */   /* load a file and show the editor */

/* built-in applications */
extern const app_t app_terminal;
extern const app_t app_files;
extern const app_t app_editor;
extern const app_t app_system;
extern const app_t app_about;
extern const app_t app_settings;
extern const app_t app_calc;
extern const app_t app_notes;
extern const app_t app_clock;
extern const app_t app_activity;
extern const app_t app_calendar;
extern const app_t app_mines;
extern const app_t app_paint;
extern const app_t app_photos;
extern const app_t app_notifications;
extern const app_t app_installer;
extern const app_t app_dev;
extern const app_t app_store;

/* CAS/installed apps bind their context while the WM calls draw/click. */
void  app_bind_priv(void *p);
void *app_current_priv(void);


/* widget helpers shared by apps (implemented in apps.c) */
void app_box(int x, int y, int w, int h, uint32_t fill, uint32_t border);
void app_hint(int x, int y, int w, const char *s);

/* toggle switch: returns 1 when clicked this frame */
int  app_switch(int x, int y, int on);
/* slider: returns 1 while the pointer is dragging inside */
int  app_slider(int x, int y, int w, int *value);
/* small colour swatch, returns 1 when clicked */
int  app_swatch(int x, int y, int r, uint32_t color, int selected);

/* rounded card used by panels */
void app_card(int x, int y, int w, int h, const char *label);
/* button: returns 1 when the pointer is inside (caller draws the hover state) */
void app_button(int x, int y, int w, int h, const char *label, int primary);
int  app_button_hover(int x, int y, int w, int h);
/* section header with the small blue rule */
void app_section(int x, int y, const char *s);
/* key/value row */
void app_kv(int x, int y, int w, const char *k, const char *v);

#endif
