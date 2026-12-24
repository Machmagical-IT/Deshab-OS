#include "cas.h"
#include "app.h"
#include "icons.h"
#include "gfx.h"
#include "theme.h"
#include "gui.h"
#include "ext4.h"
#include "settings.h"
#include "pkgsec.h"

#define CAS_MAX 8
#define CAS_TEXT 900

typedef struct {
    char id[24], name[42], body[CAS_TEXT], button[32], version[20], author[28];
    int icon, w, h, accent, clicks;
    uint32_t crc, caps;
    app_t app;
} cas_ctx_t;

static cas_ctx_t cas[CAS_MAX];
static int cas_n;

uint32_t cas_crc32(const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

static int id_ok(const char *s)
{
    if (!s || !s[0] || strlen(s) > 20) return 0;
    for (; *s; s++) if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '-')) return 0;
    return 1;
}

static void copy_field(char *d, int n, const char *s)
{
    int i = 0;
    while (s[i] && i < n - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

static int parse(const char *text, cas_ctx_t *c, char *msg, int mlen)
{
    int n = (int)strlen(text);
    memset(c, 0, sizeof(*c));
    c->icon = ICON_FILE; c->w = 460; c->h = 320; c->accent = 0;
    int i = 0, first = 1;
    while (i < n) {
        int l0 = i;
        while (i < n && text[i] != '\n') i++;
        int l1 = i;
        if (i < n) i++;
        if (first) {
            first = 0;
            if (l1 - l0 < 11 || (strncmp(text + l0, "OMERATAPKG1", 11) && strncmp(text + l0, "OMERATAAPP1", 11))) {
                if (msg) copy_field(msg, mlen, "missing OMERATAPKG1 header");
                return -2;
            }
            continue;
        }
        int e = l0;
        while (e < l1 && text[e] != '=') e++;
        if (e >= l1) continue;
        const char *k = text + l0; int kn = e - l0;
        const char *v = text + e + 1; int vn = l1 - e - 1;
        char tmp[64];
        int tn = vn < 63 ? vn : 63;
        for (int j = 0; j < tn; j++) tmp[j] = v[j]; tmp[tn] = 0;
        if (kn == 2 && !strncmp(k, "id", 2)) copy_field(c->id, sizeof(c->id), tmp);
        else if (kn == 4 && !strncmp(k, "name", 4)) copy_field(c->name, sizeof(c->name), tmp);
        else if (kn == 4 && !strncmp(k, "icon", 4)) {
            int x = 0; for (int j = 0; tmp[j] >= '0' && tmp[j] <= '9'; j++) x = x * 10 + tmp[j] - '0';
            c->icon = (x >= 0 && x < ICON_COUNT) ? x : ICON_FILE;
        } else if (kn == 5 && !strncmp(k, "width", 5)) {
            int x = 0; for (int j = 0; tmp[j] >= '0' && tmp[j] <= '9'; j++) x = x * 10 + tmp[j] - '0';
            if (x >= 320 && x <= 760) c->w = x;
        } else if (kn == 6 && !strncmp(k, "height", 6)) {
            int x = 0; for (int j = 0; tmp[j] >= '0' && tmp[j] <= '9'; j++) x = x * 10 + tmp[j] - '0';
            if (x >= 220 && x <= 560) c->h = x;
        } else if (kn == 4 && !strncmp(k, "body", 4)) {
            copy_field(c->body, sizeof(c->body), v + 0);
            /* body is the rest of the line, not the 64-byte temp */
            int bn = vn < CAS_TEXT - 1 ? vn : CAS_TEXT - 1;
            for (int j = 0; j < bn; j++) c->body[j] = v[j]; c->body[bn] = 0;
        } else if (kn == 6 && !strncmp(k, "button", 6)) copy_field(c->button, sizeof(c->button), tmp);
        else if (kn == 7 && !strncmp(k, "version", 7)) copy_field(c->version, sizeof(c->version), tmp);
        else if (kn == 6 && !strncmp(k, "author", 6)) copy_field(c->author, sizeof(c->author), tmp);
        else if (kn == 4 && !strncmp(k, "caps", 4)) {
            /* pkgsec already parsed the capability list; keep it for report */
            uint32_t x = 0;
            for (int j = 0; j < vn; j++) {
                int d = (v[j] >= '0' && v[j] <= '9') ? v[j] - '0' :
                        (v[j] >= 'a' && v[j] <= 'f') ? v[j] - 'a' + 10 : -1;
                if (d < 0) { x = 0; break; }
                x = (x << 4) | (uint32_t)d;
            }
            c->caps = x;
        }
    }
    pkg_sec_t sec;
    if (pkg_verify_text(text, (uint32_t)n, &sec) != 0) {
        if (msg) copy_field(msg, mlen, sec.error[0] ? sec.error : "security check failed");
        return -8;
    }
    if (sec.level < PKG_LEVEL_SIGNED) {
        if (msg) copy_field(msg, mlen, "package is not publisher-signed");
        return -9;
    }
    c->crc = sec.crc;
    c->caps = sec.caps;
    if (!id_ok(c->id)) { if (msg) copy_field(msg, mlen, "id must be a-z, 0-9 or -"); return -3; }
    if (!c->name[0]) copy_field(c->name, sizeof(c->name), c->id);
    if (!c->body[0]) copy_field(c->body, sizeof(c->body), "This app was built with Omerata Dev.");
    return 0;
}

static void cas_draw(int x, int y, int w, int h)
{
    cas_ctx_t *c = (cas_ctx_t *)app_current_priv();
    if (!c) return;
    gfx_frost_live(x, y + 42, w, h - 58, 14, 16, RGB(248, 250, 255), 188);
    gfx_border_aa(x, y + 42, w, h - 58, 14, RGB(255, 255, 255), 90);
    icon_draw(c->icon, x + 18, y + 62, 44);
    gfx_text_aa(x + 74, y + 60, c->name, C_TEXT);
    gfx_text(x + 74, y + 94, "Omerata App Script  /  installed", C_TEXT_FAINT, 1);
    gfx_hline(x + 18, y + 128, w - 36, RGB(220, 226, 238));
    gfx_text_clipped(x + 20, y + 142, w - 40, c->body, C_TEXT_DIM, 1);

    char label[64];
    copy_field(label, sizeof(label), c->button[0] ? c->button : "Interact");
    app_button(x + 20, y + h - 54, 180, 30, label, 1);
    char n[32] = "interactions: ";
    char num[12]; int v = c->clicks, d = 0;
    if (!v) num[d++] = '0';
    while (v) { num[d++] = (char)('0' + v % 10); v /= 10; }
    char rev[12]; int r = 0; while (d) rev[r++] = num[--d]; rev[r] = 0;
    strcat(n, rev);
    gfx_text(x + 214, y + h - 43, n, C_TEXT_FAINT, 1);
}

static void cas_click(int x, int y)
{
    cas_ctx_t *c = (cas_ctx_t *)app_current_priv();
    if (!c) return;
    if (y >= c->h - 54 && y < c->h - 24 && x >= 20 && x < 200) {
        c->clicks++;
        gui_invalidate();
    }
}

/* The struct needs stable string pointers, so ids/names live in the ctx arrays. */
static int build_app(cas_ctx_t *c)
{
    c->app.id = c->id;
    c->app.title = c->name;
    c->app.glyph = "C";
    c->app.icon = c->icon;
    c->app.dock_name = c->name;
    c->app.w = c->w; c->app.h = c->h;
    c->app.x = 210 + (cas_n % 3) * 24;
    c->app.y = 100 + (cas_n % 3) * 18;
    c->app.init = 0; c->app.draw = cas_draw; c->app.key = 0;
    c->app.click = cas_click; c->app.close = 0; c->app.focus = 0; c->app.wheel = 0;
    c->app.priv = c;
    return 0;
}

int cas_is_script(const char *path)
{
    char h[16]; uint32_t sz = 0;
    if (fs_readfile(path, h, 12, &sz) != 0 || sz < 11) return 0;
    return !strncmp(h, "OMERATAPKG1", 11) || !strncmp(h, "OMERATAAPP1", 11);
}

int cas_load(const char *path)
{
    if (cas_n >= CAS_MAX) return -1;
    char msg[64];
    cas_ctx_t *c = &cas[cas_n];
    fs_node_t n;
    if (fs_stat(path, &n) != 0 || n.type != FS_TYPE_FILE || n.size > PKG_MAX) return -2;
    uint32_t sz = 0;
    char *buf = (char *)kmalloc(PKG_MAX + 2);
    if (!buf) return -3;
    if (fs_readfile(path, buf, PKG_MAX, &sz) != 0 || !sz || sz != n.size) { kfree(buf); return -4; }
    buf[sz] = 0;
    if (parse(buf, c, msg, sizeof(msg)) != 0) { klog("cas: %s: %s", path, msg); kfree(buf); return -5; }
    kfree(buf);
    build_app(c);
    app_register(&c->app);
    klog("cas: loaded %s -> %s", path, c->id);
    cas_n++;
    return 0;
}

static char meta_buf[PKG_MAX + 2];

int cas_meta_read(const char *src, cas_meta_t *out, char *msg, int mlen)
{
    if (!out) return -1;
    char *buf = meta_buf;
    fs_node_t n;
    uint32_t sz = 0;
    if (fs_stat(src, &n) != 0 || n.type != FS_TYPE_FILE || n.size > PKG_MAX) {
        copy_field(msg, mlen, "cannot read package"); return -3;
    }
    if (fs_readfile(src, buf, PKG_MAX, &sz) != 0 || !sz || sz != n.size) {
        copy_field(msg, mlen, "cannot read package"); return -3;
    }
    buf[sz] = 0;
    cas_ctx_t tmp;
    int rc = parse(buf, &tmp, msg, mlen);
    if (rc != 0) { return rc; }
    memset(out, 0, sizeof(*out));
    copy_field(out->id, sizeof(out->id), tmp.id);
    copy_field(out->name, sizeof(out->name), tmp.name);
    copy_field(out->body, sizeof(out->body), tmp.body);
    copy_field(out->version, sizeof(out->version), tmp.version);
    copy_field(out->author, sizeof(out->author), tmp.author);
    copy_field(out->button, sizeof(out->button), tmp.button);
    out->icon = tmp.icon; out->w = tmp.w; out->h = tmp.h; out->crc = tmp.crc;
   
    return 0;
}

int cas_verify(const char *src, char *msg, int mlen)
{
    pkg_sec_t r;
    int rc = pkg_verify_file(src, &r);
    if (rc != 0) { copy_field(msg, mlen, r.error[0] ? r.error : "cannot read package"); return rc; }
    copy_field(msg, mlen, r.level >= PKG_LEVEL_SIGNED ? "signature verified" : r.error);
    return r.level >= PKG_LEVEL_SIGNED ? 0 : -4;
}

int cas_install(const char *src, char *msg, int mlen)
{
    if (!gset.install_on) { copy_field(msg, mlen, "installation disabled in Settings"); return -1; }
    pkg_sec_t sec;
    int vrc = pkg_verify_file(src, &sec);
    if (vrc != 0) { copy_field(msg, mlen, sec.error[0] ? sec.error : "security check failed"); return -2; }
    if (sec.level < PKG_LEVEL_SIGNED) { copy_field(msg, mlen, "package is not publisher-signed"); return -3; }
    fs_node_t n;
    if (fs_stat(src, &n) != 0 || n.type != FS_TYPE_FILE || n.size > PKG_MAX) { copy_field(msg, mlen, "cannot read source"); return -4; }
    char *buf = (char *)kmalloc(PKG_MAX + 2);
    if (!buf) { copy_field(msg, mlen, "out of memory"); return -5; }
    uint32_t sz = 0;
    if (fs_readfile(src, buf, PKG_MAX, &sz) != 0 || !sz || sz != n.size) {
        kfree(buf); copy_field(msg, mlen, "cannot read source"); return -4;
    }
    buf[sz] = 0;
    cas_ctx_t tmp;
    if (parse(buf, &tmp, msg, mlen) != 0) { kfree(buf); return -6; }
    if (app_index(tmp.id) >= 0) { kfree(buf); copy_field(msg, mlen, "this app id is already installed"); return -7; }
    char dest[80];
    strcpy(dest, "/bin/"); strcat(dest, tmp.id); strcat(dest, ".copk");
    if (fs_writefile(dest, buf, sz) != 0) { kfree(buf); copy_field(msg, mlen, "installer write failed"); return -8; }
    kfree(buf);
    int rc = cas_load(dest);
    if (rc != 0) { copy_field(msg, mlen, "installed but load failed"); return rc; }
    extern void gui_add_app(const app_t *a);
    gui_add_app(&cas[cas_n - 1].app);
    copy_field(msg, mlen, "installed and launched");
    return 0;
}


int cas_uninstall(const char *id, char *msg, int mlen)
{
    if (!id || !id[0] || strlen(id) > 20) { copy_field(msg, mlen, "invalid package id"); return -1; }
    for (const char *p = id; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-')) {
            copy_field(msg, mlen, "invalid package id"); return -1;
        }
    char path[80];
    ksnprintf(path, sizeof(path), "/bin/%s.copk", id);
    fs_node_t n;
    if (fs_stat(path, &n) != 0 || n.type != FS_TYPE_FILE) {
        copy_field(msg, mlen, "package is not installed"); return -2;
    }
    gui_remove_app(id);                 /* close window and drop registry entry */
    if (fs_unlink(path) != 0) {
        copy_field(msg, mlen, "cannot remove /bin package"); return -3;
    }
    klog("cas: uninstalled %s", id);
    copy_field(msg, mlen, "uninstalled; window closed");
    return 0;
}

int cas_scan_bin(void)
{
    fs_dirent_t de[16]; int n = 0, loaded = 0;
    if (fs_listdir("/bin", de, 16, &n) != 0) return 0;
    for (int i = 0; i < n; i++) {
        if (strlen(de[i].name) < 5) continue;
        char path[64] = "/bin/";
        int p = 4, j = 0;
        while (de[i].name[j] && p < 62) path[p++] = de[i].name[j++];
        path[p] = 0;
        if (cas_is_script(path)) { if (cas_load(path) == 0) loaded++; }
    }
    return loaded;
}
