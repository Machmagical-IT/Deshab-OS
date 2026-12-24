#ifndef OMERATA_POSIX_H
#define OMERATA_POSIX_H

#include "kstd.h"

/* A deliberately small POSIX file API for Omerata apps.  It is not a
   libc and it is not a syscall ABI: the kernel links these functions
   directly (freestanding, ring 0).  The point is that app code can use
   open/read/write/lseek/close with POSIX naming and flags instead of the
   private fs_* helpers. */

typedef long ssize_t;
typedef long off_t;

#define O_RDONLY 0x000
#define O_WRONLY 0x001
#define O_RDWR   0x002
#define O_CREAT  0x040
#define O_TRUNC  0x200
#define O_APPEND 0x400

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define ENOENT 2
#define EBADF  9
#define ENOMEM 12
#define EACCES 13
#define EEXIST 17
#define ENOSPC 28
#define EINVAL 22

extern int errno;

int open(const char *path, int flags, ...);
ssize_t read(int fd, void *buf, size_t count);
ssize_t write(int fd, const void *buf, size_t count);
off_t lseek(int fd, off_t off, int whence);
int close(int fd);
int unlink(const char *path);

#endif
