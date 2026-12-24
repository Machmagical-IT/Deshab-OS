#ifndef RUSTMOD_H
#define RUSTMOD_H
#include "kstd.h"

/* Rust no_std kernel module: kernel/rust/netcodec.rs (gzip / DEFLATE decoder) */
int  omerta_gunzip(const uint8_t *src, uint32_t slen, uint8_t *dst, uint32_t dcap, uint32_t *outlen);
const uint8_t *omerta_rust_version(uint32_t *len);
const uint8_t *omerta_rust_gzip_sample(uint32_t *len);
int  omerta_rust_selftest(void);

void rustmod_init(void);                  /* boot: print version + run self tests */
void rustmod_version(char *out, int cap); /* "omerta-inflate 1.0 (Rust no_std) / rustc X" */
int  rustmod_selftest(void);              /* 0 = both Rust and HTTP decode probes pass */
#endif
