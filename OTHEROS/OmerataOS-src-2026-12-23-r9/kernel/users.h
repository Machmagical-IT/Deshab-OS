#ifndef USERS_H
#define USERS_H
#include "kstd.h"

/* A tiny local account table.  No password prompts on su in this build: the
   lock screen is the one place a password is checked, and it asks the account
   that is currently logged in. */
int  users_init(void);
int  user_count(void);
const char *user_name(int i);
int  user_uid(int i);
const char *user_home(int i);
int  user_current(void);
int  user_find(const char *name);
int  user_add(const char *name);          /* 0 ok, -1 exists, -2 no room    */
int  user_switch(const char *name);       /* 0 ok, -1 unknown                */
const char *user_cur_name(void);
int  user_cur_uid(void);
const char *user_cur_home(void);
const char *user_cur_pass(void);

#endif
