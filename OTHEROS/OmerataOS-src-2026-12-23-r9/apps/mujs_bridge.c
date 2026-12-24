/* mujs_bridge.c -- real ECMAScript engine (MuJS) behind the browser's
   original js_run() API.  This replaces jsmini's hand parser with a
   compiled engine: arrays, objects, JSON, RegExp, closures, try/catch. */
#include "jsmini.h"
#include "mujs.h"

extern void *mjs_alloc(void *ctx, void *ptr, int size);

#define MJ_CODE_MAX 81920
static char mjs_code[MJ_CODE_MAX];

static js_output_fn host_out;
static js_alert_fn host_alert;
static const char *g_html;

static void report_cb(js_State *J, const char *message)
{
    (void)J;
    if (host_alert && message) host_alert(message, (int)strlen(message));
}

static void out_string(const char *s)
{
    if (host_out && s) host_out(s, (int)strlen(s));
}

static void js_document_write(js_State *J)
{
    int n = js_gettop(J);
    /* js_gettop includes the function's this value at index 0; real
       arguments are 1 .. n-1. */
    for (int i = 1; i < n; i++) out_string(js_tostring(J, i));
}

static void js_console_log(js_State *J)
{
    int n = js_gettop(J);
    for (int i = 1; i < n; i++) {
        if (i > 1) out_string(" ");
        out_string(js_tostring(J, i));
    }
    out_string("\n");
}

static void mjs_alert_host(js_State *J)
{
    if (host_alert) {
        const char *s = js_gettop(J) ? js_tostring(J, 1) : "";
        host_alert(s, (int)strlen(s));
    }
}

/* Find id="..." in the current document.  This is deliberately a small
   DOM shim: it returns an object with id/value/innerHTML/textContent so
   real page scripts can run instead of throwing on a missing node. */
static const char *find_id_attr(const char *html, const char *id)
{
    if (!html || !id || !id[0]) return NULL;
    int idlen = (int)strlen(id);
    for (const char *p = html; *p; p++) {
        if ((p[0] == 'i' || p[0] == 'I') && (p[1] == 'd' || p[1] == 'D') && p[2] == '=') {
            const char *v = p + 3;
            char q = 0;
            if (*v == '"' || *v == '\'') { q = *v++; }
            const char *e = v;
            while (*e && ((q && *e != q) || (!q && *e != ' ' && *e != '>' && *e != '/'))) e++;
            if ((int)(e - v) == idlen) {
                int ok = 1;
                for (int i = 0; i < idlen; i++) if (v[i] != id[i]) { ok = 0; break; }
                if (ok) return p;
            }
        }
    }
    return NULL;
}

static const char *attr_value(const char *tag, const char *name, char *buf, int cap)
{
    int nl = (int)strlen(name);
    for (const char *p = tag; *p && *p != '>'; p++) {
        if (p[0] == name[0] && (p == tag || p[-1] == ' ' || p[-1] == '\t')) {
            int ok = 1;
            for (int i = 0; i < nl; i++) if (p[i] != name[i]) { ok = 0; break; }
            if (ok && p[nl] == '=') {
                const char *v = p + nl + 1; char q = 0;
                if (*v == '"' || *v == '\'') { q = *v++; }
                int n = 0;
                while (*v && ((q && *v != q) || (!q && *v != ' ' && *v != '>')) && n < cap - 1) buf[n++] = *v++;
                buf[n] = 0;
                return buf;
            }
        }
    }
    buf[0] = 0;
    return buf;
}

static void push_dom_node(js_State *J, const char *html, const char *id)
{
    if (!html || !id) { js_pushnull(J); return; }
    const char *tag = find_id_attr(html, id);
    if (!tag) { js_pushnull(J); return; }
    char value[256], text[1024];
    const char *gt = strchr(tag, '>');
    if (!gt) { js_pushnull(J); return; }
    attr_value(tag, "value", value, sizeof(value));
    int n = 0;
    for (const char *p = gt + 1; *p && *p != '<' && n < (int)sizeof(text) - 1; p++) {
        if (*p != '\n' && *p != '\r') text[n++] = *p;
    }
    text[n] = 0;

    js_newobject(J);
    js_pushstring(J, id); js_setproperty(J, -2, "id");
    js_pushstring(J, value); js_setproperty(J, -2, "value");
    js_pushstring(J, text); js_setproperty(J, -2, "innerHTML");
    js_pushstring(J, text); js_setproperty(J, -2, "textContent");
    js_pushboolean(J, 1); js_setproperty(J, -2, "nodeType");
}

static void js_get_element(js_State *J)
{
    const char *id = js_gettop(J) ? js_tostring(J, 1) : "";
    push_dom_node(J, g_html, id);
}

static void js_query_selector(js_State *J)
{
    const char *sel = js_gettop(J) ? js_tostring(J, 1) : "";
    if (sel[0] == '#') sel++;
    else {
        /* no CSS engine; accept a bare tag as null for now */
        js_pushnull(J);
        return;
    }
    push_dom_node(J, g_html, sel);
}

static void js_noop(js_State *J) { (void)J; }

static void js_return_zero(js_State *J) { js_pushnumber(J, 0); }

static void js_get_item(js_State *J) { (void)J; js_pushundefined(J); }

static void js_create_element(js_State *J)
{
    js_newobject(J);
    js_pushstring(J, js_gettop(J) ? js_tostring(J, 1) : "div");
    js_setproperty(J, -2, "tagName");
    js_newobject(J);
    js_setproperty(J, -2, "style");
    js_newcfunction(J, js_noop, "appendChild", 1);
    js_setproperty(J, -2, "appendChild");
    js_newcfunction(J, js_noop, "setAttribute", 2);
    js_setproperty(J, -2, "setAttribute");
    js_newcfunction(J, js_noop, "addEventListener", 2);
    js_setproperty(J, -2, "addEventListener");
}

static void js_empty_array(js_State *J) { (void)J; js_newarray(J); }

static void js_location_href(js_State *J) { (void)J; js_pushstring(J, ""); }

static void install_globals(js_State *J)
{
    js_newobject(J);
    js_newcfunction(J, js_document_write, "write", 0);
    js_setproperty(J, -2, "write");
    js_newcfunction(J, js_get_element, "getElementById", 1);
    js_setproperty(J, -2, "getElementById");
    js_newcfunction(J, js_query_selector, "querySelector", 1);
    js_setproperty(J, -2, "querySelector");
    js_newcfunction(J, js_noop, "addEventListener", 2);
    js_setproperty(J, -2, "addEventListener");
    js_newcfunction(J, js_noop, "removeEventListener", 2);
    js_setproperty(J, -2, "removeEventListener");
    js_newcfunction(J, js_create_element, "createElement", 1);
    js_setproperty(J, -2, "createElement");
    js_newcfunction(J, js_empty_array, "getElementsByTagName", 1);
    js_setproperty(J, -2, "getElementsByTagName");
    js_newcfunction(J, js_empty_array, "getElementsByClassName", 1);
    js_setproperty(J, -2, "getElementsByClassName");
    js_newcfunction(J, js_empty_array, "querySelectorAll", 1);
    js_setproperty(J, -2, "querySelectorAll");

    /* document is already on top of the stack: add extra properties
       without creating a second object (a second object here used to
       shadow the one that carried write/getElementById). */
    js_pushstring(J, ""); js_setproperty(J, -2, "cookie");
    js_newobject(J); js_setproperty(J, -2, "body");
    js_newobject(J); js_setproperty(J, -2, "head");
    js_newobject(J); js_setproperty(J, -2, "documentElement");
    js_defglobal(J, "document", JS_DONTENUM);

    js_newcfunction(J, mjs_alert_host, "alert", 1);
    js_defglobal(J, "alert", JS_DONTENUM);

    js_newobject(J);
    js_newcfunction(J, js_console_log, "log", 0);
    js_setproperty(J, -2, "log");
    js_defglobal(J, "console", JS_DONTENUM);

    js_newcfunction(J, js_return_zero, "setTimeout", 2);
    js_defglobal(J, "setTimeout", JS_DONTENUM);
    js_newcfunction(J, js_noop, "clearTimeout", 1);
    js_defglobal(J, "clearTimeout", JS_DONTENUM);
    js_newcfunction(J, js_return_zero, "setInterval", 2);
    js_defglobal(J, "setInterval", JS_DONTENUM);
    js_newcfunction(J, js_noop, "clearInterval", 1);
    js_defglobal(J, "clearInterval", JS_DONTENUM);
    js_newcfunction(J, js_return_zero, "requestAnimationFrame", 1);
    js_defglobal(J, "requestAnimationFrame", JS_DONTENUM);
    js_newcfunction(J, js_noop, "cancelAnimationFrame", 1);
    js_defglobal(J, "cancelAnimationFrame", JS_DONTENUM);

    js_newobject(J);
    js_pushstring(J, ""); js_setproperty(J, -2, "href");
    js_newcfunction(J, js_noop, "reload", 0);
    js_setproperty(J, -2, "reload");
    js_defglobal(J, "location", JS_DONTENUM);

    js_newobject(J);
    js_newcfunction(J, js_get_item, "getItem", 1);
    js_setproperty(J, -2, "getItem");
    js_newcfunction(J, js_noop, "setItem", 2);
    js_setproperty(J, -2, "setItem");
    js_newcfunction(J, js_noop, "removeItem", 1);
    js_setproperty(J, -2, "removeItem");
    js_defglobal(J, "localStorage", JS_DONTENUM);

    js_newobject(J);
    js_pushstring(J, "Mozilla/5.0 (OmerataOS) AppleWebKit/537.36 Chrome/131 Safari/537.36");
    js_setproperty(J, -2, "userAgent");
    js_defglobal(J, "navigator", JS_DONTENUM);

    js_newobject(J);
    js_getglobal(J, "addEventListener");
    js_setproperty(J, -2, "addEventListener");
    js_newcfunction(J, js_noop, "removeEventListener", 2);
    js_setproperty(J, -2, "removeEventListener");
    js_getglobal(J, "document");
    js_setproperty(J, -2, "document");
    js_getglobal(J, "location");
    js_setproperty(J, -2, "location");
    js_newcfunction(J, mjs_alert_host, "alert", 1);
    js_setproperty(J, -2, "alert");
    js_defglobal(J, "window", JS_DONTENUM);
}

void js_set_document(const char *html) { g_html = html; }

void js_run(const char *code, int len, js_output_fn out, js_alert_fn alert)
{
    host_out = out;
    host_alert = alert;
    if (!code) return;
    if (len <= 0) len = (int)strlen(code);
    if (len > MJ_CODE_MAX - 1) len = MJ_CODE_MAX - 1;
    for (int i = 0; i < len; i++) mjs_code[i] = code[i];
    mjs_code[len] = 0;

    js_State *J = js_newstate(mjs_alloc, NULL, JS_STRICT);
    if (!J) {
        if (host_alert) host_alert("JS heap exhausted", 16);
        return;
    }
    js_setreport(J, report_cb);
    install_globals(J);
    if (js_dostring(J, mjs_code)) {
        /* report_cb already wrote the error into the browser status line */
    }
    js_freestate(J);
}
