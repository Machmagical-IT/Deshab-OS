/* deshab/malloc.h - malloc 家族（服务总线 srv.mm.* 后端）
 *
 * SDK 无 libc、无通用堆。本头封装 DKM heap 驱动经服务总线导出的内存服务，
 * 让模块能像用 libc 一样分配/释放：
 *
 *   srv.mm.alloc   void *(*)(u64 size)              必需
 *   srv.mm.free    void  (*)(void *ptr)             必需
 *   srv.mm.realloc void *(*)(void *ptr, u64 size)   可选
 *   srv.mm.calloc  void *(*)(u64 count, u64 size)   可选
 *   srv.mm.usable  u64   (*)(void *ptr)             可选
 *
 * 缺席策略（永不 panic）：
 *   - 未初始化 / alloc 或 free 缺席：分配类返回 NULL，dsb_free 为 no-op。
 *   - realloc / calloc 服务缺席：在 dsb_malloc/dsb_free 上手写实现
 *     （逐字节拷贝/清零，不依赖 libc）。
 *   - usable 服务缺席：dsb_malloc_usable_size 返回 0。
 *
 * header-only：每个编译单元持有自己的服务指针缓存，使用前需在该 TU 调用
 * 一次 dsb_mm_init()。
 *
 * 用法：
 *   const struct dkm_kernel_api *api = ...;
 *   if (dsb_mm_init(api) != 0) { ... }   // 无堆可用
 *   void *p = dsb_malloc(256);
 *   ...
 *   dsb_free(p);
 */
#ifndef DESHAB_MALLOC_H
#define DESHAB_MALLOC_H

#include "types.h"
#include "kernel_api.h"

typedef void *(*dsb_mm_alloc_fn)(u64 size);
typedef void  (*dsb_mm_free_fn)(void *ptr);
typedef void *(*dsb_mm_realloc_fn)(void *ptr, u64 size);
typedef void *(*dsb_mm_calloc_fn)(u64 count, u64 size);
typedef u64   (*dsb_mm_usable_fn)(void *ptr);

/* 本编译单元缓存的服务入口（零初始化；dsb_mm_init 前均为 NULL）。 */
static dsb_mm_alloc_fn   g_dsb_mm_alloc;
static dsb_mm_free_fn    g_dsb_mm_free;
static dsb_mm_realloc_fn g_dsb_mm_realloc;
static dsb_mm_calloc_fn  g_dsb_mm_calloc;
static dsb_mm_usable_fn  g_dsb_mm_usable;
static int               g_dsb_mm_ready;

/* 探测一个服务；缺席返回 NULL。bus 不可用时同样返回 NULL。 */
static inline void *
dsb_mm_probe(const struct dkm_kernel_api *api, const char *name)
{
    void *fn = NULL;

    if (api == NULL || api->bus == NULL || api->bus->probe == NULL)
        return NULL;
    if (api->bus->probe(name, &fn, NULL) != 0)
        return NULL;
    return fn;
}

/* 逐字节清零（无 libc）。 */
static inline void
dsb_mm_zero(void *dst, u64 n)
{
    u8 *d = (u8 *)dst;
    u64 i;

    for (i = 0; i < n; i++)
        d[i] = 0;
}

/* 逐字节拷贝（无 libc；源/目的不重叠）。 */
static inline void
dsb_mm_copy(void *dst, const void *src, u64 n)
{
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    u64 i;

    for (i = 0; i < n; i++)
        d[i] = s[i];
}

/* 探测并缓存内存服务。alloc+free 必需。
 * 返回 0 = 就绪；-1 = 缺必需服务（或 api/bus 不可用）。 */
static inline int
dsb_mm_init(const struct dkm_kernel_api *api)
{
    g_dsb_mm_alloc   = NULL;
    g_dsb_mm_free    = NULL;
    g_dsb_mm_realloc = NULL;
    g_dsb_mm_calloc  = NULL;
    g_dsb_mm_usable  = NULL;
    g_dsb_mm_ready   = 0;

    g_dsb_mm_alloc = (dsb_mm_alloc_fn)dsb_mm_probe(api, "srv.mm.alloc");
    g_dsb_mm_free  = (dsb_mm_free_fn)dsb_mm_probe(api, "srv.mm.free");
    if (g_dsb_mm_alloc == NULL || g_dsb_mm_free == NULL) {
        g_dsb_mm_alloc = NULL;
        g_dsb_mm_free  = NULL;
        return -1;
    }

    g_dsb_mm_realloc = (dsb_mm_realloc_fn)dsb_mm_probe(api, "srv.mm.realloc");
    g_dsb_mm_calloc  = (dsb_mm_calloc_fn)dsb_mm_probe(api, "srv.mm.calloc");
    g_dsb_mm_usable  = (dsb_mm_usable_fn)dsb_mm_probe(api, "srv.mm.usable");

    g_dsb_mm_ready = 1;
    return 0;
}

/* 分配 size 字节；服务缺席或 OOM 返回 NULL。 */
static inline void *
dsb_malloc(u64 size)
{
    if (g_dsb_mm_ready == 0 || g_dsb_mm_alloc == NULL)
        return NULL;
    return g_dsb_mm_alloc(size);
}

/* 释放 ptr；NULL、未初始化或服务缺席时 no-op。 */
static inline void
dsb_free(void *ptr)
{
    if (ptr == NULL || g_dsb_mm_ready == 0 || g_dsb_mm_free == NULL)
        return;
    g_dsb_mm_free(ptr);
}

/* ptr 可用容量；服务缺席返回 0。 */
static inline u64
dsb_malloc_usable_size(void *ptr)
{
    if (ptr == NULL || g_dsb_mm_ready == 0 || g_dsb_mm_usable == NULL)
        return 0u;
    return g_dsb_mm_usable(ptr);
}

/* 调整分配大小。优先用服务；缺席时 malloc+拷贝+free。
 * 旧块长度来自 usable 服务；若该服务也缺席则拷贝长度视为 0
 * （新块内容未定义，但不会越界读旧块）。 */
static inline void *
dsb_realloc(void *ptr, u64 size)
{
    u64 old;
    u64 n;
    void *fresh;

    if (g_dsb_mm_ready != 0 && g_dsb_mm_realloc != NULL)
        return g_dsb_mm_realloc(ptr, size);

    if (ptr == NULL)
        return dsb_malloc(size);
    if (size == 0u) {
        dsb_free(ptr);
        return NULL;
    }

    fresh = dsb_malloc(size);
    if (fresh == NULL)
        return NULL;

    old = dsb_malloc_usable_size(ptr);
    n = (old < size) ? old : size;
    if (n != 0u)
        dsb_mm_copy(fresh, ptr, n);
    dsb_free(ptr);
    return fresh;
}

/* 分配 count*size 字节并清零。优先用服务；缺席时本地实现。
 * 乘法溢出返回 NULL。 */
static inline void *
dsb_calloc(u64 count, u64 size)
{
    u64 total;
    void *p;

    if (g_dsb_mm_ready != 0 && g_dsb_mm_calloc != NULL)
        return g_dsb_mm_calloc(count, size);

    if (count != 0u && size > (u64)-1 / count)
        return NULL;

    total = count * size;
    p = dsb_malloc(total);
    if (p != NULL && total != 0u)
        dsb_mm_zero(p, total);
    return p;
}

#endif /* DESHAB_MALLOC_H */
