#ifndef SNAPSHOT_H
#define SNAPSHOT_H
#include "kstd.h"

/* Lightweight Time Machine: /home is copied into /backup/snapN, and any
   snapshot can be copied back over the live tree.  Copies are shallow
   (3 levels, 1 MiB per file) because the ext4 writer is still a simple one. */

#define SNAP_NAME_MAX 16

int  snap_create(char *name_out, int cap);              /* >=1 index, <0 err */
int  snap_count(void);
int  snap_list(char *names, int max_names, int stride); /* fills names[][]   */
int  snap_restore(const char *name);
const char *snap_root(void);

#endif
