/* What the W4 test DLLs (tests/win/dllsrc) share: our own declarations of the few kernel32 calls they make, and a line writer that needs no C runtime
 * (the DLLs are freestanding; their entry point is DllMain itself). DllMain prints its thread notifications only for the threads the program asked
 * about (watch()): on Windows the loader's own worker threads get them too, at moments nobody can predict. */
typedef unsigned int DWORD;
typedef void *HANDLE;
typedef int BOOL;
#define IMPORT __declspec(dllimport)
#define EXPORT __declspec(dllexport)
#define WINAPI __stdcall
IMPORT HANDLE GetStdHandle(DWORD which);
IMPORT BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *overlapped);
IMPORT DWORD GetCurrentThreadId(void);

static void say(const char *a, const char *b, int n) {
    char line[160];
    int k = 0;
    for (const char *p = a; *p && k < 100; p++) line[k++] = *p;
    for (const char *p = b; *p && k < 140; p++) line[k++] = *p;
    if (n >= 0) {
        char d[12];
        int m = 0;
        do d[m++] = (char)('0' + n % 10); while ((n /= 10) && m < 11);
        line[k++] = ' ';
        while (m) line[k++] = d[--m];
    }
    line[k++] = '\n';
    DWORD w;
    WriteFile(GetStdHandle((DWORD)-11), line, (DWORD)k, &w, 0);
}

static volatile DWORD g_watched[8];
static volatile int g_nwatched;
static __attribute__((unused)) int watched(void) {
    DWORD me = GetCurrentThreadId();
    for (int i = 0; i < g_nwatched; i++) if (g_watched[i] == me) return 1;
    return 0;
}

static const char *const g_reason[4] = { ": process detach", ": process attach", ": thread attach", ": thread detach" };
