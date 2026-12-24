/* Local host ABI v1. Providers are published only by the UTSM broker.
 * Guest processes never supply host function pointers. */
#ifndef DESHAB_WINDOWS_BRIDGE_H
#define DESHAB_WINDOWS_BRIDGE_H
#define WIN_EXEC_SERVICE  "kern.guest.windows.exec"
#define WIN_ENTER_SERVICE "kern.guest.windows.enter"
/* Return 0 only after the command completed; combined UTF-8 output, byte
 * count excluding NUL, and Windows process exit code. Timeout in ms. */
typedef int (*win_exec_v1)(const char *, char *, unsigned, unsigned *, unsigned *, unsigned);
/* Return 0 only when display and input focus transferred. Never waits for boot. */
typedef int (*win_enter_v1)(void);
#endif
