/* windows-console: what programs built by someone else ask of Windows beyond W4 (docs/WINDOWS.md, "Programs built by someone else"). The kernel32 calls of a
 * Microsoft C runtime's start and end: fiber local storage (with its callback at a thread's end and at FlsFree), code pages, the character types and case
 * mapping of the user's locale, its GetLocaleInfo values, CompareString, IsProcessorFeaturePresent, interlocked lists, encoded pointers, the version an
 * unmanifested program sees, GetModuleHandleEx, FormatMessage, the environment, FILETIME arithmetic, temporary names. Then RtlUnwindEx as C++ catch
 * blocks and the C runtime's longjmp use it: STATUS_UNWIND_CONSOLIDATE (the callback runs on the target frame's stack after the termination handlers, and
 * execution goes on where it says) and STATUS_LONGJUMP (the registers come from the jump buffer). An exception raised in a filter (offered to that frame
 * again) and one raised in a termination handler while an unwind runs (a collided unwind: the second unwind goes on from the frame the first one had
 * reached). The stack overflow, on the main thread and in a thread with a small stack, caught by __except. With an argument: "twice" overflows the stack a
 * second time without a guard left, "fastfail" calls __fastfail(7). The expected output is what Windows 11 prints. */
#include "crt.h"

typedef unsigned int DWORD;
typedef unsigned long long DWORD64;
typedef unsigned short WCHAR;
typedef void *HANDLE;
typedef int BOOL;
#define IMPORT __declspec(dllimport)
#define WINAPI __stdcall

typedef struct EXCEPTION_RECORD {
    DWORD ExceptionCode, ExceptionFlags;
    struct EXCEPTION_RECORD *ExceptionRecord;
    void *ExceptionAddress;
    DWORD NumberParameters;
    DWORD64 ExceptionInformation[15];
} EXCEPTION_RECORD;
typedef struct __declspec(align(16)) CONTEXT {
    DWORD64 Home[6];
    DWORD ContextFlags, MxCsr;
    unsigned short Seg[6];
    DWORD EFlags;
    DWORD64 Dr[6];
    DWORD64 Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi, R8, R9, R10, R11, R12, R13, R14, R15, Rip;
    unsigned char FltSave[512];
    unsigned char Rest[0x4d0 - 0x300];
} CONTEXT;
typedef struct { EXCEPTION_RECORD *ExceptionRecord; CONTEXT *ContextRecord; } EXCEPTION_POINTERS;
typedef struct { DWORD BeginAddress, EndAddress, UnwindData; } RUNTIME_FUNCTION;
typedef struct __declspec(align(16)) { DWORD64 Part[2]; } FLOAT128;
typedef struct {                                /* _JUMP_BUFFER (setjmp.h, x64) */
    DWORD64 Frame, Rbx, Rsp, Rbp, Rsi, Rdi, R12, R13, R14, R15, Rip;
    DWORD MxCsr;
    unsigned short FpCsr, Spare;
    FLOAT128 Xmm[10];
} JUMP_BUFFER;
typedef DWORD (WINAPI *ThreadProc)(void *);
typedef void (WINAPI *FlsCallback)(void *);
typedef struct __declspec(align(16)) { void *Next; } SLIST_ENTRY;      /* 16-byte aligned, as Windows requires */
typedef struct __declspec(align(16)) { DWORD64 a, b; } SLIST_HEADER;
typedef struct { DWORD Size, Major, Minor, Build, Platform; WCHAR Csd[128]; } OSVERSIONINFOW;
typedef struct { DWORD MaxCharSize; unsigned char DefaultChar[2], LeadByte[12]; } CPINFO;
typedef struct { unsigned short Year, Month, DayOfWeek, Day, Hour, Minute, Second, Ms; } SYSTEMTIME;

IMPORT void RaiseException(DWORD code, DWORD flags, DWORD n, const DWORD64 *args);
IMPORT HANDLE CreateThread(void *sa, size_t stack, ThreadProc fn, void *param, DWORD flags, DWORD *tid);
IMPORT DWORD WaitForSingleObject(HANDLE h, DWORD ms);
IMPORT BOOL CloseHandle(HANDLE h);
IMPORT DWORD GetLastError(void);
IMPORT void SetLastError(DWORD e);
IMPORT void RtlCaptureContext(CONTEXT *c);
IMPORT RUNTIME_FUNCTION *RtlLookupFunctionEntry(DWORD64 pc, DWORD64 *base, void *history);
IMPORT void *RtlVirtualUnwind(DWORD type, DWORD64 base, DWORD64 pc, RUNTIME_FUNCTION *fe, CONTEXT *c, void **data, DWORD64 *frame, void *ptrs);
IMPORT void RtlUnwindEx(void *frame, void *ip, EXCEPTION_RECORD *rec, void *retval, CONTEXT *ctx, void *history);
IMPORT void RtlUnwind(void *frame, void *ip, EXCEPTION_RECORD *rec, void *retval);
IMPORT DWORD FlsAlloc(FlsCallback cb);
IMPORT BOOL FlsFree(DWORD i);
IMPORT void *FlsGetValue(DWORD i);
IMPORT BOOL FlsSetValue(DWORD i, void *v);
IMPORT BOOL GetCPInfo(DWORD cp, CPINFO *info);
IMPORT BOOL IsValidCodePage(DWORD cp);
IMPORT BOOL GetStringTypeW(DWORD type, const WCHAR *s, int n, unsigned short *out);
IMPORT int LCMapStringEx(const WCHAR *name, DWORD flags, const WCHAR *s, int n, WCHAR *d, int dn, void *v, void *r, DWORD64 h);
IMPORT int CompareStringEx(const WCHAR *name, DWORD flags, const WCHAR *a, int na, const WCHAR *b, int nb, void *v, void *r, DWORD64 h);
IMPORT int CompareStringW(DWORD lcid, DWORD flags, const WCHAR *a, int na, const WCHAR *b, int nb);
IMPORT int GetLocaleInfoEx(const WCHAR *name, DWORD type, WCHAR *buf, int n);
IMPORT int GetLocaleInfoW(DWORD lcid, DWORD type, WCHAR *buf, int n);
IMPORT DWORD GetUserDefaultLCID(void);
IMPORT int LCIDToLocaleName(DWORD lcid, WCHAR *buf, int n, DWORD flags);
IMPORT BOOL IsValidLocale(DWORD lcid, DWORD flags);
IMPORT BOOL IsProcessorFeaturePresent(DWORD f);
IMPORT void InitializeSListHead(SLIST_HEADER *h);
IMPORT SLIST_ENTRY *InterlockedPushEntrySList(SLIST_HEADER *h, SLIST_ENTRY *e);
IMPORT SLIST_ENTRY *InterlockedPopEntrySList(SLIST_HEADER *h);
IMPORT unsigned short QueryDepthSList(SLIST_HEADER *h);
IMPORT void *EncodePointer(void *p);
IMPORT void *DecodePointer(void *p);
IMPORT BOOL GetVersionExW(OSVERSIONINFOW *v);
IMPORT BOOL GetModuleHandleExW(DWORD flags, const WCHAR *name, HANDLE *out);
IMPORT HANDLE GetModuleHandleW(const WCHAR *name);
IMPORT DWORD FormatMessageA(DWORD flags, const void *src, DWORD id, DWORD lang, char *buf, DWORD n, void *args);
IMPORT BOOL SetEnvironmentVariableA(const char *name, const char *value);
IMPORT DWORD GetEnvironmentVariableA(const char *name, char *buf, DWORD n);
IMPORT DWORD ExpandEnvironmentStringsA(const char *src, char *dst, DWORD n);
IMPORT BOOL SystemTimeToFileTime(const SYSTEMTIME *st, DWORD64 *ft);
IMPORT BOOL FileTimeToSystemTime(const DWORD64 *ft, SYSTEMTIME *st);
IMPORT DWORD GetTempFileNameA(const char *path, const char *prefix, DWORD unique, char *out);

#define EXCEPTION_EXECUTE_HANDLER 1
#define EXCEPTION_CONTINUE_SEARCH 0
#define GetExceptionCode _exception_code
#define GetExceptionInformation() ((EXCEPTION_POINTERS *)_exception_info())
unsigned long _exception_code(void);
void *_exception_info(void);
int _abnormal_termination(void);
#define AbnormalTermination _abnormal_termination

static const WCHAR EN_US[] = { 'e', 'n', '-', 'U', 'S', 0 };
static void wput(const WCHAR *w, int n) {
    for (int i = 0; i < n && w[i]; i++) {
        unsigned c = w[i];
        if (c < 0x80) putchar((int)c);
        else if (c < 0x800) { putchar(0xC0 | c >> 6); putchar(0x80 | (c & 0x3F)); }
        else { putchar(0xE0 | c >> 12); putchar(0x80 | (c >> 6 & 0x3F)); putchar(0x80 | (c & 0x3F)); }
    }
}
static void widen(const char *s, WCHAR *w) { while ((*w++ = (unsigned char)*s++)) {} }

/* ---------------------------------------------------------------- the C runtime's kernel32 */

static DWORD g_fls;
static void WINAPI fls_done(void *v) { printf("  fls callback: %d\n", (int)(DWORD64)v); }
static DWORD WINAPI fls_thread(void *p) {
    printf("  thread sees %d\n", (int)(DWORD64)FlsGetValue(g_fls));
    FlsSetValue(g_fls, (void *)(DWORD64)7);
    return 0;
}

static void crt_calls(void) {
    printf("fls:\n");
    g_fls = FlsAlloc(fls_done);
    printf("  index ok %d, empty %d\n", g_fls != 0xFFFFFFFFu, FlsGetValue(g_fls) == NULL);
    FlsSetValue(g_fls, (void *)(DWORD64)5);
    HANDLE t = CreateThread(NULL, 0, fls_thread, NULL, 0, NULL);
    WaitForSingleObject(t, 0xFFFFFFFFu);
    CloseHandle(t);
    printf("  main still %d\n", (int)(DWORD64)FlsGetValue(g_fls));
    printf("  free %d\n", FlsFree(g_fls));
    SetLastError(0);
    BOOL set = FlsSetValue(g_fls, NULL);         /* (every call before the printf: the compiler may evaluate its arguments in any order) */
    printf("  after free: %d, error %u\n", set, GetLastError());

    printf("code pages:\n");
    CPINFO ci;
    BOOL ok = GetCPInfo(65001, &ci);
    printf("  utf-8: %d, max %u, default %d\n", ok, ci.MaxCharSize, ci.DefaultChar[0]);
    printf("  valid 65001 %d, 1252 %d, 12345 %d\n", IsValidCodePage(65001), IsValidCodePage(1252), IsValidCodePage(12345));

    printf("character types:\n");
    {
        static const WCHAR s[] = { 'A', 'a', '1', ' ', ',', '\t', 0xE9, 0xD7, 0xC0, 0 };
        unsigned short ty[9];
        GetStringTypeW(1, s, 9, ty);
        printf(" ");
        for (int i = 0; i < 9; i++) printf(" %x", ty[i]);
        printf("\n");
    }
    printf("case mapping:\n");
    {
        static const WCHAR s[] = { 'H', 'e', 'l', 'l', 'o', ',', ' ', 'w', 0xF6, 'r', 'l', 'd', ' ', 0x3B1, 0x3C9, 0x436, 0 };
        WCHAR d[32];
        int n = LCMapStringEx(EN_US, 0x200, s, -1, d, 32, NULL, NULL, 0);
        printf("  upper %d: ", n); wput(d, n); printf("\n");
        n = LCMapStringEx(NULL, 0x100, s, -1, d, 32, NULL, NULL, 0);
        printf("  lower %d: ", n); wput(d, n); printf("\n");
        printf("  size asked %d\n", LCMapStringEx(EN_US, 0x200, s, -1, NULL, 0, NULL, NULL, 0));
    }
    printf("compare:\n");
    {
        WCHAR a[8], b[8], c[8], d[8];
        widen("abc", a); widen("ABC", b); widen("abd", c); widen("B", d);
        printf("  abc/ABC ignore case %d, abc/abd %d, abd/abc %d, abc/abc %d, abc/B %d\n", CompareStringEx(EN_US, 1, a, -1, b, -1, NULL, NULL, 0),
               CompareStringW(0x409, 0, a, -1, c, -1), CompareStringW(0x409, 0, c, -1, a, -1), CompareStringEx(NULL, 0, a, -1, a, -1, NULL, NULL, 0),
               CompareStringW(0x409, 0, a, -1, d, -1));
    }
    printf("locale:\n");
    {
        WCHAR w[64];
        static const DWORD types[] = { 0x5C, 0x2, 0xE, 0xF, 0x10, 0x1F, 0x1003, 0x38, 0x31, 0x28, 0x1004, 0xB, 0x14, 0x59, 0x5A };
        for (unsigned i = 0; i < sizeof types / sizeof types[0]; i++) {
            int n = GetLocaleInfoEx(NULL, types[i], w, 64);
            printf("  %x: %d ", types[i], n); wput(w, n); printf("\n");
        }
        DWORD num = 0;
        int got = GetLocaleInfoW(0x409, 0x20000000 | 0x100C, (WCHAR *)&num, 2);
        printf("  first day as a number: %d %u\n", got, num);
        printf("  lcid %x, valid %d, name ", GetUserDefaultLCID(), IsValidLocale(0x409, 2));
        int n = LCIDToLocaleName(0x409, w, 64, 0);
        wput(w, n); printf(" (%d)\n", n);
        SetLastError(0);
        got = GetLocaleInfoEx(EN_US, 0x7777, w, 64);
        printf("  bad type: %d, error %u\n", got, GetLastError());
    }
    printf("processor: sse2 %d, fastfail %d, 3dnow %d\n", IsProcessorFeaturePresent(10), IsProcessorFeaturePresent(23), IsProcessorFeaturePresent(7));
    printf("slist:");
    {
        SLIST_HEADER h;
        SLIST_ENTRY e[3];
        InitializeSListHead(&h);
        for (int i = 0; i < 3; i++) InterlockedPushEntrySList(&h, &e[i]);
        printf(" depth %u", QueryDepthSList(&h));
        for (SLIST_ENTRY *x; (x = InterlockedPopEntrySList(&h));) printf(" %d", (int)(x - e));
        printf(", empty %d\n", InterlockedPopEntrySList(&h) == NULL);
    }
    {
        void *p = (void *)crt_calls;
        printf("pointers: round trip %d, null encoded %d\n", DecodePointer(EncodePointer(p)) == p, EncodePointer(NULL) != NULL);
    }
    {
        OSVERSIONINFOW v;
        v.Size = sizeof v;
        BOOL ok = GetVersionExW(&v);
        printf("version: %d %u.%u.%u platform %u\n", ok, v.Major, v.Minor, v.Build, v.Platform);
    }
    {
        HANDLE h = (HANDLE)1;
        WCHAR m[16];
        widen("mscoree.dll", m);
        SetLastError(0);
        BOOL ok = GetModuleHandleExW(0, m, &h);
        printf("GetModuleHandleEx: mscoree %d (%d, error %u), ", ok, h == NULL, GetLastError());
        ok = GetModuleHandleExW(6, (const WCHAR *)(void *)crt_calls, &h);
        printf("by address %d, the program %d\n", ok, h == GetModuleHandleW(NULL));
    }
    {
        char *m = NULL;
        DWORD n = FormatMessageA(0x1300, NULL, 2, 0, (char *)&m, 0, NULL);
        printf("FormatMessage %u: ", n);
        for (DWORD i = 0; i < n; i++) printf(m[i] == '\r' ? "\\r" : m[i] == '\n' ? "\\n" : "%c", m[i]);
        printf("\n");
        SetLastError(0);
        n = FormatMessageA(0x1300, NULL, 0x12345, 0, (char *)&m, 0, NULL);
        printf("  unknown %u, error %u\n", n, GetLastError());
    }
    {
        char b[64];
        printf("environment: set %d, ", SetEnvironmentVariableA("WCTEST", "yes"));
        DWORD n = GetEnvironmentVariableA("wctest", b, sizeof b);
        printf("lower case %u %s, ", n, n ? b : "-");
        n = ExpandEnvironmentStringsA("%WCTEST%-%NO_SUCH_THING%", b, sizeof b);
        printf("expanded %u %s, ", n, b);
        SetEnvironmentVariableA("WCTEST", NULL);
        SetLastError(0);
        n = GetEnvironmentVariableA("WCTEST", b, sizeof b);
        printf("deleted %u error %u\n", n, GetLastError());
    }
    {
        SYSTEMTIME st = { 2000, 2, 0, 29, 12, 34, 56, 789 }, back;
        DWORD64 ft = 0;
        BOOL ok = SystemTimeToFileTime(&st, &ft);
        FileTimeToSystemTime(&ft, &back);
        printf("filetime: %d %llu, back %u-%u-%u day %u %u:%u:%u.%u\n", ok, ft, back.Year, back.Month, back.Day, back.DayOfWeek, back.Hour, back.Minute,
               back.Second, back.Ms);
    }
    {
        char b[300];
        DWORD u = GetTempFileNameA(".", "wct", 0x2A3, b);
        printf("temp name: %u %s\n", u, b);
    }
}

/* ---------------------------------------------------------------- RtlUnwindEx: consolidation and longjmp */

static DWORD64 g_target_frame;
static int g_after_finally;

/* the establisher frame of the caller of this function's caller: what RtlVirtualUnwind says for its context */
static __declspec(noinline) DWORD64 frame_of_caller(void) {
    CONTEXT c;
    RtlCaptureContext(&c);
    DWORD64 base, frame = 0;
    void *data;
    RUNTIME_FUNCTION *fe = RtlLookupFunctionEntry(c.Rip, &base, NULL);
    RtlVirtualUnwind(0, base, c.Rip, fe, &c, &data, &frame, NULL);         /* this function's frame; c becomes the caller's context */
    fe = RtlLookupFunctionEntry(c.Rip, &base, NULL);
    RtlVirtualUnwind(0, base, c.Rip, fe, &c, &data, &frame, NULL);         /* the caller's frame */
    return frame;
}

/* where both tests go on: a little assembly that aligns the stack and calls resumed(rax) */
__declspec(noreturn) void resumed(DWORD64 rax);
__asm__(".text\n.globl resume_here\nresume_here:\n and $-16, %rsp\n sub $32, %rsp\n mov %rax, %rcx\n call resumed\n int3\n");
void resume_here(void);
static int g_mode;
static JUMP_BUFFER g_jb;

static void *WINAPI consolidate_callback(EXCEPTION_RECORD *rec) {
    volatile int here = 0;
    printf("  callback: code %x, %u parameters, data %llu, finally ran first %d, on the target's stack below its frame %d\n", rec->ExceptionCode,
           rec->NumberParameters, rec->ExceptionInformation[1], g_after_finally, (DWORD64)&here < g_target_frame);
    return (void *)resume_here;
}

static __declspec(noinline) void unwinder(void) {
    __try {
        EXCEPTION_RECORD rec;
        memset(&rec, 0, sizeof rec);
        if (g_mode == 1) {
            rec.ExceptionCode = 0x80000029;     /* STATUS_UNWIND_CONSOLIDATE */
            rec.NumberParameters = 2;
            rec.ExceptionInformation[0] = (DWORD64)consolidate_callback;
            rec.ExceptionInformation[1] = 4242;
            CONTEXT scratch;
            RtlUnwindEx((void *)g_target_frame, (void *)resume_here, &rec, (void *)(DWORD64)77, &scratch, NULL);
        } else {
            rec.ExceptionCode = 0x80000026;     /* STATUS_LONGJUMP */
            rec.NumberParameters = 1;
            rec.ExceptionInformation[0] = (DWORD64)&g_jb;
            RtlUnwind((void *)g_jb.Frame, (void *)g_jb.Rip, &rec, (void *)(DWORD64)88);
        }
        printf("  not reached\n");
    } __finally {
        g_after_finally = 1;
        printf("  finally in the frame unwound (abnormal %d)\n", AbnormalTermination());
    }
}

static __declspec(noinline) void target(int mode) {
    g_mode = mode;
    g_target_frame = frame_of_caller();         /* (target's own frame: frame_of_caller is called from here) */
    if (mode == 2) {
        CONTEXT c;
        RtlCaptureContext(&c);
        memset(&g_jb, 0, sizeof g_jb);
        g_jb.Frame = g_target_frame;
        g_jb.Rbx = 0x1111; g_jb.Rsp = c.Rsp; g_jb.Rbp = c.Rbp; g_jb.Rsi = c.Rsi; g_jb.Rdi = c.Rdi;
        g_jb.R12 = 0x1212; g_jb.R13 = c.R13; g_jb.R14 = c.R14; g_jb.R15 = c.R15;
        g_jb.Rip = (DWORD64)resume_here;
        g_jb.MxCsr = 0x1F80; g_jb.FpCsr = 0x27F;
        g_jb.Xmm[0].Part[0] = 0x6666;           /* xmm6 */
    }
    unwinder();
    printf("  not reached either\n");
}

static __declspec(noreturn) void finish(void);
DWORD64 g_rbx, g_r12, g_xmm6;               /* (global: the assembly below writes them) */
__asm__(".text\n.globl grab_regs\ngrab_regs:\n mov %rbx, g_rbx(%rip)\n mov %r12, g_r12(%rip)\n movq %xmm6, %rax\n mov %rax, g_xmm6(%rip)\n ret\n");
void grab_regs(void);
void resumed(DWORD64 rax) {
    grab_regs();
    if (g_mode == 1) {
        printf("  resumed with rax %llu\n", rax);
        printf("longjmp through RtlUnwind:\n");
        g_after_finally = 0;
        target(2);
    }
    printf("  resumed with rax %llu, rbx %llx, r12 %llx, xmm6 %llx\n", rax, g_rbx, g_r12, g_xmm6);
    finish();
}

/* ---------------------------------------------------------------- an exception in a filter, an exception in a termination handler */

static int g_nested;
static int nested_filter(DWORD code, EXCEPTION_POINTERS *ep) {
    printf("  filter: %x flags %x\n", code, ep->ExceptionRecord->ExceptionFlags);
    if (code == 0xE0000001 && !g_nested++) RaiseException(0xE0000002, 0, 0, NULL);
    return code == 0xE0000002 ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}
static __declspec(noinline) void nested_inner(void) {
    __try { RaiseException(0xE0000001, 0, 0, NULL); }
    __finally { printf("  inner finally (abnormal %d)\n", AbnormalTermination()); }
}
static void nested(void) {
    printf("exception in a filter:\n");
    __try { nested_inner(); }
    __except (nested_filter(GetExceptionCode(), GetExceptionInformation())) { printf("  handler: %x\n", GetExceptionCode()); }
}

static int filt(const char *who, DWORD code, DWORD want) {
    printf("  %s filter: %x\n", who, code);
    return code == want ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}
static __declspec(noinline) void level3(void) {
    __try { RaiseException(0xE0000003, 0, 0, NULL); }
    __finally {
        printf("  level3 finally (abnormal %d), raising e0000004\n", AbnormalTermination());
        RaiseException(0xE0000004, 0, 0, NULL);
        printf("  not reached\n");
    }
}
static __declspec(noinline) void level2(void) {
    __try { level3(); }
    __finally { printf("  level2 finally (abnormal %d)\n", AbnormalTermination()); }
}
static __declspec(noinline) void level1(void) {
    __try { level2(); }
    __except (filt("level1", GetExceptionCode(), 0xE0000003)) { printf("  level1 handler (not reached)\n"); }
    printf("  after level1's handler (not reached)\n");
}
static void collided(void) {
    printf("exception in a termination handler:\n");
    __try { level1(); }
    __except (filt("outer", GetExceptionCode(), 0xE0000004)) { printf("  outer handler: %x\n", GetExceptionCode()); }
}

/* ---------------------------------------------------------------- the stack overflow */

static volatile int g_sink;
static __declspec(noinline) int recurse(int n) {
    volatile char buf[512];
    if (n == -1) return 0;                      /* never: the recursion ends in the stack overflow */
    buf[0] = (char)n;
    g_sink += buf[0];
    return recurse(n + 1) + buf[0];
}
static DWORD g_np;
static void overflow(const char *who) {
    __try { recurse(0); }
    __except (GetExceptionCode() == 0xC00000FD ? (g_np = GetExceptionInformation()->ExceptionRecord->NumberParameters, EXCEPTION_EXECUTE_HANDLER)
                                                : EXCEPTION_CONTINUE_SEARCH) {
        printf("  %s: stack overflow caught, %u parameters\n", who, g_np);
    }
}
static DWORD WINAPI overflow_thread(void *p) { overflow("thread"); return 3; }

static int g_argc;
static char **g_argv;
static __declspec(noinline) int down(int n) { volatile char buf[256]; buf[0] = 1; return n ? down(n - 1) + buf[0] : 0; }
static int recurse_free_depth(void) { return down(100); }
static void finish(void) {
    nested();
    collided();
    printf("stack overflow:\n");
    overflow("main");
    printf("  deep calls work again: %d\n", recurse_free_depth());
    HANDLE t = CreateThread(NULL, 256 * 1024, overflow_thread, NULL, 0, NULL);
    WaitForSingleObject(t, 0xFFFFFFFFu);
    CloseHandle(t);
    if (g_argc > 1 && !strcmp(g_argv[1], "twice")) {
        printf("  again, without a guard:\n");
        fflush(stdout);
        overflow("main again");
        printf("  not reached\n");
    }
    printf("done\n");
    fflush(stdout);
    exit(0);
}

int main(int argc, char **argv) {
    g_argc = argc;
    g_argv = argv;
    if (argc > 1 && !strcmp(argv[1], "fastfail")) {
        printf("before\n");
        fflush(stdout);
        __fastfail(7);
    }
    crt_calls();
    printf("consolidate through RtlUnwindEx:\n");
    target(1);
    return 1;
}
