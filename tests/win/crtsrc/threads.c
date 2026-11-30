/* W3: threads and synchronization objects. Four threads add 100000 each to a counter under a critical section, then under an SRW lock (the sums are
 * exact); a ping-pong of two threads over two auto-reset events; a producer and a consumer over a semaphore; per-thread TLS values; WaitForMultipleObjects
 * any and all, with timeouts; thread exit codes (return and ExitThread); CreateThread from a thread; a mutex's recursion and owner check; a condition
 * variable; InitOnceExecuteOnce; DuplicateHandle. Only the main thread prints (the mini C runtime's printf is not thread-safe). The expected output is
 * what this program prints on Windows 11. With the argument "exit", a thread calls ExitProcess(7) while another sleeps. */
#include "crt.h"

typedef unsigned int DWORD;
typedef void *HANDLE;
typedef int BOOL;
#define IMPORT __declspec(dllimport)
#define WINAPI __stdcall
typedef DWORD (WINAPI *ThreadProc)(void *);
IMPORT HANDLE CreateThread(void *sa, size_t stack, ThreadProc fn, void *param, DWORD flags, DWORD *tid);
IMPORT void ExitThread(DWORD code);
IMPORT DWORD ResumeThread(HANDLE h);
IMPORT BOOL GetExitCodeThread(HANDLE h, DWORD *code);
IMPORT BOOL CloseHandle(HANDLE h);
IMPORT DWORD GetLastError(void);
IMPORT void SetLastError(DWORD e);
IMPORT DWORD GetCurrentThreadId(void);
IMPORT HANDLE GetCurrentProcess(void);
IMPORT HANDLE GetCurrentThread(void);
IMPORT BOOL DuplicateHandle(HANDLE sp, HANDLE src, HANDLE dp, HANDLE *dst, DWORD access, BOOL inherit, DWORD options);
IMPORT HANDLE CreateEventA(void *sa, BOOL manual, BOOL initial, const char *name);
IMPORT BOOL SetEvent(HANDLE h);
IMPORT BOOL ResetEvent(HANDLE h);
IMPORT HANDLE CreateMutexA(void *sa, BOOL owned, const char *name);
IMPORT BOOL ReleaseMutex(HANDLE h);
IMPORT HANDLE CreateSemaphoreA(void *sa, int initial, int max, const char *name);
IMPORT BOOL ReleaseSemaphore(HANDLE h, int n, int *prev);
IMPORT DWORD WaitForSingleObject(HANDLE h, DWORD ms);
IMPORT DWORD WaitForMultipleObjects(DWORD n, const HANDLE *hs, BOOL all, DWORD ms);
IMPORT void Sleep(DWORD ms);
IMPORT void ExitProcess(DWORD code);
IMPORT DWORD TlsAlloc(void);
IMPORT void *TlsGetValue(DWORD i);
IMPORT BOOL TlsSetValue(DWORD i, void *v);
IMPORT void InitializeCriticalSection(void *cs);
IMPORT void EnterCriticalSection(void *cs);
IMPORT BOOL TryEnterCriticalSection(void *cs);
IMPORT void LeaveCriticalSection(void *cs);
IMPORT void DeleteCriticalSection(void *cs);
IMPORT void AcquireSRWLockExclusive(void **l);
IMPORT void ReleaseSRWLockExclusive(void **l);
IMPORT void AcquireSRWLockShared(void **l);
IMPORT void ReleaseSRWLockShared(void **l);
IMPORT void WakeConditionVariable(void **cv);
IMPORT BOOL SleepConditionVariableCS(void **cv, void *cs, DWORD ms);
IMPORT BOOL InitOnceExecuteOnce(void **once, BOOL (WINAPI *fn)(void **, void *, void **), void *param, void **ctx);

#define INFINITE 0xFFFFFFFFu
#define ITER 100000

static void *cs[5];                     /* a CRITICAL_SECTION: 40 bytes, pointer-aligned */
static void *srw;
static volatile long counter;

static DWORD WINAPI add_cs(void *arg) {
    for (int i = 0; i < ITER; i++) { EnterCriticalSection(cs); counter = counter + 1; LeaveCriticalSection(cs); }
    return 0;
}
static DWORD WINAPI add_srw(void *arg) {
    for (int i = 0; i < ITER; i++) { AcquireSRWLockExclusive(&srw); counter = counter + 1; ReleaseSRWLockExclusive(&srw); }
    return 0;
}

static HANDLE ping, pong;
static int volleys;
static DWORD WINAPI ponger(void *arg) {
    for (int i = 0; i < 1000; i++) { WaitForSingleObject(ping, INFINITE); volleys++; SetEvent(pong); }
    return 1000;
}

static HANDLE items, space;
static int ring[8], produced_sum;
static DWORD WINAPI producer(void *arg) {
    for (int i = 1; i <= 500; i++) { WaitForSingleObject(space, INFINITE); ring[i % 8] = i; produced_sum += i; ReleaseSemaphore(items, 1, NULL); }
    return 0;
}

static DWORD tls;
static DWORD WINAPI tls_thread(void *arg) {
    TlsSetValue(tls, arg);
    Sleep(20);
    return (DWORD)(size_t)TlsGetValue(tls) == (DWORD)(size_t)arg ? 100 + (DWORD)(size_t)arg : 999;
}

static DWORD WINAPI exit_thread(void *arg) { ExitThread(55); return 1; }
static DWORD WINAPI sleeper(void *arg) { Sleep((DWORD)(size_t)arg); return 3; }
static DWORD WINAPI grandchild(void *arg) { return 21; }
static DWORD WINAPI child(void *arg) {
    HANDLE g = CreateThread(NULL, 0, grandchild, NULL, 0, NULL);
    DWORD code = 0;
    WaitForSingleObject(g, INFINITE);
    GetExitCodeThread(g, &code);
    CloseHandle(g);
    return code * 2;
}
static DWORD WINAPI exiter(void *arg) { Sleep(50); ExitProcess(7); return 0; }

static HANDLE mutex;
static DWORD WINAPI mutex_other(void *arg) {
    BOOL r = ReleaseMutex(mutex);       /* not the owner */
    DWORD e = GetLastError();
    DWORD w = WaitForSingleObject(mutex, 0);
    return (DWORD)r * 1000000 + e * 10 + (w == 258);
}

static void *cv;
static int ready_flag;
static DWORD WINAPI cv_signaler(void *arg) {
    Sleep(30);
    EnterCriticalSection(cs);
    ready_flag = 1;
    LeaveCriticalSection(cs);
    WakeConditionVariable(&cv);
    return 0;
}

static int once_runs;
static BOOL WINAPI once_fn(void **once, void *param, void **ctx) { once_runs++; return 1; }

static DWORD run4(ThreadProc fn) {
    HANDLE h[4];
    for (int i = 0; i < 4; i++) h[i] = CreateThread(NULL, 0, fn, NULL, 0, NULL);
    DWORD w = WaitForMultipleObjects(4, h, 1, INFINITE);
    for (int i = 0; i < 4; i++) CloseHandle(h[i]);
    return w;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "exit")) {
        CreateThread(NULL, 0, sleeper, (void *)100000, 0, NULL);
        CreateThread(NULL, 0, exiter, NULL, 0, NULL);
        Sleep(100000);
        printf("ExitProcess did not end the process\n");
        return 1;
    }
    InitializeCriticalSection(cs);
    DWORD w = run4(add_cs);
    printf("critical section: wait %u, counter %ld\n", w, counter);
    counter = 0;
    w = run4(add_srw);
    printf("SRW lock: wait %u, counter %ld\n", w, counter);

    ping = CreateEventA(NULL, 0, 0, NULL);
    pong = CreateEventA(NULL, 0, 0, NULL);
    HANDLE t = CreateThread(NULL, 0, ponger, NULL, 0, NULL);
    int mine = 0;
    for (int i = 0; i < 1000; i++) { SetEvent(ping); WaitForSingleObject(pong, INFINITE); mine++; }
    DWORD code = 0;
    WaitForSingleObject(t, INFINITE);
    GetExitCodeThread(t, &code);
    CloseHandle(t);
    printf("ping-pong: %d and %d volleys, exit code %u\n", mine, volleys, code);

    items = CreateSemaphoreA(NULL, 0, 8, NULL);
    space = CreateSemaphoreA(NULL, 8, 8, NULL);
    t = CreateThread(NULL, 0, producer, NULL, 0, NULL);
    int consumed = 0;
    for (int i = 1; i <= 500; i++) { WaitForSingleObject(items, INFINITE); consumed += ring[i % 8]; ReleaseSemaphore(space, 1, NULL); }
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    int prev = -1;
    BOOL over = ReleaseSemaphore(space, 1, &prev);
    printf("semaphore: produced %d consumed %d, release over the maximum %d error %u\n", produced_sum, consumed, over, GetLastError());
    SetLastError(0);
    /* every call is its own statement before GetLastError: the order in which a function's arguments are evaluated is not specified */
    BOOL bad = CreateSemaphoreA(NULL, 3, 2, NULL) != NULL;
    printf("bad semaphore: %d error %u\n", bad, GetLastError());

    tls = TlsAlloc();
    TlsSetValue(tls, (void *)5);
    HANDLE th[3];
    for (int i = 0; i < 3; i++) th[i] = CreateThread(NULL, 0, tls_thread, (void *)(size_t)(i + 1), 0, NULL);
    WaitForMultipleObjects(3, th, 1, INFINITE);
    printf("TLS: main %d, threads", (int)(size_t)TlsGetValue(tls));
    for (int i = 0; i < 3; i++) { GetExitCodeThread(th[i], &code); printf(" %u", code); CloseHandle(th[i]); }
    printf("\n");

    HANDLE e1 = CreateEventA(NULL, 1, 0, NULL), e2 = CreateEventA(NULL, 1, 0, NULL);
    HANDLE two[2] = { e1, e2 };
    printf("wait any, none set: %u\n", WaitForMultipleObjects(2, two, 0, 30));
    SetEvent(e2);
    printf("wait any, second set: %u\n", WaitForMultipleObjects(2, two, 0, 30));
    printf("wait all, one set: %u\n", WaitForMultipleObjects(2, two, 1, 30));
    SetEvent(e1);
    printf("wait all, both set: %u\n", WaitForMultipleObjects(2, two, 1, 0));
    ResetEvent(e1);
    printf("after ResetEvent: %u\n", WaitForSingleObject(e1, 0));
    w = WaitForMultipleObjects(0, two, 0, 0);
    printf("zero handles: %x error %u\n", w, GetLastError());
    CloseHandle(e1);
    w = WaitForSingleObject(e1, 0);
    printf("closed handle: %x error %u\n", w, GetLastError());
    CloseHandle(e2);

    t = CreateThread(NULL, 0, sleeper, (void *)200, 0, NULL);
    printf("thread running: wait %u, ", WaitForSingleObject(t, 10));
    GetExitCodeThread(t, &code);
    printf("code %u; ", code);
    printf("then %u, ", WaitForSingleObject(t, INFINITE));
    GetExitCodeThread(t, &code);
    printf("code %u\n", code);
    CloseHandle(t);
    t = CreateThread(NULL, 0, exit_thread, NULL, 0, NULL);
    WaitForSingleObject(t, INFINITE);
    GetExitCodeThread(t, &code);
    printf("ExitThread: %u\n", code);
    CloseHandle(t);
    DWORD tid = 0;
    t = CreateThread(NULL, 65536, child, NULL, 4 /* CREATE_SUSPENDED */, &tid);
    printf("suspended: wait %u, ", WaitForSingleObject(t, 30));
    printf("resume %u, ", ResumeThread(t));
    WaitForSingleObject(t, INFINITE);
    GetExitCodeThread(t, &code);
    printf("thread from a thread: %u, id differs %d\n", code, tid != GetCurrentThreadId() && tid != 0);
    HANDLE dup = NULL;
    BOOL d = DuplicateHandle(GetCurrentProcess(), t, GetCurrentProcess(), &dup, 0, 0, 2 /* DUPLICATE_SAME_ACCESS */);
    CloseHandle(t);
    code = 0;
    GetExitCodeThread(dup, &code);
    printf("duplicate: %d, code through it %u, close %d\n", d, code, CloseHandle(dup));

    mutex = CreateMutexA(NULL, 1, NULL);
    printf("mutex: recursive wait %u, ", WaitForSingleObject(mutex, 0));
    t = CreateThread(NULL, 0, mutex_other, NULL, 0, NULL);
    WaitForSingleObject(t, INFINITE);
    GetExitCodeThread(t, &code);
    CloseHandle(t);
    BOOL r1 = ReleaseMutex(mutex), r2 = ReleaseMutex(mutex);
    printf("other thread %u, release %d %d, ", code, r1, r2);
    BOOL r3 = ReleaseMutex(mutex);
    printf("third release %d error %u\n", r3, GetLastError());
    CloseHandle(mutex);

    t = CreateThread(NULL, 0, cv_signaler, NULL, 0, NULL);
    EnterCriticalSection(cs);
    int sleeps = 0;
    while (!ready_flag) { SleepConditionVariableCS(&cv, cs, INFINITE); sleeps++; }
    int try_own = TryEnterCriticalSection(cs);
    if (try_own) LeaveCriticalSection(cs);
    LeaveCriticalSection(cs);
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    printf("condition variable: ready %d, woken %d, try-enter while owning %d\n", ready_flag, sleeps > 0, try_own);
    SetLastError(0);
    EnterCriticalSection(cs);
    BOOL slept = SleepConditionVariableCS(&cv, cs, 20);
    printf("condition variable timeout: %d error %u\n", slept, GetLastError());
    LeaveCriticalSection(cs);
    DeleteCriticalSection(cs);

    void *once = NULL;
    BOOL o1 = InitOnceExecuteOnce(&once, once_fn, NULL, NULL), o2 = InitOnceExecuteOnce(&once, once_fn, NULL, NULL);
    printf("init once: %d %d, ran %d time(s)\n", o1, o2, once_runs);
    AcquireSRWLockShared(&srw);
    AcquireSRWLockShared(&srw);
    ReleaseSRWLockShared(&srw);
    ReleaseSRWLockShared(&srw);
    AcquireSRWLockExclusive(&srw);
    ReleaseSRWLockExclusive(&srw);
    printf("SRW shared twice, then exclusive: ok\n");
    return 0;
}
