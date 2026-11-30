/* W4 test DLL whose DllMain refuses DLL_PROCESS_ATTACH: LoadLibrary returns NULL (ERROR_DLL_INIT_FAILED) and the DLL is not kept. */
#include "dll.h"

EXPORT int fail_never(void) { return 1; }

BOOL WINAPI DllMain(void *module, DWORD reason, void *reserved) {
    say("fail", g_reason[reason & 3], -1);
    return reason != 1;
}
