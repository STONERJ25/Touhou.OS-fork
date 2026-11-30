/* W4: static TLS (__declspec(thread)) and TLS callbacks. Each thread has its own copy of the variables, initialized from the template (an int, a
 * string, a zeroed array); gs:[0x58][_tls_index] is the start of the calling thread's block; a TLS callback sees DLL_PROCESS_ATTACH before main,
 * DLL_THREAD_ATTACH in every new thread (with that thread's copy already initialized), DLL_THREAD_DETACH when it ends, DLL_PROCESS_DETACH at
 * ExitProcess. The callback writes with WriteFile (the C runtime's stdout is buffered) and only for the threads main made: Windows' own loader threads
 * get the callbacks too. The expected output is what this program prints on Windows 11. */
#include "crt.h"

typedef unsigned int DWORD;
typedef void *HANDLE;
typedef int BOOL;
#define IMPORT __declspec(dllimport)
#define WINAPI __stdcall
typedef DWORD (WINAPI *ThreadProc)(void *);
IMPORT HANDLE CreateThread(void *sa, size_t stack, ThreadProc fn, void *param, DWORD flags, DWORD *tid);
IMPORT DWORD ResumeThread(HANDLE h);
IMPORT BOOL GetExitCodeThread(HANDLE h, DWORD *code);
IMPORT BOOL CloseHandle(HANDLE h);
IMPORT DWORD GetCurrentThreadId(void);
IMPORT DWORD WaitForSingleObject(HANDLE h, DWORD ms);
IMPORT DWORD WaitForMultipleObjects(DWORD n, HANDLE *hs, BOOL all, DWORD ms);
IMPORT HANDLE CreateEventA(void *sa, BOOL manual, BOOL initial, const char *name);
IMPORT BOOL SetEvent(HANDLE h);
IMPORT HANDLE GetStdHandle(DWORD which);
IMPORT BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *overlapped);
IMPORT void ExitProcess(DWORD code);

extern char __ImageBase;
extern unsigned _tls_index;

__declspec(thread) int tls_counter = 7;
__declspec(thread) char tls_name[16] = "template";
__declspec(thread) long long tls_zero[4];

static void out(const char *s) { DWORD w; WriteFile(GetStdHandle((DWORD)-11), s, (DWORD)strlen(s), &w, NULL); }

/* the threads main made, by id: only their callbacks print */
static volatile DWORD g_known[8];
static volatile int g_nknown, g_quiet, g_attach_seen, g_detach_seen;
static int known(DWORD id) { for (int i = 0; i < g_nknown; i++) if (g_known[i] == id) return 1; return 0; }

static void WINAPI on_tls(void *module, DWORD reason, void *reserved) {
    char line[160];
    if (reason == 1) {
        snprintf(line, sizeof line, "callback: process attach, module is the image %d, counter %d, name %s\n", module == &__ImageBase, tls_counter, tls_name);
        out(line);
    } else if (reason == 0) {
        snprintf(line, sizeof line, "callback: process detach, counter %d\n", tls_counter);
        out(line);
    } else if (known(GetCurrentThreadId())) {
        if (reason == 2) g_attach_seen++; else g_detach_seen++;
        if (g_quiet) return;
        snprintf(line, sizeof line, "callback: thread %s, counter %d, name %s\n", reason == 2 ? "attach" : "detach", tls_counter, tls_name);
        out(line);
    }
}
#pragma section(".CRT$XLB", long, read)
__declspec(allocate(".CRT$XLB")) __attribute__((used)) void (WINAPI *const tls_callback_b)(void *, DWORD, void *) = on_tls;

static void *tls_block(void) {
    void **array;
    __asm__ volatile("movq %%gs:0x58, %0" : "=r"(array));
    return array[_tls_index];
}

static HANDLE g_go;
static DWORD WINAPI worker(void *arg) {
    int n = (int)(long long)arg;
    int first = tls_counter;
    tls_counter = 200 + n;
    tls_name[0] = (char)('A' + n);
    WaitForSingleObject(g_go, 0xFFFFFFFFu);              /* all three hold their values at the same time */
    int mine = tls_counter == 200 + n && tls_name[0] == 'A' + n && (char *)&tls_counter >= (char *)tls_block();
    return (DWORD)(first * 1000 + tls_counter * 10 + mine);
}

static DWORD WINAPI changer(void *arg) {
    tls_counter += 1;
    strcpy(tls_name, "changed");
    return (DWORD)tls_counter;
}

static HANDLE start(ThreadProc fn, void *arg) {
    DWORD tid;
    HANDLE h = CreateThread(NULL, 0, fn, arg, 4 /* CREATE_SUSPENDED */, &tid);
    g_known[g_nknown++] = tid;
    ResumeThread(h);
    return h;
}

int main(int argc, char **argv) {
    int zero = 1;
    for (int i = 0; i < 4; i++) if (tls_zero[i]) zero = 0;
    printf("main: counter %d, name %s, zero fill %d, index %u\n", tls_counter, tls_name, zero, _tls_index);
    char *blk = tls_block();
    printf("main: the block is gs:[0x58][index]: %d\n", (char *)&tls_counter >= blk && (char *)&tls_counter < blk + 64 && *(int *)((char *)&tls_counter) == 7);
    tls_counter = 100;
    strcpy(tls_name, "main");

    /* one thread at a time: its callbacks and its own copy */
    for (int i = 0; i < 2; i++) {
        HANDLE h = start(changer, NULL);
        WaitForSingleObject(h, 0xFFFFFFFFu);
        DWORD code;
        GetExitCodeThread(h, &code);
        CloseHandle(h);
        printf("thread %d: returned %u, main still has %d %s\n", i, code, tls_counter, tls_name);
    }

    /* three at once, each holding a different value */
    g_quiet = 1;
    g_go = CreateEventA(NULL, 1, 0, NULL);
    HANDLE hs[3];
    for (int i = 0; i < 3; i++) hs[i] = start(worker, (void *)(long long)i);
    SetEvent(g_go);
    WaitForMultipleObjects(3, hs, 1, 0xFFFFFFFFu);
    for (int i = 0; i < 3; i++) {
        DWORD code;
        GetExitCodeThread(hs[i], &code);
        CloseHandle(hs[i]);
        printf("worker %d: %u\n", i, code);
    }
    printf("callbacks for the workers: %d attach, %d detach\n", g_attach_seen, g_detach_seen);
    printf("main: counter %d, name %s\n", tls_counter, tls_name);
    fflush(stdout);
    ExitProcess(0);
}
