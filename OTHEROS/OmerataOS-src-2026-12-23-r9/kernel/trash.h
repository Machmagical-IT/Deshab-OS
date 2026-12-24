#ifndef TRASH_H
#define TRASH_H
#include "kstd.h"
#include "ext4.h"

/* Deletions land in /home/.Trash instead of vanishing, so rm is reversible
   the way the Finder's move-to-trash is.  Files only for now: the ext4
   driver has no directory removal yet. */

int trash_put(const char *path);                 /* 0 ok, <0 error        */
int trash_count(void);                           /* entries in the bin    */
int trash_list(fs_dirent_t *ents, int max, int *count);
int trash_restore(const char *name, const char *dest);  /* dest may be 0   */
int trash_empty(void);                           /* returns removed count */
const char *trash_dir(void);

#endif
