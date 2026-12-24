#include "kstd.h"
#include "ext4.h"
#include "posix.h"

/* Four read/write file descriptors backed by a 16 KiB heap window each. */
#define PFD_MAX 4
#define PFD_CAP 16384u

typedef struct {
    int used, writable, append;
    uint32_t size, pos;
    char path[224];
    uint8_t *buf;
} pfd_t;

static pfd_t pfds[PFD_MAX];
int errno;

static void pfd_init(void)
{
    static int once;
    if (once) return;
    once = 1;
    for (int i = 0; i < PFD_MAX; i++) pfds[i].buf = (uint8_t *)kmalloc(PFD_CAP);
}

static int pfd_alloc(void)
{
    pfd_init();
    for (int i = 0; i < PFD_MAX; i++) if (!pfds[i].used) return i;
    return -1;
}

int open(const char *path, int flags, ...)
{
    if (!path) { errno = EINVAL; return -1; }
    int i = pfd_alloc();
    if (i < 0) { errno = ENOMEM; return -1; }

    pfd_t *p = &pfds[i];
    uint32_t n = 0;
    int rd = fs_readfile(path, p->buf, PFD_CAP, &n);
    if (rd < 0 && !(flags & O_CREAT)) { errno = ENOENT; return -1; }
    if (n > PFD_CAP) { errno = ENOSPC; return -1; }

    for (uint32_t k = 0; k < 224; k++) {
        p->path[k] = path[k];
        if (!path[k]) break;
    }
    p->size = (flags & O_TRUNC) ? 0 : n;
    p->pos = (flags & O_APPEND) ? p->size : 0;
    p->writable = (flags & O_WRONLY) || (flags & O_RDWR);
    p->append = (flags & O_APPEND) != 0;
    p->used = 1;
    return i;
}

ssize_t read(int fd, void *buf, size_t count)
{
    if (fd < 0 || fd >= PFD_MAX || !pfds[fd].used || !buf) { errno = EBADF; return -1; }
    pfd_t *p = &pfds[fd];
    if (p->pos >= p->size) return 0;
    uint32_t n = p->size - p->pos;
    if (n > count) n = count;
    memcpy(buf, p->buf + p->pos, n);
    p->pos += n;
    return (ssize_t)n;
}

ssize_t write(int fd, const void *buf, size_t count)
{
    if (fd < 0 || fd >= PFD_MAX || !pfds[fd].used || !buf) { errno = EBADF; return -1; }
    pfd_t *p = &pfds[fd];
    if (!p->writable) { errno = EACCES; return -1; }
    if (p->append) p->pos = p->size;
    if (p->pos + count > PFD_CAP) { errno = ENOSPC; return -1; }
    memcpy(p->buf + p->pos, buf, count);
    p->pos += count;
    if (p->pos > p->size) p->size = p->pos;
    return (ssize_t)count;
}

off_t lseek(int fd, off_t off, int whence)
{
    if (fd < 0 || fd >= PFD_MAX || !pfds[fd].used) { errno = EBADF; return -1; }
    pfd_t *p = &pfds[fd];
    long base = whence == SEEK_SET ? 0 : (whence == SEEK_CUR ? (long)p->pos : (long)p->size);
    long np = base + off;
    if (np < 0 || np > (long)PFD_CAP) { errno = EINVAL; return -1; }
    p->pos = (uint32_t)np;
    return (off_t)np;
}

int close(int fd)
{
    if (fd < 0 || fd >= PFD_MAX || !pfds[fd].used) { errno = EBADF; return -1; }
    pfd_t *p = &pfds[fd];
    int rc = 0;
    if (p->writable) rc = fs_writefile(p->path, p->buf, p->size);
    p->used = 0;
    return rc < 0 ? -1 : 0;
}

int unlink(const char *path)
{
    int rc = fs_unlink(path);
    if (rc < 0) errno = ENOENT;
    return rc < 0 ? -1 : 0;
}
