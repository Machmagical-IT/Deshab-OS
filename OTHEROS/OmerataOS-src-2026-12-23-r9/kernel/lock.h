#ifndef LOCK_H
#define LOCK_H
#include "kstd.h"
void lock_show(void);
int  lock_is_locked(void);
void lock_draw(int sw, int sh);
void lock_key(char c);
void lock_click(int x, int y);
#endif
