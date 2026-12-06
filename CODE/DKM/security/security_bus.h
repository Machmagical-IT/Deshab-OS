/* security_bus.h — optional read-only security services for save.zts. */
#ifndef DESHAB_SECURITY_BUS_H
#define DESHAB_SECURITY_BUS_H

#include "sec_core.h"

#define SECURITY_STATUS_VERSION 1u
typedef struct {
    uint32_t version;
    uint32_t size;
    uint32_t flags;
    int32_t sign_state;        /* -1 failed, 0 unsigned/degraded, 1 enforced */
    uint32_t sign_entries;
    uint32_t sign_epoch;
    uint32_t sign_epoch_persist;
    uint32_t audit_count;
    uint64_t audit_sequence;
    uint32_t panic_fallback;   /* 仅在 PANIC_KNOWN 置位时有意义 */
    uint32_t entropy_flags;    /* SEC_ENTROPY_* 能力探测结果 */
    uint32_t reserved[6];
} security_status;

/* flags */
#define SEC_STATUS_ZTS_ENABLED      0x00000001u
#define SEC_STATUS_SIGN_REQUIRED    0x00000002u
#define SEC_STATUS_BYPASS_ACTIVE    0x00000004u
#define SEC_STATUS_LEGACY_ALLOWED   0x00000008u
#define SEC_STATUS_WEAK_ENTROPY     0x00000010u
#define SEC_STATUS_DEV_MODE         0x00000020u
#define SEC_STATUS_PANIC_KNOWN      0x00000040u
#define SEC_STATUS_CONFIG_KNOWN     0x00000080u

#endif
