#ifndef PKGSEC_H
#define PKGSEC_H
#include "kstd.h"

#define PKG_MAX         8192u
#define PKG_LEVEL_NONE  0
#define PKG_LEVEL_LEGACY 1   /* CRC32 only: detected but not trusted */
#define PKG_LEVEL_SHA   2    /* SHA-256 present but no publisher signature */
#define PKG_LEVEL_SIGNED 3   /* SHA-256 + built-in publisher HMAC */

#define PKG_CAP_UI      0x0001u
#define PKG_CAP_FS_READ 0x0002u
#define PKG_CAP_FS_WRITE 0x0004u
#define PKG_CAP_NET     0x0008u
#define PKG_CAP_INSTALL 0x0010u

typedef struct {
    int      level;
    int      valid;
    int      have_sha, have_sig, sig_ok;
    uint32_t size;
    uint32_t crc;
    uint8_t  digest[32];
    uint8_t  sig[32];
    uint32_t caps;
    char     id[24];
    char     signer[24];
    char     error[72];
} pkg_sec_t;

int  pkg_verify_file(const char *path, pkg_sec_t *out);
int  pkg_verify_text(const char *data, uint32_t len, pkg_sec_t *out);
int  pkg_build_signed(const char *body, uint32_t len, char *out, uint32_t cap,
                      char *msg, int mlen);
int  pkg_report_text(const pkg_sec_t *r, char *out, int cap);
int  pkg_bin_trusted(const char *path, const void *data, uint32_t len);
int  pkg_hex_ok(const char *s, int n);
void pkg_hex32(const uint8_t *d, char out[65]);

#endif
