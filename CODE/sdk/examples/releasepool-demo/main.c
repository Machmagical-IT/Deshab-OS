/* releasepool-demo - Deshab SDK heap + releasepool end-to-end demo
 *
 * Freestanding x86_64, C11, no libc. Demonstrates:
 *   - dsb_mm_init() probing the srv.mm.* heap services;
 *   - POOL_BEGIN / PALLOC / PALIGNED / POOL_END allocation chains;
 *   - POOL_RESET to reuse a pool (drops data nodes, keeps the sentinel);
 *   - POOL_ABORT on a simulated early exit inside a helper.
 *
 * Build output: SYSTEM/ESP/system/deshab64/tools/releasepool-demo.elf
 */
#include "deshab/deshab.h"

#define RP_TAG "[rp-demo]"

/* Prefer the kernel log API; fall back to COM1 serial when it is absent.
 * Messages already carry the "[rp-demo]" tag, so no extra tag is prefixed. */
static void rp_emit_info(const dkm_kernel_api *api, const char *msg) {
    if (api != NULL && api->log != NULL && api->log->info != NULL) {
        api->log->info(msg);
        return;
    }
    dsb_swrite(msg);
    dsb_sputc('\n');
}

static void rp_emit_error(const dkm_kernel_api *api, const char *msg) {
    if (api != NULL && api->log != NULL && api->log->error != NULL) {
        api->log->error(msg);
        return;
    }
    dsb_swrite(msg);
    dsb_sputc('\n');
}

/* Exercise POOL_ABORT on a simulated failure and POOL_END on success.
 * Returns -1 on the early-exit path, 0 after a normal POOL_END. */
static int rp_abort_case(const dkm_kernel_api *api, int simulate_failure) {
    int wrote = 0;

    POOL_BEGIN
        char *p = (char *)PALLOC(16);

        if (p == NULL) {
            rp_emit_error(api, RP_TAG " abort-case: PALLOC(16) failed");
            POOL_ABORT;
            return -1;
        }

        if (simulate_failure) {
            p[0] = 'x';
            rp_emit_info(api, RP_TAG " abort-case: simulated failure -> POOL_ABORT");
            POOL_ABORT;
            return -1;
        }

        {
            u64 i;
            for (i = 0; i < 16; i++)
                p[i] = (char)('a' + i);
        }
        wrote = 1;
    POOL_END

    if (wrote)
        rp_emit_info(api, RP_TAG " abort-case: normal path -> POOL_END");
    return 0;
}

void dsk_entry(const dsk_boot_context *ctx) {
    dsb_app_context ac;
    int ok = 1;

    /* 1. Validate the boot context magic. */
    if (ctx == NULL || ctx->magic != DSK_BOOT_MAGIC) {
        dsb_slog("rp-demo", "bad boot context");
        return;
    }

    /* 2. Initialise the app context (framebuffer + block + kernel_api). */
    dsb_app_init(&ac, ctx);

    /* 3. Probe the heap services. Missing heap is a valid degraded state:
     *    log it and return; never panic. */
    if (dsb_mm_init(ac.api) != 0) {
        rp_emit_error(ac.api, RP_TAG " heap service absent; skipping");
        return;
    }
    rp_emit_info(ac.api, RP_TAG " heap service ready");

    /* ---- pool 1: plain, sized, and over-aligned allocations ---- */
    POOL_BEGIN
        char *bytes = (char *)PALLOC(64);
        int *ints = (int *)PALLOC(sizeof(int) * 16);
        char *aligned = (char *)PALIGNED(64, 64);
        int match = 1;

        if (bytes == NULL || ints == NULL || aligned == NULL) {
            match = 0;
        } else {
            u64 i;

            /* Write a few values into each allocation. */
            for (i = 0; i < 64; i++)
                bytes[i] = (char)(i & 0x7fu);
            for (i = 0; i < 16; i++)
                ints[i] = (int)(i * 7u + 3u);
            for (i = 0; i < 8; i++)
                aligned[i] = (char)(0x40u + i);

            /* Read them back with plain loops (no libc compare). */
            for (i = 0; i < 64; i++) {
                if (bytes[i] != (char)(i & 0x7fu)) {
                    match = 0;
                    break;
                }
            }
            for (i = 0; i < 16 && match; i++) {
                if (ints[i] != (int)(i * 7u + 3u)) {
                    match = 0;
                    break;
                }
            }
            for (i = 0; i < 8 && match; i++) {
                if (aligned[i] != (char)(0x40u + i)) {
                    match = 0;
                    break;
                }
            }
            if (((u64)aligned & 63u) != 0u)
                match = 0;
        }

        if (match) {
            rp_emit_info(ac.api, RP_TAG " pool1: 64B + int[16] + 64-aligned OK");
        } else {
            ok = 0;
            rp_emit_error(ac.api, RP_TAG " pool1: allocation or read-back failed");
        }
    POOL_END

    /* ---- pool 2: POOL_RESET drops data nodes, keeps the sentinel ---- */
    POOL_BEGIN
        u32 *first = (u32 *)PALLOC(32);

        if (first == NULL) {
            ok = 0;
            rp_emit_error(ac.api, RP_TAG " pool2: PALLOC before reset failed");
        } else {
            u32 *second;

            first[0] = 0xDEADBEEFu;
            if (first[0] != 0xDEADBEEFu)
                ok = 0;

            POOL_RESET;
            first = NULL;   /* released by the reset; do not touch */

            second = (u32 *)PALLOC(16);
            if (second == NULL) {
                ok = 0;
                rp_emit_error(ac.api, RP_TAG " pool2: PALLOC after reset failed");
            } else {
                second[0] = 0x12345678u;
                if (second[0] != 0x12345678u) {
                    ok = 0;
                    rp_emit_error(ac.api, RP_TAG " pool2: read-back failed");
                } else {
                    rp_emit_info(ac.api, RP_TAG " pool2: allocate -> reset -> allocate OK");
                }
            }
        }
    POOL_END

    /* ---- pool 3: POOL_ABORT early return, then the POOL_END path ---- */
    (void)rp_abort_case(ac.api, 1);   /* exercises POOL_ABORT */
    (void)rp_abort_case(ac.api, 0);   /* exercises POOL_END */

    if (ok)
        rp_emit_info(ac.api, RP_TAG " all checks passed");
    else
        rp_emit_error(ac.api, RP_TAG " one or more checks failed");
}
