#ifndef EXT4_H
#define EXT4_H
#include "kstd.h"

#define FS_TYPE_DIR   1
#define FS_TYPE_FILE  0
#define FS_TYPE_OTHER 2

typedef struct {
    char     name[32];
    uint8_t  type;
    uint32_t size;
    uint32_t inode;
} fs_dirent_t;

typedef struct {
    uint8_t  type;
    uint32_t inode;
    uint32_t size;
    uint32_t links;
    uint32_t mtime;
    uint16_t mode;          /* full ext4 i_mode: file type bits + rwxrwxrwx */
    uint16_t uid;
    uint16_t gid;
} fs_node_t;

typedef struct {
    int      mounted;
    uint32_t part_lba;
    uint32_t block_size;
    uint32_t blocks;
    uint32_t free_blocks;
    uint32_t inodes;
    uint32_t free_inodes;
    uint32_t inode_size;
    uint32_t groups;
    uint32_t desc_size;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    uint32_t first_data_block;
    uint32_t features_incompat;
    char     volume[17];
} fs_info_t;

int  fs_mount(uint32_t part_lba);
const fs_info_t *fs_info(void);

int  fs_stat(const char *path, fs_node_t *node);
int  fs_readfile(const char *path, void *buf, uint32_t max, uint32_t *out_size);
int  fs_listdir(const char *path, fs_dirent_t *ents, int max, int *count);
int  fs_path_isdir(const char *path);

/* writable API */
int  fs_writefile(const char *path, const void *data, uint32_t len);
int  fs_mkdir(const char *path);
int  fs_unlink(const char *path);
int  fs_chmod(const char *path, uint16_t perm);   /* perm = 0777 style bits */
void fs_set_root(int on);                          /* sudo switch            */
int  fs_format_counts(void);

#endif
