#ifndef CPU_H
#define CPU_H
#include "kstd.h"

/* ------------------------------------------------------------- irq flags */
static inline uint32_t cpu_flags_save(void)
{
    uint32_t f;
    __asm__ volatile ("pushfl; popl %0" : "=r"(f) :: "memory");
    return f;
}
static inline void cpu_flags_restore(uint32_t f)
{
    if (f & 0x200) __asm__ volatile ("sti" ::: "memory");
    else           __asm__ volatile ("cli" ::: "memory");
}
static inline uint32_t cpu_irq_save(void)
{
    uint32_t f = cpu_flags_save();
    __asm__ volatile ("cli" ::: "memory");
    return f;
}

/* --------------------------------------------------------------- atomics */
static inline uint32_t atomic_xchg(volatile uint32_t *p, uint32_t v)
{
    __asm__ volatile ("xchgl %0, %1" : "+r"(v), "+m"(*p) :: "memory");
    return v;
}
static inline uint32_t atomic_add(volatile uint32_t *p, uint32_t v)
{
    __asm__ volatile ("lock; xaddl %0, %1" : "+r"(v), "+m"(*p) :: "memory");
    return v;                                  /* value before the add */
}
static inline uint32_t atomic_inc(volatile uint32_t *p) { return atomic_add(p, 1); }
static inline uint32_t atomic_load(volatile uint32_t *p) { return *p; }

static inline int atomic_cas(volatile uint32_t *p, uint32_t expected, uint32_t desire)
{
    uint32_t prev;
    __asm__ volatile ("lock; cmpxchgl %2, %1"
                      : "=a"(prev), "+m"(*p)
                      : "r"(desire), "0"(expected)
                      : "memory");
    return prev == expected;
}

/* -------------------------------------------------------------- spinlock */
typedef struct { volatile uint32_t v; } spin_t;
#define SPIN_INIT { 0 }

static inline void spin_lock(spin_t *l)
{
    while (atomic_xchg(&l->v, 1)) {
        while (l->v) __asm__ volatile ("pause");
    }
    __asm__ volatile ("lock; addl $0, 0(%%esp)" ::: "memory");
}
static inline void spin_unlock(spin_t *l)
{
    __asm__ volatile ("lock; addl $0, 0(%%esp)" ::: "memory");
    l->v = 0;
}
static inline int spin_trylock(spin_t *l)
{
    return atomic_xchg(&l->v, 1) == 0;
}

/* ------------------------------------------------------------------ cpuid */
static inline void cpu_id(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    __asm__ volatile ("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf));
}
static inline uint32_t cpu_index(void) { return 0; }   /* replaced by per-cpu state */
#endif
