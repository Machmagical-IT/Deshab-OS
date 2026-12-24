/* Bridge between the C kernel and kernel/rust/netcodec.rs.
 *
 * The Rust object is produced by build.sh with rustc --emit=obj for
 * i686-unknown-linux-gnu.  It only calls back into these two hooks (plus
 * kmalloc/kfree and memcpy/memset from the C kernel). */
#include "kstd.h"
#include "klog.h"
#include "rustmod.h"
#include "net.h"

void omerta_rust_panic(const uint8_t *file, uint32_t flen, uint32_t line)
{
    char nm[48];
    uint32_t n = flen;
    if (n > sizeof(nm) - 1) {                 /* keep the tail: that is the file name */
        const uint8_t *t = file + (flen - (sizeof(nm) - 1));
        n = sizeof(nm) - 1;
        for (uint32_t i = 0; i < n; i++) nm[i] = (char)t[i];
    } else {
        for (uint32_t i = 0; i < flen; i++) nm[i] = (char)file[i];
    }
    nm[n] = 0;
    klog("rust: PANIC at %s:%u", nm, (unsigned)line);
}

/* build.sh stubs any unresolved libcore cold panics (bounds checks etc.) to
   this function; the paths are unreachable unless the decoder has a bug. */
__attribute__((noreturn)) void omerta_rust_cold_panic(void)
{
    klog("rust: cold core panic stub hit (bounds check inside no_std module)");
    for (;;) { __asm__ volatile("cli; hlt"); }
}

void rustmod_version(char *out, int cap)
{
    uint32_t vl = 0;
    const uint8_t *v = omerta_rust_version(&vl);
    char vb[24];
    int n = 0;
    for (uint32_t i = 0; i < vl && n < (int)sizeof(vb) - 1; i++) vb[n++] = (char)v[i];
    vb[n] = 0;
    ksnprintf(out, (uint32_t)cap, "omerta-inflate 1.0 (Rust no_std) / rustc %s", vb);
}

int rustmod_selftest(void)
{
    int r = omerta_rust_selftest();
    if (r != 0) return 1000 + r;
    int d = net_decode_selftest();
    if (d != 0) return 2000 + d;
    return 0;
}

void rustmod_init(void)
{
    char ver[80];
    rustmod_version(ver, sizeof(ver));
    int r = omerta_rust_selftest();
    if (r == 0) klog("rust: %s", ver);
    else        klog("rust: selftest FAILED code=%d (%s)", r, ver);
    int d = net_decode_selftest();
    if (d == 0) klog("rust: vector selftest ok (fixed + dynamic + stored); http chunked+gzip decode ok");
    else        klog("rust: selftest failed rust=%d http=%d", r, d);
}
