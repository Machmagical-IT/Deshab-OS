#ifndef CAS_H
#define CAS_H
#include "kstd.h"

/* Omerata App Script: a small declarative package that the built-in installer
   validates and copies into /bin.  CAS apps never install themselves. */
int  cas_load(const char *path);                 /* register from /bin at boot */
int  cas_install(const char *src, char *msg, int mlen); /* installer-only      */
int  cas_uninstall(const char *id, char *msg, int mlen); /* remove /bin/<id>.copk */
int  cas_verify(const char *src, char *msg, int mlen);  /* CRC only, no write  */
int  cas_is_script(const char *path);
int  cas_scan_bin(void);
uint32_t cas_crc32(const void *data, uint32_t len);

/* Read-only manifest view used by storefronts; never installs or writes. */
typedef struct {
    char id[24], name[42], body[900], version[20], author[28], button[32];
    int icon, w, h;
    uint32_t crc;
} cas_meta_t;
int cas_meta_read(const char *src, cas_meta_t *out, char *msg, int mlen);

#endif
