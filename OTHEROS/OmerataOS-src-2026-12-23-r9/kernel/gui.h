#ifndef GUI_H
#define GUI_H
#include "kstd.h"
#include "app.h"

/* hooks the apps need from the window manager */
void gui_rebuild_bg(void);     /* wallpaper changed in Settings       */
void gui_invalidate(void);
void gui_add_app(const app_t *a);   /* dynamically installed CAS app */
int  gui_remove_app(const char *id); /* uninstall: close window + unregister */
int  gui_win_minimize(const char *id);
int  gui_win_close(const char *id);
int  gui_win_zoom(const char *id);
int  gui_win_state(const char *id);
int  gui_show_desktop(int on);
int  gui_mission_control(void);
int  gui_win_activate(const char *id);
int  gui_win_move(const char *id, int x, int y);
int  gui_win_resize(const char *id, int w, int h);
int  gui_win_center(const char *id);
int  gui_stage_manager(int on);
int  gui_stage_state(void);
int  gui_app_dock_visible(const char *id);
int  gui_app_dock_set(const char *id, int visible);
void gui_invalidate_after(void); /* repaint once more after this frame */
void gui_launch(const char *id);
int  gui_screen_h(void);       /* usable height above the dock         */
int  gui_dock_visible(void);

void gui_selection(const char *path, int is_dir);  /* current Finder selection */
void gui_quicklook(const char *path);              /* open the preview overlay   */

const char *gui_drag_file(void);
void gui_clear_drag_file(void);

#endif
