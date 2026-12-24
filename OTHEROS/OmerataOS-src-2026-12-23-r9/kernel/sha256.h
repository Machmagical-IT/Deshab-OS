#ifndef SHA256_H
#define SHA256_H
#include "kstd.h"

typedef struct {
    uint32_t h[8];
    uint64_t total;
    uint32_t used;
    uint8_t  buf[64];
} sha256_ctx_t;

void sha256_init(sha256_ctx_t *c);
void sha256_update(sha256_ctx_t *c, const void *data, uint32_t len);
void sha256_final(sha256_ctx_t *c, uint8_t out[32]);
void sha256(const void *data, uint32_t len, uint8_t out[32]);
void hmac_sha256(const void *key, uint32_t keylen,
                 const void *data, uint32_t len, uint8_t out[32]);

#endif
