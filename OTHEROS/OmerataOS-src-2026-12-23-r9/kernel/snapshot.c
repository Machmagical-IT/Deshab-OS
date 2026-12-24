#include "kstd.h"
#include "ext4.h"
#include "snapshot.h"

#define SNAP_ROOT   "/backup"
#define COPY_MAX_DEPTH 3
#define COPY_MAX_FILE  1048576u

const char *snap_root(void) { return SNAP_ROOT; }

static void join(char *out, int cap, const char *a, const char *b)
{
    int i = 0;
    while (a[i] && i < cap - 1) { out[i] = a[i]; i++; }
    if (i < cap - 1 && a[i - 1] != '/') out[i++] = '/';
    int k = 0;
    while (b[k] && i < cap - 1) { out[i++] = b[k++]; }
    out[i] = 0;
}

static int ensure_dir(const char *path)
{
    fs_node_t n;
    if (fs_stat(path, &n) == 0) return (n.type == FS_TYPE_DIR) ? 0 : -1;
    return (fs_mkdir(path) == 0) ? 0 : -1;
}

static int copy_file(const char *src, const char *dst, uint32_t size)
{
    if (size > COPY_MAX_FILE) return -1;
    uint8_t *buf = (uint8_t *)kmalloc(size + 1);
    if (!buf) return -1;
    uint32_t got = 0;
    int rc = fs_readfile(src, buf, size + 1, &got);
    if (rc == 0) rc = fs_writefile(dst, buf, got);
    kfree(buf);
    return rc;
}

static int copy_tree(const char *src, const char *dst, int depth)
{
    if (depth > COPY_MAX_DEPTH) return 0;
    if (ensure_dir(dst)) return -1;

    fs_dirent_t ents[32];
    int count = 0;
    if (fs_listdir(src, ents, 32, &count)) return -1;

    for (int i = 0; i < count; i++) {
        const char *n = ents[i].name;
        if (!n[0] || !strcmp(n, ".") || !strcmp(n, "..")) continue;
        if (depth == 0 && !strcmp(n, ".Trash")) continue;   /* bin stays out */
        char s[160], d[160];
        join(s, sizeof(s), src, n);
        join(d, sizeof(d), dst, n);
        if (ents[i].type == FS_TYPE_DIR) copy_tree(s, d, depth + 1);
        else copy_file(s, d, ents[i].size);
    }
    return 0;
}

static int scan_max(void)
{
    fs_dirent_t ents[32];
    int count = 0, max = 0;
    if (fs_listdir(SNAP_ROOT, ents, 32, &count)) return 0;
    for (int i = 0; i < count; i++) {
        const char *n = ents[i].name;
        if (strncmp(n, "snap", 4)) continue;
        int v = 0, k = 4;
        while (n[k] >= '0' && n[k] <= '9') { v = v * 10 + (n[k] - '0'); k++; }
        if (v > max) max = v;
    }
    return max;
}

int snap_create(char *name_out, int cap)
{
    if (ensure_dir(SNAP_ROOT)) return -1;
    int next = scan_max() + 1;
    char name[SNAP_NAME_MAX];
    ksnprintf(name, sizeof(name), "snap%d", next);
    char dir[160];
    join(dir, sizeof(dir), SNAP_ROOT, name);
    if (ensure_dir(dir)) return -2;

    char home[160];
    join(home, sizeof(home), dir, "home");
    if (copy_tree("/home", home, 0)) return -3;

    if (name_out && cap > 0) {
        int i = 0;
        while (name[i] && i < cap - 1) { name_out[i] = name[i]; i++; }
        name_out[i] = 0;
    }
    return next;
}

int snap_count(void)
{
    fs_dirent_t ents[32];
    int count = 0, n = 0;
    if (fs_listdir(SNAP_ROOT, ents, 32, &count)) return 0;
    for (int i = 0; i < count; i++)
        if (!strncmp(ents[i].name, "snap", 4)) n++;
    return n;
}

int snap_list(char *names, int max_names, int stride)
{
    fs_dirent_t ents[32];
    int count = 0, n = 0;
    if (fs_listdir(SNAP_ROOT, ents, 32, &count)) return 0;
    for (int i = 0; i < count && n < max_names; i++) {
        if (strncmp(ents[i].name, "snap", 4)) continue;
        char *dst = names + (int)n * stride;
        int k = 0;
        while (ents[i].name[k] && k < stride - 1) { dst[k] = ents[i].name[k]; k++; }
        dst[k] = 0;
        n++;
    }
    return n;
}

int snap_restore(const char *name)
{
    if (!name || !*name) return -1;
    if (strncmp(name, "snap", 4)) return -2;
    char dir[160];
    join(dir, sizeof(dir), SNAP_ROOT, name);
    fs_node_t n;
    if (fs_stat(dir, &n) || n.type != FS_TYPE_DIR) return -3;

    char home[160];
    join(home, sizeof(home), dir, "home");
    if (fs_stat(home, &n) || n.type != FS_TYPE_DIR) return -4;
    return copy_tree(home, "/home", 0);
}
