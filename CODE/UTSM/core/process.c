/* process.c — UTSM 进程上下文与 capability 表
 *
 * 表项使用 handle 索引；撤销只清空当前槽，不搬移末项，避免旧 handle
 * 在数组压缩后“复活”。capability 的认证标签由 capability.c 用 root key
 * 计算，本表只保存内核签发结果。
 */

#include <utsm/process.h>
#include <utsm/drr.h>
#include <utsm/arena.h>
#include <utsm/log.h>
#include <utsm/spinlock.h>
#include <utsm/segment.h>
#include <utsm/pckc.h>
#include <utsm/crypto.h>

#define UTSM_PROCESS_KERNEL_SLOT 0u
#define UTSM_PROCESS_NONE_SLOT   0xFFFFFFFFu

static utsm_process_context g_process_table[UTSM_MAX_PROCESSES];
static u32 g_process_count;
static utsm_spinlock g_process_lock;

u64 utsm_process_lock_irqsave(void) {
    u64 flags;
    utsm_spin_lock_irqsave(&g_process_lock, &flags);
    return flags;
}

void utsm_process_unlock_irqrestore(u64 flags) {
    utsm_spin_unlock_irqrestore(&g_process_lock, flags);
}

static void process_init_fields(utsm_process_context *p, u32 slot, u64 seed, u32 flags) {
    for (u32 i = 0; i < sizeof(*p) / sizeof(u64); i++) {
        ((u64 *)p)[i] = 0;
    }
    p->process_slot = slot;
    p->process_uuid = uuid_make_test(seed ? seed : (u64)(slot + 1));
    p->crypto_epoch = 1;
    p->recovery_generation = drr_recovery_generation();
    p->capability_count = 0;
    p->flags = flags;
    p->state = UTSM_PROC_ACTIVE;
    p->hot_segment_slot = 0;
    p->drr_recovery_gen = drr_recovery_generation();
    p->crypto_ctx.crypto_epoch = 1;
    p->crypto_ctx.key_derivation_seed = seed ^ 0x9e3779b97f4a7c15ULL;
    p->crypto_ctx.pckc_hot_hint = 0;
    p->cap_table.count = 0;
    p->cap_table.generation = 1;
    p->task_refs = 0;
}

void utsm_process_init(void) {
    log_info("[UTSM] process table init");
    u64 flags = utsm_process_lock_irqsave();
    for (u32 i = 0; i < UTSM_MAX_PROCESSES; i++) {
        g_process_table[i].state = UTSM_PROC_UNUSED;
        g_process_table[i].process_slot = i;
        g_process_table[i].cap_table.count = 0;
        g_process_table[i].cap_table.generation = 0;
        g_process_table[i].task_refs = 0;
    }
    g_process_count = 0;
    utsm_process_unlock_irqrestore(flags);
}

/* 仅初始化调用方提供的模板；未登记进 g_process_table 的对象不能签发能力。 */
void utsm_process_create_test(utsm_process_context *process, u64 seed) {
    if (!process) return;
    process_init_fields(process, UTSM_PROCESS_NONE_SLOT, seed, UTSM_PROC_F_KERNEL);
}

static utsm_process_context *process_alloc_locked(u64 seed, u32 flags) {
    /* slot 0 永久保留给 NO_PROCESS 内核上下文。 */
    for (u32 i = (flags & UTSM_PROC_F_BOOTSTRAP) ? 0 : 1; i < UTSM_MAX_PROCESSES; i++) {
        if (g_process_table[i].state == UTSM_PROC_UNUSED) {
            utsm_process_context *p = &g_process_table[i];
            process_init_fields(p, i, seed + i, flags);
            g_process_count++;
            return p;
        }
    }
    return NULL;
}

utsm_process_context *utsm_process_alloc(void) {
    u64 flags = utsm_process_lock_irqsave();
    utsm_process_context *p = process_alloc_locked(0, 0);
    utsm_process_unlock_irqrestore(flags);
    return p;
}

utsm_process_context *utsm_process_alloc_kernel(u64 seed) {
    u64 flags = utsm_process_lock_irqsave();
    utsm_process_context *p = &g_process_table[UTSM_PROCESS_KERNEL_SLOT];
    if (p->state == UTSM_PROC_UNUSED) {
        p = process_alloc_locked(seed, UTSM_PROC_F_BOOTSTRAP | UTSM_PROC_F_KERNEL);
    }
    utsm_process_unlock_irqrestore(flags);
    return p;
}

static void revoke_all_locked(utsm_process_context *process) {
    for (u32 i = 0; i < UTSM_MAX_CAPABILITIES; i++) {
        process->cap_table.handles[i] = 0;
        process->cap_table.caps[i] = (utsm_capability){0};
    }
    process->cap_table.count = 0;
    process->capability_count = 0;
    process->cap_table.generation++;
}

void utsm_process_free(utsm_process_context *process) {
    if (!process) return;
    u64 flags = utsm_process_lock_irqsave();
    uuid128_t owner = process->process_uuid;
    u64 new_epoch = process->crypto_epoch + 1;
    int registered = process->process_slot < UTSM_MAX_PROCESSES &&
                     &g_process_table[process->process_slot] == process;
    if (registered) {
        revoke_all_locked(process);
        process->crypto_epoch = new_epoch;
        process->crypto_ctx.crypto_epoch = new_epoch;
        process->crypto_ctx.pckc_hot_hint = 0;
        process->hot_segment_slot = 0;
        process->state = UTSM_PROC_UNUSED;
        process->task_refs = 0;
        if (g_process_count > 0) g_process_count--;
    }
    utsm_process_unlock_irqrestore(flags);
    if (!registered) return;
    for (u32 slot = 0; slot < UTSM_MAX_SEGMENTS; slot++) {
        utsm_segment_desc *d = utsm_get_segment(slot);
        if (!d || d->state == UTSM_SEG_FREE ||
            !uuid_equal(d->owner_process_uuid, owner)) continue;
        utsm_pckc_invalidate_slot(slot);
    }
}

utsm_process_context *utsm_process_get(u32 slot) {
    if (slot >= UTSM_MAX_PROCESSES) return NULL;
    return &g_process_table[slot];
}

int utsm_process_task_acquire(u32 process_slot) {
    if (process_slot == UTSM_PROCESS_NONE_SLOT) return 0; /* 共享内核上下文 */
    if (process_slot >= UTSM_MAX_PROCESSES) return UTSM_ERR_INVALID;
    u64 flags = utsm_process_lock_irqsave();
    utsm_process_context *p = &g_process_table[process_slot];
    int rc = UTSM_OK;
    if (p->state != UTSM_PROC_ACTIVE) {
        rc = UTSM_ERR_STATE;
    } else if (p->task_refs == 0xFFFFFFFFu) {
        rc = UTSM_ERR_NO_MEMORY;
    } else {
        p->task_refs++;
    }
    utsm_process_unlock_irqrestore(flags);
    return rc;
}

int utsm_process_task_release(u32 process_slot) {
    if (process_slot == UTSM_PROCESS_NONE_SLOT) return UTSM_OK;
    if (process_slot >= UTSM_MAX_PROCESSES) return UTSM_ERR_INVALID;
    u64 flags = utsm_process_lock_irqsave();
    utsm_process_context *p = &g_process_table[process_slot];
    if (p->state == UTSM_PROC_UNUSED || p->task_refs == 0) {
        utsm_process_unlock_irqrestore(flags);
        return UTSM_ERR_STATE;
    }
    p->task_refs--;
    int last = (p->task_refs == 0);
    uuid128_t owner = p->process_uuid;
    u64 new_epoch = p->crypto_epoch + 1;
    if (last) {
        revoke_all_locked(p);
        p->crypto_epoch = new_epoch;
        p->crypto_ctx.crypto_epoch = p->crypto_epoch;
        p->crypto_ctx.pckc_hot_hint = 0;
        p->hot_segment_slot = 0;
    }
    utsm_process_unlock_irqrestore(flags);

    if (last) {
        /* 低频退出路径只擦除该进程各段的共享 PCKC 条目，不轮换段
         * key_epoch/tweak：段密文与 DRR 快照仍可用于 recovery/rollback。
         * 授权表已全部撤销，重新授权由内核显式执行。 */
        for (u32 slot = 0; slot < UTSM_MAX_SEGMENTS; slot++) {
            utsm_segment_desc *d = utsm_get_segment(slot);
            if (!d || d->state == UTSM_SEG_FREE ||
                !uuid_equal(d->owner_process_uuid, owner)) continue;
            utsm_pckc_invalidate_slot(slot);
        }
    }
    return UTSM_OK;
}

/* ---- Capability 操作（调用方必须持有进程锁的内部版本） ---- */
utsm_capability *utsm_process_find_cap(utsm_process_context *process, u64 handle) {
    if (!process || handle == 0) return NULL;
    for (u32 i = 0; i < UTSM_MAX_CAPABILITIES; i++) {
        if (process->cap_table.handles[i] == handle) {
            return &process->cap_table.caps[i];
        }
    }
    return NULL;
}

utsm_capability *utsm_process_get_cap(utsm_process_context *process, u32 cap_index) {
    if (!process || cap_index >= UTSM_MAX_CAPABILITIES) return NULL;
    if (process->cap_table.handles[cap_index] == 0) return NULL;
    return &process->cap_table.caps[cap_index];
}

int utsm_process_revoke_cap(utsm_process_context *process, u64 handle) {
    if (!process || handle == 0) return UTSM_ERR_INVALID;
    u64 flags = utsm_process_lock_irqsave();
    int rc = UTSM_ERR_INVALID;
    for (u32 i = 0; i < UTSM_MAX_CAPABILITIES; i++) {
        if (process->cap_table.handles[i] == handle) {
            process->cap_table.handles[i] = 0;
            process->cap_table.caps[i] = (utsm_capability){0};
            if (process->cap_table.count > 0) process->cap_table.count--;
            process->capability_count = process->cap_table.count;
            process->cap_table.generation++;
            rc = UTSM_OK;
            break;
        }
    }
    utsm_process_unlock_irqrestore(flags);
    return rc;
}

/* capability.c 提供签名；grant 在持锁状态下调用，不重复取锁。 */
int utsm_cap_sign_locked(utsm_process_context *process, utsm_capability *cap);

int utsm_process_grant_cap(utsm_process_context *process, utsm_capability cap,
                           utsm_capability *out_cap) {
    if (!process || !out_cap || process->process_slot >= UTSM_MAX_PROCESSES ||
        &g_process_table[process->process_slot] != process) {
        return UTSM_ERR_INVALID;
    }

    u64 flags = utsm_process_lock_irqsave();
    int rc = UTSM_ERR_NO_MEMORY;
    if (process->state != UTSM_PROC_ACTIVE) {
        rc = UTSM_ERR_STATE;
        goto out;
    }
    u32 idx = UTSM_MAX_CAPABILITIES;
    for (u32 i = 0; i < UTSM_MAX_CAPABILITIES; i++) {
        if (process->cap_table.handles[i] == 0) { idx = i; break; }
    }
    if (idx == UTSM_MAX_CAPABILITIES) goto out;

    cap.owner_process_slot = process->process_slot;
    cap.reserved0 = 0;
    cap.handle = 0;
    rc = utsm_cap_sign_locked(process, &cap);
    if (rc != UTSM_OK) goto out;

    process->cap_table.handles[idx] = cap.handle;
    process->cap_table.caps[idx] = cap;
    process->cap_table.count++;
    process->capability_count = process->cap_table.count;
    process->cap_table.generation++;
    *out_cap = cap;
    rc = UTSM_OK;

out:
    utsm_process_unlock_irqrestore(flags);
    return rc;
}

/* ---- Crypto context 操作 ---- */
void utsm_process_advance_epoch(utsm_process_context *process) {
    if (!process) return;
    u64 flags = utsm_process_lock_irqsave();
    process->crypto_epoch++;
    process->crypto_ctx.crypto_epoch = process->crypto_epoch;
    process->crypto_ctx.pckc_hot_hint = 0;
    process->hot_segment_slot = 0;
    utsm_process_unlock_irqrestore(flags);
}
