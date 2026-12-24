#ifndef VFS_H
#define VFS_H
#include "kstd.h"
#include "ext4.h"

/* Synthetic file systems that live above ext4.  Each call returns
   1  = path belongs to a virtual fs and the request was satisfied,
  -1  = path looks virtual but the node does not exist,
   0  = not virtual, let ext4 handle it. */
int vfs_stat(const char *path, fs_node_t *node);
int vfs_read(const char *path, void *buf, uint32_t max, uint32_t *out_size);
int vfs_list(const char *path, fs_dirent_t *ents, int max, int *count);

#endif
