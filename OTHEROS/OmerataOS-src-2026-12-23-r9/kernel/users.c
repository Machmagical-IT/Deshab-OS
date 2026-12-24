#include "users.h"
#include "ext4.h"
#include "settings.h"

#define USER_MAX 8
#define UID_BASE 1000

typedef struct {
    char name[16];
    int  uid;
    char home[32];
    char pass[16];
    int  used;
} user_t;

static user_t us[USER_MAX];
static int us_n;
static int cur;

static void copy_to(char *dst, const char *src, int cap)
{
    int n = 0;
    while (src[n] && n < cap - 1) { dst[n] = src[n]; n++; }
    dst[n] = 0;
}

int users_init(void)
{
    if (us_n) return 0;

    user_t root;
    memset(&root, 0, sizeof(root));
    copy_to(root.name, "root", sizeof(root.name));
    root.uid = 0;
    copy_to(root.home, "/root", sizeof(root.home));
    copy_to(root.pass, "omerata", sizeof(root.pass));
    root.used = 1;
    us[us_n++] = root;

    user_t u;
    memset(&u, 0, sizeof(u));
    copy_to(u.name, gset.acct_user[0] ? gset.acct_user : "omerata", sizeof(u.name));
    u.uid = UID_BASE;
    copy_to(u.home, "/home/user", sizeof(u.home));
    copy_to(u.pass, gset.acct_pass[0] ? gset.acct_pass : "omerata", sizeof(u.pass));
    u.used = 1;
    us[us_n++] = u;

    cur = 1;                       /* the desktop logs into the normal account */
    return 0;
}

int user_count(void) { return us_n; }

const char *user_name(int i) { return (i >= 0 && i < us_n) ? us[i].name : "?"; }
int user_uid(int i) { return (i >= 0 && i < us_n) ? us[i].uid : -1; }
const char *user_home(int i) { return (i >= 0 && i < us_n) ? us[i].home : "/"; }
int user_current(void) { return cur; }

int user_find(const char *name)
{
    for (int i = 0; i < us_n; i++) if (!strcmp(us[i].name, name)) return i;
    return -1;
}

int user_add(const char *name)
{
    int n = 0;
    while (name[n] && n < 15) n++;
    if (!n) return -2;
    if (user_find(name) >= 0) return -1;
    if (us_n >= USER_MAX) return -2;

    user_t *u = &us[us_n];
    memset(u, 0, sizeof(*u));
    copy_to(u->name, name, sizeof(u->name));
    u->uid = UID_BASE + us_n - 1;
    copy_to(u->home, "/home/", sizeof(u->home));
    int h = (int)strlen(u->home);
    int m = 0;
    while (name[m] && h < (int)sizeof(u->home) - 1) u->home[h++] = name[m++];
    u->home[h] = 0;
    copy_to(u->pass, "guest", sizeof(u->pass));
    u->used = 1;

    fs_mkdir(u->home);             /* existing directory is not an error       */
    us_n++;
    return 0;
}

int user_switch(const char *name)
{
    int i = user_find(name);
    if (i < 0) return -1;
    cur = i;
    return 0;
}

const char *user_cur_name(void) { return user_name(cur); }
int user_cur_uid(void) { return user_uid(cur); }
const char *user_cur_home(void) { return user_home(cur); }
const char *user_cur_pass(void) { return (cur >= 0 && cur < us_n) ? us[cur].pass : ""; }
