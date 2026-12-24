#ifndef UTSM_SHA256_H
#define UTSM_SHA256_H

#include <utsm/types.h>

#define UTSM_SHA256_DIGEST_SIZE 32

typedef struct {
    u32 state[8];
    u64 length;
    u32 curlen;
    u8 block[64];
} utsm_sha256_ctx;

void utsm_sha256_init(utsm_sha256_ctx *ctx);
void utsm_sha256_update(utsm_sha256_ctx *ctx, const void *data, usize len);
void utsm_sha256_final(utsm_sha256_ctx *ctx, u8 out[UTSM_SHA256_DIGEST_SIZE]);
void utsm_sha256(const void *data, usize len, u8 out[UTSM_SHA256_DIGEST_SIZE]);

#endif
