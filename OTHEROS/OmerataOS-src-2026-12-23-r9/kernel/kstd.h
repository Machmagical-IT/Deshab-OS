#ifndef KSTD_H
#define KSTD_H

typedef unsigned char       uint8_t;
typedef unsigned short      uint16_t;
typedef unsigned int        uint32_t;
typedef unsigned long long  uint64_t;
typedef signed char         int8_t;
typedef short               int16_t;
typedef int                 int32_t;
typedef long long           int64_t;
typedef uint32_t            size_t;

#define NULL ((void*)0)

static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint8_t inb(uint16_t port)
{
    uint8_t v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void outw(uint16_t port, uint16_t val)
{
    __asm__ volatile ("outw %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint16_t inw(uint16_t port)
{
    uint16_t v;
    __asm__ volatile ("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void outl(uint16_t port, uint32_t val)
{
    __asm__ volatile ("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint32_t inl(uint16_t port)
{
    uint32_t v;
    __asm__ volatile ("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void io_wait(void) { outb(0x80, 0); }
static inline void cli(void) { __asm__ volatile ("cli"); }
static inline void sti(void) { __asm__ volatile ("sti"); }
static inline void hlt(void) { __asm__ volatile ("hlt"); }

void  *memset(void *dst, int c, size_t n);
void  *memcpy(void *dst, const void *src, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int    strcmp(const char *a, const char *b);
char  *strstr(const char *h, const char *n);
char  *strcpy(char *d, const char *s);
char  *strcat(char *d, const char *s);
int    strncmp(const char *a, const char *b, size_t n);
char  *strcpy(char *dst, const char *src);
char  *strncpy(char *dst, const char *src, size_t n);
int    atoi(const char *s);

void   serial_init(void);
void   klog(const char *fmt, ...);
void   ksnprintf(char *out, size_t cap, const char *fmt, ...);
void   kpanic(const char *msg);

void  *kmalloc(size_t size);
void   heap_init(uint32_t ram_bytes);
void   kfree(void *p);
uint32_t heap_used_bytes(void);
uint32_t heap_capacity_bytes(void);
uint32_t heap_arena2_base_bytes(void);
uint32_t heap_arena2_bytes(void);

/* r7 heap guard: every block carries an 8-byte tail canary checked by kfree()
   and by heap_check(); freed payloads are poisoned with 0xDD. */
typedef struct {
    uint32_t arena1_bytes, arena1_used;
    uint32_t arena2_bytes, arena2_used;
    uint32_t blocks, used_blocks, free_blocks;
    uint32_t used_bytes, free_bytes;
    uint32_t free_list;                    /* nodes reachable from heap_free */
    uint32_t corrupt, guard_bad, list_bad; /* inconsistency counters          */
} heap_stats_t;
void     heap_stats(heap_stats_t *out);
int      heap_check(void);                 /* 0 = consistent, -1 = corruption */
uint32_t heap_block_size(void *p);         /* payload bytes of a live block, 0 if not */

#endif
