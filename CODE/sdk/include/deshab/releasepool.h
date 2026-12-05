/* deshab/releasepool.h - releasepool, on the Deshab heap.
 *
 * This is the original releasepool node-list algorithm, unchanged except for
 * the allocator binding: malloc/free -> dsb_malloc/dsb_free (the heap service).
 *
 *   - the pool handle is a sentinel node;
 *   - palloc() prepends an inline-data node;
 *   - reset_release_pool() frees the data nodes, keeps the sentinel;
 *   - delete_release_pool() frees everything.
 *
 * The scoped macros are kept verbatim:
 *
 *   POOL_BEGIN
 *     char *s = PALLOC(128);
 *     ...
 *   POOL_END            // or POOL_ABORT before an early exit; POOL_RESET to reuse
 *
 * REQUIREMENT: because dsb_malloc's probe cache is per translation unit, any TU
 * that uses this must first call dsb_mm_init(api) (see deshab/malloc.h).
 *
 * Ported from releasepool (Apache-2.0).
 */
#ifndef DESHAB_RELEASEPOOL_H
#define DESHAB_RELEASEPOOL_H

#include "types.h"
#include "malloc.h"

struct dsb_mem_node {
    struct dsb_mem_node *nxt;
    char memory[];
};

typedef struct dsb_mem_node *ReleasePool;

static inline ReleasePool
new_release_pool(void)
{
    ReleasePool pool = (ReleasePool)dsb_malloc(sizeof(struct dsb_mem_node));
    if (pool == NULL)
        return NULL;
    pool->nxt = NULL;
    return pool;
}

static inline void *
palloc(ReleasePool pool, u64 size)
{
    struct dsb_mem_node *node;

    if (pool == NULL)
        return NULL;
    if (size > ~(u64)0 - sizeof(struct dsb_mem_node))
        return NULL;
    node = (struct dsb_mem_node *)dsb_malloc(sizeof(struct dsb_mem_node) + size);
    if (node == NULL)
        return NULL;
    node->nxt = pool->nxt;
    pool->nxt = node;
    return (void *)node->memory;
}

static inline void *
aligned_palloc(ReleasePool pool, u64 size, u64 alignment)
{
    u64 mask;
    u64 extra;
    u64 total;
    struct dsb_mem_node *node;
    char *user;

    if (pool == NULL)
        return NULL;
    if (alignment == 0u || (alignment & (alignment - 1u)) != 0u)
        return NULL;

    extra = sizeof(struct dsb_mem_node) + (alignment - 1u);
    if (size > ~(u64)0 - extra)
        return NULL;
    total = extra + size;

    node = (struct dsb_mem_node *)dsb_malloc(total);
    if (node == NULL)
        return NULL;
    node->nxt = pool->nxt;
    pool->nxt = node;

    mask = alignment - 1u;
    user = (char *)(((u64)node->memory + mask) & ~mask);
    return (void *)user;
}

static inline void
reset_release_pool(ReleasePool pool)
{
    if (pool == NULL)
        return;
    while (pool->nxt != NULL) {
        struct dsb_mem_node *tmp = pool->nxt;
        pool->nxt = tmp->nxt;
        dsb_free(tmp);
    }
}

static inline void
delete_release_pool(ReleasePool pool)
{
    if (pool == NULL)
        return;
    while (pool->nxt != NULL) {
        struct dsb_mem_node *tmp = pool;
        pool = pool->nxt;
        dsb_free(tmp);
    }
    dsb_free(pool);
}

#define POOL_BEGIN { ReleasePool RELEASE_POOL = new_release_pool();
#define POOL_END delete_release_pool(RELEASE_POOL);}
#define POOL_ABORT do { delete_release_pool(RELEASE_POOL); RELEASE_POOL = NULL; } while (0)
#define POOL_RESET reset_release_pool(RELEASE_POOL)
#define PALLOC(SIZE) palloc(RELEASE_POOL, SIZE)
#define PALIGNED(SIZE, ALIGN) aligned_palloc(RELEASE_POOL, SIZE, ALIGN)

#endif /* DESHAB_RELEASEPOOL_H */
