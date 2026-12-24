#include "appapi.h"

/* System Monitor: a ring3 app that only knows the public API.  It samples the
   virtual /proc tree through the same fs_readfile call every other app uses,
   which proves the synthesised kernel files are readable from user space. */

static appapi_t *A;
#define gfx_fill  A->gfx_fill
#define gfx_text  A->gfx_text
#define gfx_rrect A->gfx_rrect
#define gfx_hline A->gfx_hline
#define invalidate A->gui_invalidate_after
#define readfile  A->fs_readfile
#define disk_name A->disk_name

static int heap_kb, heap_cap, tasks, upsec;
static unsigned net_gz, net_ck, net_plain;

/* appapi leaves ksnprintf null on purpose: varargs must stay inside the app,
   so format numbers by hand */
static int unum(char *o, unsigned v)
{
    char t[12]; int n = 0;
    if (!v) { o[0] = '0'; return 1; }
    while (v) { t[n++] = (char)('0' + (char)(v % 10u)); v /= 10u; }
    for (int i = 0; i < n; i++) o[i] = t[n - 1 - i];
    return n;
}

/* first number following KEY inside a /proc style buffer */
static uint32_t grab(const char *buf, const char *key)
{
    const char *p = buf;
    while (*p) {
        const char *k = key, *q = p;
        while (*k && *q == *k) { q++; k++; }
        if (!*k) {
            while (*q == ' ' || *q == ':') q++;
            uint32_t v = 0;
            while (*q >= '0' && *q <= '9') { v = v * 10u + (uint32_t)(*q - '0'); q++; }
            return v;
        }
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    return 0;
}

static void sample(void)
{
    char b[256];
    uint32_t sz = 0;
    heap_kb = heap_cap = tasks = upsec = 0;
    net_gz = net_ck = net_plain = 0;
    if (readfile("/proc/meminfo", b, 200, &sz) == 0) {
        b[sz] = 0;
        heap_kb  = (int)grab(b, "HeapUsed");
        heap_cap = (int)grab(b, "HeapCap");
        tasks    = (int)grab(b, "Tasks");
    }
    if (readfile("/proc/uptime", b, 40, &sz) == 0) {
        b[sz] = 0;
        upsec = (int)grab(b, "");
    }
    /* NETDEC row: HTTP gzip / chunked decode counters from the Rust module */
    if (readfile("/proc/netstat", b, 240, &sz) == 0) {
        b[sz] = 0;
        net_gz    = grab(b, "gzip_ok");
        net_ck    = grab(b, "chunked_ok");
        net_plain = grab(b, "plain_bytes");
    }
}

static void sm_init(void) { sample(); }

static void sm_draw(int x, int y, int w, int h)
{
    char line[48];
    sample();

    gfx_fill(x, y, w, h, 0x00FFFFFF);
    gfx_text(x + 18, y + 16, "SYSTEM MONITOR", 0x00283242, 1);
    gfx_text(x + w - 60, y + 16, "/proc", 0x0080828C, 1);
    gfx_hline(x, y + 42, w, 0x00E4E9F2);

    gfx_text(x + 18, y + 62, "UPTIME", 0x0080828C, 1);
    { int n = 0; n += unum(line, (unsigned)upsec); line[n++] = ' '; line[n++] = 's'; line[n] = 0; }
    gfx_text(x + 120, y + 62, line, 0x002F6BFF, 1);

    gfx_text(x + 18, y + 96, "HEAP", 0x0080828C, 1);
    { int n = 0;
      n += unum(line, (unsigned)heap_kb);
      line[n++] = ' '; line[n++] = '/'; line[n++] = ' ';
      n += unum(line + n, (unsigned)heap_cap);
      line[n++] = ' '; line[n++] = 'K'; line[n++] = 'i'; line[n++] = 'B'; line[n] = 0; }
    gfx_text(x + 120, y + 96, line, 0x00283242, 1);

    /* usage bar: the blue fill is heap_used / heap_total */
    int bx = x + 120, bw = w - 150, by = y + 118;
    if (bw > 40) {
        gfx_rrect(bx, by, bw, 8, 4, 0x00E9EEF6);
        int fill = heap_cap ? (int)((long)bw * heap_kb / heap_cap) : 0;
        if (fill < 3 && heap_kb) fill = 3;
        if (fill > bw) fill = bw;
        if (fill) gfx_rrect(bx, by, fill, 8, 4, 0x002F6BFF);
    }

    gfx_text(x + 18, y + 140, "TASKS", 0x0080828C, 1);
    { int n = unum(line, (unsigned)tasks); line[n] = 0; }
    gfx_text(x + 120, y + 140, line, 0x00283242, 1);

    /* API 7: controller name, capacity and primary partition count.  This
       app only sees the public appapi, so the row doubles as a ring-3 test. */
    gfx_text(x + 18, y + 174, "DISK", 0x0080828C, 1);
    { static char dn[24]; dn[0] = 0;
      if (disk_name) disk_name(dn, sizeof(dn));
      if (!dn[0]) { dn[0] = '-'; dn[1] = 0; }
      gfx_text(x + 120, y + 174, dn, 0x00283242, 1); }
    gfx_text(x + 18, y + 204, "PARTS", 0x0080828C, 1);
    { unsigned mb = A->disk_sectors() / 2048u;
      int n = unum(line, mb); line[n++] = ' '; line[n++] = 'M'; line[n++] = 'i';
      line[n++] = 'B'; line[n++] = ' '; line[n++] = '/'; line[n++] = ' ';
      n += unum(line + n, (unsigned)A->part_count());
      line[n++] = ' '; line[n++] = 'P'; line[n] = 0;
      gfx_text(x + 120, y + 204, line, 0x00283242, 1); }
    /* API 8: the app asks the kernel who it is running on. */
    gfx_text(x + 18, y + 234, "SYSTEM", 0x0080828C, 1);
    { static char on[24]; on[0] = 0;
      if (A->os_name) A->os_name(on, sizeof(on));
      if (!on[0]) { on[0] = '-'; on[1] = 0; }
      int n = 0;
      for (int i = 0; on[i] && n < 20; i++) line[n++] = on[i];
      line[n++] = ' '; line[n++] = 'A'; line[n++] = 'P'; line[n++] = 'I';
      line[n++] = ' ';
      n += unum(line + n, A->api_version ? (unsigned)A->api_version() : 0u);
      line[n] = 0;
      gfx_text(x + 120, y + 234, line, 0x002F6BFF, 1); }

    /* Rust module row: gzip inflations / chunked strips / decoded body bytes */
    gfx_text(x + 18, y + 264, "NETDEC", 0x0080828C, 1);
    { int n = 0;
      n += unum(line, net_gz); line[n++] = ' '; line[n++] = 'g'; line[n++] = 'z';
      line[n++] = ' '; line[n++] = '\xc2'; line[n++] = '\xb7'; line[n++] = ' ';
      n += unum(line + n, net_ck); line[n++] = ' '; line[n++] = 'c'; line[n++] = 'h';
      line[n++] = 'u'; line[n++] = 'n'; line[n++] = 'k'; line[n++] = ' ';
      line[n++] = '\xc2'; line[n++] = '\xb7'; line[n++] = ' ';
      n += unum(line + n, net_plain); line[n++] = ' '; line[n++] = 'B'; line[n] = 0;
      gfx_text(x + 120, y + 264, line, 0x002F6BFF, 1); }

    gfx_text(x + 18, y + h - 46, "live sample of the kernel's virtual files", 0x00A8AEB8, 1);
    gfx_hline(x, y + h - 26, w, 0x00E4E9F2);
    gfx_text(x + 18, y + h - 18, "refreshed on every repaint", 0x0080828C, 1);
}

static const app_t sysmon_app_def = {
    "sysmon", "System Monitor", "M", 4, "Monitor",
    480, 400, 270, 150,
    sm_init, sm_draw, 0, 0, 0, 0, 0
};

__attribute__((section(".text.entry")))
app_t *app_entry(appapi_t *api)
{
    A = api;
    return (app_t *)&sysmon_app_def;
}
