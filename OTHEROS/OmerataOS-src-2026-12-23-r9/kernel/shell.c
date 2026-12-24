#include "kstd.h"
#include "gfx.h"
#include "cjk.h"
#include "theme.h"
#include "shell.h"
#include "clipboard.h"
#include "trash.h"
#include "snapshot.h"
#include "ext4.h"
#include "timer.h"
#include "font.h"
#include "smp.h"
#include "sched.h"
#include "threads.h"
#include "blk.h"
#include "app.h"
#include "cas.h"
#include "settings.h"
#include "power.h"
#include "pinyin.h"
#include "klog.h"
#include "ktest.h"
#include "irq.h"
#include "net.h"
#include "rustmod.h"
#include "layout.h"
#include "fw.h"
#include "cron.h"
#include "ksec.h"
#include "usermode.h"

#define T_ROWS 60
#define T_COLS 110

static char     tch[T_ROWS][T_COLS];
static uint32_t tcode[T_ROWS][T_COLS];   /* >0x7f: unicode cell, 0xffff: wide tail */
static uint32_t tcol[T_ROWS][T_COLS];
static int      tline = 0;
static int      tpos = 0;

static char cwd[160] = "/";
static void u32s(uint32_t v, char *out);   /* defined with cmd_rm below */
static char input[128];
static int  input_len = 0;

/* --------------------------------------------------------------- buffer */
static void t_clear(void)
{
    memset(tch, 0, sizeof(tch));
    memset(tcode, 0, sizeof(tcode));
    memset(tcol, 0, sizeof(tcol));
    for (int r = 0; r < T_ROWS; r++)
        for (int c = 0; c < T_COLS; c++) tcol[r][c] = C_TEXT;
    tline = 0;
    tpos = 0;
}

static void t_scroll(void)
{
    for (int r = 1; r < T_ROWS; r++) {
        memcpy(tch[r - 1], tch[r], T_COLS);
        memcpy(tcode[r - 1], tcode[r], T_COLS * sizeof(uint32_t));
        memcpy(tcol[r - 1], tcol[r], T_COLS * sizeof(uint32_t));
    }
    memset(tch[T_ROWS - 1], 0, T_COLS);
    memset(tcode[T_ROWS - 1], 0, T_COLS * sizeof(uint32_t));
    for (int c = 0; c < T_COLS; c++) tcol[T_ROWS - 1][c] = C_TEXT;
    tline = T_ROWS - 1;
}

static void t_newline(void)
{
    tpos = 0;
    tline++;
    if (tline >= T_ROWS) t_scroll();
}

/* ---- environment --------------------------------------------------------- */
#define ENV_MAX 10
static char env_k[ENV_MAX][16];
static char env_v[ENV_MAX][56];
static int  env_n;

static void env_set(const char *k, const char *v)
{
    int klen = 0;
    while (k[klen] && klen < 15) klen++;
    if (!klen) return;
    for (int i = 0; i < env_n; i++) {
        if (!strcmp(env_k[i], k)) {
            int n = 0;
            while (v[n] && n < 55) { env_v[i][n] = v[n]; n++; }
            env_v[i][n] = 0;
            return;
        }
    }
    if (env_n >= ENV_MAX) return;
    int n = 0;
    while (k[n] && n < 15) { env_k[env_n][n] = k[n]; n++; }
    env_k[env_n][n] = 0;
    n = 0;
    while (v[n] && n < 55) { env_v[env_n][n] = v[n]; n++; }
    env_v[env_n][n] = 0;
    env_n++;
}

static const char *env_get(const char *k)
{
    for (int i = 0; i < env_n; i++) if (!strcmp(env_k[i], k)) return env_v[i];
    return 0;
}

static void env_unset(const char *k)
{
    for (int i = 0; i < env_n; i++) {
        if (strcmp(env_k[i], k)) continue;
        for (int j = i; j + 1 < env_n; j++) {
            strcpy(env_k[j], env_k[j + 1]);
            strcpy(env_v[j], env_v[j + 1]);
        }
        env_n--;
        return;
    }
}

/* $NAME and ${NAME} get substituted before parsing; unknown names stay as
   typed so a stray dollar never eats the rest of a command */
static void env_expand(const char *in, char *out, int cap)
{
    int n = 0;
    while (*in && n < cap - 1) {
        if (*in != '$') { out[n++] = *in++; continue; }
        in++;
        char name[16]; int k = 0;
        if (*in == '{') {
            in++;
            while (*in && *in != '}' && k < 15) name[k++] = *in++;
            if (*in == '}') in++;
        } else {
            while ((*in >= 'A' && *in <= 'Z') || (*in >= 'a' && *in <= 'z') ||
                   (*in >= '0' && *in <= '9') || *in == '_') {
                if (k < 15) name[k++] = *in;
                in++;
            }
        }
        name[k] = 0;
        const char *v = k ? env_get(name) : 0;
        if (v) {
            while (*v && n < cap - 1) out[n++] = *v++;
        } else {
            if (n < cap - 1) out[n++] = '$';
            for (int i = 0; i < k && n < cap - 1; i++) out[n++] = name[i];
        }
    }
    out[n] = 0;
}

/* Output redirection: while redir_on is set every character the shell would
   have painted goes to a 16 KiB heap buffer instead, then lands in the file
   when the command finishes.  Uses kmalloc/kfree so a redirected command
   leaves no memory behind. */
#define REDIR_CAP 16384
static char *redir_buf;
static int   redir_len, redir_append, redir_on;
static const char *redir_path;
/* A pipe parks the left command's captured text here and the right command
   reads it through pipe_text -- no real fd table needed for a shell this size */
static const char *pipe_text;

/* terminal cells are 8px wide, a CJK glyph is 16px, so it occupies two cells:
   the head carries the codepoint, the tail is marked 0xffff. */
static void t_putc_wide(uint32_t code, uint32_t color)
{
    if (tpos + 2 > T_COLS) t_newline();
    tch[tline][tpos] = (char)0x7F;
    tcode[tline][tpos] = code;
    tcol[tline][tpos] = color;
    tpos++;
    tch[tline][tpos] = (char)0x7F;
    tcode[tline][tpos] = 0xFFFFu;
    tcol[tline][tpos] = color;
    tpos++;
}

static int sh_utf8(const char *p, int *used)
{
    const unsigned char *b = (const unsigned char *)p;
    if (b[0] < 0x80) { *used = 1; return b[0]; }
    if ((b[0] & 0xE0) == 0xC0) { *used = 2; return ((b[0] & 0x1F) << 6) | (b[1] & 0x3F); }
    if ((b[0] & 0xF0) == 0xE0) { *used = 3; return ((b[0] & 0x0F) << 12) | ((b[1] & 0x3F) << 6) | (b[2] & 0x3F); }
    *used = 1; return -1;
}

static void t_putc(char c, uint32_t color)
{
    if (redir_on) {
        if (redir_buf && redir_len < REDIR_CAP) redir_buf[redir_len++] = c;
        return;
    }
    if (c == '\n') { t_newline(); return; }
    if (c == '\r') { tpos = 0; return; }
    if (c == '\t') {
        int n = 4 - (tpos % 4);
        while (n--) t_putc(' ', color);
        return;
    }
    if (tpos >= T_COLS) t_newline();
    tch[tline][tpos] = c;
    tcode[tline][tpos] = 0;
    tcol[tline][tpos] = color;
    tpos++;
}

/* byte-stream writer with UTF-8 awareness: cat and dump_text share it so a
   CJK file lands in the grid as wide cells instead of being dropped. */
static void t_write(const char *s, uint32_t color);
static void t_putc_wide(uint32_t code, uint32_t color);

static int sh_width(const char *s)
{
    int w = 0;
    for (const char *p = s; *p; ) {
        if ((unsigned char)*p < 0x80) { w += 8; p++; continue; }
        int used = 1;
        int code = sh_utf8(p, &used);
        w += cjk_glyph(code) ? 16 : 8;
        p += used;
    }
    return w;
}

static void t_row(const char *l, const char *d)
{
    t_write(l, C_TEXT);
    for (int w = sh_width(l); w < 152; w += 8) t_write(" ", C_TEXT);
    t_write(d, C_TEXT_DIM);
t_write("\n", C_TEXT);
}

/* label column for readouts: pad to 13 ascii cells, cjk aware */
static void t_lab(const char *s)
{
    t_write(s, C_TEXT_DIM);
    for (int w = sh_width(s); w < 104; w += 8) t_write(" ", C_TEXT);
}

/* ---------------- Chinese input: pinyin candidates, F2 to toggle --------- */
static void print_prompt(void);

static int ime_on, ime_len, ime_sel, ime_n;
static char ime_buf[20];
static const unsigned short *ime_cands;

static void ime_reset(void)
{
    ime_len = 0; ime_buf[0] = 0; ime_n = 0; ime_sel = 0; ime_cands = 0;
}

static void ime_refresh(void)
{
    ime_cands = 0; ime_n = 0; ime_sel = 0;
    if (ime_len) ime_n = pinyin_lookup(ime_buf, &ime_cands);
}

static void ime_put(uint32_t code)
{
    unsigned char u[4]; int n = 0;
    if (code < 0x800) {
        u[n++] = (unsigned char)(0xC0 | (code >> 6));
        u[n++] = (unsigned char)(0x80 | (code & 0x3F));
    } else {
        u[n++] = (unsigned char)(0xE0 | (code >> 12));
        u[n++] = (unsigned char)(0x80 | ((code >> 6) & 0x3F));
        u[n++] = (unsigned char)(0x80 | (code & 0x3F));
    }
    if (input_len + n >= 127) return;
    for (int i = 0; i < n; i++) input[input_len++] = (char)u[i];
    input[input_len] = 0;
    t_putc_wide(code, C_TEXT);
}

static void ime_commit(void)
{
    if (ime_n > 0 && ime_cands) {
        if (ime_sel < 0 || ime_sel >= ime_n) ime_sel = 0;
        ime_put(ime_cands[ime_sel]);
    } else {
        for (int i = 0; i < ime_len && input_len < 126; i++) {
            input[input_len++] = ime_buf[i];
            t_putc(ime_buf[i], C_TEXT);
        }
        input[input_len] = 0;
    }
    ime_reset();
}

static void ime_toggle(int reprompt)
{
    char keep[128];
    int kl = input_len;
    for (int i = 0; i < kl; i++) keep[i] = input[i];
    keep[kl] = 0;

    ime_on = !ime_on;
    ime_reset();

    /* replace the prompt line with the status line, then restore the prompt */
    for (int i = 0; i < tpos; i++) { tch[tline][i] = 0; tcode[tline][i] = 0; tcol[tline][i] = C_TEXT; }
    tpos = 0;
    if (ime_on) t_write("中文输入已开启：拼音输入，空格上屏，数字选字，Esc 取消\n", C_ACCENT);
    else        t_write("中文输入已关闭\n", C_TEXT_DIM);
    if (reprompt) print_prompt();
    input_len = 0; input[0] = 0;
    for (int i = 0; i < kl && input_len < 127; i++) {
        input[input_len++] = keep[i];
        input[input_len] = 0;
        t_putc(keep[i], C_TEXT);
    }
}

static void t_write_bytes(const uint8_t *data, uint32_t size, uint32_t color)
{
    uint32_t i = 0;
    while (i < size) {
        uint8_t c = data[i];
        if (c == 0) { i++; continue; }
        if (c == '\n') { t_newline(); i++; continue; }
        if (c == '\r') { tpos = 0; i++; continue; }
        if (c == '\t') { t_putc('\t', color); i++; continue; }
        if (c < 32) { i++; continue; }
        if (c < 0x80) { t_putc((char)c, color); i++; continue; }
        int need = 2;
        if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        if (i + (uint32_t)need > size) break;
        int used = 1, code = 0;
        code = sh_utf8((const char *)(data + i), &used);
        if (code > 0x7F && cjk_glyph(code)) t_putc_wide((uint32_t)code, color);
        else t_putc('?', color);
        i += (uint32_t)(used > 0 ? used : 1);
    }
}

static void t_write(const char *s, uint32_t color)
{
    if (redir_on) {                       /* redirection keeps the raw bytes */
        while (*s) t_putc(*s++, color);
        return;
    }
    for (const char *p = s; *p; ) {
        unsigned char b = (unsigned char)*p;
        if (b < 0x80) { t_putc((char)b, color); p++; continue; }
        int used = 1;
        int code = sh_utf8(p, &used);
        if (code > 0x7F && cjk_glyph(code)) t_putc_wide((uint32_t)code, color);
        else if (code > 0x7F) t_putc('?', color);   /* visibly missing glyph */
        else p++;
        if (code > 0x7F) p += used;
    }
}

/* --------------------------------------------------------------- helpers */
static void str_append(char *dst, const char *src)
{
    while (*dst) dst++;
    while ((*dst++ = *src++)) ;
}

static void num_to_str(uint32_t v, char *out)
{
    char buf[16];
    int n = 0;
    if (v == 0) buf[n++] = '0';
    while (v) { buf[n++] = (char)('0' + v % 10); v /= 10; }
    int i = 0;
    while (n) out[i++] = buf[--n];
    out[i] = 0;
}

static void fmt_size(uint32_t size, char *out)
{
    if (size < 1024) {
        num_to_str(size, out);
        str_append(out, " B");
    } else if (size < 1024 * 1024) {
        num_to_str(size / 1024, out);
        str_append(out, " KB");
    } else {
        num_to_str(size / (1024 * 1024), out);
        str_append(out, " MB");
    }
}

static void make_abs(const char *arg, char *out, int max)
{
    if (arg[0] == '/') {
        strncpy(out, arg, max - 1);
        out[max - 1] = 0;
        return;
    }
    int n;
    if (strcmp(cwd, "/") == 0) {
        out[0] = '/';
        out[1] = 0;
        n = 1;
    } else {
        strncpy(out, cwd, max - 1);
        out[max - 1] = 0;
        n = (int)strlen(out);
        if (n < max - 1) { out[n++] = '/'; out[n] = 0; }
    }
    /* r7: bounded join.  The old str_append(out, arg) wrote past the end of
       out[] whenever cwd + "/" + arg exceeded max (cwd alone can be 159). */
    for (int i = 0; arg[i] && n < max - 1; i++) out[n++] = arg[i];
    out[n] = 0;
}

/* r7: returns 0 on success, -1 when the canonical path does not fit in max.
   max used to be ignored entirely: eight 39-char components built a 319-byte
   string into cmd_cd's 160-byte stack buffer. */
static int canonical(const char *in, char *out, int max)
{
    char stack[8][64];
    int slen[8];
    int depth = 0;
    char buf[200];
    if (max < 2) return -1;
    strncpy(buf, in, 199);
    buf[199] = 0;

    char *p = buf;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char comp[64];
        int n = 0;
        while (*p && *p != '/' && n < 63) comp[n++] = *p++;
        while (*p && *p != '/') p++;
        comp[n] = 0;
        if (strcmp(comp, ".") == 0) continue;
        if (strcmp(comp, "..") == 0) { if (depth > 0) depth--; continue; }
        if (depth < 8) { memcpy(stack[depth], comp, (size_t)n + 1); slen[depth] = n; depth++; }
    }
    out[0] = 0;
    if (depth == 0) { out[0] = '/'; out[1] = 0; return 0; }
    int pos = 0;
    for (int i = 0; i < depth; i++) {
        if (pos + 1 + slen[i] > max - 1) { out[0] = 0; return -1; }
        out[pos++] = '/';
        memcpy(out + pos, stack[i], (size_t)slen[i]);
        pos += slen[i];
        out[pos] = 0;
    }
    return 0;
}


/* ---------------------------------------------------------------- dmesg */
static void dmesg_line(char *ln, int len)
{
    uint32_t color = C_TEXT;
    if (strstr(ln, "EXCEPTION") || strstr(ln, "panic") || strstr(ln, "FAIL")) color = C_ERR;
    else if (strstr(ln, "OK") || strstr(ln, "ready") || strstr(ln, "mounted")) color = C_OK;
    else if (ln[0] == '[') color = C_TEXT_DIM;
    (void)len;
    t_write(ln, color);
}

static void cmd_dmesg(const char *arg)
{
    int clear = arg && arg[0] == '-' && (arg[1] == 'c' || arg[1] == 'C');
    static char buf[16385];
    int n = klog_read(buf, sizeof(buf));
    if (n <= 0) { t_write("内核日志为空\n", C_TEXT_DIM); return; }
    t_write("dmesg: 内核日志（环形缓冲 16 KiB）\n", C_ACCENT);
    int i = 0;
    while (i < n) {
        int j = i;
        while (j < n && buf[j] != '\n') j++;
        char save = buf[j];
        buf[j] = 0;
        dmesg_line(buf + i, j - i);
        buf[j] = save;
        t_write("\n", C_TEXT);
        i = j + 1;
    }
    if (clear) { klog_clear(); t_write("已清空内核日志\n", C_TEXT_DIM); }
}

/* ---------------------------------------------------------------- ktest */
static void cmd_ktest(void)
{
    static ktest_item_t items[20];
    int n = ktest_run(items, 20);
    int pass = 0;
    t_write("内核自检\n", C_ACCENT);
    for (int i = 0; i < n; i++) {
        int ok = items[i].ok;
        if (ok) pass++;
        t_write("  ", C_TEXT);
        t_write(ok ? "[通过] " : "[失败] ", ok ? C_OK : C_ERR);
        t_write(items[i].name, ok ? C_TEXT : C_ERR);
        int w = sh_width(items[i].name) + 24;
        for (; w < 104; w += 8) t_write(" ", C_TEXT);
        t_write(items[i].detail, C_TEXT_DIM);
        t_write("\n", C_TEXT);
    }
    char b[48];
    ksnprintf(b, sizeof(b), "%d/%d 项通过", pass, n);
    t_write(pass == n ? "全部通过：内核子系统正常\n" : "有项目失败，请查看上方明细\n",
            pass == n ? C_OK : C_ERR);
    t_write(b, pass == n ? C_OK : C_ERR);
    t_write("\n", C_TEXT);
}

/* ---------------------------------------------------------------- banner */
static void print_prompt(void)
{
    t_write("omerata:", C_ACCENT);
    t_write(cwd, C_TEXT);
    t_write("$ ", C_ACCENT);
    input_len = 0;
}

static void cmd_pkg(const char *arg)
{
    char name[96], path[128];
    if (!arg || !*arg) { t_write("usage: pkg list | pkg verify <name> | pkg install <name> | pkg remove <name>\n", C_TEXT_DIM); return; }
    if (!strcmp(arg, "list")) {
        fs_dirent_t de[16]; int n = 0;
        if (fs_listdir("/home/user/Apps", de, 16, &n) == 0) {
            for (int i = 0; i < n; i++) {
                int L = (int)strlen(de[i].name);
                if (L <= 5 || strcmp(de[i].name + L - 5, ".copk")) continue;
                char id[24]; int k = 0;
                while (k < L - 5 && k < 23) { id[k] = de[i].name[k]; k++; }
                id[k] = 0;
                char bin[48];
                ksnprintf(bin, sizeof(bin), "/bin/%s.copk", id);
                int inst = (fs_stat(bin, &(fs_node_t){0}) == 0);
                t_write("  ", C_TEXT); t_write(de[i].name, C_TEXT);
                if (inst) t_write("   [installed]", RGB(30,140,80));
                t_write("\n", C_TEXT);
            }
        }
        return;
    }
    const char *p = arg;
    char verb[16]; int vn = 0;
    while (*p && *p != ' ' && vn < 15) verb[vn++] = *p++;
    verb[vn] = 0; while (*p == ' ') p++;
    if (!*p) { t_write("pkg: missing package name\n", C_ERR); return; }
    int j = 0; while (p[j] && j < 90) { name[j] = p[j]; j++; } name[j] = 0;
    if (name[0] == '/') { strcpy(path, name); }
    else { strcpy(path, "/home/user/Apps/"); strcat(path, name); }
    int n = (int)strlen(path);
    if (n < 5 || strcmp(path + n - 5, ".copk")) strcat(path, ".copk");
    char msg[96]; int rc;
    if (!strcmp(verb, "verify")) {
        rc = cas_verify(path, msg, sizeof(msg));
        klog("pkg: verify %s rc=%d msg=%s", path, rc, msg);
        t_write(rc == 0 ? "verified: " : "failed: ", rc == 0 ? RGB(30,140,80) : C_ERR);
        t_write(msg, rc == 0 ? C_TEXT : C_ERR); t_write("\n", C_TEXT);
    } else if (!strcmp(verb, "install")) {
        rc = cas_install(path, msg, sizeof(msg));
        klog("pkg: install %s rc=%d msg=%s", path, rc, msg);
        t_write(rc == 0 ? "installed: " : "failed: ", rc == 0 ? RGB(30,140,80) : C_ERR);
        t_write(msg, rc == 0 ? C_TEXT : C_ERR); t_write("\n", C_TEXT);
    } else if (!strcmp(verb, "remove")) {
        char dst[64];
        int k = 0; while (name[k] && k < 40) { dst[k] = name[k]; k++; } dst[k] = 0;
        /* strip a trailing .copk so both spellings work */
        int L = (int)strlen(dst);
        if (L > 5 && !strcmp(dst + L - 5, ".copk")) dst[L - 5] = 0;
        char out[96];
        rc = cas_uninstall(dst, out, sizeof(out));
        klog("pkg: remove %s rc=%d msg=%s", dst, rc, out);
        t_write(rc == 0 ? "uninstalled: " : "failed: ", rc == 0 ? RGB(30,140,80) : C_ERR);
        t_write(out, rc == 0 ? C_TEXT : C_ERR); t_write("\n", C_TEXT);
    } else {
        t_write("pkg: unknown action\n", C_ERR);
    }
}

/* --------------------------------------------------- copy / move / tasks */
static const char *task_state_name(int st)
{
    switch (st) {
    case 1: return "ready";
    case 2: return "running";
    case 3: return "zombie";
    case 4: return "idle";
    default: return "free";
    }
}

/* ---- grep / man ---- */
static void sub_split(const char *arg, char *sub, int cap, const char **rest);
static const char *str_contains(const char *hay, const char *needle)
{
    if (!*needle) return hay;
    for (; *hay; hay++) {
        const char *h = hay, *n = needle;
        while (*h && *n && *h == *n) { h++; n++; }
        if (!*n) return hay;
    }
    return 0;
}

/* ---- permissions / aliases / paging ---- */
static void perms_str(uint16_t mode, char *out)
{
    out[0] = (mode & 0xF000) == 0x4000 ? 'd' : '-';
    const char *rwx = "rwxrwxrwx";
    for (int i = 0; i < 9; i++) out[i + 1] = (mode & (1u << (8 - i))) ? rwx[i] : '-';
    out[10] = 0;
}

#define ALIAS_MAX 8
static char al_k[ALIAS_MAX][16];
static char al_v[ALIAS_MAX][72];
static int  al_n;

static void al_set(const char *k, const char *v)
{
    int kl = 0;
    while (k[kl] && kl < 15) kl++;
    if (!kl) return;
    for (int i = 0; i < al_n; i++) {
        if (!strcmp(al_k[i], k)) {
            int n = 0;
            while (v[n] && n < 71) { al_v[i][n] = v[n]; n++; }
            al_v[i][n] = 0;
            return;
        }
    }
    if (al_n >= ALIAS_MAX) return;
    int n = 0;
    while (k[n] && n < 15) { al_k[al_n][n] = k[n]; n++; }
    al_k[al_n][n] = 0;
    n = 0;
    while (v[n] && n < 71) { al_v[al_n][n] = v[n]; n++; }
    al_v[al_n][n] = 0;
    al_n++;
}

/* replaces the leading word when it matches an alias, keeping the arguments */
static void alias_expand(const char *in, char *out, int cap)
{
    char k[16]; int kn = 0;
    const char *p = in;
    while (*p == ' ') p++;
    while (*p && *p != ' ' && kn < 15) k[kn++] = *p++;
    k[kn] = 0;
    for (int i = 0; i < al_n; i++) {
        if (strcmp(al_k[i], k)) continue;
        int n = 0;
        const char *v = al_v[i];
        while (*v && n < cap - 1) out[n++] = *v++;
        while (*p == ' ') p++;
        if (*p) {
            if (n < cap - 1) out[n++] = ' ';
            while (*p && n < cap - 1) out[n++] = *p++;
        }
        out[n] = 0;
        return;
    }
    int n = 0; p = in;
    while (*p && n < cap - 1) out[n++] = *p++;
    out[n] = 0;
}

static void cmd_alias(const char *arg)
{
    if (!arg || !*arg) {
        for (int i = 0; i < al_n; i++) {
            t_write("  ", C_TEXT_DIM);
            t_write(al_k[i], C_ACCENT);
            t_write("=", C_TEXT_DIM);
            t_write(al_v[i], C_TEXT);
            t_write("\n", C_TEXT);
        }
        if (!al_n) t_write("(no aliases)\n", C_TEXT_DIM);
        return;
    }
    char key[16];
    int n = 0;
    while (arg[n] && arg[n] != '=' && n < 15) { key[n] = arg[n]; n++; }
    key[n] = 0;
    if (arg[n] != '=') { t_write("usage: alias name=command\n", C_TEXT_DIM); return; }
    al_set(key, arg + n + 1);
    t_write("alias ", C_TEXT_DIM); t_write(key, C_ACCENT); t_write("=", C_TEXT_DIM);
    t_write(arg + n + 1, C_TEXT); t_write("\n", C_TEXT);
}

/* print COUNT lines starting at line FROM (0 based) of a text buffer */
static void print_line_range(const char *src, int from, int count)
{
    int ln = 0;
    const char *p = src;
    while (*p && ln < from) { if (*p == '\n') ln++; p++; }
    int printed = 0;
    while (*p && printed < count) {
        const char *e = p;
        while (*e && *e != '\n') e++;
        char line[200];
        int tl = (int)(e - p);
        if (tl > 199) tl = 199;
        for (int i = 0; i < tl; i++) line[i] = p[i];
        line[tl] = 0;
        t_write(line, C_TEXT);
        t_write("\n", C_TEXT);
        printed++;
        p = *e ? e + 1 : e;
    }
}

static int count_all_lines(const char *s)
{
    if (!*s) return 0;
    int n = 0;
    for (const char *p = s; *p; p++) if (*p == '\n') n++;
    if (s[0] && s[strlen(s) - 1] != '\n') n++;
    return n;
}

/* shared front half: parse "N path" or just "path", default 5 lines */
static const char *page_source(const char *arg, int *want, char *heap_out_src, uint32_t *out_len)
{
    (void)heap_out_src; (void)out_len;
    *want = 5;
    const char *p = arg;
    while (*p == ' ') p++;
    int digits = 0, n = 0;
    while (*p >= '0' && *p <= '9') { n = n * 10 + (*p - '0'); p++; digits++; }
    if (digits) *want = n ? n : 1;
    while (*p == ' ') p++;
    return p;
}

static void cmd_head(const char *arg)
{
    int want;
    const char *file = page_source(arg, &want, 0, 0);
    char *heap = 0;
    const char *src = 0;
    if (*file) {
        char path[200];
        make_abs(file, path, sizeof(path));
        heap = (char *)kmalloc(4096);
        if (!heap) { t_write("head: out of memory\n", C_ERR); return; }
        uint32_t sz = 0;
        if (fs_readfile(path, heap, 4095, &sz) != 0) {
            t_write("head: cannot read\n", C_ERR);
            kfree(heap);
            return;
        }
        heap[sz] = 0;
        src = heap;
    } else if (pipe_text) {
        src = pipe_text;
    } else {
        t_write("usage: head [n] <file>   or   cmd | head n\n", C_TEXT_DIM);
        return;
    }
    print_line_range(src, 0, want);
    if (heap) kfree(heap);
}

static void cmd_tail(const char *arg)
{
    int want;
    const char *file = page_source(arg, &want, 0, 0);
    char *heap = 0;
    const char *src = 0;
    if (*file) {
        char path[200];
        make_abs(file, path, sizeof(path));
        heap = (char *)kmalloc(4096);
        if (!heap) { t_write("tail: out of memory\n", C_ERR); return; }
        uint32_t sz = 0;
        if (fs_readfile(path, heap, 4095, &sz) != 0) {
            t_write("tail: cannot read\n", C_ERR);
            kfree(heap);
            return;
        }
        heap[sz] = 0;
        src = heap;
    } else if (pipe_text) {
        src = pipe_text;
    } else {
        t_write("usage: tail [n] <file>   or   cmd | tail n\n", C_TEXT_DIM);
        return;
    }
    int total = count_all_lines(src);
    int from = total - want;
    if (from < 0) from = 0;
    print_line_range(src, from, want);
    if (heap) kfree(heap);
}

static void cmd_grep(const char *arg)
{
    char pat[41], file[97];
    const char *rest;
    sub_split(arg, pat, sizeof(pat), &rest);
    int fn = 0;
    while (*rest && *rest != ' ' && fn < 96) file[fn++] = *rest++;
    file[fn] = 0;
    if (!pat[0]) { t_write("usage: grep <pattern> <file>  |  cmd | grep <pattern>\n", C_TEXT_DIM); return; }

    char *heap = 0;
    const char *src;
    if (file[0]) {
        heap = (char *)kmalloc(4096);
        if (!heap) { t_write("grep: out of memory\n", C_ERR); return; }
        uint32_t sz = 0;
        if (fs_readfile(file, heap, 4095, &sz) != 0) {
            t_write("grep: cannot read ", C_ERR); t_write(file, C_ERR); t_write("\n", C_ERR);
            kfree(heap);
            return;
        }
        heap[sz] = 0;
        src = heap;
    } else if (pipe_text) {
        src = pipe_text;
    } else {
        t_write("usage: grep <pattern> <file>  |  cmd | grep <pattern>\n", C_TEXT_DIM);
        return;
    }

    const char *ln = src;
    int line_no = 1, hits = 0;
    while (*ln) {
        const char *e = ln;
        while (*e && *e != '\n') e++;
        int len = (int)(e - ln);
        char tmp[160];
        int tl = len < 159 ? len : 159;
        for (int i = 0; i < tl; i++) tmp[i] = ln[i];
        tmp[tl] = 0;
        const char *hit = str_contains(tmp, pat);
        if (hit) {
            char num[10]; num_to_str((uint32_t)line_no, num);
            t_write(num, C_TEXT_FAINT); t_write(": ", C_TEXT_DIM);
            int pre = (int)(hit - tmp);
            char seg[160];
            for (int i = 0; i < pre; i++) seg[i] = tmp[i];
            seg[pre] = 0;
            if (pre) t_write(seg, C_TEXT_DIM);
            t_write(pat, C_ACCENT);
            t_write(hit + strlen(pat), C_TEXT);
            t_write("\n", C_TEXT);
            hits++;
        }
        line_no++;
        ln = *e ? e + 1 : e;
    }
    if (!hits) t_write("grep: no match\n", C_TEXT_DIM);
    if (heap) kfree(heap);
}

static void cmd_users(void)
{
    int cur = user_current();
    for (int i = 0; i < user_count(); i++) {
        t_write(i == cur ? "  * " : "    ", i == cur ? C_ACCENT : C_TEXT_DIM);
        t_write(user_name(i), i == cur ? C_TEXT : C_TEXT_DIM);
        for (uint32_t k = strlen(user_name(i)); k < 12; k++) t_write(" ", C_TEXT);
        char b[16]; num_to_str((uint32_t)user_uid(i), b);
        t_write("uid=", C_TEXT_DIM); t_write(b, C_TEXT_DIM);
        t_write("  ", C_TEXT_DIM); t_write(user_home(i), C_TEXT_DIM);
        t_write("\n", C_TEXT);
    }
}

static void cmd_useradd(const char *arg)
{
    if (!arg || !*arg) { t_write("usage: useradd <name>\n", C_TEXT_DIM); return; }
    char nm[16]; int n = 0;
    while (arg[n] && arg[n] != ' ' && n < 15) { nm[n] = arg[n]; n++; }
    nm[n] = 0;
    int rc = user_add(nm);
    if (rc == -1) { t_write("useradd: user already exists\n", C_ERR); return; }
    if (rc != 0) { t_write("useradd: no room in the account table\n", C_ERR); return; }
    int i = user_find(nm);
    t_write("added ", C_TEXT_DIM); t_write(nm, C_ACCENT);
    t_write("  uid=", C_TEXT_DIM);
    char b[16]; num_to_str((uint32_t)user_uid(i), b); t_write(b, C_TEXT);
    t_write("  home=", C_TEXT_DIM); t_write(user_home(i), C_TEXT);
    t_write("  (default password: guest)\n", C_TEXT_DIM);
}

static void cmd_su(const char *arg)
{
    const char *want = (arg && *arg) ? arg : "root";
    char nm[16]; int n = 0;
    while (want[n] && want[n] != ' ' && n < 15) { nm[n] = want[n]; n++; }
    nm[n] = 0;
    if (user_switch(nm)) { t_write("su: no such user: ", C_ERR); t_write(nm, C_ERR); t_write("\n", C_ERR); return; }
    fs_mkdir(user_cur_home());           /* /root and friends appear on demand */
    shell_set_cwd(user_cur_home());
    t_write("switched to ", C_TEXT_DIM); t_write(user_cur_name(), C_ACCENT);
    t_write("  uid=", C_TEXT_DIM);
    char b[16]; num_to_str((uint32_t)user_cur_uid(), b); t_write(b, C_TEXT);
    t_write("  cwd=", C_TEXT_DIM); t_write(user_cur_home(), C_TEXT);
    t_write("\n", C_TEXT_DIM);
}

/* ---- tree / du / more ---- */
static void files_join_ls(const char *dir, const char *name, char *out, int cap);
static void dump_text(const char *data, uint32_t size);
static void tree_walk(const char *path, int depth, int maxd)
{
    fs_dirent_t ents[40];
    int n = 0;
    if (fs_listdir(path, ents, 40, &n)) return;
    for (int i = 0; i < n; i++) {
        for (int d = 0; d < depth; d++) t_write("  ", C_TEXT_DIM);
        if (ents[i].type == FS_TYPE_DIR) {
            t_write("+ ", C_ACCENT);
            t_write(ents[i].name, C_ACCENT);
            t_write("/", C_TEXT_DIM);
        } else {
            t_write("- ", C_TEXT_DIM);
            t_write(ents[i].name, C_TEXT);
            char sz[24]; fmt_size(ents[i].size, sz);
            t_write("  ", C_TEXT_DIM); t_write(sz, C_TEXT_DIM);
        }
        t_write("\n", C_TEXT);
        if (ents[i].type == FS_TYPE_DIR && depth + 1 < maxd) {
            char sub[200];
            files_join_ls(path, ents[i].name, sub, sizeof(sub));
            tree_walk(sub, depth + 1, maxd);
        }
    }
}

static void cmd_tree(const char *arg)
{
    int maxd = 3;
    const char *p = arg;
    while (*p == ' ') p++;
    int digits = 0, nn = 0;
    while (*p >= '0' && *p <= '9') { nn = nn * 10 + (*p - '0'); p++; digits++; }
    if (digits) maxd = nn ? nn : 1;
    while (*p == ' ') p++;
    char path[200];
    if (*p) make_abs(p, path, sizeof(path));
    else strcpy(path, cwd);
    fs_node_t nd;
    if (fs_stat(path, &nd)) { t_write("tree: cannot access ", C_ERR); t_write(path, C_ERR); t_write("\n", C_ERR); return; }
    t_write(path, C_ACCENT); t_write("/\n", C_ACCENT);
    tree_walk(path, 0, maxd);
}

static uint32_t du_walk(const char *path, int depth, int *files)
{
    fs_node_t nd;
    if (fs_stat(path, &nd)) return 0;
    if (nd.type != FS_TYPE_DIR) { (*files)++; return nd.size; }
    if (depth > 4) return 0;
    fs_dirent_t ents[40];
    int n = 0;
    if (fs_listdir(path, ents, 40, &n)) return 0;
    uint32_t total = 0;
    for (int i = 0; i < n; i++) {
        if (ents[i].name[0] == '.' ) continue;
        char sub[200];
        files_join_ls(path, ents[i].name, sub, sizeof(sub));
        total += du_walk(sub, depth + 1, files);
    }
    return total;
}

static void cmd_du(const char *arg)
{
    char path[200];
    if (arg && *arg) make_abs(arg, path, sizeof(path));
    else strcpy(path, cwd);
    int files = 0;
    uint32_t total = du_walk(path, 0, &files);
    char sz[24]; fmt_size(total, sz);
    t_write("  ", C_TEXT_DIM); t_write(sz, C_TEXT);
    t_write("  ", C_TEXT_DIM);
    char b[16]; num_to_str((uint32_t)files, b);
    t_write(b, C_TEXT_DIM); t_write(" files  ", C_TEXT_DIM);
    t_write(path, C_TEXT); t_write("\n", C_TEXT);
}

/* ---- more: 18 line pages, Enter advances, q quits ---- */
static char *more_buf;
static int more_len, more_pos, more_active;

static void more_end(void)
{
    more_active = 0;
    if (more_buf) { kfree(more_buf); more_buf = 0; }
    more_len = more_pos = 0;
}

static void more_page(void)
{
    if (!more_buf) { more_end(); return; }
    int start = more_pos, n = 0;
    while (more_pos < more_len) {
        if (more_buf[more_pos] == '\n') {
            n++;
            more_pos++;
            if (n >= 18) break;
            continue;
        }
        more_pos++;
    }
    for (int i = start; i < more_pos; i++) {
        char ch = more_buf[i];
        if (ch == '\n') t_putc('\n', C_TEXT);
        else if (ch == '\t') t_putc('\t', C_TEXT);
        else if (ch >= 32) t_putc(ch, C_TEXT);
    }
    if (more_pos < more_len) {
        char pct[24] = "  -- more (";
        char b[8]; num_to_str((uint32_t)((long)more_pos * 100 / more_len), b);
        str_append(pct, b); str_append(pct, "%)  Enter next  q quit --\n");
        t_write(pct, C_TEXT_DIM);
    } else {
        more_end();
    }
}

static void cmd_more(const char *arg)
{
    const char *file = arg;
    while (*file == ' ') file++;
    char *buf = (char *)kmalloc(4096);
    if (!buf) { t_write("more: out of memory\n", C_ERR); return; }
    uint32_t sz = 0;
    int got = 0;
    if (*file) {
        char path[200];
        make_abs(file, path, sizeof(path));
        if (fs_readfile(path, buf, 4095, &sz) == 0) got = 1;
    } else if (pipe_text) {
        uint32_t l = (uint32_t)strlen(pipe_text);
        if (l > 4095) l = 4095;
        for (uint32_t i = 0; i < l; i++) buf[i] = pipe_text[i];
        sz = l; got = 1;
    }
    if (!got) {
        t_write("usage: more <file>   or   cmd | more\n", C_TEXT_DIM);
        kfree(buf);
        return;
    }
    buf[sz] = 0;
    more_buf = buf; more_len = (int)sz; more_pos = 0; more_active = 1;
    int lines = 0;
    for (uint32_t i = 0; i < sz; i++) if (buf[i] == '\n') lines++;
    if (lines <= 18) {                     /* fits on one screen: no pager */
        dump_text(buf, sz);
        more_end();
        return;
    }
    more_page();
}

static void cmd_chmod(const char *arg)
{
    char mode[10], path[200];
    const char *rest;
    sub_split(arg, mode, sizeof(mode), &rest);
    int fn = 0;
    while (*rest && *rest != ' ' && fn < 199) path[fn++] = *rest++;
    path[fn] = 0;
    if (!mode[0] || !path[0]) { t_write("usage: chmod 644 <file>\n", C_TEXT_DIM); return; }
    uint32_t m = 0;
    for (int i = 0; mode[i]; i++) {
        if (mode[i] < '0' || mode[i] > '7') { t_write("chmod: octal digits only\n", C_ERR); return; }
        m = m * 8u + (uint32_t)(mode[i] - '0');
    }
    char abs[200];
    make_abs(path, abs, sizeof(abs));
    int rc = fs_chmod(abs, (uint16_t)(m & 0x0FFF));
    if (rc != 0) { t_write("chmod: cannot change ", C_ERR); t_write(abs, C_ERR); t_write("\n", C_ERR); return; }
    char perms[12]; perms_str((uint16_t)(0x8000 | (m & 0x0FFF)), perms);
    t_write("mode ", C_TEXT_DIM); t_write(perms, C_ACCENT);
    t_write(" on ", C_TEXT_DIM); t_write(abs, C_TEXT); t_write("\n", C_TEXT);
}

static void cmd_stat(const char *arg)
{
    if (!arg || !*arg) { t_write("usage: stat <file>\n", C_TEXT_DIM); return; }
    char path[200];
    make_abs(arg, path, sizeof(path));
    fs_node_t nd;
    if (fs_stat(path, &nd)) { t_write("stat: cannot stat ", C_ERR); t_write(path, C_ERR); t_write("\n", C_ERR); return; }
    char perms[12]; perms_str(nd.mode, perms);
    char b[24];
    t_write("  File:  ", C_TEXT_DIM); t_write(path, C_TEXT); t_write("\n", C_TEXT);
    t_write("  Mode:  ", C_TEXT_DIM); t_write(perms, C_ACCENT);
    t_write("  uid=", C_TEXT_DIM); num_to_str((uint32_t)nd.uid, b); t_write(b, C_TEXT);
    t_write("  gid=", C_TEXT_DIM); num_to_str((uint32_t)nd.gid, b); t_write(b, C_TEXT);
    t_write("\n", C_TEXT);
    t_write("  Inode: ", C_TEXT_DIM); num_to_str(nd.inode, b); t_write(b, C_TEXT);
    t_write("  Links: ", C_TEXT_DIM); num_to_str(nd.links, b); t_write(b, C_TEXT);
    t_write("\n", C_TEXT);
    t_write("  Size:  ", C_TEXT_DIM); num_to_str(nd.size, b); t_write(b, C_TEXT);
    t_write(" B", C_TEXT_DIM);
    t_write("  mtime: ", C_TEXT_DIM); num_to_str(nd.mtime, b); t_write(b, C_TEXT);
    t_write("\n", C_TEXT);
}

static void cmd_wc(const char *arg)
{
    char *heap = 0;
    const char *src;
    int mode = 0;
    const char *a = arg;
    while (a && *a == ' ') a++;
    if (a && a[0] == '-' && (a[1] == 'l' || a[1] == 'w' || a[1] == 'c')) {
        mode = a[1];
        a += 2;
        while (*a == ' ') a++;
    }
    if (a && *a) {
        char path[200];
        make_abs(a, path, sizeof(path));
        heap = (char *)kmalloc(4096);
        if (!heap) { t_write("wc: out of memory\n", C_ERR); return; }
        uint32_t sz = 0;
        if (fs_readfile(path, heap, 4095, &sz) != 0) {
            t_write("wc: cannot read\n", C_ERR);
            kfree(heap);
            return;
        }
        heap[sz] = 0;
        src = heap;
    } else if (pipe_text) {
        src = pipe_text;
    } else {
        t_write("usage: wc <file>   or   cmd | wc\n", C_TEXT_DIM);
        return;
    }

    uint32_t bytes = (uint32_t)strlen(src);
    int lines = 0, words = 0, inw = 0;
    for (const char *q = src; *q; q++) {
        if (*q == '\n') lines++;
        if (*q == ' ' || *q == '\t' || *q == '\n') inw = 0;
        else if (!inw) { inw = 1; words++; }
    }
    char b[24];
    if (mode == 0) t_write("  ", C_TEXT_DIM);
    if (mode == 0 || mode == 'l') {
        num_to_str((uint32_t)lines, b); t_write(b, C_TEXT);
        t_write(mode == 'l' ? "\n" : " lines  ", mode == 'l' ? C_TEXT : C_TEXT_DIM);
    }
    if (mode == 0 || mode == 'w') {
        num_to_str((uint32_t)words, b); t_write(b, C_TEXT);
        t_write(mode == 'w' ? "\n" : " words  ", mode == 'w' ? C_TEXT : C_TEXT_DIM);
    }
    if (mode == 0 || mode == 'c') {
        num_to_str(bytes, b); t_write(b, C_TEXT);
        t_write(mode == 'c' ? "\n" : " bytes\n", mode == 'c' ? C_TEXT : C_TEXT_DIM);
    }
    if (heap) kfree(heap);
}

static void cmd_env(const char *verb, const char *arg)
{
    if (!strcmp(verb, "env")) {
        for (int i = 0; i < env_n; i++) {
            t_write("  ", C_TEXT_DIM);
            t_write(env_k[i], C_ACCENT);
            t_write("=", C_TEXT_DIM);
            t_write(env_v[i], C_TEXT);
            t_write("\n", C_TEXT);
        }
        if (!env_n) t_write("(environment is empty)\n", C_TEXT_DIM);
        return;
    }
    if (!strcmp(verb, "unset")) {
        if (!arg || !*arg) { t_write("usage: unset <NAME>\n", C_TEXT_DIM); return; }
        char k[16]; int n = 0;
        while (arg[n] && arg[n] != ' ' && n < 15) { k[n] = arg[n]; n++; }
        k[n] = 0;
        env_unset(k);
        t_write("unset ", C_TEXT_DIM); t_write(k, C_TEXT); t_write("\n", C_TEXT);
        return;
    }
    /* export NAME=VALUE */
    if (!arg || !*arg) { t_write("usage: export NAME=VALUE\n", C_TEXT_DIM); return; }
    char key[16], val[56];
    int n = 0;
    while (arg[n] && arg[n] != '=' && n < 15) { key[n] = arg[n]; n++; }
    key[n] = 0;
    if (arg[n] != '=') { t_write("usage: export NAME=VALUE\n", C_TEXT_DIM); return; }
    const char *vp = arg + n + 1;
    int vn = 0;
    while (*vp && vn < 55) val[vn++] = *vp++;
    val[vn] = 0;
    env_set(key, val);
    t_write("exported ", C_TEXT_DIM); t_write(key, C_ACCENT); t_write("=", C_TEXT_DIM);
    t_write(val, C_TEXT); t_write("\n", C_TEXT);
}

typedef struct { const char *n; const char *u; const char *d; } man_t;

static const man_t man_tbl[] = {
    { "ls",     "ls <dir>",                    "list one directory, ext4 or virtual" },
    { "cat",    "cat <file>",                  "print a file; /proc and /dev work too" },
    { "cd",     "cd <dir>",                    "change the shell's working directory" },
    { "write",  "write <path> <text>",         "create or replace a small text file" },
    { "cp",     "cp <src> <dst>",              "copy a file, 256 KiB ceiling" },
    { "mv",     "mv <src> <dst>",              "copy then unlink the source" },
    { "rm",     "rm <path>",                   "delete a file or empty directory" },
    { "mkdir",  "mkdir <path>",                "create one directory level" },
    { "ps",     "ps",                          "kernel tasks, ticks and slice counts" },
    { "kill",   "kill <pid>",                  "stop a task, never idle or self" },
    { "mem",    "mem",                         "heap in use after kfree returns blocks" },
    { "power",  "power off|sleep|reboot",      "ACPI S5, screen sleep, keyboard reset" },
    { "grep",   "grep <pattern> <file>",       "print matching lines with line numbers" },
    { "pkg",    "pkg list|verify|install|remove", "Omerata App Script package manager" },
    { "snap",   "snap create|list|restore",    "timestamped /home snapshots" },
    { "trash",  "trash put|list|restore|empty", "the desktop wastebasket" },
    { "clip",   "clip set|get|list|clear",     "system clipboard and its history" },
    { "echo",   "echo <text>",                 "print text; add > file to redirect" },
    { "mount",  "mount",                       "show the ext4 volume geometry" },
    { "df",     "df",                          "blocks and inodes, free and used" },
    { "netstat","netstat",                     "HTTP chunked/gzip decode statistics" },
    { "gunzip", "gunzip <file.gz> [out]",      "inflate a gzip file with the Rust kernel module" },
    { "ifconfig","ifconfig [eth0 ip mask gw dns]", "show/configure NIC; DHCP lease state and counters" },
    { "dhcp",   "dhcp [status|renew|release]", "DHCP client (auto T1/T2 renew, saved lease)" },
    { "arp",    "arp [-d | <ip> <mac>]",       "show or edit the ARP cache (also /proc/arp)" },
    { "host",   "host <name|ip>",              "resolve via literal, /etc/hosts, DNS cache or DNS" },
    { "ss",     "ss",                          "TCP socket state, window/MSS/RTO and retransmit stats" },
    { "fw",     "fw [add|del|flush|default|on|off]", "kernel packet filter: rules, default policy, counters" },
    { "cron",   "cron [list|reload|run|on|off]", "scheduled commands from /home/user/.crontab" },
    { "heapcheck", "heapcheck",                "walk kernel heap: tail canaries, free list, double-free stats" },
    { "secstat",   "secstat",                  "kernel security audit counters (bad ptr, heap guard, ext4/net rejects)" },
    { "secprobe",  "secprobe",                 "send bad-pointer args to syscalls 73/79 through the dispatcher and check rejection" },
    { "tcptest","tcptest <0-8>",               "inject loss of n fresh data segments to test retransmit" },
    { "ping",   "ping [-c N] <host>",          "ICMP echo request through the kernel stack" },
    { "wget",   "wget <url> [outfile]",        "download into ext4; gzip/chunked decoded by kernel" },
};

static void cmd_man(const char *arg)
{
    if (!arg || !*arg) { t_write("usage: man <command>\n", C_TEXT_DIM); return; }
    char nm[24]; int n = 0;
    while (arg[n] && arg[n] != ' ' && n < 23) { nm[n] = arg[n]; n++; }
    nm[n] = 0;
    int total = (int)(sizeof(man_tbl) / sizeof(man_tbl[0]));
    for (int i = 0; i < total; i++) {
        if (strcmp(man_tbl[i].n, nm)) continue;
        t_write("NAME\n  ", C_TEXT_DIM); t_write(man_tbl[i].n, C_TEXT); t_write(" - ", C_TEXT_DIM);
        t_write(man_tbl[i].d, C_TEXT); t_write("\n", C_TEXT);
        t_write("SYNOPSIS\n  ", C_TEXT_DIM); t_write(man_tbl[i].u, C_ACCENT); t_write("\n", C_TEXT);
        return;
    }
    t_write("no manual entry for ", C_ERR); t_write(nm, C_ERR); t_write("\n", C_ERR);
}

/* split "<a> <b>" into two absolute paths; returns 0 when both are present */
static int two_paths(const char *arg, char *a, int acap, char *b, int bcap, const char **braw)
{
    const char *p = arg;
    while (*p == ' ') p++;
    int n = 0;
    while (*p && *p != ' ' && n < acap - 1) a[n++] = *p++;
    a[n] = 0;
    while (*p == ' ') p++;
    *braw = p;
    n = 0;
    while (*p && *p != ' ' && n < bcap - 1) b[n++] = *p++;
    b[n] = 0;
    return (a[0] && b[0]) ? 0 : -1;
}

static void path_base(const char *p, char *out, int cap)
{
    const char *b = p;
    for (int i = 0; p[i]; i++) if (p[i] == '/') b = p + i + 1;
    int n = 0;
    while (b[n] && n < cap - 1) { out[n] = b[n]; n++; }
    out[n] = 0;
}

/* copy one regular file; returns 0 or a small negative code */
static int shell_copy_file(const char *src, const char *dst)
{
    fs_node_t sn, dn;
    if (fs_stat(src, &sn)) return -1;
    if (sn.type == FS_TYPE_DIR) return -2;
    if (sn.size > 262144u) return -3;
    if (fs_stat(dst, &dn) == 0 && dn.type == FS_TYPE_DIR) return -4;
    uint8_t *buf = (uint8_t *)kmalloc(sn.size + 1);
    if (!buf) return -5;
    uint32_t got = 0;
    int rc = fs_readfile(src, buf, sn.size + 1, &got);
    if (rc == 0) rc = fs_writefile(dst, buf, got);
    kfree(buf);
    return rc;
}

static void cmd_cp(const char *arg, int move)
{
    char src[128], dst[128], abs_src[160], abs_dst[160], base[64];
    const char *raw_dst = 0;
    if (two_paths(arg, src, sizeof(src), dst, sizeof(dst), &raw_dst) != 0) {
        t_write(move ? "usage: mv <src> <dst>\n" : "usage: cp <src> <dst>\n", C_TEXT_DIM);
        return;
    }
    make_abs(src, abs_src, sizeof(abs_src));
    make_abs(dst, abs_dst, sizeof(abs_dst));

    fs_node_t n;
    if (fs_stat(abs_src, &n)) { t_write("no such file: ", C_ERR); t_write(abs_src, C_ERR); t_write("\n", C_ERR); return; }
    if (n.type == FS_TYPE_DIR) { t_write("directories are not supported yet\n", C_ERR); return; }

    int rc = shell_copy_file(abs_src, abs_dst);
    if (rc == -4) {                       /* dst is a directory: keep the name */
        path_base(abs_src, base, sizeof(base));
        int k = (int)strlen(abs_dst);
        if (k && abs_dst[k - 1] != '/') strcat(abs_dst, "/");
        strcat(abs_dst, base);
        rc = shell_copy_file(abs_src, abs_dst);
    }
    if (rc == 0 && move) rc = fs_unlink(abs_src);
    if (rc == 0) {
        t_write(move ? "moved " : "copied ", C_TEXT_DIM);
        t_write(abs_src, C_TEXT);
        t_write(" -> ", C_TEXT_DIM);
        t_write(abs_dst, C_ACCENT);
        t_write("\n", C_TEXT_DIM);
    } else {
        char b[12]; u32s((uint32_t)(-rc), b);
        t_write(move ? "mv failed (rc=" : "cp failed (rc=", C_ERR);
        t_write(b, C_ERR); t_write(")\n", C_ERR);
    }
}

static void cmd_ps(void)
{
    int count = sched_task_count();
    char b[16];
    t_write("  PID  NAME             STATE    TICKS  SLICES\n", C_TEXT_DIM);
    for (int i = 0; i < count; i++) {
        int pid = 0, st = 0; const char *nm = ""; uint32_t tk = 0, sl = 0;
        if (!sched_task_ps(i, &pid, &nm, &st, &tk, &sl)) break;
        t_write("  ", C_TEXT);
        u32s((uint32_t)pid, b);
        while (strlen(b) < 4) { str_append(b, " "); }
        t_write(b, C_TEXT);
        t_write(nm, C_TEXT);
        int pad = 18 - (int)strlen(nm);
        while (pad-- > 0) t_putc(' ', C_TEXT);
        t_write(task_state_name(st), st == 2 ? C_ACCENT : C_TEXT_DIM);
        pad = 9 - (int)strlen(task_state_name(st));
        while (pad-- > 0) t_putc(' ', C_TEXT);
        u32s(tk, b); t_write(b, C_TEXT);
        pad = 7 - (int)strlen(b);
        while (pad-- > 0) t_putc(' ', C_TEXT);
        u32s(sl, b); t_write(b, C_TEXT);
        t_write("\n", C_TEXT);
    }
}

static void cmd_kill(const char *arg)
{
    if (!arg || !*arg) { t_write("usage: kill <pid>\n", C_TEXT_DIM); return; }
    int pid = 0;
    for (int i = 0; arg[i] >= '0' && arg[i] <= '9'; i++) pid = pid * 10 + (arg[i] - '0');
    if (!pid) { t_write("kill: bad pid\n", C_ERR); return; }
    int rc = sched_kill(pid);
    if (rc == 0) { t_write("killed pid ", C_TEXT_DIM); u32s((uint32_t)pid, arg); t_write(arg, C_TEXT); t_write("\n", C_TEXT); }
    else if (rc == -2) t_write("kill: that is an idle task\n", C_ERR);
    else if (rc == -3) t_write("kill: cannot kill the running task\n", C_ERR);
    else t_write("kill: no such task\n", C_ERR);
}

static void cmd_help(void)
{
    t_write("可用命令\n", C_ACCENT);
    t_row("  ls [路径]", "列出 ext4 目录");
    t_row("  cd <路径>", "切换目录");
    t_row("  cat <文件>", "显示文件内容");
    t_row("  pwd", "显示当前目录");
    t_row("  mount / df", "ext4 超级块 / 块使用情况");
    t_row("  uname / uptime", "内核信息 / 开机秒数");
    t_row("  echo <文本>", "原样回显");
    t_row("  clear", "清屏");
    t_row("  reboot", "重启机器");
    t_row("  pkg list|verify|install", "管理 .copk 软件包");
    t_row("  open <应用>", "启动应用");
    t_row("  clip / trash / snap", "剪贴板 / 废纸篓 / 快照");
    t_row("  date / cal [月] [年]", "实时时钟 / 月历");
    t_row("  netstat", "HTTP gzip/chunked 解码统计（Rust 模块）");
    t_row("  gunzip <文件.gz> [输出]", "用 Rust 内核模块解压 gzip 文件");
    t_row("  ifconfig / ip / route", "网卡 MAC、IP、掩码、网关、DNS 与 DHCP 状态");
    t_row("  ifconfig eth0 <IP> [掩码] [网关] [DNS]", "手动配置静态 IPv4 地址");
    t_row("  dhcp [status|renew|release]", "DHCP 自动获取/续租/释放（T1/T2 自动续租，租约落盘）");
    t_row("  ping [-c N] <主机>", "ICMP 回显测试（内核协议栈）");
    t_row("  wget <URL> [保存路径]", "下载到 ext4（自动 gzip/chunked 解码）");
    t_row("  find <路径> <关键字>", "递归按名查找");
    t_row("  history", "最近命令");
    t_row("  ime", "中文输入法（或按 F2）");
    t_row("  dmesg [-c]", "查看内核启动日志 / 清空");
    t_row("  ktest", "内核自检（ext4、Rust 解压、DHCP、包安全等探针）");
    t_row("  /proc", "meminfo cpuinfo interrupts stat kmsg …");
}

static void files_join_ls(const char *dir, const char *name, char *out, int cap)
{
    int n = 0;
    while (dir[n] && n < cap - 2) { out[n] = dir[n]; n++; }
    if (n && out[n - 1] != '/') out[n++] = '/';
    int k = 0;
    while (name[k] && n < cap - 1) out[n++] = name[k++];
    out[n] = 0;
}

static void cmd_ls(const char *arg)
{
    char path[200];
    char full[200];
    int lf = 0;

    if (arg && arg[0] == '-' && arg[1] == 'l') {
        lf = 1;
        arg += 2;
        while (*arg == ' ') arg++;
    }
    if (!arg || !*arg) strcpy(path, cwd);
    else make_abs(arg, path, sizeof(path));

    fs_node_t node;
    if (fs_stat(path, &node)) {
        t_write("ls: cannot access '", C_ERR);
        t_write(path, C_ERR);
        t_write("'\n", C_ERR);
        return;
    }
    if (node.type != FS_TYPE_DIR) {
        char sz[24] = {0};
        fmt_size(node.size, sz);
        t_write("  ", C_TEXT);
        t_write(path, C_TEXT);
        t_write("   ", C_TEXT);
        t_write(sz, C_TEXT_DIM);
        t_write("\n", C_TEXT);
        return;
    }

    fs_dirent_t ents[40];
    int count = 0;
    if (fs_listdir(path, ents, 40, &count)) {
        t_write("ls: read error\n", C_ERR);
        return;
    }

    for (int i = 0; i < count; i++) {
        char sz[24] = {0};
        if (ents[i].type != FS_TYPE_DIR) fmt_size(ents[i].size, sz);
        else strcpy(sz, "目录");

        if (lf) {
            /* one stat per entry: only -l pays the extra inode read */
            files_join_ls(path, ents[i].name, full, sizeof(full));
            fs_node_t nd;
            char perms[12] = "----------";
            uint16_t uid = 1000;
            if (fs_stat(full, &nd) == 0) { perms_str(nd.mode, perms); uid = nd.uid; }
            t_write("  ", C_TEXT_DIM);
            t_write(perms, (perms[0] == 'd') ? C_ACCENT : C_TEXT);
            char ub[8] = "1000";
            num_to_str((uint32_t)uid, ub);
            t_write(uid == 1000 ? "  omerata " : "  root    ", C_TEXT_DIM);
            t_write(ents[i].name, ents[i].type == FS_TYPE_DIR ? C_ACCENT : C_TEXT);
            for (int pad = sh_width(ents[i].name); pad < 160; pad += 8) t_write(" ", C_TEXT);
            t_write(sz, C_TEXT_DIM);
            t_write("\n", C_TEXT);
            continue;
        }
        t_write(ents[i].type == FS_TYPE_DIR ? "  [d] " : "  [f] ",
                ents[i].type == FS_TYPE_DIR ? C_ACCENT : C_TEXT_DIM);
        t_write(ents[i].name, ents[i].type == FS_TYPE_DIR ? C_ACCENT : C_TEXT);
        for (int pad = sh_width(ents[i].name); pad < 176; pad += 8) t_write(" ", C_TEXT);
        t_write(sz, C_TEXT_DIM);
        t_write("\n", C_TEXT);
        (void)full;
    }
    char total[64] = "  ";
    num_to_str((uint32_t)count, total + 2);
    str_append(total, " 项\n");
    t_write(total, C_TEXT_FAINT);
}

static void dump_text(const char *data, uint32_t size)
{
    t_write_bytes((const uint8_t *)data, size, C_TEXT);
    if (size && data[size - 1] != '\n') t_write("\n", C_TEXT);
}

static void cmd_cat(const char *arg)
{
    if (!arg || !*arg) {
        if (pipe_text) {
            dump_text(pipe_text, (uint32_t)strlen(pipe_text));
            return;
        }
        t_write("cat: missing file name\n", C_ERR);
        return;
    }

    char path[200];
    make_abs(arg, path, sizeof(path));

    static char data[16384];
    uint32_t size = 0;
    int rc = fs_readfile(path, data, sizeof(data) - 1, &size);
    if (rc == -2) { t_write("cat: is a directory\n", C_ERR); return; }
    if (rc) { t_write("cat: no such file\n", C_ERR); return; }

    t_write_bytes((const uint8_t *)data, size, C_TEXT);
    if (size && data[size - 1] != '\n') t_write("\n", C_TEXT);
}

static void cmd_cd(const char *arg)
{
    char path[200];
    if (!arg || !*arg) { strcpy(cwd, "/"); return; }
    make_abs(arg, path, sizeof(path));

    fs_node_t node;
    if (fs_stat(path, &node)) { t_write("cd: no such directory\n", C_ERR); return; }
    if (node.type != FS_TYPE_DIR) { t_write("cd: not a directory\n", C_ERR); return; }

    char canon[160];
    if (canonical(path, canon, sizeof(canon))) { t_write("cd: path too long\n", C_ERR); return; }
    strcpy(cwd, canon);
}

static void cmd_mount(void)
{
    const fs_info_t *fi = fs_info();
    char b[64];

    t_write("ext4 superblock\n", C_TEXT_DIM);
    t_write("  device      /dev/hda  (LBA ", C_TEXT);
    strcpy(b, "");
    num_to_str(fi->part_lba, b);
    t_write(b, C_TEXT);
    t_write(")\n", C_TEXT);

    t_write("  volume      ", C_TEXT);
    t_write(fi->volume, C_ACCENT);
    t_write("\n", C_TEXT);

    t_write("  block size  ", C_TEXT);
    num_to_str(fi->block_size, b);
    t_write(b, C_TEXT);
    t_write(" bytes\n", C_TEXT);

    t_write("  blocks      ", C_TEXT);
    num_to_str(fi->blocks, b);
    t_write(b, C_TEXT);
    t_write("  (free ", C_TEXT);
    num_to_str(fi->free_blocks, b);
    t_write(b, C_TEXT);
    t_write(")\n", C_TEXT);

    t_write("  inodes      ", C_TEXT);
    num_to_str(fi->inodes, b);
    t_write(b, C_TEXT);
    t_write("  (inode size ", C_TEXT);
    num_to_str(fi->inode_size, b);
    t_write(b, C_TEXT);
    t_write(")\n", C_TEXT);

    t_write("  groups      ", C_TEXT);
    num_to_str(fi->groups, b);
    t_write(b, C_TEXT);
    t_write("   descriptor ", C_TEXT);
    num_to_str(fi->desc_size, b);
    t_write(b, C_TEXT);
    t_write(" bytes\n", C_TEXT);

    t_write("  features    extents", C_TEXT);
    if (fi->features_incompat & 0x0040) t_write(" + checksums", C_TEXT);
    t_write("\n", C_TEXT);
}

static void cmd_df(void)
{
    const fs_info_t *fi = fs_info();
    char b[64];
    uint32_t used = fi->blocks - fi->free_blocks;

    t_write("Filesystem      Blocks    Used    Free\n", C_TEXT_DIM);
    t_write("/dev/hda        ", C_TEXT);
    num_to_str(fi->blocks, b); t_write(b, C_TEXT);
    t_write("   ", C_TEXT);
    num_to_str(used, b); t_write(b, C_TEXT);
    t_write("   ", C_TEXT);
    num_to_str(fi->free_blocks, b); t_write(b, C_TEXT);
    t_write("\n", C_TEXT);
}


static const char *gz_err_str(int c)
{
    switch (c) {
    case -1: return "参数错误";
    case -2: return "不是有效的 gzip 头";
    case -3: return "DEFLATE 数据流损坏";
    case -4: return "解压结果超过 512 KiB 上限";
    case -5: return "CRC32 / ISIZE 校验失败";
    case -6: return "输入被截断";
    case -7: return "内核堆内存不足";
    default: return "未知错误";
    }
}

static void cmd_netstat(void)
{
    net_decode_stats_t st;
    net_decode_stats(&st);
    char b[96], ver[88];
    rustmod_version(ver, sizeof(ver));
    int saved = (int)st.plain_bytes - (int)st.raw_bytes;  /* wire bytes saved by gzip */
    t_write("HTTP 内容解码统计（内核网络层透明完成）\n", C_ACCENT);
    t_lab("请求头");
    t_write("Accept-Encoding: gzip · 自动剥离 chunked / 解压 gzip\n", C_TEXT);
    t_lab("经手响应");
    num_to_str(st.requests, b); t_write(b, C_TEXT); t_write(" 个\n", C_TEXT);
    t_lab("gzip 解压");
    num_to_str(st.gzip_ok, b); t_write(b, C_TEXT);
    t_write(" 成功 / ", C_TEXT_DIM);
    num_to_str(st.gzip_fail, b); t_write(b, st.gzip_fail ? C_ERR : C_TEXT_DIM);
    t_write(" 失败\n", C_TEXT_DIM);
    t_lab("chunked");
    num_to_str(st.chunked_ok, b); t_write(b, C_TEXT); t_write(" 个分块正文已剥离\n", C_TEXT);
    t_lab("线上正文");
    num_to_str(st.raw_bytes, b); t_write(b, C_TEXT); t_write(" bytes\n", C_TEXT);
    t_lab("解码后");
    num_to_str(st.plain_bytes, b); t_write(b, C_TEXT); t_write(" bytes\n", C_TEXT);
    t_lab("节省流量");
    if (saved < 0) { t_write("-", C_TEXT); num_to_str((uint32_t)(-saved), b); } else num_to_str((uint32_t)saved, b);
    t_write(b, C_ACCENT); t_write(" bytes\n", C_TEXT);
    t_lab("Rust 模块");
    t_write(ver, C_TEXT); t_write("\n", C_TEXT);
    t_write("  /proc/netstat 输出同样字段；系统监视器的 NETDEC 行实时采样\n", C_TEXT_DIM);
}

static void cmd_gunzip(const char *arg)
{
    char src[144], dst[144], abs_src[160], abs_dst[160];
    if (!arg || !*arg) { t_write("usage: gunzip <file.gz> [out]\n", C_TEXT_DIM); return; }
    const char *p = arg;
    while (*p == ' ') p++;
    int n = 0;
    while (*p && *p != ' ' && n < (int)sizeof(src) - 1) src[n++] = *p++;
    src[n] = 0;
    if (!src[0]) { t_write("usage: gunzip <file.gz> [out]\n", C_TEXT_DIM); return; }
    while (*p == ' ') p++;
    if (*p) {
        int k = 0;
        while (*p && *p != ' ' && k < (int)sizeof(dst) - 1) dst[k++] = *p++;
        dst[k] = 0;
    } else {
        strcpy(dst, src);
        int l = (int)strlen(dst);
        if (l > 3 && !strcmp(dst + l - 3, ".gz")) dst[l - 3] = 0;
        else strcat(dst, ".out");
    }
    make_abs(src, abs_src, sizeof(abs_src));
    make_abs(dst, abs_dst, sizeof(abs_dst));

    fs_node_t node;
    if (fs_stat(abs_src, &node)) { t_write("no such file: ", C_ERR); t_write(abs_src, C_ERR); t_write("\n", C_ERR); return; }
    if (node.type == FS_TYPE_DIR) { t_write("gunzip: 不支持目录\n", C_ERR); return; }

    const uint32_t ccap = 384u * 1024u, ocap = 512u * 1024u;
    uint8_t *cbuf = (uint8_t *)kmalloc(ccap);
    uint8_t *obuf = (uint8_t *)kmalloc(ocap);
    if (!cbuf || !obuf) {
        if (cbuf) kfree(cbuf);
        if (obuf) kfree(obuf);
        t_write("gunzip: 内核堆内存不足\n", C_ERR);
        return;
    }
    uint32_t sz = 0;
    int rr = fs_readfile(abs_src, cbuf, ccap, &sz);
    if (rr) {
        kfree(cbuf); kfree(obuf);
        t_write("gunzip: 读取失败 rc=", C_ERR); { char b[16]; u32s((uint32_t)(-rr), b); t_write(b, C_ERR); }
        t_write("（压缩文件上限 384 KiB）\n", C_ERR);
        return;
    }
    uint32_t olen = 0;
    int gr = omerta_gunzip(cbuf, sz, obuf, ocap, &olen);
    if (gr) {
        kfree(cbuf); kfree(obuf);
        char b[16];
        t_write("gunzip: 解压失败 - ", C_ERR); t_write(gz_err_str(gr), C_ERR);
        t_write(" (code ", C_ERR); u32s((uint32_t)(-gr), b); t_write(b, C_ERR); t_write(")\n", C_ERR);
        return;
    }
    int wr = fs_writefile(abs_dst, obuf, olen);
    kfree(cbuf); kfree(obuf);
    if (wr) { t_write("gunzip: 写入失败: ", C_ERR); t_write(abs_dst, C_ERR); t_write("\n", C_ERR); return; }
    char b[24];
    t_write("解压完成  ", C_TEXT_DIM); t_write(abs_src, C_TEXT);
    t_write(" -> ", C_TEXT_DIM); t_write(abs_dst, C_ACCENT); t_write("\n", C_TEXT);
    t_lab("压缩体积");
    num_to_str(sz, b); t_write(b, C_TEXT); t_write(" bytes\n", C_TEXT);
    t_lab("解压后");
    num_to_str(olen, b); t_write(b, C_TEXT); t_write(" bytes\n", C_TEXT);
    t_lab("校验");
    t_write("CRC32 + ISIZE 通过（kernel/rust/netcodec.rs）\n", C_TEXT_DIM);
}


static void ipfmt(uint32_t ip, char *b)
{
    ksnprintf(b, 20, "%u.%u.%u.%u", (ip >> 24) & 255u, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u);
}

static void ifconfig_show(void)
{
    net_info_t ni;
    net_info(&ni);
    char b[32], i1[20], i2[20], i3[20], i4[20];
    t_write("eth0: Intel e1000\n", C_ACCENT);
    if (!ni.ready) { t_write("  状态    未就绪（未发现 e1000 网卡）\n", C_ERR); return; }
    ipfmt(ni.ip, i1); ipfmt(ni.mask, i2); ipfmt(ni.gw, i3); ipfmt(ni.dns, i4);
    t_lab("  MAC");
    ksnprintf(b, sizeof(b), "%02x:%02x:%02x:%02x:%02x:%02x",
              ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5]);
    t_write(b, C_TEXT); t_write("\n", C_TEXT);
    t_lab("  IPv4");
    t_write(i1, C_TEXT); t_write("  掩码 ", C_TEXT_DIM); t_write(i2, C_TEXT);
    t_write("  网关 ", C_TEXT_DIM); t_write(i3, C_TEXT); t_write("\n", C_TEXT);
    t_lab("  DNS");
    t_write(i4, C_TEXT); t_write("\n", C_TEXT);
    t_lab("  配置");
    if (ni.dhcp == 1) {
        ipfmt(ni.dhcp_server, i1);
        t_write("DHCP 已租约 · 服务器 ", C_TEXT); t_write(i1, C_TEXT);
        u32s(ni.lease_s, b); t_write(" · 租期 ", C_TEXT_DIM); t_write(b, C_TEXT); t_write(" s", C_TEXT_DIM);
        u32s(ni.lease_age_s, b); t_write(" · 已用 ", C_TEXT_DIM); t_write(b, C_TEXT); t_write(" s\n", C_TEXT_DIM);
        if (ni.renew_stage == 1) t_write("  续租: T1 续租中（unicast REQUEST）\n", C_TEXT_DIM);
        else if (ni.renew_stage == 2) t_write("  续租: T2 重绑定中（broadcast REQUEST）\n", C_TEXT_DIM);
        else if (ni.persisted) t_write("  续租: 自动 T1/T2 · 租约已保存\n", C_TEXT_DIM);
        else t_write("  续租: 自动 T1/T2 · 租约未保存\n", C_TEXT_DIM);
    } else if (ni.dhcp == 2) {
        t_write("DHCP 已释放（保留当前 IPv4，可 dhcp 重新获取）\n", C_TEXT_DIM);
    } else if (ni.renew_stage == 3) {
        t_write("DHCP 租约已过期，正在重新获取（保留当前 IPv4）\n", C_ERR);
    } else {
        t_write("静态 / 默认地址（DHCP 未绑定，可运行 dhcp）\n", C_TEXT_DIM);
    }
    t_lab("  RX");
    u32s(ni.rx_frames, b); t_write(b, C_TEXT); t_write(" 帧 / ", C_TEXT_DIM);
    u32s(ni.rx_bytes, b); t_write(b, C_TEXT); t_write(" bytes\n", C_TEXT);
    t_lab("  TX");
    u32s(ni.tx_frames, b); t_write(b, C_TEXT); t_write(" 帧 / ", C_TEXT_DIM);
    u32s(ni.tx_bytes, b); t_write(b, C_TEXT); t_write(" bytes\n", C_TEXT);
    t_lab("  ARP");
    u32s(ni.arp_entries, b); t_write(b, C_TEXT); t_write(" 条 · 命中 ", C_TEXT_DIM);
    u32s(ni.arp_hits, b); t_write(b, C_TEXT); t_write(" · 未命中 ", C_TEXT_DIM);
    u32s(ni.arp_misses, b); t_write(b, C_TEXT); t_write(" · 学习 ", C_TEXT_DIM);
    u32s(ni.arp_learned, b); t_write(b, C_TEXT); t_write("\n", C_TEXT);
    t_lab("  DNS");
    u32s(ni.dns_cache_entries, b); t_write(b, C_TEXT); t_write(" 条 · 命中 ", C_TEXT_DIM);
    u32s(ni.dns_hits, b); t_write(b, C_TEXT); t_write(" · 查询 ", C_TEXT_DIM);
    u32s(ni.dns_queries, b); t_write(b, C_TEXT); t_write(" 次 · hosts 命中 ", C_TEXT_DIM);
    u32s(ni.hosts_hits, b); t_write(b, C_TEXT); t_write("\n", C_TEXT);
    t_write("  /proc/netdev 输出同样字段，/proc/arp 列出邻居表\n", C_TEXT_DIM);
}

static int if_split_words(const char *arg, char w[][28], int maxw)
{
    int n = 0;
    const char *p = arg ? arg : "";
    while (*p && n < maxw) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        int k = 0;
        while (*p && *p != ' ' && *p != '\t' && k < 27) w[n][k++] = *p++;
        w[n][k] = 0;
        n++;
    }
    return n;
}

static uint32_t mask_from_prefix(int pfx)
{
    if (pfx <= 0) return 0u;
    if (pfx >= 32) return 0xFFFFFFFFu;
    return 0xFFFFFFFFu << (32 - pfx);
}

static void cmd_dhcp(const char *arg);

static void cmd_ifconfig(const char *arg)
{
    char w[9][28];
    int n = if_split_words(arg, w, 9);
    if (n == 0 || (n == 1 && (!strcmp(w[0], "-a") || !strcmp(w[0], "eth0")))) {
        ifconfig_show();
        return;
    }
    if (strcmp(w[0], "eth0")) { t_write("usage: ifconfig [eth0 <ip> [netmask <m>] [gateway <gw>] [dns <dns>] | eth0 dhcp]\n", C_TEXT_DIM); return; }
    if (n == 2 && !strcmp(w[1], "dhcp")) { cmd_dhcp(""); return; }
    if (n < 2) { ifconfig_show(); return; }

    char ips[28]; int k = 0;
    for (; w[1][k] && w[1][k] != '/' && k < 27; k++) ips[k] = w[1][k];
    ips[k] = 0;
    uint32_t ip = 0, mask = 0xFFFFFF00u, gw = 0, dns = 0;
    if (net_parse_ip(ips, &ip) != 0) { t_write("ifconfig: 无效的 IPv4 地址\n", C_ERR); return; }
    if (w[1][k] == '/') {
        int pfx = 0;
        for (k++; w[1][k] >= '0' && w[1][k] <= '9'; k++) pfx = pfx * 10 + (w[1][k] - '0');
        if (pfx < 1 || pfx > 32) { t_write("ifconfig: 前缀长度需在 1..32\n", C_ERR); return; }
        mask = mask_from_prefix(pfx);
    }
    int i = 2, pos = 2;
    while (i < n) {
        if (!strcmp(w[i], "netmask") || !strcmp(w[i], "mask")) {
            if (i + 1 >= n || net_parse_ip(w[i + 1], &mask) != 0) { t_write("ifconfig: netmask 参数无效\n", C_ERR); return; }
            i += 2; pos = 3;
        } else if (!strcmp(w[i], "gateway") || !strcmp(w[i], "gw")) {
            if (i + 1 >= n || net_parse_ip(w[i + 1], &gw) != 0) { t_write("ifconfig: gateway 参数无效\n", C_ERR); return; }
            i += 2; pos = 4;
        } else if (!strcmp(w[i], "dns")) {
            if (i + 1 >= n || net_parse_ip(w[i + 1], &dns) != 0) { t_write("ifconfig: dns 参数无效\n", C_ERR); return; }
            i += 2; pos = 5;
        } else if (w[i][0] >= '0' && w[i][0] <= '9' && pos < 5) {
            uint32_t v = 0;
            if (net_parse_ip(w[i], &v) != 0) { t_write("ifconfig: 地址参数无效: ", C_ERR); t_write(w[i], C_ERR); t_write("\n", C_ERR); return; }
            if (pos == 2) mask = v;
            else if (pos == 3) gw = v;
            else dns = v;
            pos++; i++;
        } else {
            t_write("ifconfig: 不认识的参数: ", C_ERR); t_write(w[i], C_ERR); t_write("\n", C_ERR); return;
        }
    }
    int rc = net_set_config(ip, mask, gw, dns);
    if (rc == 0) {
        t_write("ifconfig: 已应用静态 IPv4 配置\n", C_ACCENT);
        ifconfig_show();
    } else if (rc == -3) t_write("ifconfig: 网关不在当前子网内（检查掩码/网关）\n", C_ERR);
    else if (rc == -2) t_write("ifconfig: IPv4 地址无效\n", C_ERR);
    else t_write("ifconfig: 网卡未就绪\n", C_ERR);
}

static void cmd_dhcp(const char *arg)
{
    char w[4][24];
    int n = if_split_words(arg, w, 4);
    net_info_t ni;
    net_info(&ni);
    if (!ni.ready) { t_write("dhcp: 网卡未就绪（未发现 e1000）\n", C_ERR); return; }
    const char *sub = n ? w[0] : "renew";
    if (!strcmp(sub, "status")) {
        if (ni.dhcp == 1) {
            char b[28], ip[20], gw[20], dn[20], sv[20];
            ipfmt(ni.ip, ip); ipfmt(ni.mask, b); ipfmt(ni.gw, gw); ipfmt(ni.dns, dn); ipfmt(ni.dhcp_server, sv);
            t_write("DHCP 已绑定\n", C_ACCENT);
            t_lab("  IPv4"); t_write(ip, C_TEXT); t_write("  掩码 ", C_TEXT_DIM); t_write(b, C_TEXT); t_write("\n", C_TEXT);
            t_lab("  网关"); t_write(gw, C_TEXT); t_write("  DNS ", C_TEXT_DIM); t_write(dn, C_TEXT); t_write("\n", C_TEXT);
            t_lab("  服务器"); t_write(sv, C_TEXT); t_write("\n", C_TEXT);
            u32s(ni.lease_s, b); t_write("  租期    ", C_TEXT_DIM); t_write(b, C_TEXT); t_write(" s\n", C_TEXT_DIM);
            u32s(ni.lease_age_s, b); t_write("  已用    ", C_TEXT_DIM); t_write(b, C_TEXT); t_write(" s\n", C_TEXT_DIM);
            u32s(ni.lease_remaining_s, b); t_write("  剩余    ", C_TEXT_DIM); t_write(b, C_TEXT); t_write(" s\n", C_TEXT_DIM);
            u32s(ni.t1_s, b); t_write("  T1/T2   ", C_TEXT_DIM); t_write(b, C_TEXT);
            u32s(ni.t2_s, b); t_write(" / ", C_TEXT_DIM); t_write(b, C_TEXT); t_write(" s\n", C_TEXT_DIM);
            u32s(ni.renew_ok, b); t_write("  续租成功 ", C_TEXT_DIM); t_write(b, C_TEXT);
            u32s(ni.renew_fail, b); t_write(" / 失败 ", C_TEXT_DIM); t_write(b, C_TEXT);
            u32s(ni.expired, b); t_write(" / 过期 ", C_TEXT_DIM); t_write(b, C_TEXT); t_write("\n", C_TEXT_DIM);
            if (ni.renew_stage == 1) t_write("  状态    T1 续租中\n", C_TEXT);
            else if (ni.renew_stage == 2) t_write("  状态    T2 重绑定中\n", C_TEXT);
            else t_write("  状态    已绑定（自动续租开启）\n", C_TEXT);
            t_write(ni.persisted ? "  持久化  已写入 /home/user/.dhcp.lease\n"
                                 : "  持久化  未保存\n", C_TEXT_DIM);
        } else if (ni.dhcp == 2) t_write("DHCP: 已释放（无活动租约，租约文件已清除）\n", C_TEXT_DIM);
        else if (ni.renew_stage == 3) t_write("DHCP: 租约已过期，正在自动重新获取（DISCOVER/REQUEST）\n", C_TEXT_DIM);
        else t_write("DHCP: 未绑定（当前为静态/默认地址）\n", C_TEXT_DIM);
        return;
    }
    if (!strcmp(sub, "release")) {
        int rc = net_dhcp_release();
        if (rc == 0) t_write("DHCP: 已发送 RELEASE\n", C_ACCENT);
        else t_write("dhcp: 当前没有可释放的租约\n", C_TEXT_DIM);
        return;
    }
    if (strcmp(sub, "renew") && strcmp(sub, "up") && strcmp(sub, "discover")) {
        t_write("usage: dhcp [status|renew|release]\n", C_TEXT_DIM); return;
    }
    t_write("DHCP: 发送 DISCOVER 广播（UDP 68 → 67）...\n", C_TEXT_DIM);
    int rc = net_dhcp(3500);
    if (rc == 0) {
        net_info(&ni);
        char b[28], ip[20], msk[20], gw[20], dn[20], sv[20];
        ipfmt(ni.ip, ip); ipfmt(ni.mask, msk); ipfmt(ni.gw, gw); ipfmt(ni.dns, dn); ipfmt(ni.dhcp_server, sv);
        t_write("DHCP: 已绑定租约\n", C_ACCENT);
        t_lab("  IPv4"); t_write(ip, C_TEXT); t_write("  掩码 ", C_TEXT_DIM); t_write(msk, C_TEXT); t_write("\n", C_TEXT);
        t_lab("  网关"); t_write(gw, C_TEXT); t_write("  DNS ", C_TEXT_DIM); t_write(dn, C_TEXT); t_write("\n", C_TEXT);
        t_lab("  服务器"); t_write(sv, C_TEXT); t_write("\n", C_TEXT);
        u32s(ni.lease_s, b); t_write("  租期    ", C_TEXT_DIM); t_write(b, C_TEXT); t_write(" s\n", C_TEXT_DIM);
    } else {
        t_write("DHCP: 获取失败（", C_ERR);
        if (rc == -2) t_write("未收到 OFFER，超时", C_ERR);
        else if (rc == -3) t_write("服务器返回 NAK", C_ERR);
        else if (rc == -4) t_write("未收到 ACK，超时", C_ERR);
        else t_write("网卡不可用", C_ERR);
        t_write("），保留原配置\n", C_ERR);
    }
}

static int parse_mac6(const char *s, uint8_t out[6])
{
    for (int i = 0; i < 6; i++) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            char c = *s++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (int)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (int)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (int)(c - 'A' + 10);
            else return -1;
        }
        out[i] = (uint8_t)v;
        if (i < 5 && *s++ != ':') return -1;
    }
    return *s == 0 ? 0 : -1;
}

static void cmd_arp(const char *arg)
{
    char w[4][28];
    int n = if_split_words(arg, w, 4);
    if (n >= 1 && (!strcmp(w[0], "-d") || !strcmp(w[0], "flush") || !strcmp(w[0], "clear"))) {
        net_arp_flush();
        t_write("arp: 已清空 ARP 缓存\n", C_ACCENT);
        return;
    }
    if (n == 2) {
        uint32_t ip = 0;
        uint8_t m[6];
        if (net_parse_ip(w[0], &ip) != 0 || parse_mac6(w[1], m) != 0) {
            t_write("usage: arp | arp -d | arp <ip> <aa:bb:cc:dd:ee:ff>\n", C_TEXT_DIM);
            return;
        }
        net_arp_set(ip, m);
        char ipb[20], mb[32], b[24];
        ipfmt(ip, ipb);
        ksnprintf(mb, sizeof(mb), "%02x:%02x:%02x:%02x:%02x:%02x",
                  m[0], m[1], m[2], m[3], m[4], m[5]);
        t_write("arp: 已加入 ", C_ACCENT); t_write(ipb, C_TEXT);
        t_write(" -> ", C_TEXT_DIM); t_write(mb, C_TEXT); t_write("\n", C_TEXT);
        return;
    }
    if (n > 0) { t_write("usage: arp | arp -d | arp <ip> <aa:bb:cc:dd:ee:ff>\n", C_TEXT_DIM); return; }
    net_arp_entry_t e[16];
    int cnt = net_arp_list(e, 16);
    net_info_t ni;
    net_info(&ni);
    char b[24], ipb[20], mb[32];
    t_write("ARP 邻居表\n", C_ACCENT);
    if (!cnt) { t_write("  （空）\n", C_TEXT_DIM); }
    for (int i = 0; i < cnt; i++) {
        ipfmt(e[i].ip, ipb);
        ksnprintf(mb, sizeof(mb), "%02x:%02x:%02x:%02x:%02x:%02x",
                  e[i].mac[0], e[i].mac[1], e[i].mac[2], e[i].mac[3], e[i].mac[4], e[i].mac[5]);
        t_write("  ", C_TEXT_DIM); t_write(ipb, C_TEXT);
        t_write("  ", C_TEXT_DIM); t_write(mb, C_TEXT);
        t_write("  ", C_TEXT_DIM); u32s(e[i].age_s, b); t_write(b, C_TEXT_DIM); t_write(" s\n", C_TEXT_DIM);
    }
    t_write("  命中 ", C_TEXT_DIM); u32s(ni.arp_hits, b); t_write(b, C_TEXT);
    t_write(" / 未命中 ", C_TEXT_DIM); u32s(ni.arp_misses, b); t_write(b, C_TEXT);
    t_write(" / 学习 ", C_TEXT_DIM); u32s(ni.arp_learned, b); t_write(b, C_TEXT); t_write("\n", C_TEXT_DIM);
}

static void cmd_host(const char *arg)
{
    char w[2][28];
    int n = if_split_words(arg, w, 2);
    if (n < 1) { t_write("usage: host <主机名或IP>\n", C_TEXT_DIM); return; }
    uint32_t ip = 0;
    int src = 0;
    if (net_resolve_ex(w[0], &ip, &src) != 0) {
        t_write("host: 无法解析 ", C_ERR); t_write(w[0], C_ERR); t_write("\n", C_ERR);
        return;
    }
    char ipb[20];
    ipfmt(ip, ipb);
    const char *srcname = src == 1 ? "IPv4 字面量" : (src == 2 ? "/etc/hosts" :
                        (src == 3 ? "DNS 缓存" : "DNS 查询"));
    t_write(w[0], C_ACCENT); t_write(" -> ", C_TEXT_DIM); t_write(ipb, C_TEXT);
    t_write("  [", C_TEXT_DIM); t_write(srcname, C_TEXT_DIM); t_write("]\n", C_TEXT_DIM);
}

static void cmd_ss(void)
{
    net_tcp_info_t t;
    net_tcp_info(&t);
    static const char *st[] = { "CLOSED", "SYN_SENT", "ESTABLISHED", "FIN_WAIT", "RESET" };
    char b[24], i1[20], i2[20];
    t_write("TCP 连接\n", C_ACCENT);
    t_lab("  状态"); t_write(st[t.state < 5 ? t.state : 0], C_TEXT); t_write("\n", C_TEXT);
    t_lab("  本地");
    ipfmt(t.local_ip, i1); t_write(i1, C_TEXT); t_write(":", C_TEXT_DIM);
    u32s(t.local_port, b); t_write(b, C_TEXT); t_write("\n", C_TEXT);
    t_lab("  对端");
    ipfmt(t.peer_ip, i2); t_write(i2, C_TEXT); t_write(":", C_TEXT_DIM);
    u32s(t.peer_port, b); t_write(b, C_TEXT); t_write("\n", C_TEXT);
    t_lab("  窗口");
    u32s(t.peer_win, b); t_write(b, C_TEXT); t_write(" · MSS ", C_TEXT_DIM);
    u32s(t.peer_mss, b); t_write(b, C_TEXT); t_write(" · RTO ", C_TEXT_DIM);
    u32s(t.rto_ms, b); t_write(b, C_TEXT); t_write(" ms\n", C_TEXT_DIM);
    t_lab("  在途");
    u32s(t.inflight, b); t_write(b, C_TEXT); t_write(" 字节 / ", C_TEXT_DIM);
    u32s(t.queued, b); t_write(b, C_TEXT); t_write(" 段\n", C_TEXT_DIM);
    t_write("统计（开机累计）\n", C_ACCENT);
    t_lab("  重传");
    u32s(t.retrans, b); t_write(b, C_TEXT); t_write(" · SYN 重试 ", C_TEXT_DIM);
    u32s(t.syn_retries, b); t_write(b, C_TEXT); t_write(" · 快速重传 ", C_TEXT_DIM);
    u32s(t.fast_retrans, b); t_write(b, C_TEXT); t_write(" · 超时 ", C_TEXT_DIM);
    u32s(t.timeouts, b); t_write(b, C_TEXT); t_write("\n", C_TEXT);
    t_lab("  RST");
    t_write("收 ", C_TEXT_DIM); u32s(t.rst_rx, b); t_write(b, C_TEXT);
    t_write(" / 发 ", C_TEXT_DIM); u32s(t.rst_tx, b); t_write(b, C_TEXT);
    t_write(" · 重复 ACK ", C_TEXT_DIM); u32s(t.dup_acks, b); t_write(b, C_TEXT);
    t_write(" · 注入丢弃 ", C_TEXT_DIM); u32s(t.dropped, b); t_write(b, C_TEXT); t_write("\n", C_TEXT);
    t_lab("  字节");
    t_write("提交 ", C_TEXT_DIM); u32s(t.bytes_sent, b); t_write(b, C_TEXT);
    t_write(" / 确认 ", C_TEXT_DIM); u32s(t.bytes_acked, b); t_write(b, C_TEXT);
    t_write(" / 接收 ", C_TEXT_DIM); u32s(t.bytes_recv, b); t_write(b, C_TEXT); t_write("\n", C_TEXT);
    t_lab("  连接");
    t_write("成功 ", C_TEXT_DIM); u32s(t.open_ok, b); t_write(b, C_TEXT);
    t_write(" / 失败 ", C_TEXT_DIM); u32s(t.open_fail, b); t_write(b, C_TEXT); t_write("\n", C_TEXT);
    t_write("  tcptest <n> 注入丢弃 n 个新数据段，可验证重传（也见 /proc/tcp）\n", C_TEXT_DIM);
}

static void cmd_tcptest(const char *arg)
{
    const char *p = arg;
    while (*p == ' ') p++;
    if (!*p) { t_write("usage: tcptest <0-8>  注入丢弃接下来 n 个新数据段\n", C_TEXT_DIM); return; }
    int n = 0, d = 0;
    while (*p >= '0' && *p <= '9') { n = n * 10 + (*p++ - '0'); d++; }
    if (!d || n > 8) { t_write("tcptest: 次数须为 0-8\n", C_ERR); return; }
    net_tcp_drop_arm(n);
    char b[12];
    u32s((uint32_t)n, b);
    t_write("已注入：接下来 ", C_TEXT); t_write(b, C_ACCENT);
    t_write(" 个新数据段不上线（队列仍会按 RTO 重传）。用 wget / 浏览器触发流量，ss 查看重传计数。\n", C_TEXT_DIM);
}


/* ------------------------------------------------------------ fw command */
static void fw_rule_text(const fw_rule_t *r, char *out, int cap)
{
    char pb[12];
    if (r->port) ksnprintf(pb, sizeof(pb), "%u", (unsigned)r->port);
    else strcpy(pb, "any");
    ksnprintf(out, (size_t)cap, "%s %s %s", r->action ? "allow" : "deny",
              fw_proto_name(r->proto), pb);
}

static int tok_uint(const char *s, int *out)
{
    if (!s || !*s) return 0;
    int v = 0;
    while (*s) {
        if (*s < '0' || *s > '9') return 0;
        v = v * 10 + (*s++ - '0');
        if (v > 1000000) return 0;
    }
    *out = v;
    return 1;
}

static void fw_show(void)
{
    fw_stats_t st;
    fw_stats(&st);
    char b[16], rb[48];
    t_write("防火墙\n", C_ACCENT);
    t_lab("  状态"); t_write(st.enabled ? "启用" : "停用", st.enabled ? C_OK : C_WARN);
    t_write(" · 规则 ", C_TEXT_DIM); u32s((uint32_t)st.nrules, b); t_write(b, C_TEXT);
    t_write(" / 16\n", C_TEXT_DIM);
    t_lab("  默认");
    t_write("入站 ", C_TEXT_DIM); t_write(st.def_in ? "允许" : "拒绝", st.def_in ? C_TEXT : C_WARN);
    t_write(" · 出站 ", C_TEXT_DIM); t_write(st.def_out ? "允许" : "拒绝", st.def_out ? C_TEXT : C_WARN);
    t_write("\n", C_TEXT);
    t_lab("  计数");
    t_write("入站 通过 ", C_TEXT_DIM); u32s(st.in_pass, b); t_write(b, C_OK);
    t_write(" 丢弃 ", C_TEXT_DIM); u32s(st.in_drop, b); t_write(b, C_ERR);
    t_write(" · 出站 通过 ", C_TEXT_DIM); u32s(st.out_pass, b); t_write(b, C_OK);
    t_write(" 丢弃 ", C_TEXT_DIM); u32s(st.out_drop, b); t_write(b, C_ERR);
    t_write("\n", C_TEXT);
    t_lab("  规则");
    int any = 0;
    for (int i = 0; i < FW_RULES; i++) {
        fw_rule_t r;
        if (fw_rule_get(i, &r) != 0) continue;
        if (!any) t_write("\n", C_TEXT);
        any = 1;
        fw_rule_text(&r, rb, sizeof(rb));
        t_write("    #", C_TEXT_DIM); u32s((uint32_t)(i + 1), b); t_write(b, C_TEXT);
        t_write("  ", C_TEXT_DIM);
        t_write(rb, r.action ? C_OK : C_ERR);
        t_write("   命中 ", C_TEXT_DIM); u32s(r.hits, b); t_write(b, C_TEXT); t_write("\n", C_TEXT);
    }
    if (!any) t_write("无规则\n", C_TEXT_DIM);
    t_write("  fw add|del|flush|default|on|off · 配置保存在 /home/user/.fw.conf（也见 /proc/fw）\n", C_TEXT_DIM);
}

static void cmd_fw(const char *arg)
{
    char tok[5][16];
    memset(tok, 0, sizeof(tok));
    const char *p = arg;
    int nt = 0;
    while (nt < 5) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        int n = 0;
        while (*p && *p != ' ' && *p != '\t' && n < 15) tok[nt][n++] = *p++;
        tok[nt][n] = 0;
        if (*p && *p != ' ' && *p != '\t') { t_write("fw: 参数过长或过多\n", C_ERR); return; }
        nt++;
    }
    while (*p == ' ' || *p == '\t') p++;
    if (*p) { t_write("fw: 参数过多\n", C_ERR); return; }

    if (nt == 0 || !strcmp(tok[0], "list") || !strcmp(tok[0], "status")) { fw_show(); return; }
    if (!strcmp(tok[0], "on") || !strcmp(tok[0], "off")) {
        int on = strcmp(tok[0], "on") == 0;
        fw_set_enabled(on);
        fw_save();
        t_write(on ? "防火墙已启用\n" : "防火墙已停用（数据包直接放行）\n", on ? C_OK : C_WARN);
        return;
    }
    if (!strcmp(tok[0], "flush")) {
        fw_flush();
        fw_save();
        t_write("已清空全部规则\n", C_TEXT);
        return;
    }
    if (!strcmp(tok[0], "add")) {
        int action = !strcmp(tok[1], "allow") ? FW_ALLOW :
                     (!strcmp(tok[1], "deny") ? FW_DENY : -1);
        int proto = -1;
        if (!strcmp(tok[2], "tcp")) proto = 6;
        else if (!strcmp(tok[2], "udp")) proto = 17;
        else if (!strcmp(tok[2], "icmp")) proto = 1;
        else if (!strcmp(tok[2], "any")) proto = 0;
        int port = 0, okp = 1;
        if (nt == 3 && proto == 1) {
            /* icmp has no ports: "fw add deny icmp" is complete on its own */
        } else if (nt == 4) {
            if (strcmp(tok[3], "any")) {
                int v = 0;
                if (!tok_uint(tok[3], &v) || v <= 0 || v > 65535) okp = 0;
                else port = v;
            }
        } else okp = 0;
        if (action < 0 || proto < 0 || !okp) {
            t_write("fw add: 用法 fw add allow|deny tcp|udp|any <端口|any> · icmp 可省略端口\n", C_ERR);
            return;
        }
        int slot = fw_add(action, (uint8_t)proto, (uint16_t)port);
        if (slot < 0) { t_write("fw: 规则表已满（最多 16 条），先 fw del 或 fw flush\n", C_ERR); return; }
        fw_save();
        fw_rule_t r; fw_rule_get(slot, &r);
        char rb[48], b[16];
        fw_rule_text(&r, rb, sizeof(rb));
        t_write("已添加规则 #", C_TEXT_DIM); u32s((uint32_t)(slot + 1), b); t_write(b, C_ACCENT);
        t_write("  ", C_TEXT_DIM); t_write(rb, action ? C_OK : C_ERR); t_write("\n", C_TEXT);
        return;
    }
    if (!strcmp(tok[0], "del")) {
        int n = 0;
        if (nt != 2 || !tok_uint(tok[1], &n) || n < 1 || n > FW_RULES) {
            t_write("fw del: 用法 fw del <规则号 1-16>\n", C_ERR);
            return;
        }
        if (fw_del(n - 1) != 0) { t_write("fw del: 没有这条规则\n", C_ERR); return; }
        fw_save();
        char b[16];
        t_write("已删除规则 #", C_TEXT_DIM); u32s((uint32_t)n, b); t_write(b, C_TEXT); t_write("\n", C_TEXT);
        return;
    }
    if (!strcmp(tok[0], "default")) {
        int dir = -1, allow = -1;
        if (!strcmp(tok[1], "in")) dir = FW_DIR_IN;
        else if (!strcmp(tok[1], "out")) dir = FW_DIR_OUT;
        if (!strcmp(tok[2], "allow")) allow = FW_ALLOW;
        else if (!strcmp(tok[2], "deny")) allow = FW_DENY;
        if (nt != 3 || dir < 0 || allow < 0) {
            t_write("fw default: 用法 fw default in|out allow|deny\n", C_ERR);
            return;
        }
        fw_set_default(dir, allow);
        fw_save();
        t_write("默认策略已更新：", C_TEXT_DIM);
        t_write(dir == FW_DIR_IN ? "入站 " : "出站 ", C_TEXT_DIM);
        t_write(allow ? "允许\n" : "拒绝\n", allow ? C_OK : C_WARN);
        return;
    }
    t_write("usage: fw [list] | fw add allow|deny <tcp|udp|any> <port|any> | fw add allow|deny icmp | fw del <n> | fw flush | fw default in|out allow|deny | fw on|off\n", C_TEXT_DIM);
}

/* ---------------------------------------------------------- cron command */
static void cron_show(void)
{
    cron_stats_t st;
    cron_stats(&st);
    char b[16];
    t_write("计划任务 cron\n", C_ACCENT);
    t_lab("  状态"); t_write(st.enabled ? "启用" : "停用", st.enabled ? C_OK : C_WARN);
    t_write(" · 任务 ", C_TEXT_DIM); u32s((uint32_t)st.loaded, b); t_write(b, C_TEXT);
    t_write(" · 已执行 ", C_TEXT_DIM); u32s(st.runs, b); t_write(b, C_TEXT);
    t_write(" · 坏行 ", C_TEXT_DIM); u32s((uint32_t)st.bad_lines, b); t_write(b, st.bad_lines ? C_WARN : C_TEXT);
    t_write("\n", C_TEXT);
    t_lab("  上次");
    if (st.last_job) {
        t_write("#", C_TEXT_DIM); u32s((uint32_t)st.last_job, b); t_write(b, C_TEXT);
        t_write("  ", C_TEXT_DIM); t_write(st.last_time, C_TEXT_DIM);
        t_write("  ", C_TEXT_DIM); t_write(st.last_cmd, C_TEXT); t_write("\n", C_TEXT);
    } else t_write("尚未执行过任务\n", C_TEXT_DIM);
    t_lab("  任务");
    int any = 0;
    for (int i = 0; i < CRON_JOBS; i++) {
        char jb[160];
        if (cron_format_job(i, jb, (int)sizeof(jb)) != 0) continue;
        if (!any) t_write("\n", C_TEXT);
        any = 1;
        t_write("    #", C_TEXT_DIM); u32s((uint32_t)(i + 1), b); t_write(b, C_ACCENT);
        t_write("  ", C_TEXT_DIM); t_write(jb, C_TEXT); t_write("\n", C_TEXT);
    }
    if (!any) t_write("无任务\n", C_TEXT_DIM);
    t_write("  编辑 /home/user/.crontab（分 时 日 月 周 命令，支持 * , - /n）后 cron reload；每分钟检查一次（也见 /proc/cron）\n", C_TEXT_DIM);
}

static void cmd_cron(const char *arg)
{
    char sub[16] = "", a1[16] = "";
    const char *p = arg;
    while (*p == ' ' || *p == '\t') p++;
    int n = 0;
    while (*p && *p != ' ' && *p != '\t' && n < 15) sub[n++] = *p++;
    sub[n] = 0;
    while (*p == ' ' || *p == '\t') p++;
    n = 0;
    while (*p && *p != ' ' && *p != '\t' && n < 15) a1[n++] = *p++;
    a1[n] = 0;

    if (!sub[0] || !strcmp(sub, "list") || !strcmp(sub, "status")) { cron_show(); return; }
    if (!strcmp(sub, "reload")) {
        int cnt = cron_reload();
        cron_stats_t st;
        cron_stats(&st);
        char b[16];
        t_write("已加载 ", C_TEXT_DIM); u32s((uint32_t)cnt, b); t_write(b, C_ACCENT);
        t_write(" 个任务", C_TEXT); t_write("（坏行 ", C_TEXT_DIM); u32s((uint32_t)st.bad_lines, b);
        t_write(b, st.bad_lines ? C_WARN : C_TEXT); t_write("）\n", C_TEXT_DIM);
        return;
    }
    if (!strcmp(sub, "run")) {
        int idx = 0;
        if (!tok_uint(a1, &idx) || idx < 1 || idx > CRON_JOBS) {
            t_write("cron run: 用法 cron run <任务号 1-8>\n", C_ERR);
            return;
        }
        if (cron_run(idx - 1) != 0) { t_write("cron run: 没有这个任务\n", C_ERR); return; }
        return;
    }
    if (!strcmp(sub, "on") || !strcmp(sub, "off")) {
        int on = !strcmp(sub, "on");
        cron_set_enabled(on);
        t_write(on ? "cron 调度已启用\n" : "cron 调度已暂停（任务保留）\n", on ? C_OK : C_WARN);
        return;
    }
    t_write("usage: cron [list] | cron reload | cron run <n> | cron on|off\n", C_TEXT_DIM);
}

/* ------------------------------------------------------- r7 heap guard -- */
static void cmd_heapcheck(const char *arg)
{
    (void)arg;
    heap_stats_t st;
    heap_stats(&st);
    int ok = heap_check() == 0;
    char b[64];
    t_write("内核堆检查（金丝雀 + 双释放检测）\n", C_ACCENT);
    t_write("  扫描结果   : ", C_TEXT);
    if (ok) t_write("一致性 OK（所有已用块尾部金丝雀完好）\n", C_OK);
    else    t_write("发现异常！详见 dmesg 与下行计数\n", C_ERR);
    t_write("  堆块       : ", C_TEXT);
    num_to_str(st.blocks, b); t_write(b, C_TEXT);
    t_write(" 个（已用 ", C_TEXT_DIM); num_to_str(st.used_blocks, b); t_write(b, C_TEXT);
    t_write(" / 空闲 ", C_TEXT_DIM); num_to_str(st.free_blocks, b); t_write(b, C_TEXT);
    t_write(" / 空闲链表 ", C_TEXT_DIM); num_to_str(st.free_list, b); t_write(b, C_TEXT);
    t_write("）\n", C_TEXT);
    t_write("  负载       : 已用 ", C_TEXT);
    num_to_str(st.used_bytes, b); t_write(b, C_TEXT);
    t_write(" B，空闲 ", C_TEXT_DIM); num_to_str(st.free_bytes, b); t_write(b, C_TEXT);
    t_write(" B\n", C_TEXT);
    t_write("  竞技场     : arena1 ", C_TEXT_DIM);
    num_to_str(st.arena1_used, b); t_write(b, C_TEXT); t_write("/", C_TEXT_DIM);
    num_to_str(st.arena1_bytes, b); t_write(b, C_TEXT);
    t_write(" B，arena2 ", C_TEXT_DIM);
    num_to_str(st.arena2_used, b); t_write(b, C_TEXT); t_write("/", C_TEXT_DIM);
    num_to_str(st.arena2_bytes, b); t_write(b, C_TEXT);
    t_write(" B\n", C_TEXT);
    t_write("  结构异常   : 头损坏 ", C_TEXT_DIM); num_to_str(st.corrupt, b); t_write(b, C_TEXT);
    t_write("，金丝雀损坏 ", C_TEXT_DIM); num_to_str(st.guard_bad, b); t_write(b, C_TEXT);
    t_write("，链表异常 ", C_TEXT_DIM); num_to_str(st.list_bad, b); t_write(b, C_TEXT);
    t_write("\n", C_TEXT);
    t_write("  累计拦截   : 越界写 ", C_TEXT_DIM); num_to_str(sec_get(SEC_EV_HEAP_OVF), b); t_write(b, C_TEXT);
    t_write("，重复释放 ", C_TEXT_DIM); num_to_str(sec_get(SEC_EV_HEAP_DFREE), b); t_write(b, C_TEXT);
    t_write("，非法释放 ", C_TEXT_DIM); num_to_str(sec_get(SEC_EV_HEAP_BADFREE), b); t_write(b, C_TEXT);
    t_write("\n", C_TEXT);
    t_write("  提示       : 释放的载荷会填充 0xDD 投毒；完整数据也见 /proc/heap\n", C_TEXT_DIM);
}

/* ------------------------------------------------------- r7 secstat ----- */
static void cmd_secstat(const char *arg)
{
    (void)arg;
    char buf[1024];
    sec_format(buf, (int)sizeof(buf));
    t_write(buf, C_TEXT);
    t_write("\n", C_TEXT);
    int hs = heap_check();
    t_write("heap_check: ", C_TEXT_DIM);
    t_write(hs == 0 ? "OK（堆结构一致）\n" : "FAILED（堆结构损坏）\n", hs == 0 ? C_OK : C_ERR);
    t_write("说明: bad_ptr 统计所有被 user_ptr_ok/str_ok 拒绝的系统调用指针；\n"
            "      r7 修复的 audio_info / net_set_cookie 等入口都会经过该校验。\n"
            "      也可以用 cat /proc/sec、cat /proc/heap 查看。\n", C_TEXT_DIM);
}

/* r7: exercise the hardened syscall entry points through the real dispatcher.
   Before r7, syscall 73 (audio_info) wrote an os_audio_t to the pointer it
   was given without any check - 0x00100000 is the kernel image.  Now the
   pointer gate must reject every one of these and bump bad_ptr. */
static void cmd_secprobe(const char *arg)
{
    (void)arg;
    static const uint32_t bad_addrs[5] = { 0x00100000u, 0x00700000u, 0x00600000u, 0x00100000u, 0x7FFFFFF0u };
    static const int      bad_sys[5]    = { 73, 73, 73, 79, 79 };
    static const char *what[5] = {
        "audio_info(kernel 0x100000)",
        "audio_info(heap   0x700000)",
        "audio_info(pgtab  0x600000)",
        "net_set_cookie(kernel 0x100000)",
        "net_set_cookie(unmapped 0x7FFFFFF0)",
    };
    t_write("内核系统调用安全探针（r7）\n", C_ACCENT);
    uint32_t b0 = sec_get(SEC_EV_BAD_PTR);
    int pass = 0;
    for (int i = 0; i < 5; i++) {
        int rc = syscall_dispatch(bad_sys[i], bad_addrs[i], 0, 0, 0, 0, 0);
        int rejected = (rc != 0);
        if (rejected) pass++;
        t_write("  ", C_TEXT_DIM);
        t_write(what[i], C_TEXT);
        t_write(" -> ", C_TEXT_DIM);
        t_write(rejected ? "已拒绝 (rc=-1)\n" : "未被拒绝！\n", rejected ? C_OK : C_ERR);
    }
    uint32_t b1 = sec_get(SEC_EV_BAD_PTR);
    char nb[24] = {0};
    num_to_str(b1 - b0, nb);
    t_write("  非法指针拦截 ", C_TEXT);
    t_write(nb, pass == 5 && (b1 - b0) >= 5 ? C_OK : C_ERR);
    t_write(" 次；bad_ptr 计数 ", C_TEXT_DIM);
    num_to_str(b0, nb); t_write(nb, C_TEXT_DIM);
    t_write(" -> ", C_TEXT_DIM);
    num_to_str(b1, nb); t_write(nb, C_TEXT_DIM);
    t_write("\n", C_TEXT_DIM);
    t_write(pass == 5 && (b1 - b0) >= 5 ? "结果: PASS，内核映像/堆/页表与未映射地址均被挡在门外\n"
                                          : "结果: FAIL，有探针未被拦截\n",
            pass == 5 && (b1 - b0) >= 5 ? C_OK : C_ERR);
    t_write("  NULL 清除 Cookie 仍允许: ", C_TEXT_DIM);
    int r = syscall_dispatch(79, 0, 0, 0, 0, 0, 0);
    t_write(r == 0 ? "OK\n" : "FAILED\n", r == 0 ? C_OK : C_ERR);
}

static void cmd_ping(const char *arg)
{
    int count = 4;
    const char *p = arg;
    if (!p || !*p) { t_write("usage: ping [-c 次数] <主机或IP>\n", C_TEXT_DIM); return; }
    while (*p == ' ') p++;
    if (p[0] == '-' && (p[1] == 'c' || p[1] == 'C')) {
        p += 2;
        while (*p == ' ') p++;
        int v = 0, d = 0;
        while (*p >= '0' && *p <= '9') { v = v * 10 + (*p++ - '0'); d++; }
        if (d && v > 0 && v <= 20) count = v;
        while (*p == ' ') p++;
    }
    char host[80]; int n = 0;
    while (*p && *p != ' ' && n < (int)sizeof(host) - 1) host[n++] = *p++;
    host[n] = 0;
    if (!host[0]) { t_write("usage: ping [-c 次数] <主机或IP>\n", C_TEXT_DIM); return; }
    uint32_t ip = 0;
    if (net_resolve(host, &ip) != 0) {
        t_write("ping: 无法解析主机 ", C_ERR); t_write(host, C_ERR); t_write("\n", C_ERR); return;
    }
    char ipb[20], b[24];
    ipfmt(ip, ipb);
    t_write("PING ", C_TEXT); t_write(host, C_ACCENT); t_write(" (", C_TEXT_DIM);
    t_write(ipb, C_TEXT); t_write(") 32 字节 ICMP 数据\n", C_TEXT_DIM);
    int sent = 0, got = 0;
    uint32_t rmin = 0xFFFFFFFFu, rmax = 0, rsum = 0;
    for (int i = 0; i < count; i++) {
        uint32_t rtt = 0; int ttl = 0, bytes = 0;
        int r = net_ping(ip, 1000, &rtt, &ttl, &bytes);
        sent++;
        if (r == 0) {
            got++;
            if (rtt < rmin) rmin = rtt;
            if (rtt > rmax) rmax = rtt;
            rsum += rtt;
            t_write("  ", C_TEXT_DIM);
            num_to_str((uint32_t)bytes, b); t_write(b, C_TEXT); t_write(" bytes from ", C_TEXT_DIM);
            t_write(ipb, C_TEXT);
            t_write("  icmp_seq=", C_TEXT_DIM); num_to_str((uint32_t)(i + 1), b); t_write(b, C_TEXT_DIM);
            t_write("  ttl=", C_TEXT_DIM); num_to_str((uint32_t)ttl, b); t_write(b, C_TEXT);
            t_write("  time=", C_TEXT_DIM); num_to_str(rtt, b); t_write(b, C_ACCENT); t_write(" ms\n", C_TEXT_DIM);
        } else {
            t_write("  请求超时  icmp_seq=", C_ERR); num_to_str((uint32_t)(i + 1), b); t_write(b, C_ERR); t_write("\n", C_ERR);
        }
    }
    t_write("  --- ", C_TEXT_DIM); t_write(host, C_TEXT); t_write(" ping 统计 ---\n", C_TEXT_DIM);
    num_to_str((uint32_t)sent, b); t_write("  已发送 ", C_TEXT_DIM); t_write(b, C_TEXT);
    num_to_str((uint32_t)got, b); t_write("  已接收 ", C_TEXT_DIM); t_write(b, C_TEXT);
    if (sent) { num_to_str((uint32_t)((sent - got) * 100 / sent), b); t_write("  丢包率 ", C_TEXT_DIM); t_write(b, C_TEXT); t_write("%\n", C_TEXT); }
    if (got) {
        t_write("  rtt min/avg/max = ", C_TEXT_DIM);
        num_to_str(rmin, b); t_write(b, C_TEXT); t_write("/", C_TEXT_DIM);
        num_to_str(rsum / (uint32_t)got, b); t_write(b, C_TEXT); t_write("/", C_TEXT_DIM);
        num_to_str(rmax, b); t_write(b, C_TEXT); t_write(" ms\n", C_TEXT_DIM);
    }
}

static int ci_has_prefix(const char *s, const char *p)
{
    while (*p) {
        char a = *s++, b = *p++;
        if (a >= 'A' && a <= 'Z') a += 32;
        if (a != b) return 0;
    }
    return 1;
}

/* copy the value of header `name` (lowercase, includes the colon) */
static int get_resp_header(const char *resp, int len, const char *name, char *out, int cap)
{
    int nl = (int)strlen(name);
    int i = 0;
    while (i < len) {
        int ls = i, le = i;
        while (le < len && resp[le] != '\n') le++;
        if (le - ls > nl && ci_has_prefix(resp + ls, name)) {
            int v = ls + nl;
            while (v < le && (resp[v] == ' ' || resp[v] == '\t')) v++;
            int n = 0;
            while (v < le && resp[v] != '\r' && resp[v] != '\n' && n < cap - 1) out[n++] = resp[v++];
            out[n] = 0;
            return 1;
        }
        i = le + 1;
    }
    return 0;
}

static void cmd_wget(const char *arg)
{
    char url[400], outp[160], absout[180];
    if (!arg || !*arg) { t_write("usage: wget <http(s)://url> [保存路径]\n", C_TEXT_DIM); return; }
    const char *p = arg;
    while (*p == ' ') p++;
    int n = 0;
    while (*p && *p != ' ' && n < (int)sizeof(url) - 1) url[n++] = *p++;
    url[n] = 0;
    while (*p == ' ') p++;
    outp[0] = 0;
    if (*p) {
        int k = 0;
        while (*p && *p != ' ' && k < (int)sizeof(outp) - 1) outp[k++] = *p++;
        outp[k] = 0;
    }
    if (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) {
        t_write("wget: 只支持 http:// 或 https:// 地址\n", C_ERR); return;
    }
    const int WMAX = 384 * 1024;
    char *buf = (char *)kmalloc((size_t)WMAX);
    if (!buf) { t_write("wget: 内核堆内存不足\n", C_ERR); return; }
    char cur[512], err[96], loc[300], dec[40];
    strcpy(cur, url);
    char *body = 0;
    int code = 0, hops = 0, blen = 0, rn = 0;
    dec[0] = 0;
    for (int hop = 0; hop < 6; hop++) {
        err[0] = 0;
        rn = net_http_get(cur, buf, WMAX, err, sizeof(err));
        if (rn <= 0) {
            t_write("wget: 请求失败 ", C_ERR); t_write(err[0] ? err : net_last_error(), C_ERR); t_write("\n", C_ERR);
            kfree(buf); return;
        }
        buf[rn] = 0;
        code = 0;
        if (!strncmp(buf, "HTTP/", 5)) {
            const char *c = buf;
            while (*c && *c != ' ') c++;
            if (*c) c++;
            while (*c >= '0' && *c <= '9') code = code * 10 + (*c++ - '0');
        }
        char *he = 0;
        for (int i = 0; i + 3 < rn; i++)
            if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') { he = buf + i + 4; break; }
        if (!he) he = buf;
        body = he;
        blen = rn - (int)(body - buf);
        dec[0] = 0;
        get_resp_header(buf, rn, "x-omerta-decode:", dec, sizeof(dec));
        if ((code == 301 || code == 302 || code == 303 || code == 307 || code == 308) &&
            get_resp_header(buf, rn, "location:", loc, sizeof(loc))) {
            if (loc[0] == '/') {
                const char *sc = strstr(cur, "://");
                if (!sc) break;
                const char *hs = sc + 3, *hh = hs;
                while (*hh && *hh != '/') hh++;
                int pre = (int)(hh - cur);
                int ll = (int)strlen(loc);
                if (pre + ll >= (int)sizeof(cur)) break;
                cur[pre] = 0;
                strcat(cur, loc);
            } else if (!strncmp(loc, "http://", 7) || !strncmp(loc, "https://", 8)) {
                if ((int)strlen(loc) < (int)sizeof(cur)) strcpy(cur, loc); else break;
            } else {
                break;
            }
            hops++;
            continue;
        }
        break;
    }
    if (!outp[0]) {
        const char *sc = strstr(cur, "://");
        const char *q = sc ? sc + 3 : cur;
        const char *slash = q;
        while (*slash && *slash != '/') slash++;
        const char *last = 0;
        for (const char *t = slash; *t; t++) if (*t == '/') last = t;
        const char *nm = last ? last + 1 : slash;
        char nmb[64]; int k = 0;
        while (*nm && *nm != '?' && *nm != '#' && *nm != '&' && k < 60) nmb[k++] = *nm++;
        nmb[k] = 0;
        if (!nmb[0]) strcpy(nmb, "index.html");
        ksnprintf(outp, sizeof(outp), "/home/user/%s", nmb);
    }
    make_abs(outp, absout, sizeof(absout));
    int wr = fs_writefile(absout, body, (uint32_t)blen);
    kfree(buf);
    if (wr) {
        t_write("wget: 写入失败 rc=", C_ERR); {
            char b[16]; u32s((uint32_t)(-wr), b); t_write(b, C_ERR);
        }
        t_write("  ", C_ERR); t_write(absout, C_ERR); t_write("\n", C_ERR);
        return;
    }
    char b[32];
    t_write("wget: 已保存 ", C_TEXT_DIM); t_write(absout, C_ACCENT); t_write("\n", C_TEXT);
    t_lab("  正文大小");
    num_to_str((uint32_t)blen, b); t_write(b, C_TEXT); t_write(" bytes\n", C_TEXT);
    t_lab("  HTTP");
    num_to_str((uint32_t)code, b); t_write(b, C_TEXT);
    t_write("   跳转 ", C_TEXT_DIM); num_to_str((uint32_t)hops, b); t_write(b, C_TEXT); t_write(" 次\n", C_TEXT);
    if (dec[0]) {
        t_lab("  内核解码");
        t_write(dec, C_ACCENT); t_write("（gzip / chunked 已由内核还原，落盘即明文）\n", C_TEXT_DIM);
    }
    t_write("  来源 ", C_TEXT_DIM); t_write(cur, C_TEXT_DIM); t_write("\n", C_TEXT_DIM);
}

static void cmd_uname(void)
{
    int h, m, s;
    char b[64];
    t_write("OmerataOS PRE1.0.1  (i386, 32-bit protected mode)\n", C_TEXT);
    t_write("kernel      C + Rust no_std, freestanding, no libc\n", C_TEXT_DIM);
    { char rv[88]; rustmod_version(rv, sizeof(rv));
      t_write("rust        ", C_TEXT_DIM); t_write(rv, C_TEXT_DIM); t_write("\n", C_TEXT_DIM); }
    t_write("boot        stage1 MBR -> stage2 real mode -> kernel\n", C_TEXT_DIM);
    t_write("video       VBE linear framebuffer ", C_TEXT_DIM);
    num_to_str((uint32_t)gfx_width(), b); t_write(b, C_TEXT_DIM);
    t_write("x", C_TEXT_DIM);
    num_to_str((uint32_t)gfx_height(), b); t_write(b, C_TEXT_DIM);
    t_write("x32\n", C_TEXT_DIM);
    time_now(&h, &m, &s);
    t_write("time        ", C_TEXT_DIM);
    num_to_str((uint32_t)h, b); if (h < 10) { b[1] = b[0]; b[0] = '0'; b[2] = 0; } t_write(b, C_TEXT_DIM);
    t_write(":", C_TEXT_DIM);
    num_to_str((uint32_t)m, b); if (m < 10) { b[1] = b[0]; b[0] = '0'; b[2] = 0; } t_write(b, C_TEXT_DIM);
    t_write(":", C_TEXT_DIM);
    num_to_str((uint32_t)s, b); if (s < 10) { b[1] = b[0]; b[0] = '0'; b[2] = 0; } t_write(b, C_TEXT_DIM);
    t_write("\n", C_TEXT_DIM);
}

static void cmd_uptime(void)
{
    char b[32];
    t_write("up ", C_TEXT);
    num_to_str(timer_uptime_s(), b);
    t_write(b, C_ACCENT);
    t_write(" seconds\n", C_TEXT);
}


static void cmd_write(const char *arg)
{
    /* write <path> <text...> */
    char path[96];
    const char *p = arg;
    while (*p == ' ') p++;
    int n = 0;
    while (*p && *p != ' ' && n < 95) path[n++] = *p++;
    path[n] = 0;
    while (*p == ' ') p++;
    if (!path[0]) { t_write("usage: write <path> <text>\n", C_ERR); return; }

    /* r7: bounded join; cwd (159) + relative path (95) no longer smashes
       this stack frame. */
    char full[200];
    make_abs(path, full, sizeof(full));

    int rc = fs_writefile(full, p, (uint32_t)strlen(p));
    if (rc == 0) {
        t_write("wrote ", C_TEXT_DIM); t_write(full, C_ACCENT);
        t_write(" (", C_TEXT_DIM); num_to_str((uint32_t)strlen(p), path); t_write(path, C_TEXT_DIM);
        t_write(" bytes)\n", C_TEXT_DIM);
    } else if (rc == -3) {
        t_write("permission denied: owner write bit is off (chmod 644 or sudo write)\n", C_ERR);
    } else {
        t_write("write failed\n", C_ERR);
    }
}

static void cmd_mkdir(const char *arg)
{
    char full[200];                       /* r7: bounded join (was full[128]) */
    make_abs(arg, full, sizeof(full));
    int rc = fs_mkdir(full);
    if (rc == 0) { t_write("created ", C_TEXT_DIM); t_write(full, C_ACCENT); t_write("\n", C_TEXT_DIM); }
    else { t_write("mkdir failed (rc=", C_ERR); num_to_str((uint32_t)(-rc), full); t_write(")\n", C_ERR); }
}

static void cmd_rm(const char *arg)
{
    char full[200];                       /* r7: bounded join (was full[128]) */
    make_abs(arg, full, sizeof(full));
    int rc = fs_unlink(full);
    if (rc == 0) { t_write("removed ", C_TEXT_DIM); t_write(full, C_ACCENT); t_write("\n", C_TEXT_DIM); }
    else { t_write("rm failed (rc=", C_ERR); num_to_str((uint32_t)(-rc), full); t_write(")\n", C_ERR); }
}

static void u32s(uint32_t v, char *out)
{
    char tmp[12]; int n = 0;
    if (!v) { out[0] = '0'; out[1] = 0; return; }
    while (v) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    int i = 0; while (n) out[i++] = tmp[--n];
    out[i] = 0;
}

static void cmd_cpu(void)
{
    char b[96];
    t_lab("处理器");
    u32s((uint32_t)smp_cpu_count(), b);
    strcat(b, "  (1 引导核 + "); u32s((uint32_t)(smp_cpu_count() - 1), b + strlen(b));
    strcat(b, " 应用核)");
    t_write(b, C_TEXT); t_write("\n", C_TEXT);

    t_lab("在线 AP");
    u32s(smp_ap_online(), b); strcat(b, "\n");
    t_write(b, C_TEXT);

    t_lab("任务");
    u32s(sched_task_count(), b); strcat(b, " 个任务, "); u32s((uint32_t)sched_total_switches(), b + strlen(b));
    strcat(b, " 次切换");
    t_write(b, C_TEXT); t_write("\n", C_TEXT);

    t_lab("核间中断");
    u32s(smp_ipi_count(), b); strcat(b, " 已发送 "); u32s(threads_ipi_rounds(), b + strlen(b));
    t_write(b, C_TEXT); t_write("\n", C_TEXT);

    t_lab("块设备");
    strcpy(b, blk_name());
    strcat(b, "\n");
    t_write(b, C_TEXT);

    t_lab("工作线程");
    u32s(threads_clock_ticks(), b); strcat(b, " 时钟节拍  "); u32s(threads_disk_reads(), b + strlen(b));
    strcat(b, " 次磁盘");
    t_write(b, C_TEXT); t_write("\n", C_TEXT);
}


/* ------------------------------------------------- system services (v3) */
static void sub_split(const char *arg, char *sub, int cap, const char **rest)
{
    const char *p = arg;
    int n = 0;
    while (*p == ' ') p++;
    while (*p && *p != ' ' && n < cap - 1) sub[n++] = *p++;
    sub[n] = 0;
    while (*p == ' ') p++;
    *rest = p;
}

static void cmd_clip(const char *arg)
{
    char sub[24];
    const char *rest;
    sub_split(arg, sub, sizeof(sub), &rest);

    if (!strcmp(sub, "set")) {
        clip_set(rest);
        t_write("clipboard set\n", C_TEXT_DIM);
    } else if (!strcmp(sub, "get") || !strcmp(sub, "show")) {
        char buf[256];
        if (!clip_get(buf, sizeof(buf))) t_write("(clipboard empty)\n", C_TEXT_DIM);
        else { t_write(buf, C_TEXT); t_write("\n", C_TEXT); }
    } else if (!strcmp(sub, "list")) {
        char buf[256];
        int total = clip_count();
        if (!total) { t_write("(clipboard empty)\n", C_TEXT_DIM); return; }
        t_write("clipboard history\n", C_TEXT_DIM);
        for (int i = 0; i < total; i++) {
            clip_history(i, buf, sizeof(buf));
            t_write(i == 0 ? "  * " : "    ", i == 0 ? C_ACCENT : C_TEXT_DIM);
            t_write(buf, i == 0 ? C_TEXT : C_TEXT_DIM);
            t_write("\n", C_TEXT);
        }
    } else if (!strcmp(sub, "clear")) {
        clip_clear();
        t_write("clipboard cleared\n", C_TEXT_DIM);
    } else {
        t_write("usage: clip set <text> | clip get | clip list | clip clear\n", C_TEXT_DIM);
    }
}

static void cmd_trash(const char *arg)
{
    char sub[24];
    const char *rest;
    sub_split(arg, sub, sizeof(sub), &rest);

    if (!strcmp(sub, "put")) {
        if (!*rest) { t_write("usage: trash put <path>\n", C_TEXT_DIM); return; }
        char full[200];
        make_abs(rest, full, sizeof(full));
        int rc = trash_put(full);
        if (rc == 0) { t_write("moved to trash: ", C_TEXT_DIM); t_write(full, C_TEXT); t_write("\n", C_TEXT); }
        else {
            char b[12]; u32s((uint32_t)(-rc), b);
            t_write("trash failed (rc=", C_ERR); t_write(b, C_ERR); t_write(")\n", C_ERR);
        }
    } else if (!strcmp(sub, "list")) {
        fs_dirent_t ents[32];
        int count = 0;
        if (trash_list(ents, 32, &count) || !count) { t_write("(trash empty)\n", C_TEXT_DIM); return; }
        t_write(trash_dir(), C_TEXT_DIM); t_write("\n", C_TEXT_DIM);
        for (int i = 0; i < count; i++) {
            char sz[24] = {0};
            fmt_size(ents[i].size, sz);
            t_write("  ", C_TEXT);
            t_write(ents[i].name, C_TEXT);
            t_write("   ", C_TEXT);
            t_write(sz, C_TEXT_DIM);
            t_write("\n", C_TEXT);
        }
    } else if (!strcmp(sub, "restore")) {
        char name[64] = {0}, dest[96] = {0};
        sub_split(rest, name, sizeof(name), &rest);
        if (!name[0]) { t_write("usage: trash restore <name> [dest]\n", C_TEXT_DIM); return; }
        if (rest && *rest) {
            int i = 0; while (rest[i] && rest[i] != ' ' && i < 95) { dest[i] = rest[i]; i++; }
            dest[i] = 0;
        }
        int rc = trash_restore(name, dest[0] ? dest : 0);
        if (rc == 0) t_write("restored\n", C_TEXT_DIM);
        else { t_write("restore failed\n", C_ERR); }
    } else if (!strcmp(sub, "empty")) {
        int n = trash_empty();
        char b[12]; u32s((uint32_t)(n < 0 ? 0 : n), b);
        t_write("trash emptied, ", C_TEXT_DIM); t_write(b, C_TEXT); t_write(" item(s)\n", C_TEXT_DIM);
    } else {
        t_write("usage: trash put <path> | list | restore <name> [dest] | empty\n", C_TEXT_DIM);
    }
}

static void cmd_snap(const char *arg)
{
    char sub[24];
    const char *rest;
    sub_split(arg, sub, sizeof(sub), &rest);

    if (!strcmp(sub, "create") || !strcmp(sub, "backup")) {
        char name[SNAP_NAME_MAX];
        int idx = snap_create(name, sizeof(name));
        if (idx > 0) {
            char b[12]; u32s((uint32_t)idx, b);
            t_write("snapshot ", C_TEXT_DIM); t_write(name, C_ACCENT);
            t_write(" created (#", C_TEXT_DIM); t_write(b, C_TEXT); t_write(")\n", C_TEXT_DIM);
        } else {
            t_write("snapshot failed\n", C_ERR);
        }
    } else if (!strcmp(sub, "list")) {
        char names[8][SNAP_NAME_MAX];
        int n = snap_list(&names[0][0], 8, SNAP_NAME_MAX);
        if (!n) { t_write("(no snapshots)\n", C_TEXT_DIM); return; }
        t_write(snap_root(), C_TEXT_DIM); t_write("\n", C_TEXT_DIM);
        for (int i = 0; i < n; i++) {
            t_write("  ", C_TEXT);
            t_write(names[i], C_TEXT);
            t_write("\n", C_TEXT);
        }
    } else if (!strcmp(sub, "restore")) {
        char name[24];
        sub_split(rest, name, sizeof(name), &rest);
        if (!name[0]) { t_write("usage: snap restore <snapN>\n", C_TEXT_DIM); return; }
        int rc = snap_restore(name);
        if (rc == 0) { t_write("restored ", C_TEXT_DIM); t_write(name, C_ACCENT); t_write(" over /home\n", C_TEXT_DIM); }
        else t_write("restore failed\n", C_ERR);
    } else {
        t_write("usage: snap create | snap list | snap restore <snapN>\n", C_TEXT_DIM);
    }
}

/* -------------------------------------------------------------- execute */
static void exec_one(const char *line);
static void cmd_date(void);
static void cmd_cal(const char *arg);
static void cmd_find(const char *arg);
static void cmd_history(void);

static void redir_flush(void)
{
    if (!redir_on) return;
    redir_on = 0;
    const char *path = redir_path;
    redir_path = 0;
    if (!path || !*path) { if (redir_buf) { kfree(redir_buf); redir_buf = 0; } return; }
    uint32_t total = (uint32_t)redir_len;
    if (redir_append && redir_buf) {
        uint32_t old = 0;
        if (fs_readfile(path, redir_buf + redir_len, (uint32_t)(REDIR_CAP - redir_len), &old) == 0)
            total += old;
    }
    if (redir_buf && fs_writefile(path, redir_buf, total) == 0) {
        char msg[96];
        ksnprintf(msg, sizeof(msg), "wrote %u bytes to ", (unsigned)total);
        t_write(msg, C_TEXT_DIM); t_write(path, C_TEXT); t_write("\n", C_TEXT_DIM);
    } else {
        t_write("redirect failed: cannot write ", C_ERR); t_write(path, C_ERR); t_write("\n", C_ERR);
    }
    if (redir_buf) { kfree(redir_buf); redir_buf = 0; }
}

/* "left | right": the left side is captured, then handed to the right side
   as stdin.  Returns 1 when the line contained a pipe. */
static int exec_pipe(const char *line)
{
    const char *bar = 0;
    for (const char *p = line; *p; p++) if (*p == '|') { bar = p; break; }
    if (!bar) return 0;

    char left[170], right[170];
    int ll = 0, rl = 0;
    const char *p = line;
    while (p < bar && *p && ll < 169) left[ll++] = *p++;
    while (ll > 0 && left[ll - 1] == ' ') left[--ll] = 0;
    p = bar + 1;
    while (*p == ' ') p++;
    while (*p && rl < 169) right[rl++] = *p++;
    while (rl > 0 && right[rl - 1] == ' ') right[--rl] = 0;
    left[ll] = 0; right[rl] = 0;

    if (!ll || !rl) { t_write("pipe: empty side\n", C_ERR); return 1; }

    char *buf = (char *)kmalloc(REDIR_CAP);
    if (!buf) { t_write("pipe: out of memory\n", C_ERR); return 1; }
    redir_buf = buf; redir_len = 0; redir_on = 1; redir_path = 0;
    exec_one(left);
    redir_on = 0;
    if (redir_len >= REDIR_CAP) redir_len = REDIR_CAP - 1;
    buf[redir_len] = 0;              /* the readers below are text based */

    pipe_text = buf;
    exec_one(right);
    pipe_text = 0;
    kfree(buf);
    redir_buf = 0;
    return 1;
}

static void execute(const char *line)
{
    char expanded[200];
    char aliased[220];
    env_expand(line, expanded, sizeof(expanded));
    alias_expand(expanded, aliased, sizeof(aliased));
    if (exec_pipe(aliased)) return;

    char body[180];
    int bl = 0, app = 0;
    const char *path = 0;
    const char *p = aliased;
    while (*p && bl < 179) {
        if (*p == '>') {
            p++;
            if (*p == '>') { app = 1; p++; }
            while (*p == ' ') p++;
            path = p;
            break;
        }
        body[bl++] = *p++;
    }
    body[bl] = 0;
    while (bl > 0 && body[bl - 1] == ' ') body[--bl] = 0;
    if (path && *path) {
        redir_buf = (char *)kmalloc(REDIR_CAP);
        if (!redir_buf) { t_write("out of memory for redirect\n", C_ERR); return; }
        redir_len = 0; redir_append = app; redir_path = path; redir_on = 1;
    }
    exec_one(body);
    redir_flush();
}

static void exec_one(const char *line)
{
    char cmd[80] = {0};
    const char *p = line;
    while (*p == ' ') p++;
    int n = 0;
    while (*p && *p != ' ' && n < 79) cmd[n++] = *p++;
    cmd[n] = 0;
    while (*p == ' ') p++;
    const char *arg = p;

    if (!cmd[0]) return;

    if (!strcmp(cmd, "sudo")) {
        fs_set_root(1);
        exec_one(arg);
        fs_set_root(0);
        return;
    }
    if (!strcmp(cmd, "help")) cmd_help();
    else if (!strcmp(cmd, "ls") || !strcmp(cmd, "dir")) cmd_ls(arg);
    else if (!strcmp(cmd, "cd")) cmd_cd(arg);
    else if (!strcmp(cmd, "cat") || !strcmp(cmd, "type")) cmd_cat(arg);
    else if (!strcmp(cmd, "grep")) cmd_grep(arg);
    else if (!strcmp(cmd, "wc")) cmd_wc(arg);
    else if (!strcmp(cmd, "head")) cmd_head(arg);
    else if (!strcmp(cmd, "chmod")) cmd_chmod(arg);
    else if (!strcmp(cmd, "tree")) cmd_tree(arg);
    else if (!strcmp(cmd, "du")) cmd_du(arg);
    else if (!strcmp(cmd, "more")) cmd_more(arg);
    else if (!strcmp(cmd, "date")) cmd_date();
    else if (!strcmp(cmd, "cal")) cmd_cal(arg);
    else if (!strcmp(cmd, "find")) cmd_find(arg);
    else if (!strcmp(cmd, "history")) cmd_history();
    else if (!strcmp(cmd, "ime")) ime_toggle(0);
    else if (!strcmp(cmd, "dmesg")) cmd_dmesg(arg);
    else if (!strcmp(cmd, "ktest")) cmd_ktest();
    else if (!strcmp(cmd, "stat")) cmd_stat(arg);
    else if (!strcmp(cmd, "tail")) cmd_tail(arg);
    else if (!strcmp(cmd, "alias")) cmd_alias(arg);
    else if (!strcmp(cmd, "users")) cmd_users();
    else if (!strcmp(cmd, "useradd")) cmd_useradd(arg);
    else if (!strcmp(cmd, "su")) cmd_su(arg);
    else if (!strcmp(cmd, "whoami")) { t_write(user_cur_name(), C_TEXT); t_write("\n", C_TEXT); }
    else if (!strcmp(cmd, "id")) {
        char b[16];
        t_write("uid=", C_TEXT_DIM); num_to_str((uint32_t)user_cur_uid(), b); t_write(b, C_TEXT);
        t_write("(", C_TEXT_DIM); t_write(user_cur_name(), C_ACCENT); t_write(")", C_TEXT_DIM);
        t_write(" gid=1000(users) groups=1000(users),27(sudo)\n", C_TEXT_DIM);
    }
    else if (!strcmp(cmd, "env")) cmd_env("env", arg);
    else if (!strcmp(cmd, "export")) cmd_env("export", arg);
    else if (!strcmp(cmd, "unset")) cmd_env("unset", arg);
    else if (!strcmp(cmd, "man") || !strcmp(cmd, "help::man")) cmd_man(arg);
    else if (!strcmp(cmd, "pwd")) { t_write(cwd, C_TEXT); t_write("\n", C_TEXT); }
    else if (!strcmp(cmd, "mount")) cmd_mount();
    else if (!strcmp(cmd, "df")) cmd_df();
    else if (!strcmp(cmd, "netstat") || !strcmp(cmd, "httpstat")) cmd_netstat();
    else if (!strcmp(cmd, "gunzip")) cmd_gunzip(arg);
    else if (!strcmp(cmd, "ifconfig") || !strcmp(cmd, "ip") || !strcmp(cmd, "route")) cmd_ifconfig(arg);
    else if (!strcmp(cmd, "dhcp")) cmd_dhcp(arg);
    else if (!strcmp(cmd, "arp")) cmd_arp(arg);
    else if (!strcmp(cmd, "host") || !strcmp(cmd, "nslookup")) cmd_host(arg);
    else if (!strcmp(cmd, "ss") || !strcmp(cmd, "tcpstat")) cmd_ss();
    else if (!strcmp(cmd, "tcptest")) cmd_tcptest(arg);
    else if (!strcmp(cmd, "fw")) cmd_fw(arg);
    else if (!strcmp(cmd, "cron")) cmd_cron(arg);
    else if (!strcmp(cmd, "heapcheck")) cmd_heapcheck(arg);
    else if (!strcmp(cmd, "secstat")) cmd_secstat(arg);
    else if (!strcmp(cmd, "secprobe")) cmd_secprobe(arg);
    else if (!strcmp(cmd, "ping")) cmd_ping(arg);
    else if (!strcmp(cmd, "wget")) cmd_wget(arg);
    else if (!strcmp(cmd, "uname") || !strcmp(cmd, "about")) cmd_uname();
    else if (!strcmp(cmd, "uptime")) cmd_uptime();
    else if (!strcmp(cmd, "echo")) { t_write(arg, C_TEXT); t_write("\n", C_TEXT); }
    else if (!strcmp(cmd, "write")) cmd_write(arg);
    else if (!strcmp(cmd, "mkdir")) cmd_mkdir(arg);
    else if (!strcmp(cmd, "rm")) cmd_rm(arg);
    else if (!strcmp(cmd, "cp")) cmd_cp(arg, 0);
    else if (!strcmp(cmd, "mv")) cmd_cp(arg, 1);
    else if (!strcmp(cmd, "mem")) {
        char b[24];
        extern uint8_t __bss_start[], __bss_end[];
        t_write("内存布局\n", C_ACCENT);
        t_write("  image : 0x100000..0x500000 (4 MiB cap)\n", C_TEXT);
        t_write("  bss   : 0x500000..0x600000  ", C_TEXT_DIM);
        u32s(((uint32_t)__bss_end - (uint32_t)__bss_start) / 1024u, b);
        t_write(b, C_TEXT); t_write(" KiB\n", C_TEXT_DIM);
        t_write("  ptab  : 0x600000-0x609000\n", C_TEXT_DIM);
        t_write("  stack : 0x620000 (BSP), 0x700000 down (AP)\n", C_TEXT_DIM);
        t_write("  heap1 : 0x700000..0x1F00000 (24 MiB)\n", C_TEXT_DIM);
        if (heap_arena2_bytes()) {
            t_write("  heap2 : ", C_TEXT_DIM);
            u32s(heap_arena2_base_bytes() >> 20, b); t_write(b, C_TEXT);
            t_write(" MiB..", C_TEXT_DIM);
            u32s((heap_arena2_base_bytes() + heap_arena2_bytes()) >> 20, b); t_write(b, C_TEXT);
            t_write(" MiB\n", C_TEXT_DIM);
        }
        t_write("  heap  : ", C_TEXT);
        u32s(heap_used_bytes() / 1024u, b); t_write(b, C_TEXT);
        t_write(" / ", C_TEXT_DIM);
        u32s(heap_capacity_bytes() / 1024u, b); t_write(b, C_TEXT);
        t_write(" KiB used\n", C_TEXT_DIM);
    }
    else if (!strcmp(cmd, "ps")) cmd_ps();
    else if (!strcmp(cmd, "power")) {
        if (!strcmp(arg, "off") || !strcmp(arg, "shutdown")) { t_write("shutting down...\n", C_TEXT_DIM); power_off(); }
        else if (!strcmp(arg, "sleep")) { t_write("sleeping, press any key\n", C_TEXT_DIM); power_sleep_request(); }
        else if (!strcmp(arg, "reboot")) power_reboot();
        else t_write("usage: power off | sleep | reboot\n", C_TEXT_DIM);
    }
    else if (!strcmp(cmd, "kill")) cmd_kill(arg);
    else if (!strcmp(cmd, "clear")) { t_clear(); return; }
    else if (!strcmp(cmd, "cpu") || !strcmp(cmd, "top")) { cmd_cpu(); }
    else if (!strcmp(cmd, "pkg")) { cmd_pkg(arg); }
    else if (!strcmp(cmd, "clip") || !strcmp(cmd, "pasteboard")) cmd_clip(arg);
    else if (!strcmp(cmd, "trash") || !strcmp(cmd, "bin")) cmd_trash(arg);
    else if (!strcmp(cmd, "snap") || !strcmp(cmd, "timemachine")) cmd_snap(arg);
    else if (!strcmp(cmd, "open")) { if (*arg) app_launch(arg); else t_write("usage: open <appid>\n", C_TEXT_DIM); }
    else if (!strcmp(cmd, "reboot")) {
        t_write("rebooting...\n", C_ACCENT);
        outb(0x64, 0xFE);
    }
    else {
        t_write("omerata: command not found: ", C_ERR);
        t_write(cmd, C_ERR);
        t_write("\n", C_ERR);
    }
}

/* ------------------------------------------------------------------- API */
void shell_init(void)
{
    users_init();
    env_set("HOME", user_cur_home());
    env_set("USER", user_cur_name());
    env_set("SHELL", "/bin/sh");
    env_set("PATH", "/bin");
    env_set("OS", "Omerata");
    t_clear();
    t_write("OmerataOS PRE1.0.1", C_ACCENT);
    t_write("   C 内核 / ext4 / VBE 桌面\n", C_TEXT_DIM);
    t_write("输入 ", C_TEXT_DIM);
    t_write("help", C_TEXT);
    t_write(" 查看命令列表\n\n", C_TEXT_DIM);
    print_prompt();
}

void shell_set_cwd(const char *path)
{
    if (!path) { strcpy(cwd, "/"); return; }
    strncpy(cwd, path, sizeof(cwd) - 1);
    cwd[sizeof(cwd) - 1] = 0;
}
const char *shell_cwd(void) { return cwd; }
int shell_line_count(void) { return tline + 1; }
int shell_cur_line(void) { return tline; }
int shell_cur_col(void) { return tpos; }

void shell_print_banner(void)
{
    t_write("OmerataOS PRE1.0.1", C_ACCENT);
    t_write("   C 内核 / ext4 / VBE 桌面\n", C_TEXT_DIM);
    t_write("输入 ", C_TEXT_DIM);
    t_write("help", C_TEXT);
    t_write(" 查看命令列表\n\n", C_TEXT_DIM);
    print_prompt();
}

/* ---- line editing: history ring and command completion ------------------ */
#define SH_HIST 16
static char sh_hist[SH_HIST][128];
static int  sh_hist_n, sh_vis;      /* sh_vis: 0 = editing a fresh line      */

static const char *sh_cmds[] = {
    "help", "ls", "dir", "cd", "cat", "type", "pwd", "mount", "df", "uname",
    "about", "uptime", "echo", "write", "mkdir", "rm", "clear", "cpu", "top",
    "pkg", "clip", "pasteboard", "trash", "bin", "snap", "timemachine", "open",
    "reboot", "cp", "mv", "ps", "kill", "power", "mem", "grep", "man",
    "wc", "env", "export", "unset",
    "head", "tail", "alias", "whoami", "id", "chmod", "stat", "sudo", "users", "su", "useradd",
    "tree", "du", "more", "date", "cal", "find", "history", "ime", "dmesg", "ktest",
    "netstat", "gunzip", "ifconfig", "ip", "route", "dhcp", "arp", "host", "nslookup", "ping", "wget", "ss", "tcpstat", "tcptest", "fw", "cron", "heapcheck", "secstat", "secprobe", 0
};

/* ------------------ date / cal / find / history ------------------ */

/* day of week, 0 = Sunday (Sakamoto) */
static int dow_of(int y, int mo, int d)
{
    static const int t[] = {0,3,2,5,0,3,5,1,4,6,2,4};
    if (mo < 3) y -= 1;
    return (y + y / 4 - y / 100 + y / 400 + t[mo-1] + d) % 7;
}

static int leap_of(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

static int str_has(const char *hay, const char *needle)
{
    if (!needle || !*needle) return 1;
    int nl = (int)strlen(needle);
    for (const char *p = hay; *p; p++) {
        int i = 0;
        while (i < nl && p[i] && p[i] == needle[i]) i++;
        if (i == nl) return 1;
    }
    return 0;
}

static void num2(char *b, int v)
{
    if (v < 10) { b[0] = ' '; b[1] = (char)('0' + v); }
    else { b[0] = (char)('0' + v / 10); b[1] = (char)('0' + v % 10); }
    b[2] = 0;
}

static void cmd_date(void)
{
    int h, mi, s, d, mo, y;
    time_now(&h, &mi, &s);
    date_now(&d, &mo, &y);
    static const char *WD[] = {"星期日","星期一","星期二","星期三","星期四","星期五","星期六"};
    char b[80];
    ksnprintf(b, sizeof(b), "%d 年 %d 月 %d 日 %s %02d:%02d:%02d\n",
              y, mo, d, WD[dow_of(y, mo, d)], h, mi, s);
    t_write(b, C_TEXT);
}

static void cmd_cal(const char *arg)
{
    int d, mo, y;
    date_now(&d, &mo, &y);
    int m2 = 0, y2 = 0;
    const char *p = arg;
    while (*p == ' ') p++;
    if (*p >= '0' && *p <= '9') {
        m2 = atoi(p);
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
        if (*p >= '0' && *p <= '9') y2 = atoi(p);
    }
    if (m2 < 1 || m2 > 12) m2 = mo;
    if (y2 < 1970 || y2 > 2200) y2 = y;
    static const char *MN[] = {"一月","二月","三月","四月","五月","六月",
                               "七月","八月","九月","十月","十一月","十二月"};
    static const int DM[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int dim = DM[m2-1];
    if (m2 == 2 && leap_of(y2)) dim = 29;
    char b[96];
    ksnprintf(b, sizeof(b), "%d 年 %d 月\n", y2, m2);
    int len = (sh_width(b) / 8) - 1;      /* ignore the newline cell */
    int pad = (20 - len) / 2;
    if (pad < 0) pad = 0;
    for (int i = 0; i < pad; i++) t_write(" ", C_TEXT);
    t_write(b, C_ACCENT);
    t_write("日 一 二 三 四 五 六\n", C_TEXT_DIM);
    int wd = dow_of(y2, m2, 1);
    char row[128];
    int pos = 0;
    for (int i = 0; i < wd; i++) { row[pos++] = ' '; row[pos++] = ' '; row[pos++] = ' '; }
    for (int day = 1; day <= dim; day++) {
        char nb[4]; num2(nb, day);
        row[pos++] = nb[0]; row[pos++] = nb[1]; row[pos++] = ' ';
        wd++;
        if (wd == 7) { row[pos] = 0; t_write(row, C_TEXT); t_write("\n", C_TEXT); pos = 0; wd = 0; }
    }
    if (pos) { row[pos] = 0; t_write(row, C_TEXT); t_write("\n", C_TEXT); }
}

static void find_walk(const char *dir, const char *kw, int depth, int *hits)
{
    if (depth > 6) return;
    fs_dirent_t e[32];
    int n = 0;
    if (fs_listdir(dir, e, 32, &n) != 0) return;
    for (int i = 0; i < n; i++) {
        if (!strcmp(e[i].name, ".") || !strcmp(e[i].name, "..")) continue;
        char full[220];
        if (dir[0] == '/' && dir[1] == 0) ksnprintf(full, sizeof(full), "/%s", e[i].name);
        else ksnprintf(full, sizeof(full), "%s/%s", dir, e[i].name);
        if (str_has(e[i].name, kw)) {
            char b[260];
            if (e[i].type == FS_TYPE_DIR) ksnprintf(b, sizeof(b), "%s/\n", full);
            else ksnprintf(b, sizeof(b), "%s  %u B\n", full, (unsigned)e[i].size);
            t_write(b, e[i].type == FS_TYPE_DIR ? C_ACCENT : C_TEXT);
            (*hits)++;
        }
        if (e[i].type == FS_TYPE_DIR) find_walk(full, kw, depth + 1, hits);
    }
}

static void cmd_find(const char *arg)
{
    const char *p = arg;
    while (*p == ' ') p++;
    char base[160];
    int bn = 0;
    while (*p && *p != ' ' && bn < 159) base[bn++] = *p++;
    base[bn] = 0;
    while (*p == ' ') p++;
    char kw[64];
    int kn = 0;
    while (*p && kn < 63) kw[kn++] = *p++;
    kw[kn] = 0;
    char path[200];
    if (bn) make_abs(base, path, sizeof(path));
    else strcpy(path, cwd);
    fs_node_t nd;
    if (fs_stat(path, &nd)) { t_write("find: no such path ", C_ERR); t_write(path, C_ERR); t_write("\n", C_ERR); return; }
    int hits = 0;
    find_walk(path, kw, 0, &hits);
    char b[64];
    num_to_str((uint32_t)hits, b);
    t_write(b, C_ACCENT);
    t_write(" matches under ", C_TEXT_DIM);
    t_write(path, C_ACCENT);
    t_write("\n", C_TEXT_DIM);
}

static void cmd_history(void)
{
    int start = sh_hist_n > SH_HIST ? sh_hist_n - SH_HIST : 0;
    for (int i = start; i < sh_hist_n; i++) {
        char b[160];
        ksnprintf(b, sizeof(b), "%4d  %s\n", i + 1, sh_hist[i % SH_HIST]);
        t_write(b, i == sh_hist_n - 1 ? C_ACCENT : C_TEXT);
    }
}

/* wipe the current edit line and type a new one behind a fresh prompt */
static void sh_rewrite(const char *text)
{
    for (int i = 0; i < tpos; i++) { tch[tline][i] = 0; tcode[tline][i] = 0; tcol[tline][i] = C_TEXT; }
    tpos = 0;
    print_prompt();
    input_len = 0;
    input[0] = 0;
    for (int i = 0; text[i] && input_len < 127; i++) {
        input[input_len++] = text[i];
        input[input_len] = 0;
        t_putc(text[i], C_TEXT);
    }
}

void shell_key(char c)
{
    unsigned char kc = (unsigned char)c;   /* 0x81 arrives as -127 in signed char */
    if (kc == 0x8E) { ime_toggle(1); return; }        /* F2 */
    if (ime_on) {
        if (kc == '\b' && ime_len) { ime_buf[--ime_len] = 0; ime_refresh(); return; }
        if (kc == '\n' && ime_len) { ime_commit(); return; }
        if (kc == ' ' && ime_len) { ime_commit(); return; }
        if (kc >= '1' && kc <= '9' && ime_len) {
            int i = kc - '1';
            if (i < ime_n) { ime_sel = i; ime_commit(); }
            return;
        }
        if ((kc >= 'a' && kc <= 'z') || kc == '\'') {
            if (ime_len < 18) { ime_buf[ime_len++] = (char)kc; ime_buf[ime_len] = 0; ime_refresh(); }
            return;
        }
        if (kc == 27) { ime_reset(); return; }
        if (kc >= 'A' && kc <= 'Z') ime_reset();          /* shift: ascii passthrough */
    }
    if (more_active) {
        if (kc == 'q' || kc == 27) more_end();
        else more_page();
        if (!more_active) print_prompt();
        return;
    }
    if (kc == 0x81) {                /* up: older entries */
        if (sh_hist_n && sh_vis < sh_hist_n) {
            sh_vis++;
            sh_rewrite(sh_hist[(sh_hist_n - sh_vis) % SH_HIST]);
        }
        return;
    }
    if (kc == 0x82) {                /* down: newer, back to a blank line */
        if (sh_vis > 0) {
            sh_vis--;
            sh_rewrite(sh_vis ? sh_hist[(sh_hist_n - sh_vis) % SH_HIST] : "");
        }
        return;
    }
    if (c == '\t') {                 /* complete a command name */
        if (!input_len) return;
        const char *hit = 0;
        int hits = 0;
        for (int i = 0; sh_cmds[i]; i++)
            if (!strncmp(input, sh_cmds[i], input_len)) { hits++; hit = sh_cmds[i]; }
        if (hits == 1) {
            sh_rewrite(hit);
            if (input_len < 127) { input[input_len++] = ' '; input[input_len] = 0; t_putc(' ', C_TEXT); }
        }
        return;
    }
    if (c == '\n') {
        t_newline();
        char line[128];
        strncpy(line, input, 127);
        line[127] = 0;
        input_len = 0;
        input[0] = 0;
        if (line[0]) {
            int last = sh_hist_n ? (sh_hist_n - 1) % SH_HIST : -1;
            if (last < 0 || strcmp(sh_hist[last], line)) {
                int i = 0;
                while (line[i] && i < 127) { sh_hist[sh_hist_n % SH_HIST][i] = line[i]; i++; }
                sh_hist[sh_hist_n % SH_HIST][i] = 0;
                if (sh_hist_n < SH_HIST) sh_hist_n++;
            }
        }
        sh_vis = 0;
        execute(line);
        if (!more_active) print_prompt();
        return;
    }
    if (c == '\b') {
        if (input_len > 0) {
            int back = 1;
            int i = input_len - 1;
            if ((input[i] & 0xC0) == 0x80) {       /* a committed cjk glyph is 2 cells */
                while (i > 0 && (input[i] & 0xC0) == 0x80) i--;
                back = input_len - i;
            }
            input_len -= back;
            input[input_len] = 0;
            if (back > 1) {
                if (tpos >= 2) tpos -= 2;
                tch[tline][tpos] = 0; tcode[tline][tpos] = 0; tcol[tline][tpos] = C_TEXT;
                if (tpos + 1 < T_COLS) {
                    tch[tline][tpos + 1] = 0; tcode[tline][tpos + 1] = 0; tcol[tline][tpos + 1] = C_TEXT;
                }
            } else {
                if (tpos > 0) tpos--;
                tch[tline][tpos] = 0; tcode[tline][tpos] = 0; tcol[tline][tpos] = C_TEXT;
            }
        }
        return;
    }
    if (c < 32) return;
    if (input_len >= 127) return;
    input[input_len++] = c;
    input[input_len] = 0;
    t_putc(c, C_TEXT);
}

void shell_backspace(void) { shell_key('\b'); }

/* feed a whole command line as if the user had typed it */
void shell_auto(const char *line)
{
    for (const char *p = line; *p; p++) shell_key(*p);
    shell_key('\n');
}

/* ---------------------------------------------------------------- render */
void shell_render(int x, int y, int w, int h)
{
    int rows = h / 18;
    if (ime_on) rows -= 2;          /* keep the edit line above the IME bar */
    int cols = w / 8;
    if (rows < 1 || cols < 1) return;
    if (cols > T_COLS) cols = T_COLS;

    int start = 0;
    if (tline - rows + 1 > 0) start = tline - rows + 1;

    gfx_set_clip(x, y, w, h);
    for (int r = 0; r < rows; r++) {
        int line = start + r;
        if (line > tline) break;
        int py = y + r * 18;
        for (int c = 0; c < cols; c++) {
            char ch = tch[line][c];
            uint32_t cd = tcode[line][c];
            if (!ch && !cd) break;
            if (cd == 0xFFFFu) continue;          /* wide glyph tail */
            uint32_t color = tcol[line][c];
            if (color == 0) color = C_TEXT;
            if (cd) {
                const uint8_t *gl = cjk_glyph((int)cd);
                if (gl) gfx_cjk(x + c * 8, py, gl, color, 1);
                c++;                               /* skip the tail cell */
                continue;
            }
            if (ch < 32 || ch > 126) continue;
            if (ch == ' ') continue;
            gfx_char(x + c * 8, py, ch, color);
        }
    }

    /* block cursor on the active line */
    int cy = y + (tline - start) * 18;
    if (tline - start < rows) {
        int cx = x + tpos * 8;
        if (tpos < cols) gfx_fill(cx, cy, 7, 14, C_ACCENT_PALE);
    }
    gfx_reset_clip();

    if (ime_on) {
        int bh = 28, by = y + h - bh - 2;
        gfx_rrect_aa(x + 2, by, w - 4, bh, 7, RGB(240, 245, 252), 252);
        gfx_border_aa(x + 2, by, w - 4, bh, 7, RGB(186, 200, 220), 130);
        int tx = x + 12;
        gfx_text(tx, by + 6, "拼音", C_ACCENT, 1);
        tx += gfx_text_width("拼音", 1) + 10;
        if (ime_len) {
            gfx_text(tx, by + 6, ime_buf, C_TEXT, 1);
            tx += gfx_text_width(ime_buf, 1) + 16;
            for (int i = 0; i < ime_n && i < 9; i++) {
                char nb[4];
                nb[0] = (char)('1' + i); nb[1] = ' '; nb[2] = 0;
                gfx_text(tx, by + 6, nb, i == ime_sel ? C_ACCENT : C_TEXT_DIM, 1);
                tx += 16;
                const uint8_t *gl = cjk_glyph((int)ime_cands[i]);
                if (gl) gfx_cjk(tx, by + 6, gl, i == ime_sel ? C_ACCENT : C_TEXT, 1);
                tx += 22;
            }
            if (!ime_n) {
                gfx_text(tx, by + 6, "无候选", C_TEXT_FAINT, 1);
            }
        } else {
            gfx_text(tx, by + 6, "输入拼音，空格上屏，数字选字，Esc 取消（F2 关闭）", C_TEXT_DIM, 1);
        }
    }
}
