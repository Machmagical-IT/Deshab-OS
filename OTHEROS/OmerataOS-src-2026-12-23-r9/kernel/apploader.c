#include "appapi.h"
#include "gfx.h"
#include "gui.h"
#include "ext4.h"
#include "net.h"
#include "notify.h"
#include "settings.h"
#include "lock.h"
#include "icons.h"
#include "usermode.h"
#include "sched.h"
#include "mm.h"
#include "pkgsec.h"

/* ------------------------------------------------------------------------- *
 * External .app images are flat, linked at APP_BASE, and run in ring 3.
 * Three slot records let several apps coexist: the live image is swapped out
 * to a store block whenever another app's callback has to run, so each app
 * keeps its own static state (browser page, notes buffer, ...) without a
 * second address space.
 * ------------------------------------------------------------------------- */

typedef struct {
    int used, broken;
    app_t proxy;
    char id[24], title[40], glyph[4], dock[24], drag[128];
    uint32_t fn_init, fn_draw, fn_key, fn_click, fn_close, fn_focus, fn_wheel, fn_drag;
} slot_t;

static slot_t slots[SLOT_MAX];

static int copy_str(char *dst, int cap, const char *src)
{
    if (!src || !user_ptr_ok((uint32_t)src, (uint32_t)cap)) return -1;
    int i = 0;
    while (src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
    return 0;
}

static int fn_ok(uint32_t f)
{
    return f == 0 || (f >= APP_BASE && f < APP_BASE + APP_SIZE);
}

static int id_ok(const char *s)
{
    int n = 0;
    if (!s || !s[0]) return 0;
    for (; s[n]; n++) {
        if (n >= 23) return 0;
        if (!((s[n] >= 'a' && s[n] <= 'z') || (s[n] >= '0' && s[n] <= '9') ||
              s[n] == '-' || s[n] == '_')) return 0;
    }
    return 1;
}

static void fault(int s)
{
    if (slots[s].broken) return;
    slots[s].broken = 1;
    klog("ring3: app '%s' faulted, sandboxed and stopped", slots[s].id);
    notify_post("App stopped", "It touched kernel memory or hung", ICON_LOGO);
}

static int call(int s, uint32_t fn, int nargs, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    if (slots[s].broken) return 0;
    um_slot_activate(s);
    uint32_t r = user_call(fn, nargs, a, b, c, d);
    if (r == UM_FAULT) { fault(s); return 0; }
    return 1;
}

#define SLOT_FNS(n)                                                          \
    static void p##n##_init(void)  { um_slot_activate(n); user_win_set(0, -1, 0, 0); call(n, slots[n].fn_init, 0, 0, 0, 0, 0); } \
    static void p##n##_draw(int x, int y, int w, int h) { if (slots[n].broken) return; \
        um_slot_activate(n); user_win_set(x, y, w, h);                        \
        call(n, slots[n].fn_draw, 4, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h); \
        user_win_set(0, -1, 0, 0); }                                          \
    static void p##n##_key(char c) { um_slot_activate(n); call(n, slots[n].fn_key, 1, (uint32_t)(uint8_t)c, 0, 0, 0); } \
    static void p##n##_click(int x, int y) { um_slot_activate(n); call(n, slots[n].fn_click, 2, (uint32_t)x, (uint32_t)y, 0, 0); } \
    static void p##n##_wheel(int dy) { um_slot_activate(n); call(n, slots[n].fn_wheel, 1, (uint32_t)dy, 0, 0, 0); } \
    static void p##n##_focus(int on) { if (!slots[n].fn_focus) return; um_slot_activate(n); call(n, slots[n].fn_focus, 1, (uint32_t)on, 0, 0, 0); } \
    static void p##n##_close(void) { if (slots[n].fn_close) call(n, slots[n].fn_close, 0, 0, 0, 0, 0); } \
    static const char *p##n##_drag(int x, int y) {                            \
        if (slots[n].broken || !slots[n].fn_drag) return 0;                   \
        um_slot_activate(n);                                                   \
        uint32_t r = user_call(slots[n].fn_drag, 2, (uint32_t)x, (uint32_t)y, 0, 0); \
        if (r == UM_FAULT) { fault(n); return 0; }                             \
        if (!r || !user_ptr_ok(r, 1)) return 0;                                \
        copy_str(slots[n].drag, sizeof(slots[n].drag), (const char *)r);       \
        return slots[n].drag[0] ? slots[n].drag : 0; }

SLOT_FNS(0)
SLOT_FNS(1)
SLOT_FNS(2)
SLOT_FNS(3)
SLOT_FNS(4)

static void (*const b_init[SLOT_MAX])(void)   = { p0_init, p1_init, p2_init, p3_init, p4_init };
static void (*const b_draw[SLOT_MAX])(int,int,int,int) = { p0_draw, p1_draw, p2_draw, p3_draw, p4_draw };
static void (*const b_key[SLOT_MAX])(char)    = { p0_key, p1_key, p2_key, p3_key, p4_key };
static void (*const b_click[SLOT_MAX])(int,int) = { p0_click, p1_click, p2_click, p3_click, p4_click };
static void (*const b_wheel[SLOT_MAX])(int)   = { p0_wheel, p1_wheel, p2_wheel, p3_wheel, p4_wheel };
static void (*const b_focus[SLOT_MAX])(int)   = { p0_focus, p1_focus, p2_focus, p3_focus, p4_focus };
static void (*const b_close[SLOT_MAX])(void)  = { p0_close, p1_close, p2_close, p3_close, p4_close };
static const char *(*const b_drag[SLOT_MAX])(int,int) = { p0_drag, p1_drag, p2_drag, p3_drag, p4_drag };

int app_load_external(const char *path)
{
    uint8_t *base = (uint8_t *)APP_BASE;
    uint32_t sz = 0;
    int s = -1;
    char id[24];

    if (!usermode_ready()) { klog("ring3: paging/usermode not ready"); return -1; }
    for (int i = 0; i < SLOT_MAX; i++)
        if (!slots[i].used && !slots[i].broken) { s = i; break; }
    if (s < 0) { klog("ring3: all %d app slots are taken", SLOT_MAX); return -1; }

    fs_node_t node;
    if (fs_stat(path, &node) != 0 || node.type != FS_TYPE_FILE || node.size > APP_SIZE) {
        klog("ring3: %s rejected: bad image size", path);
        return -1;
    }
    um_slot_activate(s);
    memset(base, 0, APP_SIZE);
    if (fs_readfile(path, base, APP_SIZE, &sz) != 0 || sz != node.size) return -1;
    if (sz < 32) return -2;
    if (!pkg_bin_trusted(path, base, sz)) {
        klog("ring3: %s rejected: not in /bin/apps.sha256", path);
        return -3;
    }
    klog("ring3: %s loaded (%u bytes) into slot %d", path, (unsigned)sz, s);

    uint32_t app_ptr = user_call(APP_BASE, 1, user_api_addr(), 0, 0, 0);
    if (app_ptr == UM_FAULT) { fault(s); return -4; }
    if (!user_ptr_ok(app_ptr, sizeof(app_t))) {
        klog("ring3: app_t pointer %x outside the sandbox", (unsigned)app_ptr);
        return -5;
    }

    const app_t *ua = (const app_t *)app_ptr;
    int cs = 0;
    cs |= copy_str(slots[s].id, sizeof(slots[s].id), ua->id);
    cs |= copy_str(slots[s].title, sizeof(slots[s].title), ua->title);
    cs |= copy_str(slots[s].glyph, sizeof(slots[s].glyph), ua->glyph);
    cs |= copy_str(slots[s].dock, sizeof(slots[s].dock), ua->dock_name);
    if (cs) { klog("ring3: app_t string field outside the sandbox"); return -6; }
    memcpy(id, slots[s].id, sizeof(id));
    id[sizeof(id) - 1] = 0;
    if (!id_ok(id)) { klog("ring3: invalid app id '%s'", id); return -7; }
    if (app_index(id) >= 0) { klog("ring3: duplicate app id '%s'", id); return -8; }
    if (ua->w < 200 || ua->w > 1000 || ua->h < 100 || ua->h > 760) {
        klog("ring3: invalid window %dx%d", ua->w, ua->h); return -9;
    }
    int icon = ua->icon;
    if (icon < 0 || icon >= ICON_COUNT) icon = ICON_FILE;

    slots[s].fn_init  = (uint32_t)ua->init;
    slots[s].fn_draw  = (uint32_t)ua->draw;
    slots[s].fn_key   = (uint32_t)ua->key;
    slots[s].fn_click = (uint32_t)ua->click;
    slots[s].fn_close = (uint32_t)ua->close;
    slots[s].fn_focus = (uint32_t)ua->focus;
    slots[s].fn_wheel = (uint32_t)ua->wheel;
    slots[s].fn_drag  = (uint32_t)ua->drag;
    if (!fn_ok(slots[s].fn_init) || !fn_ok(slots[s].fn_draw) ||
        !fn_ok(slots[s].fn_key) || !fn_ok(slots[s].fn_click) ||
        !fn_ok(slots[s].fn_close) || !fn_ok(slots[s].fn_focus) ||
        !fn_ok(slots[s].fn_wheel) || !fn_ok(slots[s].fn_drag) ||
        !slots[s].fn_draw) {
        klog("ring3: app function pointer outside the sandbox");
        return -10;
    }

    slots[s].proxy.id = slots[s].id;
    slots[s].proxy.title = slots[s].title;
    slots[s].proxy.glyph = slots[s].glyph;
    slots[s].proxy.icon = icon;
    slots[s].proxy.dock_name = slots[s].dock;
    slots[s].proxy.w = ua->w;
    slots[s].proxy.h = ua->h;
    slots[s].proxy.x = ua->x;
    slots[s].proxy.y = ua->y;
    slots[s].proxy.init = slots[s].fn_init ? b_init[s] : 0;
    slots[s].proxy.draw = slots[s].fn_draw ? b_draw[s] : 0;
    slots[s].proxy.key = slots[s].fn_key ? b_key[s] : 0;
    slots[s].proxy.click = slots[s].fn_click ? b_click[s] : 0;
    slots[s].proxy.close = slots[s].fn_close ? b_close[s] : 0;
    slots[s].proxy.focus = b_focus[s];
    slots[s].proxy.wheel = slots[s].fn_wheel ? b_wheel[s] : 0;
    slots[s].proxy.drag = slots[s].fn_drag ? b_drag[s] : 0;
    slots[s].proxy.priv = 0;

    um_slot_save(s);
    slots[s].used = 1;
    app_register(&slots[s].proxy);
    klog("ring3: '%s' registered in slot %d, draw %x", slots[s].id, s, slots[s].fn_draw);
    return 0;
}
