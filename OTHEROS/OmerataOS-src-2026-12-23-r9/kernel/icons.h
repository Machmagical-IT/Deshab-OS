#ifndef ICONS_H
#define ICONS_H

/* Prerendered app icons. Each icon is painted at 4x into an offscreen surface
 * and box-downsampled, so the curved edges come out smooth instead of stair-
 * stepped.  Draw them at any size; the compositor resamples with coverage. */

#define ICON_LOGO     0
#define ICON_TERM     1
#define ICON_FILES    2
#define ICON_EDITOR   3
#define ICON_SYSTEM   4
#define ICON_ABOUT    5
#define ICON_FILE     6
#define ICON_FOLDER   7
#define ICON_SETTINGS 8
#define ICON_CALC     9
#define ICON_NOTES    10
#define ICON_LPAD     11
#define ICON_ACTIVITY 12
#define ICON_CLOCK    13
#define ICON_CALENDAR 14
#define ICON_MINES    15
#define ICON_PAINT    16
#define ICON_PHOTOS   17
#define ICON_BROWSER  18
#define ICON_BELL     19
#define ICON_N        20
#define ICON_STORE    20
#define ICON_COUNT    21

void icons_init(void);
void icon_draw(int id, int x, int y, int size);

void draw_logo_mark(int x, int y, int size, int dark);

#endif
