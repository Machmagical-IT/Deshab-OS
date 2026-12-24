#ifndef UTSM_DMA_H
#define UTSM_DMA_H

#include <utsm/types.h>

typedef struct dkm_dma_buffer {
    void *virt;
    u64 phys;
    u64 size;
} dkm_dma_buffer;

typedef struct dkm_dma_api {
    int (*alloc_pages)(u64 page_count, u64 alignment, u64 max_phys, dkm_dma_buffer *out);
} dkm_dma_api;

void dma_init(void);
int dma_alloc_pages(u64 page_count, u64 alignment, u64 max_phys, dkm_dma_buffer *out);
/* 高内存（≥4G）分配：供 EPT 映射的 guest RAM 使用，失败返回 -2 不 panic。 */
int dma_alloc_high_pages(u64 page_count, u64 alignment, dkm_dma_buffer *out);
/* 非设备 DMA（EPT 页表、按需 guest RAM）：高内存优先，低 4G 后备。
 * 不得用于真实设备总线描述符/缓冲区。 */
int dma_alloc_guest_pages(u64 page_count, u64 alignment, dkm_dma_buffer *out);
const dkm_dma_api *dma_get_api(void);

#endif
