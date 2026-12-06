/* zts_save.h — public command/response contract for save.zts. */
#ifndef ZTS_SAVE_H
#define ZTS_SAVE_H

#include <stdint.h>

#define ZTS_SAVE_UUID "d4b7f6a2-39c1-4e8a-9f65-2b7c1d5e8a03"
#define ZTS_SAVE_NAME "save"
#define ZTS_SAVE_RESP_MAGIC 0x53415645u /* "SAVE" */
#define ZTS_SAVE_RESP_VERSION 1u
#define ZTS_SAVE_TEXT_MAX 4096u
#define ZTS_SAVE_INPUT_MAX 256u

typedef struct {
    uint32_t magic;
    uint32_t version;
    int32_t status;
    uint32_t length;
    uint32_t flags;
    uint32_t sequence;
    uint32_t reserved[4];
    char text[ZTS_SAVE_TEXT_MAX];
} zts_save_response;

/* zts_module_exec input points to a NUL-terminated command. The host service
 * passes the substring after '|' in srv.zts.execute("save|<command>").
 * output may be NULL; otherwise it must point to zts_save_response.
 */
#endif
