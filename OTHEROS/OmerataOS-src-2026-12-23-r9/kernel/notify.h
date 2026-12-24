#ifndef NOTIFY_H
#define NOTIFY_H
#include "kstd.h"

/* Notification API shared by built-in apps and external .app modules. */
void notify_init(void);
int  notify_post(const char *title, const char *body, int icon);
int  notify_count(void);
int  notify_get(int index, const char **title, const char **body,
                int *icon, uint32_t *age_ms);
void notify_tick(void);
void notify_draw(int sw, int sh);
int  notify_animating(void);

#endif
