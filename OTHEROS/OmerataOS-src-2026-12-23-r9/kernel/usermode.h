#ifndef USERMODE_H
#define USERMODE_H
#include "kstd.h"

#define APP_BASE     0x02000000u
#define APP_SIZE     0x00C00000u        /* 12 MiB window for one app       */
#define USTACK_BOT   0x02E00000u
#define USTACK_TOP   0x02F00000u
#define SHARED_BASE  0x03000000u
#define SLOT_MAX        5
#define SLOT_STORE_BASE 0x06000000u      /* 96 MiB: identity, kernel only   */
#define SLOT_STRIDE     0x01000000u      /* 16 MiB apart, 12 MiB image each */
#define SHARED_SIZE  0x00004000u

#define SYS_USER_RET 99
#define UM_FAULT     0xFFFFFFFEu        /* user_call returned a fault       */

void     usermode_init(void);
int      usermode_ready(void);
uint32_t user_call(uint32_t fn, int nargs, uint32_t a1, uint32_t a2,
                   uint32_t a3, uint32_t a4);
int      user_ptr_ok(uint32_t p, uint32_t len);
uint32_t user_api_addr(void);
void     user_win_set(int x, int y, int w, int h);
int      syscall_dispatch(int num, uint32_t a1, uint32_t a2, uint32_t a3,
                          uint32_t a4, uint32_t a5, uint32_t a6);
void     user_fault_unwind(void);
void     um_slot_activate(int slot);
void     um_slot_save(int slot);
int      um_current_slot(void);

#endif
