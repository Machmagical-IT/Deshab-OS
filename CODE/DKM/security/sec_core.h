/* sec_core.h — Deshab 凭据、审计与恢复快照的共享安全格式。
 *
 * 同时用于 freestanding DKM/ZTS 和主机侧测试。这里的原语只提供
 * 离线篡改检测/口令校验；Ring0 恶意代码可以直接读取内存中的密钥。
 */
#ifndef DESHAB_SEC_CORE_H
#define DESHAB_SEC_CORE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SEC_OK                 0
#define SEC_E01_ARG           -1
#define SEC_E02_BOUNDS        -2
#define SEC_E03_FORMAT        -3
#define SEC_E04_RANDOM        -4
#define SEC_E05_STATE         -5

#define CRED_E01_MAGIC      -101
#define CRED_E02_VERSION    -102
#define CRED_E03_KDF        -103
#define CRED_E04_ITERATIONS -104
#define CRED_E05_SALT       -105
#define CRED_E06_VERIFIER   -106
#define CRED_E07_PASSWORD   -107
#define CRED_E08_MIGRATE    -108

#define SAVE_E01_MAGIC      -201
#define SAVE_E02_VERSION    -202
#define SAVE_E03_LENGTH     -203
#define SAVE_E04_FLAGS      -204
#define SAVE_E05_PAYLOAD    -205
#define SAVE_E06_ENTRY      -206
#define SAVE_E07_DUPLICATE  -207
#define SAVE_E08_HASH       -208
#define SAVE_E09_AUTH       -209
#define SAVE_E10_SEQUENCE   -210
#define SAVE_E11_SLOT       -211
#define SAVE_E12_IO         -212

#define AUDIT_E01_FULL      -301

#define SEC_SALT_SIZE        16u
#define SEC_SHA256_SIZE      32u
#define SEC_CRED_VERIFIER_HEX 64u
#define SEC_PBKDF2_ITER_DEFAULT 10000u
#define SEC_PBKDF2_ITER_MIN     1000u
#define SEC_PBKDF2_ITER_MAX     100000u
#define SEC_USERCONF_CAP      1024u

#define SEC_ENTROPY_TSC      0x01u
#define SEC_ENTROPY_RDRAND   0x02u
#define SEC_ENTROPY_WEAK     0x04u

typedef struct {
    uint32_t state[8];
    uint64_t length;
    uint32_t curlen;
    uint8_t block[64];
} sec_sha256_ctx;

void sec_sha256_init(sec_sha256_ctx *ctx);
void sec_sha256_update(sec_sha256_ctx *ctx, const void *data, size_t len);
void sec_sha256_final(sec_sha256_ctx *ctx, uint8_t out[32]);
void sec_sha256(const void *data, size_t len, uint8_t out[32]);
void sec_hmac_sha256(const void *key, size_t key_len,
                     const void *data, size_t data_len, uint8_t out[32]);
void sec_hmac_sha256_two(const void *key, size_t key_len,
                         const void *a, size_t a_len,
                         const void *b, size_t b_len, uint8_t out[32]);
int sec_pbkdf2_sha256(const void *password, size_t password_len,
                      const void *salt, size_t salt_len,
                      uint32_t iterations, uint8_t out[32]);
int sec_consttime_eq(const void *a, const void *b, size_t len);
void sec_bzero(void *p, size_t len);
int sec_hex_decode(const char *hex, size_t chars, uint8_t *out, size_t out_cap);
void sec_hex_encode(const uint8_t *in, size_t len, char *out);
int sec_conf_value(const uint8_t *buf, size_t size, const char *key,
                   char *out, size_t out_cap);
int sec_conf_present(const uint8_t *buf, size_t size, const char *key);

/* 返回 SEC_ENTROPY_*；没有 RDRAND 时使用 TSC 抖动并置 WEAK。
 * 调用者必须把 WEAK 状态展示到安全基线。 */
uint32_t sec_random_salt(uint8_t salt[SEC_SALT_SIZE]);

/* 生成 V2 头部（含末尾换行），返回长度或负错误码。 */
int sec_cred_build_header(char *out, size_t cap,
                          const char *username,
                          const char *password, size_t password_len,
                          uint32_t iterations,
                          const uint8_t salt[SEC_SALT_SIZE],
                          uint32_t entropy_flags);

/* 验证完整 V2 USER.CONF。username 可空；非空时同时核对。 */
int sec_cred_verify_v2(const uint8_t *conf, size_t size,
                       const char *username,
                       const char *password, size_t password_len,
                       uint32_t *iterations_out);

/* 将已解密的 V1 文本迁移为 V2：保留 computer/username/偏好行，
 * 删除 passwordSha256 和旧版本头。返回新长度或负错误码。 */
int sec_cred_migrate_v1(const uint8_t *v1_plain, size_t v1_len,
                        const char *password, size_t password_len,
                        const uint8_t salt[SEC_SALT_SIZE],
                        uint32_t entropy_flags,
                        char *out, size_t out_cap);

#define SEC_SNAP_MAGIC_SIZE   8u
#define SEC_SNAP_HEADER_SIZE  128u
#define SEC_SNAP_MAX_SIZE     65536u
#define SEC_SNAP_MAX_FILES    2u
#define SEC_SNAP_ENTRY_HEADER 8u

#define SEC_SNAP_FLAG_AUTH    0x00000001u
#define SEC_SNAP_FLAG_KNOWN   0x00000001u

#define SEC_SNAP_FILE_USERCONF   1u
#define SEC_SNAP_FILE_FIRSTINIT  2u

/* 固定 128 字节头，所有多字节整数使用 little-endian。
 * auth_tag 计算时这 32 字节视为零；AAD 为除 auth_tag 外的头+载荷。 */
typedef struct __attribute__((packed)) {
    uint8_t  magic[8];          /* "DESSAV01" */
    uint16_t version;           /* 1 */
    uint16_t header_size;       /* 128 */
    uint32_t flags;
    uint64_t sequence;
    uint64_t created_ms;
    uint32_t iterations;
    uint32_t entry_count;
    uint32_t payload_len;
    uint32_t total_len;
    uint8_t  salt[SEC_SALT_SIZE];
    uint8_t  payload_sha256[32];
    uint8_t  auth_tag[32];
} sec_snap_header;

typedef struct {
    uint64_t sequence;
    uint64_t created_ms;
    uint32_t flags;
    uint32_t iterations;
    uint32_t entry_count;
    uint32_t payload_len;
    const uint8_t *entry_data[SEC_SNAP_MAX_FILES];
    uint32_t entry_len[SEC_SNAP_MAX_FILES];
    uint32_t entry_id[SEC_SNAP_MAX_FILES];
} sec_snap_info;

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t payload_len;
    uint32_t count;
    uint64_t sequence;
    uint64_t created_ms;
    uint32_t iterations;
    uint32_t flags;
    uint8_t salt[SEC_SALT_SIZE];
} sec_snap_builder;

int sec_snap_build_init(sec_snap_builder *b, void *buf, size_t cap,
                        uint64_t sequence, uint64_t created_ms,
                        const uint8_t salt[SEC_SALT_SIZE],
                        uint32_t iterations, int authenticated);
int sec_snap_add(sec_snap_builder *b, uint32_t file_id,
                 const void *data, uint32_t len);
int sec_snap_finish(sec_snap_builder *b,
                    const char *recovery_password, size_t password_len,
                    size_t *total_len_out);

int sec_snap_verify(const void *buf, size_t len,
                    const char *recovery_password, size_t password_len,
                    sec_snap_info *info_out);
int sec_snap_entry(const sec_snap_info *info, uint32_t file_id,
                   const uint8_t **data, uint32_t *len);

/* 返回 0=A, 1=B, 负值=无有效槽；相等序号时优先 B 的调用由上层决定。 */
int sec_snap_choose(const sec_snap_info *a, int a_valid,
                    const sec_snap_info *b, int b_valid);
/* 只有显式开发模式 + 显式不安全开关才允许跳过相应阶段。 */
int sec_bypass_allowed(int dev_mode, int allow_insecure_bypass, int skip_requested);

const char *sec_error_code(int err);

/* 固定审计事件；detail 必须是不含秘密的短文本。 */
#define SEC_AUDIT_DETAIL_MAX 48u
#define SEC_AUDIT_MAGIC 0x41554454u /* "AUDT" */
#define SEC_AUDIT_EVENT_AUTH_FAIL    1u
#define SEC_AUDIT_EVENT_AUTH_OK      2u
#define SEC_AUDIT_EVENT_BYPASS       3u
#define SEC_AUDIT_EVENT_SIGNATURE    4u
#define SEC_AUDIT_EVENT_BASELINE     5u
#define SEC_AUDIT_EVENT_SNAP_CREATE  6u
#define SEC_AUDIT_EVENT_SNAP_VERIFY  7u
#define SEC_AUDIT_EVENT_SNAP_RESTORE 8u
#define SEC_AUDIT_EVENT_CRED_MIGRATE 9u

typedef struct {
    uint32_t magic;
    uint32_t event_type;
    int32_t result;
    uint32_t severity; /* 0=info, 1=warn, 2=critical */
    uint64_t sequence;
    uint64_t timestamp_ms;
    char detail[SEC_AUDIT_DETAIL_MAX];
} sec_audit_event;

void sec_audit_init(uint64_t (*now_ms)(void));
int sec_audit_push(const sec_audit_event *event);
uint32_t sec_audit_count(void);
uint64_t sec_audit_sequence(void);
int sec_audit_recent(sec_audit_event *out, uint32_t max_events, uint32_t *count_out);

#ifdef __cplusplus
}
#endif
#endif
