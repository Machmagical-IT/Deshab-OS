#include "kstd.h"
#include "pinyin.h"
#include "ext4.h"

static uint8_t *py_data;
static int py_syl, py_nch;

int pinyin_init(void)
{
    uint8_t head[8];
    uint32_t sz = 0;
    if (fs_readfile("/system/pinyin.dat", head, sizeof(head), &sz) != 0) {
        klog("pinyin: table missing, ime disabled");
        return -1;
    }
    if (sz < 8 || memcmp(head, "PYI1", 4) != 0) return -1;
    int ns = head[4] | (head[5] << 8);
    int nc = head[6] | (head[7] << 8);
    if (ns <= 0 || ns > 2000 || nc <= 0 || nc > 20000) return -1;
    uint32_t total = 8u + (uint32_t)ns * 12u + (uint32_t)nc * 2u;
    py_data = (uint8_t *)kmalloc(total);
    if (!py_data) { klog("pinyin: heap refused %u bytes", (unsigned)total); return -1; }
    sz = 0;
    if (fs_readfile("/system/pinyin.dat", py_data, total, &sz) != 0 || sz < total) {
        kfree(py_data);
        py_data = 0;
        return -1;
    }
    py_syl = ns;
    py_nch = nc;
    klog("pinyin: %d syllables, %d candidates", ns, nc);
    return 0;
}

int pinyin_ready(void) { return py_data != 0; }
int pinyin_syllables(void) { return py_syl; }

int pinyin_lookup(const char *syl, const unsigned short **chars)
{
    if (!py_data || !syl || !*syl) return 0;
    int lo = 0, hi = py_syl - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        const uint8_t *e = py_data + 8 + mid * 12;
        int cmp = strcmp(syl, (const char *)e);
        if (cmp == 0) {
            int cnt = e[9];
            int start = (int)(e[10] | (e[11] << 8));
            *chars = (const unsigned short *)(py_data + 8 + py_syl * 12) + start;
            return cnt;
        }
        if (cmp < 0) hi = mid - 1; else lo = mid + 1;
    }
    return 0;
}
