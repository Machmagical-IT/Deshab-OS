/* jsmini.c -- a compact JavaScript subset interpreter.
 *
 * Scope of this first engine: lexical scanning, integer/string values,
 * variables, arithmetic/comparison/logic, if/while/for, function
 * declarations and calls, and the browser's document.write/alert host
 * calls. It intentionally has no heap and no libc dependency: the browser
 * is a flat ring-3 binary and the pools below are sized for a web page.
 */
#include "jsmini.h"

#define JS_TOK_MAX   4096
#define JS_VAR_MAX   96
#define JS_FUNC_MAX  24
#define JS_POOL_MAX  65536
#define JS_ARG_MAX   8

enum { T_UNDEF, T_NUM, T_STR, T_BOOL, T_MEMBER };
enum { TK_EOF, TK_NUM, TK_STR, TK_ID, TK_PUNCT };

typedef struct {
    int type;
    int start;
    int len;
    int num;
} Tok;

typedef struct {
    int t;              /* T_* */
    int n;              /* numeric payload */
    char *s;            /* string / dotted member name */
    int ref;            /* variable slot for lvalues, -1 otherwise */
    int idtok;          /* identifier token for direct calls */
} JV;

typedef struct {
    char name[20];
    JV v;
} Var;

typedef struct {
    char name[20];
    char param[4][16];
    int nparam;
    int body_start;
    int body_end;
} Func;

static const char *src;
static int srclen;
static int pos;
static Tok tok[JS_TOK_MAX];
static int ntok;
static int ti;

static Var var[JS_VAR_MAX];
static int nvar;
static Func func[JS_FUNC_MAX];
static int nfunc;

static char pool[JS_POOL_MAX];
static int pool_n;

static JV js_retval;
static int js_returning;

static js_output_fn host_out;
static js_alert_fn host_alert;

/* ------------------------------------------------------------- utilities */
static int s_len(const char *s)
{
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static int s_eq(const char *a, const char *b)
{
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}

static int s_ceq(const char *a, const char *b)
{
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}

static void s_copy(char *d, const char *s, int max)
{
    int i = 0;
    if (max <= 0) return;
    while (s[i] && i < max - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

static char *pool_copy(const char *s, int n)
{
    char *p;
    if (n < 0) n = s_len(s);
    if (pool_n + n + 1 > JS_POOL_MAX) return (char *)"";
    p = pool + pool_n;
    for (int i = 0; i < n; i++) p[i] = s[i];
    p[n] = 0;
    pool_n += n + 1;
    return p;
}

static void put_utf8(char *out, int *on, int cp)
{
    if (cp < 0x80) out[(*on)++] = (char)cp;
    else if (cp < 0x800) {
        out[(*on)++] = (char)(0xC0 | (cp >> 6));
        out[(*on)++] = (char)(0x80 | (cp & 0x3F));
    } else {
        out[(*on)++] = (char)(0xE0 | (cp >> 12));
        out[(*on)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*on)++] = (char)(0x80 | (cp & 0x3F));
    }
}

/* ---------------------------------------------------------------- lexing */
static int is_space(int c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f';
}

static int is_digit(int c) { return c >= '0' && c <= '9'; }

static int is_alpha(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

static int is_alnum(int c) { return is_alpha(c) || is_digit(c); }

static void lex_push(int type, int start, int len)
{
    if (ntok >= JS_TOK_MAX - 1) return;
    tok[ntok].type = type;
    tok[ntok].start = start;
    tok[ntok].len = len;
    tok[ntok].num = 0;
    ntok++;
}

static void lex_all(void)
{
    ntok = 0;
    pos = 0;
    while (pos < srclen) {
        int c = (unsigned char)src[pos];
        if (is_space(c)) { pos++; continue; }
        if (c == '/' && pos + 1 < srclen && src[pos + 1] == '/') {
            pos += 2;
            while (pos < srclen && src[pos] != '\n') pos++;
            continue;
        }
        if (c == '/' && pos + 1 < srclen && src[pos + 1] == '*') {
            pos += 2;
            while (pos + 1 < srclen && !(src[pos] == '*' && src[pos + 1] == '/')) pos++;
            if (pos + 1 < srclen) pos += 2;
            continue;
        }
        if (c == '<' && pos + 3 < srclen && src[pos + 1] == '!' &&
            src[pos + 2] == '-' && src[pos + 3] == '-') {
            pos += 4;
            while (pos < srclen && src[pos] != '\n') pos++;
            continue;
        }
        if (c == '-' && pos + 2 < srclen && src[pos + 1] == '-' &&
            src[pos + 2] == '>') {
            pos += 3;
            while (pos < srclen && src[pos] != '\n') pos++;
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') {
            int q = c, s = pos++;
            while (pos < srclen) {
                if (src[pos] == '\\' && pos + 1 < srclen) { pos += 2; continue; }
                if (src[pos] == q) { pos++; break; }
                if (src[pos] == '\n' && q != '`') break;
                pos++;
            }
            lex_push(TK_STR, s, pos - s);
            continue;
        }
        if (is_digit(c) || (c == '.' && pos + 1 < srclen && is_digit((unsigned char)src[pos + 1]))) {
            int s = pos;
            while (pos < srclen && is_digit((unsigned char)src[pos])) pos++;
            if (pos < srclen && src[pos] == '.') {
                pos++;
                while (pos < srclen && is_digit((unsigned char)src[pos])) pos++;
            }
            lex_push(TK_NUM, s, pos - s);
            continue;
        }
        if (is_alpha(c)) {
            int s = pos;
            while (pos < srclen && is_alnum((unsigned char)src[pos])) pos++;
            lex_push(TK_ID, s, pos - s);
            continue;
        }
        {
            const char *ops3[] = { "===", "!==", ">>>", "<<=", ">>=", 0 };
            const char *ops2[] = { "==", "!=", "<=", ">=", "&&", "||", "+=", "-=", "*=", "/=", "++", "--", "=>", 0 };
            int matched = 0;
            for (int i = 0; ops3[i]; i++) {
                int n = s_len(ops3[i]);
                if (pos + n <= srclen) {
                    int k = 0; while (k < n && src[pos + k] == ops3[i][k]) k++;
                    if (k == n) { lex_push(TK_PUNCT, pos, n); pos += n; matched = 1; break; }
                }
            }
            if (matched) continue;
            for (int i = 0; ops2[i]; i++) {
                int n = s_len(ops2[i]);
                if (pos + n <= srclen) {
                    int k = 0; while (k < n && src[pos + k] == ops2[i][k]) k++;
                    if (k == n) { lex_push(TK_PUNCT, pos, n); pos += n; matched = 1; break; }
                }
            }
            if (matched) continue;
            lex_push(TK_PUNCT, pos, 1);
            pos++;
        }
    }
    lex_push(TK_EOF, pos, 0);
}

static int tok_is(int i, const char *s)
{
    if (i >= ntok) return 0;
    if (tok[i].type != TK_ID && tok[i].type != TK_PUNCT) return 0;
    int n = s_len(s);
    if (tok[i].len != n) return 0;
    for (int k = 0; k < n; k++) if (src[tok[i].start + k] != s[k]) return 0;
    return 1;
}

static int punct_is(int i, const char *s) { return tok_is(i, s); }

static const char *tok_text(int i, char *buf, int max)
{
    int n = tok[i].len;
    if (n >= max) n = max - 1;
    for (int k = 0; k < n; k++) buf[k] = src[tok[i].start + k];
    buf[n] = 0;
    return buf;
}

static int tok_num(int i)
{
    int n = 0;
    for (int k = 0; k < tok[i].len; k++) {
        char c = src[tok[i].start + k];
        if (c >= '0' && c <= '9') n = n * 10 + (c - '0');
    }
    return n;
}

/* decode a quoted token into the string pool */
static char *tok_string(int i)
{
    char tmp[1024];
    int on = 0;
    int n = tok[i].len;
    int p = tok[i].start + 1;
    int e = tok[i].start + n - 1;
    if (e < p) return pool_copy("", 0);
    while (p < e) {
        char c = src[p++];
        if (c != '\\') { if (on < (int)sizeof(tmp) - 1) tmp[on++] = c; continue; }
        if (p >= e) break;
        c = src[p++];
        if (c == 'n') tmp[on++] = '\n';
        else if (c == 'r') tmp[on++] = '\r';
        else if (c == 't') tmp[on++] = '\t';
        else if (c == 'b') tmp[on++] = '\b';
        else if (c == 'x' && p + 1 < e) {
            int v = 0;
            for (int k = 0; k < 2; k++) {
                char h = src[p++]; v <<= 4;
                if (h >= '0' && h <= '9') v |= h - '0';
                else if (h >= 'a' && h <= 'f') v |= h - 'a' + 10;
                else if (h >= 'A' && h <= 'F') v |= h - 'A' + 10;
            }
            if (on < (int)sizeof(tmp) - 1) tmp[on++] = (char)v;
        } else if (c == 'u' && p + 3 < e) {
            int v = 0;
            for (int k = 0; k < 4; k++) {
                char h = src[p++]; v <<= 4;
                if (h >= '0' && h <= '9') v |= h - '0';
                else if (h >= 'a' && h <= 'f') v |= h - 'a' + 10;
                else if (h >= 'A' && h <= 'F') v |= h - 'A' + 10;
            }
            put_utf8(tmp, &on, v);
        } else if (on < (int)sizeof(tmp) - 1) tmp[on++] = c;
    }
    if (on >= (int)sizeof(tmp)) on = sizeof(tmp) - 1;
    return pool_copy(tmp, on);
}

/* -------------------------------------------------------------- variables */
static int var_slot(const char *name, int create)
{
    for (int i = 0; i < nvar; i++) if (s_eq(var[i].name, name)) return i;
    if (!create || nvar >= JS_VAR_MAX) return -1;
    s_copy(var[nvar].name, name, sizeof(var[nvar].name));
    var[nvar].v.t = T_UNDEF;
    var[nvar].v.n = 0;
    var[nvar].v.s = 0;
    var[nvar].v.ref = -1;
    var[nvar].v.idtok = -1;
    return nvar++;
}

static JV make_undef(void) { JV v; v.t = T_UNDEF; v.n = 0; v.s = 0; v.ref = -1; v.idtok = -1; return v; }
static JV make_num(int n) { JV v; v.t = T_NUM; v.n = n; v.s = 0; v.ref = -1; v.idtok = -1; return v; }
static JV make_bool(int b) { JV v; v.t = T_BOOL; v.n = b ? 1 : 0; v.s = 0; v.ref = -1; v.idtok = -1; return v; }
static JV make_str(const char *s) { JV v; v.t = T_STR; v.n = 0; v.s = (char *)s; v.ref = -1; v.idtok = -1; return v; }

static int truthy(JV v)
{
    if (v.t == T_NUM || v.t == T_BOOL) return v.n != 0;
    if (v.t == T_STR) return v.s && v.s[0];
    if (v.t == T_MEMBER) return 1;
    return 0;
}

static int num_of(JV v)
{
    if (v.t == T_NUM || v.t == T_BOOL) return v.n;
    if (v.t == T_STR && v.s) {
        int n = 0, sign = 1;
        const char *p = v.s;
        while (*p == ' ') p++;
        if (*p == '-') { sign = -1; p++; }
        while (*p >= '0' && *p <= '9') { n = n * 10 + (*p - '0'); p++; }
        return n * sign;
    }
    return 0;
}

static const char *str_of(JV v, char *buf)
{
    if (v.t == T_STR) return v.s ? v.s : "";
    if (v.t == T_BOOL) return v.n ? "true" : "false";
    if (v.t == T_UNDEF) return "undefined";
    if (v.t == T_MEMBER) return v.s ? v.s : "";
    {
        int n = v.n, k = 0, neg = 0;
        char tmp[16];
        if (n < 0) { neg = 1; n = -n; }
        if (!n) tmp[k++] = '0';
        while (n) { tmp[k++] = (char)('0' + n % 10); n /= 10; }
        int o = 0;
        if (neg) buf[o++] = '-';
        while (k) buf[o++] = tmp[--k];
        buf[o] = 0;
        return buf;
    }
}

static JV set_slot(int slot, JV v)
{
    if (slot >= 0 && slot < nvar) var[slot].v = v;
    return v;
}

/* ------------------------------------------------------------- expressions */
static JV parse_assign(int ev);
static JV parse_expr(int ev);
static void exec_stmt(void);
static void skip_stmt(void);

static JV concat(JV a, JV b)
{
    char ba[32], bb[32];
    const char *sa = str_of(a, ba);
    const char *sb = str_of(b, bb);
    int la = s_len(sa), lb = s_len(sb);
    char tmp[512];
    if (la + lb >= (int)sizeof(tmp)) lb = (int)sizeof(tmp) - la - 1;
    for (int i = 0; i < la; i++) tmp[i] = sa[i];
    for (int i = 0; i < lb; i++) tmp[la + i] = sb[i];
    return make_str(pool_copy(tmp, la + lb));
}

static JV call_value(JV callee, JV *args, int nargs)
{
    char name[64];
    if (callee.t == T_MEMBER && callee.s) s_copy(name, callee.s, sizeof(name));
    else if (callee.idtok >= 0) tok_text(callee.idtok, name, sizeof(name));
    else return make_undef();

    for (int i = 0; i < nfunc; i++) {
        if (s_eq(func[i].name, name)) {
            int save_n = nvar;
            int save_ti = ti;
            int n = func[i].nparam;
            if (n > nargs) n = nargs;
            for (int k = 0; k < n; k++) {
                int slot = var_slot(func[i].param[k], 1);
                if (slot >= 0) var[slot].v = args[k];
            }
            js_returning = 0;
            js_retval = make_undef();
            ti = func[i].body_start;
            while (ti < func[i].body_end && !js_returning) exec_stmt();
            JV r = js_retval;
            ti = save_ti;
            nvar = save_n;
            js_returning = 0;
            return r;
        }
    }
    if (s_eq(name, "document.getElementById") || s_eq(name, "document.querySelector") ||
        s_eq(name, "document.querySelectorAll") || s_eq(name, "document.addEventListener") ||
        s_eq(name, "window.addEventListener") || s_eq(name, "window.removeEventListener")) {
        /* DOM binding is the next stage; return undefined instead of
           aborting the whole script on a real page's feature probe. */
        return make_undef();
    }
    if (s_eq(name, "document.write") || s_eq(name, "window.document.write")) {
        for (int i = 0; i < nargs; i++) {
            char b[32];
            const char *s = str_of(args[i], b);
            if (host_out && s && s[0]) host_out(s, s_len(s));
        }
        return make_undef();
    }
    if (s_eq(name, "alert")) {
        char b[32];
        const char *s = nargs ? str_of(args[0], b) : "";
        if (host_alert) host_alert(s, s_len(s));
        return make_undef();
    }
    if (s_eq(name, "console.log")) {
        for (int i = 0; i < nargs; i++) {
            char b[32];
            const char *s = str_of(args[i], b);
            if (host_out && s && s[0]) host_out(s, s_len(s));
        }
        return make_undef();
    }
    if (s_eq(name, "Math.floor")) return make_num(nargs ? num_of(args[0]) : 0);
    if (s_eq(name, "Math.ceil")) return make_num(nargs ? num_of(args[0]) : 0);
    if (s_eq(name, "Math.round")) return make_num(nargs ? num_of(args[0]) : 0);
    if (s_eq(name, "Math.abs")) { int n = nargs ? num_of(args[0]) : 0; return make_num(n < 0 ? -n : n); }
    if (s_eq(name, "parseInt")) return make_num(nargs ? num_of(args[0]) : 0);
    if (s_eq(name, "Number")) return make_num(nargs ? num_of(args[0]) : 0);
    if (s_eq(name, "String")) {
        char b[32];
        if (!nargs) return make_str("");
        return make_str(pool_copy(str_of(args[0], b), -1));
    }
    if (s_eq(name, "isNaN")) return make_bool(0);
    return make_undef();
}

static JV parse_primary(int ev)
{
    if (ti >= ntok) return make_undef();
    if (tok[ti].type == TK_NUM) { int n = tok_num(ti); ti++; return make_num(n); }
    if (tok[ti].type == TK_STR) { char *s = ev ? tok_string(ti) : (char *)""; ti++; return make_str(s); }
    if (tok[ti].type == TK_ID) {
        char name[64];
        int id = ti;
        tok_text(ti, name, sizeof(name));
        ti++;
        if (s_eq(name, "function") && ti < ntok && punct_is(ti, "(")) {
            /* Anonymous function expression: skip params and body entirely.
               v1 has no closures; executing a callback body inline would be
               wrong, and leaving its braces unconsumed stalls the parser. */
            int d = 0;
            while (ti < ntok) {
                if (punct_is(ti, "(")) { d++; ti++; }
                else if (punct_is(ti, ")")) { d--; ti++; if (d == 0) break; }
                else ti++;
            }
            if (punct_is(ti, "{")) {
                d = 0;
                while (ti < ntok) {
                    if (punct_is(ti, "{")) { d++; ti++; }
                    else if (punct_is(ti, "}")) { d--; ti++; if (d == 0) break; continue; }
                    else ti++;
                }
            }
            return make_undef();
        }
        if (s_eq(name, "true")) return make_bool(1);
        if (s_eq(name, "false")) return make_bool(0);
        if (s_eq(name, "undefined")) return make_undef();
        if (s_eq(name, "null")) return make_undef();
        if (s_eq(name, "NaN")) return make_num(0);
        if (ti < ntok && punct_is(ti, ".")) {
            char path[64];
            s_copy(path, name, sizeof(path));
            while (ti < ntok && punct_is(ti, ".")) {
                char seg[32];
                ti++;
                if (ti >= ntok || tok[ti].type != TK_ID) break;
                tok_text(ti, seg, sizeof(seg));
                int l = s_len(path);
                if (l + 1 + s_len(seg) < (int)sizeof(path)) {
                    path[l] = '.'; s_copy(path + l + 1, seg, sizeof(path) - l - 1);
                }
                ti++;
            }
            JV m = make_str(ev ? pool_copy(path, -1) : "");
            m.t = T_MEMBER;
            return m;
        }
        int slot = var_slot(name, 1);
        if (slot < 0) return make_undef();
        JV v = var[slot].v;
        v.ref = slot;
        v.idtok = id;
        return v;
    }
    if (punct_is(ti, "(")) {
        ti++;
        JV v = parse_expr(ev);
        if (punct_is(ti, ")")) ti++;
        return v;
    }
    if (punct_is(ti, "[")) {
        int depth = 1; ti++;
        while (ti < ntok && depth) {
            if (punct_is(ti, "[")) depth++;
            else if (punct_is(ti, "]")) depth--;
            ti++;
        }
        return make_undef();
    }
    if (punct_is(ti, "{")) { skip_stmt(); return make_undef(); }
    return make_undef();
}

static JV parse_postfix(int ev)
{
    JV v = parse_primary(ev);
    while (ti < ntok && punct_is(ti, "(")) {
        JV args[JS_ARG_MAX];
        int n = 0;
        ti++;
        while (ti < ntok && !punct_is(ti, ")")) {
            JV a = parse_assign(ev);
            if (n < JS_ARG_MAX) args[n++] = a;
            if (punct_is(ti, ",")) ti++;
            else break;
        }
        if (punct_is(ti, ")")) ti++;
        if (ev) v = call_value(v, args, n);
        else v = make_undef();
    }
    /* Property access after a host call: document.getElementById("x").value
       must consume the .value tokens even though this v1 has no DOM nodes,
       otherwise the rest of a real page script would be misparsed. */
    while (ti < ntok && punct_is(ti, ".")) {
        ti++;
        if (ti < ntok && tok[ti].type == TK_ID) ti++;
        if (ev) v = make_undef();
    }
    while (ti < ntok && (punct_is(ti, "++") || punct_is(ti, "--"))) {
        int add = punct_is(ti, "++") ? 1 : -1;
        ti++;
        if (ev && v.ref >= 0) v = set_slot(v.ref, make_num(num_of(v) + add));
    }
    return v;
}

static JV parse_unary(int ev)
{
    if (ti < ntok && punct_is(ti, "!")) { ti++; JV v = parse_unary(ev); return make_bool(!truthy(v)); }
    if (ti < ntok && punct_is(ti, "-")) { ti++; JV v = parse_unary(ev); return make_num(-num_of(v)); }
    if (ti < ntok && punct_is(ti, "+")) { ti++; return parse_unary(ev); }
    if (ti < ntok && tok_is(ti, "typeof")) {
        ti++;
        JV v = parse_unary(ev);
        if (v.t == T_NUM) return make_str("number");
        if (v.t == T_STR) return make_str("string");
        if (v.t == T_BOOL) return make_str("boolean");
        return make_str("undefined");
    }
    return parse_postfix(ev);
}

static JV parse_mul(int ev)
{
    JV v = parse_unary(ev);
    while (ti < ntok && (punct_is(ti, "*") || punct_is(ti, "/") || punct_is(ti, "%"))) {
        int op = src[tok[ti].start]; ti++;
        JV r = parse_unary(ev);
        if (!ev) { v = make_undef(); continue; }
        int b = num_of(r);
        if (op == '*') v = make_num(num_of(v) * b);
        else if (op == '/') v = make_num(b ? num_of(v) / b : 0);
        else v = make_num(b ? num_of(v) % b : 0);
    }
    return v;
}

static JV parse_add(int ev)
{
    JV v = parse_mul(ev);
    while (ti < ntok && (punct_is(ti, "+") || punct_is(ti, "-"))) {
        int op = src[tok[ti].start]; ti++;
        JV r = parse_mul(ev);
        if (!ev) { v = make_undef(); continue; }
        if (op == '+') {
            if (v.t == T_STR || r.t == T_STR) v = concat(v, r);
            else v = make_num(num_of(v) + num_of(r));
        } else v = make_num(num_of(v) - num_of(r));
    }
    return v;
}

static JV parse_rel(int ev)
{
    JV v = parse_add(ev);
    while (ti < ntok && (punct_is(ti, "<") || punct_is(ti, ">") ||
                         punct_is(ti, "<=") || punct_is(ti, ">="))) {
        char op[3]; tok_text(ti, op, sizeof(op)); ti++;
        JV r = parse_add(ev);
        if (!ev) { v = make_undef(); continue; }
        int a = num_of(v), b = num_of(r), c = 0;
        if (s_eq(op, "<")) c = a < b;
        else if (s_eq(op, ">")) c = a > b;
        else if (s_eq(op, "<=")) c = a <= b;
        else c = a >= b;
        v = make_bool(c);
    }
    return v;
}

static JV parse_eq(int ev)
{
    JV v = parse_rel(ev);
    while (ti < ntok && (punct_is(ti, "==") || punct_is(ti, "!=") ||
                         punct_is(ti, "===") || punct_is(ti, "!=="))) {
        char op[4]; tok_text(ti, op, sizeof(op)); ti++;
        JV r = parse_rel(ev);
        if (!ev) { v = make_undef(); continue; }
        int c;
        if (v.t == T_STR || r.t == T_STR) {
            char ba[32], bb[32];
            c = s_eq(str_of(v, ba), str_of(r, bb));
        } else c = num_of(v) == num_of(r);
        if (op[0] == '!') c = !c;
        v = make_bool(c);
    }
    return v;
}

static JV parse_and(int ev)
{
    JV v = parse_eq(ev);
    while (ti < ntok && punct_is(ti, "&&")) {
        ti++;
        int take = ev && truthy(v);
        JV r = parse_eq(take);
        if (!ev) v = make_undef();
        else if (take) v = r;
    }
    return v;
}

static JV parse_or(int ev)
{
    JV v = parse_and(ev);
    while (ti < ntok && punct_is(ti, "||")) {
        ti++;
        int take = ev && !truthy(v);
        JV r = parse_and(take);
        if (!ev) v = make_undef();
        else if (take) v = r;
    }
    return v;
}

static JV parse_cond(int ev)
{
    JV c = parse_or(ev);
    if (ti < ntok && punct_is(ti, "?")) {
        ti++;
        int take = ev && truthy(c);
        JV a = parse_assign(take);
        if (punct_is(ti, ":")) ti++;
        JV b = parse_assign(ev && !truthy(c));
        if (!ev) return make_undef();
        return truthy(c) ? a : b;
    }
    return c;
}

static JV parse_assign(int ev)
{
    JV left = parse_cond(ev);
    if (ti < ntok && (punct_is(ti, "=") || punct_is(ti, "+=") ||
                      punct_is(ti, "-=") || punct_is(ti, "*=") || punct_is(ti, "/="))) {
        char op[3]; tok_text(ti, op, sizeof(op)); ti++;
        JV right = parse_assign(ev);
        if (!ev) return make_undef();
        if (left.ref >= 0) {
            if (op[0] == '=') left = set_slot(left.ref, right);
            else if (op[0] == '+') left = set_slot(left.ref, concat(left, right));
            else if (op[0] == '-') left = set_slot(left.ref, make_num(num_of(left) - num_of(right)));
            else if (op[0] == '*') left = set_slot(left.ref, make_num(num_of(left) * num_of(right)));
            else left = set_slot(left.ref, make_num(num_of(right) ? num_of(left) / num_of(right) : 0));
        }
        return left;
    }
    return left;
}

static JV parse_expr(int ev)
{
    JV v = parse_assign(ev);
    while (ti < ntok && punct_is(ti, ",")) {
        ti++;
        v = parse_assign(ev);
    }
    return v;
}

/* -------------------------------------------------------------- statements */
static void skip_block(void)
{
    if (!punct_is(ti, "{")) return;
    int d = 0;
    while (ti < ntok) {
        if (punct_is(ti, "{")) d++;
        else if (punct_is(ti, "}")) { d--; if (!d) { ti++; return; } }
        ti++;
    }
}

static void skip_stmt(void)
{
    if (punct_is(ti, "{")) { skip_block(); return; }
    int d = 0;
    while (ti < ntok) {
        if (tok[ti].type == TK_EOF) return;
        if (punct_is(ti, "{")) d++;
        else if (punct_is(ti, "}")) { if (d == 0) return; d--; }
        else if (punct_is(ti, ";") && d == 0) { ti++; return; }
        ti++;
    }
}

static void exec_block_until(int end)
{
    while (ti < end && ti < ntok && !js_returning) exec_stmt();
}

static void exec_block(void)
{
    int end = 0;
    if (!punct_is(ti, "{")) return;
    ti++;
    while (ti < ntok && !punct_is(ti, "}") && !js_returning) exec_stmt();
    if (punct_is(ti, "}")) ti++;
    (void)end;
}

static void declare_var(void)
{
    ti++; /* var / let / const */
    while (ti < ntok && tok[ti].type == TK_ID) {
        char name[32];
        tok_text(ti, name, sizeof(name));
        ti++;
        int slot = var_slot(name, 1);
        if (punct_is(ti, "=")) {
            ti++;
            JV v = parse_assign(1);
            if (slot >= 0) set_slot(slot, v);
        }
        if (punct_is(ti, ",")) { ti++; continue; }
        break;
    }
    if (punct_is(ti, ";")) ti++;
}

static void exec_if(void)
{
    int has_else;
    ti++;
    if (punct_is(ti, "(")) ti++;
    JV c = parse_expr(1);
    if (punct_is(ti, ")")) ti++;
    has_else = 0;
    if (truthy(c)) {
        exec_stmt();
    } else {
        skip_stmt();
    }
    if (tok_is(ti, "else")) {
        has_else = 1;
        ti++;
    }
    if (has_else) {
        if (truthy(c)) skip_stmt();
        else exec_stmt();
    }
}

static void exec_while(void)
{
    int cond_start, body_start, after;
    ti++;
    if (punct_is(ti, "(")) ti++;
    cond_start = ti;
    while (ti < ntok && !punct_is(ti, ")")) ti++;
    if (punct_is(ti, ")")) ti++;
    body_start = ti;
    after = ti;
    int guard = 0;
    while (guard++ < 20000) {
        ti = cond_start;
        JV c = parse_expr(1);
        if (!truthy(c)) break;
        ti = body_start;
        exec_stmt();
        if (js_returning) break;
        after = ti;
    }
    ti = after;
}

static void exec_for(void)
{
    int cond_start, step_start, body_start, after;
    ti++;
    if (punct_is(ti, "(")) ti++;
    if (tok_is(ti, "var") || tok_is(ti, "let") || tok_is(ti, "const")) declare_var();
    else { parse_expr(1); if (punct_is(ti, ";")) ti++; }
    cond_start = ti;
    while (ti < ntok && !punct_is(ti, ";")) ti++;
    if (punct_is(ti, ";")) ti++;
    step_start = ti;
    while (ti < ntok && !punct_is(ti, ")")) ti++;
    if (punct_is(ti, ")")) ti++;
    body_start = ti;
    after = ti;
    int guard = 0;
    while (guard++ < 20000) {
        ti = cond_start;
        JV c = parse_expr(1);
        if (!truthy(c)) break;
        ti = body_start;
        exec_stmt();
        if (js_returning) break;
        after = ti;
        ti = step_start;
        parse_expr(1);
    }
    ti = after;
}

static void exec_function_decl(void)
{
    char name[20];
    Func *f;
    ti++;
    if (ti >= ntok || tok[ti].type != TK_ID) return;
    tok_text(ti, name, sizeof(name));
    ti++;
    if (nfunc < JS_FUNC_MAX) {
        f = &func[nfunc++];
        s_copy(f->name, name, sizeof(f->name));
        f->nparam = 0;
    } else f = 0;
    if (punct_is(ti, "(")) ti++;
    while (ti < ntok && !punct_is(ti, ")")) {
        if (tok[ti].type == TK_ID && f && f->nparam < 4) {
            tok_text(ti, f->param[f->nparam], sizeof(f->param[0]));
            f->nparam++;
        }
        ti++;
        if (punct_is(ti, ",")) ti++;
    }
    if (punct_is(ti, ")")) ti++;
    if (punct_is(ti, "{")) ti++;
    if (f) {
        f->body_start = ti;
        int d = 1;
        while (ti < ntok && d) {
            if (punct_is(ti, "{")) d++;
            else if (punct_is(ti, "}")) { d--; if (!d) break; }
            ti++;
        }
        f->body_end = ti;
        if (punct_is(ti, "}")) ti++;
    }
}

static void exec_stmt(void)
{
    while (ti < ntok && punct_is(ti, ";")) ti++;
    if (ti >= ntok) return;
    if (punct_is(ti, "{")) { exec_block(); return; }
    if (tok_is(ti, "var") || tok_is(ti, "let") || tok_is(ti, "const")) { declare_var(); return; }
    if (tok_is(ti, "if")) { exec_if(); return; }
    if (tok_is(ti, "while")) { exec_while(); return; }
    if (tok_is(ti, "for")) { exec_for(); return; }
    if (tok_is(ti, "function")) { exec_function_decl(); return; }
    if (tok_is(ti, "return")) {
        ti++;
        if (punct_is(ti, ";") || tok[ti].type == TK_EOF) { js_retval = make_undef(); ti++; }
        else js_retval = parse_expr(1);
        js_returning = 1;
        while (ti < ntok && !punct_is(ti, ";") && !punct_is(ti, "}")) ti++;
        if (punct_is(ti, ";")) ti++;
        return;
    }
    if (tok_is(ti, "break") || tok_is(ti, "continue")) {
        while (ti < ntok && !punct_is(ti, ";") && !punct_is(ti, "}")) ti++;
        if (punct_is(ti, ";")) ti++;
        return;
    }
    if (tok_is(ti, "else")) { ti++; skip_stmt(); return; }
    while (punct_is(ti, ")") || punct_is(ti, ",") || punct_is(ti, "]")) ti++;
    int before = ti;
    parse_expr(1);
    /* Hard safety net: a malformed / unsupported expression must not leave
       ti parked on the same token forever. */
    if (ti == before) ti++;
    if (punct_is(ti, ";")) ti++;
}

void js_run(const char *code, int len, js_output_fn out, js_alert_fn alert)
{
    src = code;
    srclen = len > 0 ? len : s_len(code);
    pos = 0;
    ntok = 0;
    nvar = 0;
    nfunc = 0;
    pool_n = 0;
    js_returning = 0;
    js_retval = make_undef();
    host_out = out;
    host_alert = alert;
    lex_all();
    ti = 0;
    while (ti < ntok && tok[ti].type != TK_EOF) exec_stmt();
}
