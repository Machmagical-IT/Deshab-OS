#include "kstd.h"
#include "app.h"
#include "clipboard.h"
#include "trash.h"
#include "icons.h"
#include "gfx.h"
#include "theme.h"
#include "smp.h"
#include "sched.h"
#include "threads.h"
#include "ext4.h"
#include "shell.h"
#include "timer.h"
#include "drivers.h"
#include "notify.h"

/* ------------------------------------------------------------------ registry */
static const app_t *registry[APP_MAX];
static int registry_n;

void app_register(const app_t *a)
{
    if (registry_n >= APP_MAX) return;
    registry[registry_n++] = a;
}

int app_count(void) { return registry_n; }

const app_t *app_at(int i)
{
    if (i < 0 || i >= registry_n) return 0;
    return registry[i];
}

int app_index(const char *id)
{
    for (int i = 0; i < registry_n; i++)
        if (registry[i] && strcmp(registry[i]->id, id) == 0) return i;
    return -1;
}

int app_unregister(const char *id)
{
    int idx = app_index(id);
    if (idx < 0) return -1;
    for (int i = idx; i + 1 < registry_n; i++) registry[i] = registry[i + 1];
    registry[registry_n - 1] = 0;
    registry_n--;
    return idx;
}

static void u32_to_str(uint32_t v, char *out)
{
    char buf[16];
    int n = 0;
    if (!v) buf[n++] = '0';
    while (v) { buf[n++] = (char)('0' + v % 10); v /= 10; }
    int i = 0;
    while (n) out[i++] = buf[--n];
    out[i] = 0;
}

/* ------------------------------------------------------------------ widgets */
void app_box(int x, int y, int w, int h, uint32_t fill, uint32_t border)
{
    gfx_fill(x, y, w, h, fill);
    if (border) gfx_outline(x, y, w, h, border);
}

void app_hint(int x, int y, int w, const char *s)
{
    gfx_hline(x, y - 8, w, RGB(232, 235, 242));
    gfx_text(x, y, s, C_TEXT_FAINT, 1);
}

/* rounded panel with a small blue header label */
void app_card(int x, int y, int w, int h, const char *label)
{
    gfx_rrect_blend(x, y, w, h, 12, C_WHITE, 90);
    gfx_rrect_aa(x, y, w, h, 12, RGB(255, 255, 255), 40);
    gfx_rrect_aa(x, y, w, h, 12, RGB(150, 175, 210), 26);
    if (label) gfx_text(x + 12, y + 9, label, C_ACCENT, 1);
}

void app_button(int x, int y, int w, int h, const char *label, int primary)
{
    int hover = app_button_hover(x, y, w, h);
    if (primary) {
        gfx_rrect(x, y, w, h, 9, hover ? RGB(0, 106, 236) : C_ACCENT);
        gfx_rrect_aa(x, y, w, h, 9, C_WHITE, hover ? 26 : 12);
    } else {
        gfx_rrect(x, y, w, h, 9, hover ? RGB(232, 238, 248) : RGB(241, 244, 250));
        gfx_rrect_aa(x, y, w, h, 9, RGB(180, 195, 215), 90);
    }
    int tw = gfx_text_width(label, 1);
    gfx_text(x + (w - tw) / 2, y + (h - 16) / 2, label,
             primary ? C_WHITE : RGB(40, 52, 70), 1);
}

int app_button_hover(int x, int y, int w, int h)
{
    /* x,y 是内容区局部坐标，鼠标是屏幕绝对坐标：先换算到同一个坐标系，
       否则鼠标碰巧落在数值相同的坐标上时按钮会莫名高亮 */
    extern int gui_content_ox, gui_content_oy;
    int mx = mouse_x() - gui_content_ox, my = mouse_y() - gui_content_oy;
    return mx >= x && my >= y && mx < x + w && my < y + h;
}

void app_section(int x, int y, const char *s)
{
    gfx_text(x, y, s, C_ACCENT, 1);
    gfx_rrect(x, y + 18, 18, 2, 1, C_ACCENT_PALE);
}

void app_kv(int x, int y, int w, const char *k, const char *v)
{
    gfx_text(x, y, k, C_TEXT_DIM, 1);
    int vw = gfx_text_width(v, 1);
    gfx_text(x + w - vw, y, v, C_TEXT, 1);
}

/* ----------------------------------------------------------------- terminal */
static void term_init(void) { }

static void term_draw(int x, int y, int w, int h)
{
    shell_render(x, y, w, h);
}

static void term_key(char c) { shell_key(c); }

static void term_click(int x, int y) { (void)x; (void)y; }

const app_t app_terminal = {
    "terminal", "终端", "T", ICON_TERM, "终端", 700, 520, 64, 92,
    term_init, term_draw, term_key, term_click, 0, 0, 0
};

/* -------------------------------------------------------------------- files */
static char files_path[160] = "/home/user";
static char files_full[200];
static fs_dirent_t files_ents[64];
static int files_n, files_sel, files_refresh = 1;
static int files_open_armed = -1;
static int files_in_trash;
static char files_query[32];
static int files_querying;

#define FILES_TRASH "/home/.Trash"

static int files_match(const char *name, const char *q)
{
    if (!q[0]) return 1;
    for (int i = 0; name[i]; i++) {
        int k = 0;
        while (q[k] && name[i + k]) {
            char a = name[i + k], b = q[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            k++;
        }
        if (!q[k]) return 1;
    }
    return 0;
}

static void files_join(const char *name, char *out, int cap)
{
    int n = (int)strlen(files_path);
    int skip = (n && files_path[n - 1] == '/') ? 1 : 0;
    strcpy(out, files_path);
    if (!skip) strcat(out, "/");
    strcat(out, name);
    (void)cap;
}

static void files_load(void)
{
    files_n = 0;
    files_in_trash = !strcmp(files_path, FILES_TRASH);
    if (files_in_trash) {
        if (trash_list(files_ents, 63, &files_n)) files_n = 0;
    } else {
        if (fs_listdir(files_path, files_ents, 64, &files_n)) files_n = 0;
        /* dot files stay hidden, the way Finder treats them */
        int keep = 0;
        for (int i = 0; i < files_n; i++)
            if (files_ents[i].name[0] != '.') {
                if (keep != i) files_ents[keep] = files_ents[i];
                keep++;
            }
        files_n = keep;
        if (files_query[0]) {                 /* filter what the user typed */
            int fk = 0;
            for (int i = 0; i < files_n; i++)
                if (files_match(files_ents[i].name, files_query)) {
                    if (fk != i) files_ents[fk] = files_ents[i];
                    fk++;
                }
            files_n = fk;
        }
        /* Trash shows up as a folder inside /home, like Finder's sidebar */
        if (!files_query[0] && !strcmp(files_path, "/home") && files_n < 63) {
            fs_dirent_t *t = &files_ents[files_n++];
            strcpy(t->name, "废纸篓");
            t->type = FS_TYPE_DIR;
            t->size = 0;
            t->inode = 0;
        }
    }
    if (files_sel >= files_n) files_sel = files_n ? files_n - 1 : 0;
    files_refresh = 0;
}

static void files_init(void) { files_refresh = 1; }

/* wheel over the Finder list moves the selection, like a trackpad swipe */
static void files_wheel(int dy)
{
    if (!files_n) return;
    files_sel -= dy;
    if (files_sel < 0) files_sel = 0;
    if (files_sel >= files_n) files_sel = files_n - 1;
    gui_invalidate();
}

static void files_open_selected(void)
{
    if (!files_n) return;
    fs_dirent_t *e = &files_ents[files_sel];
    if (files_in_trash) {                       /* Enter restores the file */
        if (trash_restore(e->name, 0) == 0) {
            files_sel = files_sel ? files_sel - 1 : 0;
            files_refresh = 1;
            gui_invalidate();
        }
        return;
    }
    files_join(e->name, files_full, sizeof(files_full));
    if (e->type == FS_TYPE_DIR) {
        if (!strcmp(e->name, "废纸篓") && !strcmp(files_path, "/home")) {
            strcpy(files_path, FILES_TRASH);
            files_sel = 0;
            files_refresh = 1;
            return;
        }
        if (strcmp(e->name, "..") == 0) {
            int n = (int)strlen(files_path);
            while (n > 1 && files_path[n - 1] != '/') n--;
            if (n > 1) n--; else n = 1;
            files_path[n] = 0;
            if (!files_path[0]) strcpy(files_path, "/");
        } else {
            strcpy(files_path, files_full);
        }
        files_sel = 0;
        files_refresh = 1;
    } else {
        app_editor_open(files_full);
    }
}

static void files_draw(int x, int y, int w, int h)
{
    char b[32];
    if (files_refresh) files_load();

    /* publish what is selected so Quick Look (space) has something to show */
    if (files_n) {
        int si = files_sel < files_n ? files_sel : 0;
        files_join(files_ents[si].name, files_full, sizeof(files_full));
        gui_selection(files_full, files_ents[si].type == FS_TYPE_DIR);
    }

    gfx_text(x, y, "文件", C_ACCENT, 1);
    int pw = w - 8 * 5;
    char qb[48];
    qb[0] = 0;
    if (files_querying || files_query[0]) {
        ksnprintf(qb, sizeof(qb), "查找：%s%s", files_query, files_querying ? "_" : "");
        pw = w - gfx_text_width(qb, 1) - 24;
        if (pw < 40) pw = 40;
    }
    gfx_text_clipped(x + 52, y, pw, files_in_trash ? "废纸篓" : files_path, C_TEXT, 1);
    if (qb[0]) gfx_text(x + w - gfx_text_width(qb, 1) - 6, y, qb,
                        files_querying ? C_ACCENT : C_TEXT_DIM, 1);
    y += 20;
    gfx_hline(x, y, w, RGB(232, 235, 242));
    y += 8;

    int row_h = 26;
    int rows = (h - 74) / row_h;
    if (rows < 1) rows = 1;
    int top = 0;
    if (files_sel >= rows) top = files_sel - rows + 1;

    for (int i = 0; i < rows; i++) {
        int idx = top + i;
        if (idx >= files_n) break;
        fs_dirent_t *e = &files_ents[idx];
        int ry = y + i * row_h;
        if (idx == files_sel) {
            gfx_rrect(x - 4, ry - 2, w + 8, row_h, 6, RGB(232, 242, 255));
            gfx_fill(x - 4, ry - 2, 3, row_h, C_ACCENT);
        }
        icon_draw(e->type == FS_TYPE_DIR ? ICON_FOLDER : ICON_FILE, x + 2, ry + 4, 18);

        gfx_text_clipped(x + 26, ry + 5, w - 110, e->name, C_TEXT, 1);

        if (e->type == FS_TYPE_DIR) {
            gfx_text(x + w - 44, ry + 5, "目录", C_TEXT_FAINT, 1);
        } else {
            char sz[16];
            u32_to_str(e->size, sz);
            int l = (int)strlen(sz);
            gfx_text(x + w - 16 - 8 * (l + 2), ry + 5, sz, C_TEXT_DIM, 1);
            gfx_text(x + w - 24, ry + 5, "B", C_TEXT_FAINT, 1);
        }
    }

    if (!files_n) {
        gfx_text(x + 8, y + 16, "空目录", C_TEXT_FAINT, 1);
    }

    int fy = y + rows * row_h + 10;
    strcpy(b, "");
    app_hint(x, fy, w, files_querying ? "输入以筛选   Esc 取消"
                                 : (files_in_trash ? "Enter 还原  Cmd+F 查找  Cmd+Del 彻底删除"
                                                   : "Enter 打开  Cmd+F 查找  Cmd+Del 废纸篓"));
    gfx_text(x + w - 60, fy, files_n ? " " : " ", C_TEXT_FAINT, 1);
}

static void files_key(char c)
{
    unsigned char kc = (unsigned char)c;
    if (kc == 0x06) {                 /* Cmd+F starts a new search */
        files_querying = 1;
        files_query[0] = 0;
        files_refresh = 1;
        gui_invalidate();
        return;
    }
    if (files_querying) {
        if (c == 27) {                /* Esc clears and leaves the field */
            files_querying = 0;
            files_query[0] = 0;
            files_refresh = 1;
            gui_invalidate();
            return;
        }
        if (c == '\n') { files_querying = 0; files_refresh = 1; return; }
        if (kc == '\b') {
            int n = (int)strlen(files_query);
            if (n > 0) files_query[n - 1] = 0;
            files_refresh = 1;
            return;
        }
        int n = (int)strlen(files_query);
        if (c >= 32 && c <= 126 && n < 31) {
            files_query[n] = c;
            files_query[n + 1] = 0;
            files_refresh = 1;
        }
        return;
    }
    if (kc == 0x7f) {                /* Cmd+Delete -> Trash, or erase in it */
        if (!files_n) return;
        fs_dirent_t *e = &files_ents[files_sel];
        if (e->type == FS_TYPE_DIR || !strcmp(e->name, "..")) return;
        files_join(e->name, files_full, sizeof(files_full));
        int ok = files_in_trash ? (fs_unlink(files_full) == 0)
                                : (trash_put(files_full) == 0);
        if (ok) {
            files_sel = files_sel ? files_sel - 1 : 0;
            files_refresh = 1;
            gui_invalidate();
        }
        return;
    }
    if (kc == 0x81) {                /* up */
        if (files_sel > 0) files_sel--;
    } else if (kc == 0x82) {         /* down */
        if (files_sel + 1 < files_n) files_sel++;
    } else if (c == '\n') {
        files_open_selected();
    } else if (c == '\b') {
        int n = (int)strlen(files_path);
        if (n > 1) {
            while (n > 1 && files_path[n - 1] != '/') n--;
            if (n > 1) n--;
            else n = 1;
            files_path[n] = 0;
            if (!files_path[0]) strcpy(files_path, "/");
            files_sel = 0;
            files_refresh = 1;
        }
    } else if (c == 'r' || c == 'R') {
        files_refresh = 1;
    }
}

static const char *files_drag_path(int x, int y)
{
    int row_h = 26;
    int idx = (y - 28) / row_h;
    if (idx < 0 || idx >= files_n) return 0;
    fs_dirent_t *e = &files_ents[idx];
    if (e->type == FS_TYPE_DIR) return 0;
    int n = (int)strlen(e->name);
    if (n < 6 || strcmp(e->name + n - 5, ".copk")) return 0;
    files_join(e->name, files_full, sizeof(files_full));
    return files_full;
}

static void files_click(int x, int y)
{
    /* rows start 28px under the client origin */
    int row_h = 26;
    int idx = (y - 28) / row_h;
    if (idx < 0) idx = 0;
    if (idx >= files_n) return;
    if (files_sel == idx && files_open_armed == idx) {
        files_open_selected();
        files_open_armed = -1;
        return;
    }
    files_sel = idx;
    files_open_armed = idx;
    files_refresh = 1;
}

const app_t app_files = {
    "files", "文件", "F", ICON_FILES, "文件", 404, 410, 586, 132,
    files_init, files_draw, files_key, files_click, 0, 0, files_wheel, 0, files_drag_path
};

/* ------------------------------------------------------------------- editor */
#define ED_MAX 3800
static char ed_path[160];
static char ed_text[ED_MAX];
static int  ed_len, ed_cur, ed_dirty, ed_msg_timer;
static char ed_msg[48];

static void ed_note(const char *s)
{
    strcpy(ed_msg, s);
    ed_msg_timer = 40;
}

void app_editor_open(const char *path)
{
    uint32_t sz = 0;
    ed_len = 0;
    ed_dirty = 0;
    ed_cur = 0;
    ed_msg[0] = 0;
    strcpy(ed_path, path);
    if (fs_readfile(path, ed_text, ED_MAX - 1, &sz) == 0) {
        ed_len = (int)sz;
        ed_note("已载入");
    } else {
        ed_note("新文件");
    }
    app_launch("editor");
}

static void ed_save(void)
{
    int rc = fs_writefile(ed_path, ed_text, (uint32_t)ed_len);
    if (rc == 0) {
        ed_dirty = 0;
        ed_note("已保存到 ext4");
    } else {
        ed_note("保存失败");
    }
}

static void ed_insert(char c)
{
    if (ed_len >= ED_MAX - 1) return;
    for (int i = ed_len; i > ed_cur; i--) ed_text[i] = ed_text[i - 1];
    ed_text[ed_cur] = c;
    ed_len++;
    ed_cur++;
    ed_dirty = 1;
}

static void ed_backspace(void)
{
    if (ed_cur <= 0) return;
    for (int i = ed_cur; i < ed_len; i++) ed_text[i - 1] = ed_text[i];
    ed_len--;
    ed_cur--;
    ed_dirty = 1;
}

static void editor_init(void)
{
    if (!ed_path[0]) {
        strcpy(ed_path, "/home/user/notes.txt");
        ed_len = 0;
        ed_cur = 0;
        ed_dirty = 0;
        /* launch straight from the Dock must still show the file, not a blank
           page: load the default note on first init */
        uint32_t sz = 0;
        if (fs_readfile(ed_path, ed_text, ED_MAX - 1, &sz) == 0) ed_len = (int)sz;
        ed_msg[0] = 0;
    }
    ed_msg_timer = 0;
}

static void editor_draw(int x, int y, int w, int h)
{
    int cols = (w - 8) / 8;
    int rows = (h - 54) / 18;
    if (cols < 4) cols = 4;
    if (rows < 1) rows = 1;

    gfx_text(x, y, "文本编辑", C_ACCENT, 1);
    gfx_text_clipped(x + 56, y, w - 56 - 60, ed_path, C_TEXT, 1);
    if (ed_dirty) gfx_text(x + w - 44, y, "已修改", RGB(255, 149, 0), 1);
    else gfx_text(x + w - 40, y, "已保存", RGB(47, 179, 68), 1);

    y += 20;
    gfx_hline(x, y, w, RGB(232, 235, 242));
    y += 10;

    /* render text with wrapping and track the caret cell */
    int caret_x = x, caret_y = y;
    int lx = 0, ly = 0;
    int row = 0, col = 0;
    gfx_set_clip(x, y, w, h - 54);

    for (int i = 0; i <= ed_len; i++) {
        if (i == ed_cur) {
            caret_x = x + col * 8;
            caret_y = y + row * 18;
        }
        if (i == ed_len) break;
        char ch = ed_text[i];
        if (ch == '\n' || col >= cols) {
            row++;
            col = 0;
            if (ch == '\n') continue;
        }
        if (ch >= 32 && ch <= 126) {
            gfx_char(x + col * 8, y + row * 18, ch, C_TEXT);
        }
        col++;
    }
    if (row < rows) gfx_fill(caret_x, caret_y, 2, 16, C_ACCENT);
    gfx_reset_clip();

    int fy = y + rows * 18 + 6;
    app_hint(x, fy, w, "Cmd+S 保存  Cmd+C 复制  Cmd+V 粘贴");
    if (ed_msg[0]) gfx_text(x + w - gfx_text_width(ed_msg, 1) - 4, fy, ed_msg, C_TEXT_FAINT, 1);
    (void)lx; (void)ly;
}

static char ed_clip[ED_MAX];

static void editor_key(char c)
{
    unsigned char kc = (unsigned char)c;
    if (c == 0x13) { ed_save(); return; }        /* Ctrl+S / Cmd+S */
    if (c == 0x03) {                              /* Ctrl+C / Cmd+C */
        clip_set(ed_text);
        ed_note("已复制到剪贴板");
        return;
    }
    if (c == 0x16) {                              /* Ctrl+V / Cmd+V */
        int n = clip_get(ed_clip, ED_MAX - 1);
        if (n <= 0) { ed_note("clipboard empty"); return; }
        for (int i = 0; i < n; i++) {
            if (ed_len >= ED_MAX - 1) break;
            ed_insert(ed_clip[i]);
        }
        ed_note("pasted");
        return;
    }
    if (c == '\b') { ed_backspace(); return; }
    if (c == '\n') { ed_insert('\n'); return; }
    if (kc == 0x83) { if (ed_cur > 0) ed_cur--; return; }
    if (kc == 0x84) { if (ed_cur < ed_len) ed_cur++; return; }
    if (kc == 0x81 || kc == 0x82) {              /* line up/down */
        int lines = 0;
        for (int i = 0; i < ed_cur; i++) if (ed_text[i] == '\n') lines++;
        int target = lines + (kc == 0x81 ? -1 : 1);
        if (target < 0) return;
        int pos = 0, seen = 0, col = 0;
        while (pos < ed_len && seen < target) {
            if (ed_text[pos] == '\n') seen++;
            pos++;
        }
        int end = pos;
        while (end < ed_len && ed_text[end] != '\n') end++;
        ed_cur = pos + (col < end - pos ? col : end - pos);
        return;
    }
    if (c >= 32 && c <= 126) ed_insert(c);
}

static void editor_click(int x, int y)
{
    (void)x; (void)y;
}

const app_t app_editor = {
    "editor", "文本编辑", "E", ICON_EDITOR, "编辑", 560, 420, 244, 168,
    editor_init, editor_draw, editor_key, editor_click, 0, 0, 0
};

/* ------------------------------------------------------------------- system */
/* 内容区高度是窗口高减去标题栏和边距（334px）。原来行距写死 18，15 行排完
   按钮下沿正好越界，被窗口裁剪掉小半个，页脚整行落在可视区外 —— 看着就像
   窗口底部缺了一块。行距现在按可用高度算，任何高度都留出下边距。 */
static int sy_by, sy_bw;   /* 按钮行位置/宽度，内容区局部坐标 */

static void sys_init(void) { }

static void sys_draw(int x, int y, int w, int h)
{
    extern volatile uint32_t g_lm_active;
    const fs_info_t *fi = fs_info();
    char b[32];
    const int rows = 16, btn_h = 28, gap = 10, foot = 18;

    gfx_text(x, y, "系统", C_ACCENT, 1);
    gfx_hline(x, y + 20, w, RGB(232, 235, 242));

    int top = y + 28;
    int row = (h - 28 - gap - btn_h - foot - 4) / rows;
    if (row > 18) row = 18;          /* 窗口拉高后别把行距拉散 */
    if (row < 14) row = 14;

    static const char *keys[16] = { "系统", "内核", "启动", "显示",
                                    "文件系统", "卷名", "可用块", "索引节点",
                                    "处理器", "在线 AP", "任务", "切换",
                                    "核间中断", "通知", "运行时长", "帧缓冲" };
    int cy = top;
    for (int i = 0; i < rows; i++) {
        gfx_text(x, cy, keys[i], C_TEXT_DIM, 1);
        const char *val = "";
        if (i == 0) val = "预览版";
        else if (i == 1) val = g_lm_active ? "x86_64 LM" : "C / i386";
        else if (i == 2) val = "stage1-2";
        else if (i == 3) val = "1024x768";
        else if (i == 4) val = "ext4 读写";
        else if (i == 5) val = fi->volume;
        else if (i == 6) { u32_to_str(fi->free_blocks, b); val = b; }
        else if (i == 7) { u32_to_str(fi->inodes, b); val = b; }
        else if (i == 8) { u32_to_str((uint32_t)smp_cpu_count(), b); val = b; }
        else if (i == 9) { u32_to_str(smp_ap_online(), b); val = b; }
        else if (i == 10) { u32_to_str(sched_task_count(), b); val = b; }
        else if (i == 11) { u32_to_str((uint32_t)sched_total_switches(), b); val = b; }
        else if (i == 12) { u32_to_str(smp_ipi_count(), b); val = b; }
        else if (i == 13) { u32_to_str((uint32_t)notify_count(), b); val = b; }
        else if (i == 14) { u32_to_str(timer_uptime_s(), b); val = b; }
        else val = gfx_lfb_wc() ? "WC" : "UC";
        gfx_text(x + 96, cy, val, C_TEXT, 1);
        if (i == 6) gfx_text(x + 96 + 8 * (int)strlen(val), cy, " 块", C_TEXT_FAINT, 1);
        if (i == 14) gfx_text(x + 96 + 8 * (int)strlen(val), cy, "s", C_TEXT_FAINT, 1);
        if (i == 8) gfx_text(x + 96 + 8 * (int)strlen(val), cy, " 核", C_TEXT_FAINT, 1);
        if (i == 12) gfx_text(x + 96 + 8 * (int)strlen(val), cy, " 中断", C_TEXT_FAINT, 1);
        cy += row;
    }

    sy_by = (top - y) + rows * row + gap;
    sy_bw = (w - 10) / 2;
    app_button(x, y + sy_by, sy_bw, btn_h, "关于", 1);
    app_button(x + sy_bw + 10, y + sy_by, sy_bw, btn_h, "重新启动", 0);
    gfx_text(x, y + sy_by + btn_h + 6, "所有写入直达 ext4",
             C_TEXT_FAINT, 1);
}

static void sys_key(char c) { (void)c; }

static void sys_click(int x, int y)
{
    /* 命中框跟画出来的按钮走，不再用写死的 230..266 —— 之前那个区间是旧布局
       的残留，按钮挪到下面以后整块点不动 */
    if (y >= sy_by && y < sy_by + 28) {
        if (x >= 0 && x < sy_bw) app_launch("about");
        else if (x >= sy_bw + 10 && x < sy_bw + 10 + sy_bw) {
            outb(0x64, 0xFE);
            for (;;) hlt();
        }
    }
}

const app_t app_system = {
    "system", "系统", "S", ICON_SYSTEM, "系统", 236, 410, 766, 80,
    sys_init, sys_draw, sys_key, sys_click, 0, 0, 0
};

/* -------------------------------------------------------------------- about */
static void about_init(void) { }

static void about_draw(int x, int y, int w, int h)
{
    icon_draw(ICON_LOGO, x + 16, y + 14, 48);
    gfx_text_aa(x + 80, y + 18, "Omerata", C_TEXT);
    gfx_text(x + 82, y + 56, "预览构建流程  /  C 内核", C_TEXT_DIM, 1);

    gfx_hline(x + 16, y + 88, w - 32, RGB(232, 235, 242));
    gfx_text(x + 16, y + 94, "引导      stage1 mbr → stage2 → 内核", C_TEXT_DIM, 1);
    gfx_text(x + 16, y + 118, "显示      VBE 线性帧缓冲 1024×768", C_TEXT_DIM, 1);
    gfx_text(x + 16, y + 142, "文件系统  ext4 读写挂载", C_TEXT_DIM, 1);
    gfx_text(x + 16, y + 166, "界面      毛玻璃、应用与程序坞", C_TEXT_DIM, 1);
    gfx_text(x + 16, y + h - 22, "从零以 NASM 与 C 编写", C_TEXT_FAINT, 1);
    (void)h;
}

static void about_key(char c) { (void)c; }
static void about_click(int x, int y) { (void)x; (void)y; }

const app_t app_about = {
    "about", "关于本机", "i", ICON_ABOUT, "关于", 400, 288, 320, 185,
    about_init, about_draw, about_key, about_click, 0, 0, 0
};
