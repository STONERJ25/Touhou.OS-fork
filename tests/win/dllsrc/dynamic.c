/* W4 test DLL for LoadLibrary: linked at the same base as helper.dll, so that one of them has to be moved and relocated (absolute pointers in its data:
 * a table of int pointers, a string pointer, a function pointer that is exported as data); an export by ordinal (@3), static TLS in a DLL that is
 * loaded while the program runs, and DllMain. */
#include "dll.h"

static int g_numbers[3] = { 10, 20, 30 };
static int *g_table[3] = { &g_numbers[0], &g_numbers[1], &g_numbers[2] };
static const char *g_greeting = "relocated pointers work";
__declspec(thread) int dynamic_tls = 77;

EXPORT int dynamic_sum(void) { return *g_table[0] + *g_table[1] + *g_table[2]; }
EXPORT const char *dynamic_greeting(void) { return g_greeting; }
EXPORT int (*dynamic_fnptr)(void) = dynamic_sum;
int dynamic_ordinal(void) { return 333; }
EXPORT int dynamic_tls_get(void) { return dynamic_tls; }
EXPORT void dynamic_tls_set(int v) { dynamic_tls = v; }
EXPORT void dynamic_watch(DWORD tid) { g_watched[g_nwatched++] = tid; }

BOOL WINAPI DllMain(void *module, DWORD reason, void *reserved) {
    if (reason == 1) say("dynamic", reserved ? ": process attach (load time), tls" : ": process attach (LoadLibrary), tls", dynamic_tls);
    else if (reason == 0) say("dynamic", reserved ? ": process detach (process exit)" : ": process detach (FreeLibrary)", -1);
    else if (watched()) say("dynamic", g_reason[reason & 3], dynamic_tls);
    return 1;
}
