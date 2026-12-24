#ifndef CLIPBOARD_H
#define CLIPBOARD_H
#include "kstd.h"

/* System pasteboard: one current string plus a ring of recent ones.
   Mirrors NSPasteboard's job without owning any app's selection model. */

void clip_set(const char *text);
int  clip_get(char *out, int max);          /* returns length copied        */
int  clip_count(void);                       /* entries in history           */
int  clip_copy(int index);                   /* make index the newest        */
int  clip_history(int i, char *out, int max);/* 0 = newest                   */
void clip_clear(void);

#endif
