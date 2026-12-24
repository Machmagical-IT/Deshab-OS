#include <utsm/pckc.h>
#include <utsm/segment.h>
#include <utsm/config.h>
#include <utsm/spinlock.h>

/* 当前是全局共享缓存，不是真正 per-CPU 副本。锁保证 SMP 下查找、
 * 派生替换和密钥擦除不会并发操作同一槽位。 */
static utsm_pckc g_pckc;
static utsm_spinlock g_pckc_lock;

void utsm_pckc_init(void) {
    g_pckc.current_process_uuid = uuid_make_test(0);
    g_pckc.hit_count = 0;
    g_pckc.miss_count = 0;
    g_pckc.next_replace = 0;
    for (u32 i = 0; i < UTSM_MAX_PCKC_KEYS; i++) {
        g_pckc.entries[i].valid = false;
    }
}

int utsm_pckc_get_or_derive(u32 segment_slot, utsm_segment_desc *desc, utsm_key_material *out_key) {
    if (!desc || !out_key) return UTSM_ERR_INVALID;
    u64 flags;
    utsm_spin_lock_irqsave(&g_pckc_lock, &flags);
    int rc = UTSM_OK;
    for (u32 i = 0; i < UTSM_MAX_PCKC_KEYS; i++) {
        utsm_pckc_entry *entry = &g_pckc.entries[i];
        if (entry->valid && entry->segment_slot == segment_slot && entry->key_epoch == desc->key_epoch) {
            *out_key = entry->key;
            g_pckc.hit_count++;
            goto out;
        }
    }

    g_pckc.miss_count++;
    u32 idx = g_pckc.next_replace++ % UTSM_MAX_PCKC_KEYS;
    utsm_pckc_entry *entry = &g_pckc.entries[idx];
    entry->valid = false;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    entry->segment_slot = segment_slot;
    entry->key_epoch = desc->key_epoch;
    utsm_kdf_segment_key(desc->owner_process_uuid, desc->segment_uuid, desc->key_epoch, &entry->key);
    *out_key = entry->key;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    entry->valid = true;

out:
    utsm_spin_unlock_irqrestore(&g_pckc_lock, flags);
    return rc;
}

void utsm_pckc_invalidate_slot(u32 segment_slot) {
    u64 flags;
    utsm_spin_lock_irqsave(&g_pckc_lock, &flags);
    for (u32 i = 0; i < UTSM_MAX_PCKC_KEYS; i++) {
        utsm_pckc_entry *entry = &g_pckc.entries[i];
        if (entry->valid && entry->segment_slot == segment_slot) {
            entry->valid = false;
            entry->key = (utsm_key_material){ { 0, 0, 0, 0 } };  /* 擦除密钥材料 */
        }
    }
    utsm_spin_unlock_irqrestore(&g_pckc_lock, flags);
}
