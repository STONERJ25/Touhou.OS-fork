/* W4 test DLL, imported by dlltest.exe at load time: exports by name, one by ordinal only (helper_secret, @7 NONAME), a data export, static TLS,
 * and a DllMain that says what it was called for (lpReserved tells a load-time attach from LoadLibrary's and the process's end from FreeLibrary's). */
#include "dll.h"

EXPORT int helper_counter = 40;
EXPORT int helper_add(int a, int b) { return a + b + helper_counter; }
EXPORT const char *helper_name(void) { return "helper"; }
int helper_secret(void) { return 4242; }
__declspec(thread) int helper_tls = 5;
EXPORT int helper_tls_get(void) { return helper_tls; }
EXPORT void helper_tls_set(int v) { helper_tls = v; }
EXPORT void helper_watch(DWORD tid) { g_watched[g_nwatched++] = tid; }

BOOL WINAPI DllMain(void *module, DWORD reason, void *reserved) {
    if (reason == 1) say("helper", reserved ? ": process attach (load time), tls" : ": process attach (LoadLibrary), tls", helper_tls);
    else if (reason == 0) say("helper", reserved ? ": process detach (process exit)" : ": process detach (FreeLibrary)", -1);
    else if (watched()) say("helper", g_reason[reason & 3], helper_tls);
    return 1;
}
