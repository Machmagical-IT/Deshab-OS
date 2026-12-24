/* Shared by the DKM and ELF shells after their terminal helpers. */
#include "../DKM/windows_bridge.h"
static void cmd_dsw(const struct dkm_kernel_api *api, const char *args) {
    void *fn = 0;
    u32 version = 0;
    if (!api || !api->bus || api->bus->probe(WIN_EXEC_SERVICE, &fn, &version) ||
        !fn || version != 1) {
        term_puts_color("dsw: Windows Guest Agent unavailable; no command sent.\n", ERROR_FG);
        return;
    }
    if (!*args) { term_puts("Usage: dsw <Windows command line>\n"); return; }
    static char out[8192];
    unsigned used = 0, code = 0;
    int rc = ((win_exec_v1)fn)(args, out, sizeof(out)-1, &used, &code, 15000);
    if (rc || used >= sizeof(out)) {
        term_puts_color("dsw: request failed or timed out; check guest before retry.\n", ERROR_FG);
        return;
    }
    out[used] = 0;
    term_puts(out);
    char num[12];
    u32_to_dec(num, code);
    term_puts("\n[Windows exit "); term_puts(num); term_puts("]\n");
}
