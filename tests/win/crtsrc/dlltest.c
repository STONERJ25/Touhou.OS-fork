/* W4: DLLs that come with the program. helper.dll is imported at load time (functions, data, an export by ordinal, its static TLS, DllMain before
 * main); dynamic.dll is loaded with LoadLibrary (linked at helper.dll's base, so one of them is relocated), found with GetProcAddress by name and by
 * ordinal, counted (a second LoadLibrary, two FreeLibrary), loaded again with LoadLibraryW and LoadLibraryExA; fail.dll's DllMain refuses; a missing
 * DLL and a missing function; GetModuleHandle of DLLs and of kernel32; a thread sees DLL_THREAD_ATTACH and DETACH in both DLLs and in the program's
 * own TLS callback. The expected output is what this program prints on Windows 11. */
#include "crt.h"

typedef unsigned int DWORD;
typedef void *HANDLE;
typedef void *HMODULE;
typedef int BOOL;
typedef long long (__stdcall *FARPROC)(void);
#define IMPORT __declspec(dllimport)
#define WINAPI __stdcall
typedef DWORD (WINAPI *ThreadProc)(void *);
IMPORT HMODULE LoadLibraryA(const char *name);
IMPORT HMODULE LoadLibraryW(const unsigned short *name);
IMPORT HMODULE LoadLibraryExA(const char *name, HANDLE file, DWORD flags);
IMPORT BOOL FreeLibrary(HMODULE m);
IMPORT FARPROC GetProcAddress(HMODULE m, const char *name);
IMPORT HMODULE GetModuleHandleA(const char *name);
IMPORT HMODULE GetModuleHandleW(const unsigned short *name);
IMPORT DWORD GetModuleFileNameA(HMODULE m, char *buf, DWORD size);
IMPORT DWORD GetLastError(void);
IMPORT void SetLastError(DWORD e);
IMPORT DWORD GetCurrentThreadId(void);
IMPORT HANDLE CreateThread(void *sa, size_t stack, ThreadProc fn, void *param, DWORD flags, DWORD *tid);
IMPORT DWORD ResumeThread(HANDLE h);
IMPORT DWORD WaitForSingleObject(HANDLE h, DWORD ms);
IMPORT BOOL GetExitCodeThread(HANDLE h, DWORD *code);
IMPORT BOOL CloseHandle(HANDLE h);
IMPORT HANDLE GetStdHandle(DWORD which);
IMPORT BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *overlapped);

/* helper.dll, imported at load time */
IMPORT int helper_add(int a, int b);
IMPORT const char *helper_name(void);
IMPORT int helper_tls_get(void);
IMPORT void helper_tls_set(int v);
IMPORT void helper_watch(DWORD tid);
IMPORT extern int helper_counter;

extern char __ImageBase;

static void out(const char *s) { DWORD w; WriteFile(GetStdHandle((DWORD)-11), s, (DWORD)strlen(s), &w, NULL); }
static volatile DWORD g_thread;
static void WINAPI on_tls(void *module, DWORD reason, void *reserved) {
    if (reason == 1) out("program tls callback: process attach\n");
    else if (reason == 0) out("program tls callback: process detach\n");
    else if (GetCurrentThreadId() == g_thread) out(reason == 2 ? "program tls callback: thread attach\n" : "program tls callback: thread detach\n");
}
#pragma section(".CRT$XLB", long, read)
__declspec(allocate(".CRT$XLB")) __attribute__((used)) void (WINAPI *const tls_callback_b)(void *, DWORD, void *) = on_tls;

static const char *base_name(const char *p) {
    const char *b = p;
    for (; *p; p++) if (*p == '\\' || *p == '/') b = p + 1;
    return b;
}

typedef int (*IntFn)(void);
static IntFn g_dyn_tls_get;
static DWORD WINAPI worker(void *arg) {
    printf("thread: helper tls %d, dynamic tls %d\n", helper_tls_get(), g_dyn_tls_get());
    return 9;
}

int main(int argc, char **argv) {
    printf("main: helper_add(1, 2) = %d, data %d, name %s, tls %d\n", helper_add(1, 2), helper_counter, helper_name(), helper_tls_get());
    helper_tls_set(6);
    HMODULE h = GetModuleHandleA("helper.dll");
    printf("GetModuleHandle: helper %d, HELPER without extension %d, wide %d, program %d\n", h != NULL, GetModuleHandleA("HELPER") == h,
           GetModuleHandleW((const unsigned short *)L"Helper.DLL") == h, GetModuleHandleA(NULL) == (HMODULE)&__ImageBase);
    /* each call before the GetLastError that reads its error (the order of a call's arguments is not defined) */
    SetLastError(0);
    int got = GetModuleHandleA("dynamic.dll") != NULL;
    printf("not loaded yet: %d error %u\n", got, GetLastError());
    printf("GetProcAddress: by name %d, by ordinal 7 -> %d\n", GetProcAddress(h, "helper_add") == (FARPROC)helper_add, (int)GetProcAddress(h, (const char *)7)());
    SetLastError(0);
    got = GetProcAddress(h, "helper_nothing") != NULL;
    printf("missing name: %d error %u\n", got, GetLastError());
    SetLastError(0);
    got = GetProcAddress(h, (const char *)99) != NULL;
    printf("missing ordinal: %d error %u\n", got, GetLastError());
    HMODULE k = GetModuleHandleA("kernel32.dll");
    printf("kernel32: handle %d, GetCurrentThreadId through it %d\n", k != NULL, GetProcAddress(k, "GetCurrentThreadId") == (FARPROC)GetCurrentThreadId);

    HMODULE d = LoadLibraryA("dynamic.dll");
    printf("LoadLibrary: %d, a different base %d\n", d != NULL, d != h);
    IntFn sum = (IntFn)GetProcAddress(d, "dynamic_sum");
    const char *(*greeting)(void) = (const char *(*)(void))GetProcAddress(d, "dynamic_greeting");
    IntFn *fnptr = (IntFn *)GetProcAddress(d, "dynamic_fnptr");
    printf("dynamic: sum %d, %s, through the exported pointer %d, ordinal 3 -> %d\n", sum(), greeting(), (*fnptr)(), (int)GetProcAddress(d, (const char *)3)());
    g_dyn_tls_get = (IntFn)GetProcAddress(d, "dynamic_tls_get");
    void (*dyn_tls_set)(int) = (void (*)(int))GetProcAddress(d, "dynamic_tls_set");
    void (*dyn_watch)(DWORD) = (void (*)(DWORD))GetProcAddress(d, "dynamic_watch");
    printf("dynamic tls %d\n", g_dyn_tls_get());
    dyn_tls_set(78);
    printf("again: same handle %d, GetModuleHandle %d\n", LoadLibraryA("DYNAMIC") == d, GetModuleHandleA("dynamic") == d);
    char path[300];
    DWORD n = GetModuleFileNameA(d, path, sizeof path);
    printf("file name: %s (length matches %d)\n", base_name(path), n == strlen(path));

    DWORD tid;
    HANDLE t = CreateThread(NULL, 0, worker, NULL, 4 /* CREATE_SUSPENDED */, &tid);
    g_thread = tid;
    helper_watch(tid);
    dyn_watch(tid);
    ResumeThread(t);
    WaitForSingleObject(t, 0xFFFFFFFFu);
    DWORD code;
    GetExitCodeThread(t, &code);
    CloseHandle(t);
    printf("thread exit code %u; main: helper tls %d, dynamic tls %d\n", code, helper_tls_get(), g_dyn_tls_get());

    printf("FreeLibrary: %d (still loaded %d)\n", FreeLibrary(d), GetModuleHandleA("dynamic.dll") == d);
    printf("FreeLibrary: %d\n", FreeLibrary(d));
    printf("after: loaded %d\n", GetModuleHandleA("dynamic.dll") != NULL);
    SetLastError(0);
    got = LoadLibraryA("missing.dll") != NULL;
    printf("missing.dll: %d error %u\n", got, GetLastError());
    SetLastError(0);
    got = LoadLibraryA("fail.dll") != NULL;
    DWORD err = GetLastError();
    printf("fail.dll: %d error %u, loaded %d\n", got, err, GetModuleHandleA("fail.dll") != NULL);
    HMODULE w = LoadLibraryW((const unsigned short *)L"dynamic.dll");
    printf("LoadLibraryW: %d, sum %d, tls %d\n", w != NULL, ((IntFn)GetProcAddress(w, "dynamic_sum"))(), ((IntFn)GetProcAddress(w, "dynamic_tls_get"))());
    HMODULE x = LoadLibraryExA("dynamic.dll", NULL, 0);
    printf("LoadLibraryExA: same %d; free %d %d\n", x == w, FreeLibrary(x), FreeLibrary(w));
    printf("main ends\n");
    return 0;
}
