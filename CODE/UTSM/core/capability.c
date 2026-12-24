#include <utsm/capability.h>
#include <utsm/segment.h>
#include <utsm/process.h>
#include <utsm/sched.h>
#include <utsm/sched_ext.h>
#include <utsm/crypto.h>
#include <utsm/blake2b.h>
#include <utsm/drr.h>

#define CAP_DOMAIN_SIZE 80
#define CAP_KERNEL_SLOT 0u
#define CAP_NO_PROCESS  0xFFFFFFFFu
#define CAP_SELFTEST_OVERRIDE_NONE       0xFFFFFFFFu
#define CAP_SELFTEST_OVERRIDE_NO_PROCESS 0xFFFFFFFEu

static u32 g_selftest_owner = CAP_SELFTEST_OVERRIDE_NONE;
static u64 g_handle_counter;

/* handle 需要不可预测；即使没有 RDRAND，也不能仅靠递增计数让伪造更容易。
 * auth_tag 才是最终判据，handle 只负责索引与防止偶然重用。 */
static int cap_have_rdrand(void) {
    u32 a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(1u), "c"(0u));
    return (int)((c >> 30) & 1u);
}

static u64 cap_random_handle(void) {
    u64 v = 0;
    u8 ok = 0;
    if (cap_have_rdrand()) {
        for (u32 i = 0; i < 8 && !ok; i++) {
            __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok) :: "cc");
        }
    }
    if (!ok) {
        v = drr_get_root_key()[2] ^ (++g_handle_counter * 0x9e3779b97f4a7c15ULL);
    }
    v &= 0x7fffffffffffffffULL;
    if (v == 0) v = ++g_handle_counter;
    return v;
}

static void cap_make_tag(const utsm_capability *cap, u64 tag[1]) {
    u8 root_le[32];
    u8 data[CAP_DOMAIN_SIZE];
    u8 digest[32];
    const u64 *root = drr_get_root_key();

    for (int i = 0; i < 4; i++) utsm_store64_le(root_le + 8 * i, root[i]);
    utsm_store64_le(data + 0, 0x4342415455535455ULL); /* UTSUTABC */
    utsm_store32_le(data + 8, cap->segment_slot);
    utsm_store32_le(data + 12, cap->generation);
    utsm_store32_le(data + 16, cap->rights);
    utsm_store32_le(data + 20, cap->epoch);
    utsm_store32_le(data + 24, cap->owner_process_slot);
    utsm_store32_le(data + 28, cap->reserved0);
    utsm_store64_le(data + 32, cap->handle);
    utsm_store64_le(data + 40, cap->uuid_digest);
    /* 其余字节留作后续 ABI 扩展，必须保持确定的零值。 */
    for (u32 i = 48; i < sizeof(data); i++) data[i] = 0;

    utsm_blake2b(data, sizeof(data), root_le, sizeof(root_le), digest, sizeof(digest));
    *tag = utsm_load64_le(digest);
}

int utsm_cap_sign_locked(utsm_process_context *process, utsm_capability *cap) {
    if (!process || !cap) return UTSM_ERR_INVALID;
    cap->owner_process_slot = process->process_slot;
    if (cap->handle == 0) cap->handle = cap_random_handle();
    cap_make_tag(cap, &cap->auth_tag);
    return UTSM_OK;
}

static u32 cap_current_owner(void) {
    if (g_selftest_owner == CAP_SELFTEST_OVERRIDE_NO_PROCESS)
        return CAP_NO_PROCESS;
    if (g_selftest_owner != CAP_SELFTEST_OVERRIDE_NONE)
        return g_selftest_owner;
    u32 task = utsm_sched_current_slot();
    if (task == UTSM_SCHED_INVALID_SLOT) return CAP_KERNEL_SLOT;
    extern utsm_sched_tcb *utsm_sched_current_tcb_for_security(void);
    utsm_sched_tcb *t = utsm_sched_current_tcb_for_security();
    if (!t) return CAP_KERNEL_SLOT;
    return t->process_slot == CAP_NO_PROCESS ? CAP_KERNEL_SLOT : t->process_slot;
}

void utsm_cap_selftest_set_owner(u32 process_slot) {
    g_selftest_owner = process_slot;
}

void utsm_cap_selftest_clear_owner(void) {
    g_selftest_owner = CAP_SELFTEST_OVERRIDE_NONE;
}

int utsm_cap_selftest_sign(utsm_capability *cap) {
    if (!cap) return UTSM_ERR_INVALID;
    u32 owner = cap_current_owner();
    utsm_process_context *p = utsm_process_get(owner);
    if (!p || p->state != UTSM_PROC_ACTIVE) return UTSM_ERR_ACCESS;
    u64 flags = utsm_process_lock_irqsave();
    int rc = UTSM_ERR_ACCESS;
    if (utsm_process_find_cap(p, cap->handle)) rc = utsm_cap_sign_locked(p, cap);
    utsm_process_unlock_irqrestore(flags);
    return rc;
}

/* 调用方不得持进程锁；本函数短暂关中断并与 revoke/free 互斥。
 * out_desc 只在所有检查通过后写入，避免失败路径泄露段指针。 */
int utsm_cap_validate(utsm_capability cap, u32 required_rights, u64 offset, u64 len,
                      utsm_segment_desc **out_desc) {
    if (!out_desc) return UTSM_ERR_INVALID;
    *out_desc = 0;

    u32 owner = cap_current_owner();
    if (cap.owner_process_slot != owner) return UTSM_ERR_ACCESS;

    utsm_process_context *process = utsm_process_get(owner);
    if (!process || process->state != UTSM_PROC_ACTIVE) return UTSM_ERR_ACCESS;

    u64 flags = utsm_process_lock_irqsave();
    utsm_capability *stored = utsm_process_find_cap(process, cap.handle);
    if (!stored) {
        utsm_process_unlock_irqrestore(flags);
        return UTSM_ERR_ACCESS;
    }

    u64 expected_tag;
    cap_make_tag(&cap, &expected_tag);
    if (expected_tag != cap.auth_tag) {
        utsm_process_unlock_irqrestore(flags);
        return UTSM_ERR_ACCESS;
    }
    /* 字段必须与当前表项一致；只有 epoch 可使用已签名旧副本。 */
    if (stored->auth_tag == 0 || stored->rights != cap.rights ||
        stored->segment_slot != cap.segment_slot || stored->uuid_digest != cap.uuid_digest ||
        stored->handle != cap.handle || stored->owner_process_slot != cap.owner_process_slot) {
        utsm_process_unlock_irqrestore(flags);
        return UTSM_ERR_ACCESS;
    }

    utsm_segment_desc *desc = utsm_get_segment(cap.segment_slot);
    if (!desc) {
        utsm_process_unlock_irqrestore(flags);
        return UTSM_ERR_INVALID;
    }
    int rc = UTSM_OK;
    if (desc->state == UTSM_SEG_POISONED) rc = UTSM_ERR_POISONED;
    else if (desc->state != UTSM_SEG_ACTIVE) rc = UTSM_ERR_STATE;
    else if (desc->generation != cap.generation) rc = UTSM_ERR_STALE_CAP;
    else if ((cap.rights & required_rights) != required_rights) rc = UTSM_ERR_ACCESS;
    else if ((u32)desc->key_epoch != cap.epoch) rc = UTSM_ERR_EPOCH;
    else if (offset > desc->cipher_length || len > desc->cipher_length ||
             offset + len > desc->cipher_length) rc = UTSM_ERR_BOUNDS;

    if (rc == UTSM_OK) *out_desc = desc;
    utsm_process_unlock_irqrestore(flags);
    return rc;
}

/* slow path 只能刷新“除 epoch 外均与活动表项一致”的旧句柄。
 * 刷新同步更新内核表，避免返回的新 cap 与表项不一致。 */
int utsm_cap_refresh_epoch(utsm_capability stale, utsm_capability *out_cap) {
    if (!out_cap) return UTSM_ERR_INVALID;
    u32 owner = cap_current_owner();
    if (stale.owner_process_slot != owner) return UTSM_ERR_ACCESS;
    utsm_process_context *process = utsm_process_get(owner);
    if (!process || process->state != UTSM_PROC_ACTIVE) return UTSM_ERR_ACCESS;

    u64 flags = utsm_process_lock_irqsave();
    utsm_capability *stored = utsm_process_find_cap(process, stale.handle);
    if (!stored) {
        utsm_process_unlock_irqrestore(flags);
        return UTSM_ERR_ACCESS;
    }
    u64 expected_tag;
    cap_make_tag(&stale, &expected_tag);
    utsm_segment_desc *desc = utsm_get_segment(stale.segment_slot);
    if (expected_tag != stale.auth_tag ||
        stored->rights != stale.rights || stored->generation != stale.generation ||
        stored->segment_slot != stale.segment_slot || stored->uuid_digest != stale.uuid_digest ||
        !desc || desc->state != UTSM_SEG_ACTIVE || desc->generation != stale.generation) {
        utsm_process_unlock_irqrestore(flags);
        return UTSM_ERR_STALE_CAP;
    }

    stale.epoch = (u32)desc->key_epoch;
    int rc = utsm_cap_sign_locked(process, &stale);
    if (rc == UTSM_OK) {
        *stored = stale;
        *out_cap = stale;
    }
    utsm_process_unlock_irqrestore(flags);
    return rc;
}
