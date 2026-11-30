/* W4: structured exception handling (clang's __try / __except / __finally for x86_64-pc-windows-msvc, dispatched through .pdata and .xdata). Hardware
 * exceptions: an access violation (read and write, the address and the kind in ExceptionInformation), an integer division by zero, an illegal
 * instruction, a breakpoint continued past; the filter's three answers; __finally blocks of the frames in between, innermost first; RaiseException
 * with parameters and flags, continued; a filter that repairs the faulting register and continues; vectored handlers; an exception in a thread;
 * xmm6 restored from a callee's save slot; RtlCaptureContext, RtlLookupFunctionEntry and RtlVirtualUnwind walking the stack. With an argument:
 * "unhandled" (the SetUnhandledExceptionFilter filter answers EXECUTE_HANDLER), "crash" (no filter at all), "raise" (an unhandled RaiseException),
 * "continue" (the unhandled filter repairs and continues): the exit status is the exception code. The expected output is what Windows 11 prints. */
#include "crt.h"

typedef unsigned int DWORD;
typedef unsigned long long DWORD64;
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
/* the x64 CONTEXT: only the offsets this program reads, the rest as bytes (1232 bytes, 16-byte aligned) */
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
typedef long (WINAPI *VectoredHandler)(EXCEPTION_POINTERS *);
typedef long (WINAPI *TopFilter)(EXCEPTION_POINTERS *);
typedef DWORD (WINAPI *ThreadProc)(void *);

IMPORT void RaiseException(DWORD code, DWORD flags, DWORD n, const DWORD64 *args);
IMPORT TopFilter SetUnhandledExceptionFilter(TopFilter f);
IMPORT void *AddVectoredExceptionHandler(DWORD first, VectoredHandler h);
IMPORT DWORD RemoveVectoredExceptionHandler(void *h);
IMPORT DWORD SetErrorMode(DWORD mode);
IMPORT HANDLE CreateThread(void *sa, size_t stack, ThreadProc fn, void *param, DWORD flags, DWORD *tid);
IMPORT DWORD WaitForSingleObject(HANDLE h, DWORD ms);
IMPORT BOOL GetExitCodeThread(HANDLE h, DWORD *code);
IMPORT BOOL CloseHandle(HANDLE h);
IMPORT void ExitProcess(DWORD code);
IMPORT void RtlCaptureContext(CONTEXT *c);
IMPORT RUNTIME_FUNCTION *RtlLookupFunctionEntry(DWORD64 pc, DWORD64 *base, void *history);
IMPORT void *RtlVirtualUnwind(DWORD type, DWORD64 base, DWORD64 pc, RUNTIME_FUNCTION *fe, CONTEXT *c, void **data, DWORD64 *frame, void *ptrs);
IMPORT void *RtlPcToFileHeader(void *pc, void **base);

#define EXCEPTION_EXECUTE_HANDLER 1
#define EXCEPTION_CONTINUE_SEARCH 0
#define EXCEPTION_CONTINUE_EXECUTION (-1)
#define GetExceptionCode _exception_code
#define GetExceptionInformation() ((EXCEPTION_POINTERS *)_exception_info())
unsigned long _exception_code(void);
void *_exception_info(void);
int _abnormal_termination(void);
#define AbnormalTermination _abnormal_termination

extern char __ImageBase;

/* the faulting operations, in functions of their own so that the __try's scope covers the call */
__declspec(noinline) static int read_at(volatile int *p) { return *p; }
__declspec(noinline) static void write_at(volatile int *p) { *p = 5; }
__declspec(noinline) static int divide(volatile int a, volatile int b) { return a / b; }
/* ud2, int3, and a load through rcx that a filter can repair: their addresses are known */
int bad_opcode(void);
int breakpoint(void);
int load_rcx(volatile int *p);
__asm__(".text\n.globl bad_opcode\nbad_opcode:\n ud2\n mov $7, %eax\n ret\n"
        ".globl breakpoint\nbreakpoint:\n int3\n mov $9, %eax\n ret\n"
        ".globl load_rcx\nload_rcx:\n movl (%rcx), %eax\n ret\n");

static const int g_readonly = 3;
static int g_good = 77;
static char g_log[256];
static void logs(const char *s) { strcat(g_log, s); }

static volatile int g_zero;                 /* read after a call, so that the call is not a tail call (the frame must stay on the stack) */

/* prints the record; a parameter inside the image as its offset from the image base (Windows moves the image, /dynamicbase) */
static long show(EXCEPTION_POINTERS *ep, long answer) {
    EXCEPTION_RECORD *r = ep->ExceptionRecord;
    DWORD64 base = (DWORD64)&__ImageBase;
    printf("  filter: code %08x flags %u params %u", r->ExceptionCode, r->ExceptionFlags, r->NumberParameters);
    for (DWORD i = 0; i < r->NumberParameters && i < 3; i++) {
        DWORD64 v = r->ExceptionInformation[i];
        if (v >= base && v < base + 0x100000) printf(" [image+%llx]", v - base); else printf(" [%llx]", v);
    }
    printf("\n");
    return answer;
}

static long breakpoint_filter(EXCEPTION_POINTERS *ep) {
    show(ep, 0);
    printf("  at the int3 %d, context rip at the int3 %d\n", ep->ExceptionRecord->ExceptionAddress == (void *)breakpoint, ep->ContextRecord->Rip == (DWORD64)breakpoint);
    ep->ContextRecord->Rip = (DWORD64)breakpoint + 1;
    return EXCEPTION_CONTINUE_EXECUTION;
}

__declspec(noinline) static int level3(volatile int *p) {
    __try { return read_at(p); }
    __finally { logs(AbnormalTermination() ? "level3 finally (abnormal) " : "level3 finally (normal) "); }
    return 0;
}
__declspec(noinline) static int level2(volatile int *p) {
    int r;
    __try { r = level3(p) + 1; }
    __finally { logs(AbnormalTermination() ? "level2 finally (abnormal) " : "level2 finally (normal) "); }
    return r;
}

static DWORD WINAPI thread_fault(void *arg) {
    __try { return (DWORD)read_at((volatile int *)arg); }
    __except (GetExceptionCode() == 0xC0000005 ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) { return 1234; }
}

static int g_vec_calls;
static long WINAPI vec_first(EXCEPTION_POINTERS *ep) {
    g_vec_calls++;
    printf("  vectored handler: code %08x\n", ep->ExceptionRecord->ExceptionCode);
    return EXCEPTION_CONTINUE_SEARCH;
}
static long WINAPI vec_skip_ud2(EXCEPTION_POINTERS *ep) {
    if (ep->ExceptionRecord->ExceptionCode != 0xC000001D) return EXCEPTION_CONTINUE_SEARCH;
    ep->ContextRecord->Rip += 2;                         /* past the ud2 */
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* xmm6 is callee-saved: inner() saves it in its prologue (UWOP_SAVE_XMM128), changes it and faults; the unwinder must give outer() its own value back */
__declspec(noinline) static int inner_xmm(volatile int *p) {
    __asm__ volatile("mov $0x4058c00000000000, %%rax\n movq %%rax, %%xmm6" ::: "rax", "xmm6");     /* 99.0 */
    int r = read_at(p);
    return r + g_zero;
}
__declspec(noinline) static unsigned long long outer_xmm(void) {
    unsigned long long bits;
    __asm__ volatile("mov $0x3ff8000000000000, %%rax\n movq %%rax, %%xmm6" ::: "rax", "xmm6");     /* 1.5 */
    __try { inner_xmm(NULL); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    __asm__ volatile("movq %%xmm6, %0" : "=r"(bits));
    return bits;
}

/* a walk with the unwinder itself: walk3 <- walk2 <- walk1 <- main */
__declspec(noinline) static int walk3(DWORD64 *pcs, int max) {
    CONTEXT c;
    RtlCaptureContext(&c);
    int n = 0;
    while (n < max) {
        DWORD64 base, frame;
        void *data;
        RUNTIME_FUNCTION *fe = RtlLookupFunctionEntry(c.Rip, &base, NULL);
        if (!fe || base != (DWORD64)&__ImageBase) break;         /* out of the program: Windows' own start code, or winrun's */
        pcs[n++] = base + fe->BeginAddress;
        RtlVirtualUnwind(0, base, c.Rip, fe, &c, &data, &frame, NULL);
    }
    return n;
}
__declspec(noinline) static int walk2(DWORD64 *pcs, int max) { int n = walk3(pcs, max); return n + g_zero; }
__declspec(noinline) static int walk1(DWORD64 *pcs, int max) { int n = walk2(pcs, max); return n + g_zero; }

static long WINAPI top_execute(EXCEPTION_POINTERS *ep) {
    printf("unhandled filter: code %08x\n", ep->ExceptionRecord->ExceptionCode);
    fflush(stdout);
    return EXCEPTION_EXECUTE_HANDLER;
}
static long WINAPI top_repair(EXCEPTION_POINTERS *ep) {
    printf("unhandled filter: repairing rcx\n");
    ep->ContextRecord->Rcx = (DWORD64)&g_good;
    return EXCEPTION_CONTINUE_EXECUTION;
}

int main(int argc, char **argv) {
    SetErrorMode(0x0002 /* SEM_NOGPFAULTERRORBOX */);
    if (argc > 1) {
        if (!strcmp(argv[1], "unhandled")) { SetUnhandledExceptionFilter(top_execute); printf("before\n"); fflush(stdout); read_at(NULL); }
        if (!strcmp(argv[1], "crash")) { printf("before\n"); fflush(stdout); write_at((int *)&g_readonly); }
        if (!strcmp(argv[1], "raise")) { printf("before\n"); fflush(stdout); RaiseException(0xE0000042, 0, 0, NULL); }
        if (!strcmp(argv[1], "continue")) {
            SetUnhandledExceptionFilter(top_repair);
            printf("loaded %d\n", load_rcx(NULL));
            fflush(stdout);
            ExitProcess(0);
        }
        printf("still here\n");
        return 1;
    }

    printf("read of address 0:\n");
    __try { read_at(NULL); printf("  not reached\n"); }
    __except (show(GetExceptionInformation(), EXCEPTION_EXECUTE_HANDLER)) { printf("  handler: code %08lx\n", GetExceptionCode()); }

    printf("write to a read-only page:\n");
    __try { write_at((int *)&g_readonly); }
    __except (show(GetExceptionInformation(), EXCEPTION_EXECUTE_HANDLER)) {
        EXCEPTION_RECORD *r = NULL;
        (void)r;
        printf("  handler: still %d\n", g_readonly);
    }
    __try { write_at((int *)&g_readonly); }
    __except (GetExceptionInformation()->ExceptionRecord->ExceptionInformation[1] == (DWORD64)&g_readonly) { printf("  the address is the variable's\n"); }

    printf("division by zero:\n");
    __try { printf("  %d\n", divide(1, 0)); }
    __except (show(GetExceptionInformation(), EXCEPTION_EXECUTE_HANDLER)) { printf("  handler\n"); }

    printf("illegal instruction:\n");
    __try { bad_opcode(); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        printf("  handler: code %08lx\n", GetExceptionCode());
    }
    __try { bad_opcode(); }
    __except (GetExceptionInformation()->ExceptionRecord->ExceptionAddress == (void *)bad_opcode) { printf("  at the ud2\n"); }

    printf("breakpoint:\n");
    {
        int r = 0;
        __try { r = breakpoint(); }
        __except (breakpoint_filter(GetExceptionInformation())) { printf("  not reached\n"); }
        printf("  continued: %d\n", r);
    }

    printf("search, then an outer handler:\n");
    __try {
        __try { read_at(NULL); }
        __except (printf("  inner filter: continue search\n"), EXCEPTION_CONTINUE_SEARCH) { printf("  not reached\n"); }
    }
    __except (printf("  outer filter: execute\n"), EXCEPTION_EXECUTE_HANDLER) { printf("  outer handler\n"); }

    printf("finally blocks on the way:\n");
    __try { level2(NULL); }
    __except (logs("filter "), EXCEPTION_EXECUTE_HANDLER) { logs("handler"); }
    printf("  %s\n", g_log);
    g_log[0] = 0;
    printf("  no exception: %d, %s\n", level2(&g_good), g_log);

    printf("RaiseException:\n");
    {
        DWORD64 args[3] = { 1, 0xbeef, 3 };
        __try { RaiseException(0xE0000001, 0, 3, args); }
        __except (show(GetExceptionInformation(), EXCEPTION_EXECUTE_HANDLER)) { printf("  handler: code %08lx\n", GetExceptionCode()); }
        __try { RaiseException(0xE0000002, 1 /* EXCEPTION_NONCONTINUABLE */, 0, NULL); }
        __except (show(GetExceptionInformation(), EXCEPTION_EXECUTE_HANDLER)) { printf("  handler: code %08lx\n", GetExceptionCode()); }
        int went_on = 0;
        __try { RaiseException(0xE0000003, 0, 0, NULL); went_on = 1; }
        __except (EXCEPTION_CONTINUE_EXECUTION) { printf("  not reached\n"); }
        printf("  continued after RaiseException: %d\n", went_on);
    }

    printf("a filter repairs the register:\n");
    {
        int v = -1;
        __try { v = load_rcx(NULL); }
        __except (GetExceptionInformation()->ContextRecord->Rcx = (DWORD64)&g_good, EXCEPTION_CONTINUE_EXECUTION) {}
        printf("  loaded %d\n", v);
    }

    printf("vectored handlers:\n");
    {
        void *h = AddVectoredExceptionHandler(1, vec_first);
        __try { read_at(NULL); }
        __except (printf("  frame filter\n"), EXCEPTION_EXECUTE_HANDLER) { printf("  frame handler\n"); }
        printf("  removed %d\n", RemoveVectoredExceptionHandler(h) != 0);
        __try { read_at(NULL); }
        __except (EXCEPTION_EXECUTE_HANDLER) { printf("  frame handler, vectored calls %d\n", g_vec_calls); }
        void *h2 = AddVectoredExceptionHandler(0, vec_skip_ud2);
        printf("  past the ud2: %d\n", bad_opcode());
        RemoveVectoredExceptionHandler(h2);
        printf("  removed twice %d\n", RemoveVectoredExceptionHandler(h2) != 0);
    }

    printf("in a thread:\n");
    {
        HANDLE t = CreateThread(NULL, 0, thread_fault, NULL, 0, NULL);
        WaitForSingleObject(t, 0xFFFFFFFFu);
        DWORD code;
        GetExitCodeThread(t, &code);
        CloseHandle(t);
        printf("  exit code %u\n", code);
    }

    printf("xmm6 after the unwind: %llx\n", outer_xmm());

    {
        DWORD64 pcs[8];
        int n = walk1(pcs, 8);
        printf("stack walk: %d frames:", n);
        const DWORD64 known[4] = { (DWORD64)walk3, (DWORD64)walk2, (DWORD64)walk1, (DWORD64)main };
        const char *names[4] = { "walk3", "walk2", "walk1", "main" };
        for (int i = 0; i < n && i < 4; i++) printf(" %s", pcs[i] == known[i] ? names[i] : "?");
        printf("\n");
        void *b1 = NULL, *b2 = (void *)1;
        printf("RtlPcToFileHeader: the program's %d, a heap address %d\n", RtlPcToFileHeader((void *)walk1, &b1) == &__ImageBase && b1 == &__ImageBase,
               RtlPcToFileHeader(malloc(16), &b2) == NULL && b2 == NULL);
    }
    printf("done\n");
    return 0;
}
