/* Imports from GDI32.dll, which winrun does not build in: refused at load time (status 126), nothing runs. (Until windows-proc this was USER32.dll,
 * which is built in now.) */
#include "win.h"

IMPORT int TextOutA(void *dc, int x, int y, const char *text, int n);

void start(void) {
    out("this must not be printed\n");
    TextOutA(0, 0, 0, "x", 1);
    ExitProcess(0);
}
