#ifndef UTSM_CAPABILITY_H
#define UTSM_CAPABILITY_H

#include <utsm/types.h>
#include <utsm/status.h>

#define UTSM_RIGHT_READ  (1U << 0)
#define UTSM_RIGHT_WRITE (1U << 1)
#define UTSM_RIGHT_EXEC  (1U << 2)
#define UTSM_RIGHT_SHARE (1U << 3)
#define UTSM_RIGHT_DMA   (1U << 4)

struct utsm_segment_desc;

typedef struct {
    u32 segment_slot;
    u32 generation;
    u32 rights;
    u32 epoch;
    u32 owner_process_slot;   /* 签发时绑定；跨进程使用一律拒绝 */
    u32 reserved0;
    u64 handle;               /* 进程表内唯一句柄，不可由调用方伪造 */
    u64 uuid_digest;
    u64 auth_tag;             /* keyed BLAKE2b，覆盖除 tag 外全部字段 */
} utsm_capability;

int utsm_cap_validate(utsm_capability cap, u32 required_rights, u64 offset, u64 len, struct utsm_segment_desc **out_desc);

/* 仅供 UTRW slow path：确认表项与其余身份字段后刷新 epoch 并重新签发。 */
int utsm_cap_refresh_epoch(utsm_capability stale, utsm_capability *out_cap);

/* 仅供内核自测切换“当前进程”；不得加入 DKM/kernel_api 导出表。 */
void utsm_cap_selftest_set_owner(u32 process_slot);
void utsm_cap_selftest_clear_owner(void);
int utsm_cap_selftest_sign(utsm_capability *cap); /* 构造合法但过期的测试副本 */

#endif
