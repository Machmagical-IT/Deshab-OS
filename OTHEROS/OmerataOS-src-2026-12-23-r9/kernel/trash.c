#include "kstd.h"
#include "ext4.h"
#include "trash.h"

#define TRASH_DIR "/home/.Trash"
#define TRASH_NAME_MAX 63

const char *trash_dir(void) { return TRASH_DIR; }

static const char *base_of(const char *p)
{
    const char *b = p;
    for (int i = 0; p[i]; i++) if (p[i] == '/') b = p + i + 1;
    return b;
}

static void join(char *out, int cap, const char *a, const char *b)
{
    int i = 0;
    while (a[i] && i < cap - 1) { out[i] = a[i]; i++; }
    if (i < cap - 1 && a[i - 1] != '/') out[i++] = '/';
    int k = 0;
    while (b[k] && i < cap - 1) { out[i++] = b[k++]; }
    out[i] = 0;
}

static int ensure_dir(void)
{
    fs_node_t n;
    if (fs_stat(TRASH_DIR, &n) == 0) return (n.type == FS_TYPE_DIR) ? 0 : -1;
    return (fs_mkdir(TRASH_DIR) == 0) ? 0 : -1;
}

/* pick /home/.Trash/name, or name-2, name-3 ... so an older copy survives */
static int free_slot(const char *base, char *dst, int cap)
{
    fs_node_t n;
    for (int k = 1; k < 100; k++) {
        if (k == 1) join(dst, cap, TRASH_DIR, base);
        else {
            char tmp[80];
            int i = 0;
            while (base[i] && i < 70) { tmp[i] = base[i]; i++; }
            tmp[i++] = '-';
            if (k >= 10) tmp[i++] = (char)('0' + k / 10);
            tmp[i++] = (char)('0' + k % 10);
            tmp[i] = 0;
            join(dst, cap, TRASH_DIR, tmp);
        }
        if (fs_stat(dst, &n)) return k;
    }
    return -1;
}

int trash_put(const char *path)
{
    if (!path || !*path) return -1;
    fs_node_t node;
    if (fs_stat(path, &node)) return -2;
    if (node.type == FS_TYPE_DIR) return -3;      /* no dir removal yet */
    if (ensure_dir()) return -4;

    char dst[160];
    if (free_slot(base_of(path), dst, sizeof(dst)) < 0) return -5;

    uint32_t cap = node.size + 1;
    if (cap > 2097152u) return -6;                /* keep the heap sane */
    uint8_t *buf = (uint8_t *)kmalloc(cap);
    if (!buf) return -7;
    uint32_t got = 0;
    int rc = fs_readfile(path, buf, cap, &got);
    if (rc == 0) rc = fs_writefile(dst, buf, got);
    if (rc == 0) rc = fs_unlink(path);
    kfree(buf);
    return rc;
}

int trash_count(void)
{
    fs_dirent_t ents[32];
    int count = 0;
    if (fs_listdir(TRASH_DIR, ents, 32, &count)) return 0;
    return count;
}

int trash_list(fs_dirent_t *ents, int max, int *count)
{
    return fs_listdir(TRASH_DIR, ents, max, count);
}

int trash_restore(const char *name, const char *dest)
{
    if (!name || !*name) return -1;
    char src[160];
    join(src, sizeof(src), TRASH_DIR, name);
    fs_node_t node;
    if (fs_stat(src, &node)) return -2;

    char dpath[160];
    if (dest && *dest) {
        if (dest[0] != '/') join(dpath, sizeof(dpath), "/home", dest);
        else {
            int i = 0;
            while (dest[i] && i < 159) { dpath[i] = dest[i]; i++; }
            dpath[i] = 0;
        }
    } else join(dpath, sizeof(dpath), "/home", name);

    uint32_t cap = node.size + 1;
    uint8_t *buf = (uint8_t *)kmalloc(cap);
    if (!buf) return -3;
    uint32_t got = 0;
    int rc = fs_readfile(src, buf, cap, &got);
    if (rc == 0) rc = fs_writefile(dpath, buf, got);
    if (rc == 0) fs_unlink(src);
    kfree(buf);
    return rc;
}

int trash_empty(void)
{
    fs_dirent_t ents[32];
    int count = 0, removed = 0;
    if (fs_listdir(TRASH_DIR, ents, 32, &count)) return -1;
    for (int i = 0; i < count; i++) {
        if (ents[i].type == FS_TYPE_DIR) continue;
        char p[160];
        join(p, sizeof(p), TRASH_DIR, ents[i].name);
        if (fs_unlink(p) == 0) removed++;
    }
    return removed;
}
