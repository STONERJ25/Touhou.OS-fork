/* windows-proc: CreateProcessW as programs use it (docs/WINDOWS.md, "Starting other programs"). The program is its own child: with a first argument it is
 * one of the children below, without one the parent that starts them. The command line reaches the child exactly as written (quotes, backslashes, ""),
 * the program is found without a path and without ".exe", the 32-bit exit code comes back (GetExitCodeProcess), the standard handles go through pipes
 * (STARTF_USESTDHANDLES; the reader sees ERROR_BROKEN_PIPE when the child is gone), an environment block (CREATE_UNICODE_ENVIRONMENT) and an inherited
 * variable, a current directory, CREATE_SUSPENDED and ResumeThread, TerminateProcess, a job object's TerminateJobObject, WaitForMultipleObjects on two
 * children, a program that is not there, and PATH in Windows form. Inherited handles: a child given bInheritHandles gets the inheritable handles at the
 * same values (it writes through one whose value it finds on its command line) and not the others (the parent's read of a pipe whose only other end was
 * not inheritable ends at once); with a handle list (STARTUPINFOEX, PROC_THREAD_ATTRIBUTE_HANDLE_LIST) only the listed ones. With "native" (TouhouOS only) it runs a native program through a pipe. The expected output is what Windows 11 prints. */
#include "crt.h"

typedef unsigned int DWORD;
typedef unsigned short WCHAR;
typedef void *HANDLE;
typedef int BOOL;
#define IMPORT __declspec(dllimport)
#define WINAPI __stdcall

typedef struct {
    DWORD cb;
    WCHAR *reserved, *desktop, *title;
    DWORD x, y, xsize, ysize, xchars, ychars, fill, flags;
    unsigned short show, reserved2_size;
    unsigned char *reserved2;
    HANDLE in, out, err;
} STARTUPINFOW;
typedef struct { HANDLE process, thread; DWORD pid, tid; } PROCESS_INFORMATION;
typedef struct { DWORD length; void *descriptor; BOOL inherit; } SECURITY_ATTRIBUTES;

IMPORT BOOL CreateProcessW(const WCHAR *app, WCHAR *cmd, void *psa, void *tsa, BOOL inherit, DWORD flags, void *env, const WCHAR *cwd, STARTUPINFOW *si,
                           PROCESS_INFORMATION *pi);
IMPORT DWORD WaitForSingleObject(HANDLE h, DWORD ms);
IMPORT DWORD WaitForMultipleObjects(DWORD n, HANDLE *hs, BOOL all, DWORD ms);
IMPORT BOOL GetExitCodeProcess(HANDLE h, DWORD *code);
IMPORT BOOL TerminateProcess(HANDLE h, DWORD code);
IMPORT DWORD ResumeThread(HANDLE h);
IMPORT BOOL CloseHandle(HANDLE h);
IMPORT BOOL CreatePipe(HANDLE *r, HANDLE *w, SECURITY_ATTRIBUTES *sa, DWORD size);
IMPORT BOOL SetHandleInformation(HANDLE h, DWORD mask, DWORD flags);
IMPORT BOOL GetHandleInformation(HANDLE h, DWORD *flags);
IMPORT BOOL InitializeProcThreadAttributeList(void *list, DWORD count, DWORD flags, unsigned long long *size);
IMPORT BOOL UpdateProcThreadAttribute(void *list, DWORD flags, unsigned long long attr, void *value, unsigned long long size, void *prev, void *retsize);
IMPORT void DeleteProcThreadAttributeList(void *list);
IMPORT BOOL ReadFile(HANDLE h, void *buf, DWORD n, DWORD *got, void *ov);
IMPORT BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *got, void *ov);
IMPORT HANDLE GetStdHandle(DWORD which);
IMPORT DWORD GetLastError(void);
IMPORT void SetLastError(DWORD e);
IMPORT WCHAR *GetCommandLineW(void);
IMPORT DWORD GetEnvironmentVariableA(const char *name, char *buf, DWORD n);
IMPORT BOOL SetEnvironmentVariableA(const char *name, const char *value);
IMPORT DWORD GetCurrentDirectoryA(DWORD n, char *buf);
IMPORT BOOL CreateDirectoryA(const char *name, void *sa);
IMPORT BOOL RemoveDirectoryA(const char *name);
IMPORT void Sleep(DWORD ms);
IMPORT void ExitProcess(DWORD code);
IMPORT HANDLE CreateJobObjectW(void *sa, const WCHAR *name);
IMPORT BOOL AssignProcessToJobObject(HANDLE job, HANDLE proc);
IMPORT BOOL TerminateJobObject(HANDLE job, DWORD code);

#define STD_INPUT_HANDLE ((DWORD)-10)
#define STD_OUTPUT_HANDLE ((DWORD)-11)
#define STD_ERROR_HANDLE ((DWORD)-12)
#define CREATE_SUSPENDED 0x4
#define CREATE_UNICODE_ENVIRONMENT 0x400
#define STARTF_USESTDHANDLES 0x100
#define HANDLE_FLAG_INHERIT 1
#define INFINITE 0xFFFFFFFFu
#define TRUE_ARG 1

static void widen(const char *s, WCHAR *w) { while ((*w++ = (unsigned char)*s++)) {} }
static void narrow(const WCHAR *w, char *s, int n) { int i = 0; for (; w[i] && i < n - 1; i++) s[i] = (char)w[i]; s[i] = 0; }
static unsigned hexval(const char *s) { unsigned v = 0; for (; *s; s++) v = v * 16 + (*s <= '9' ? *s - '0' : (*s | 32) - 'a' + 10); return v; }

/* starts the command line (with this program's own search rules) and returns the process; NULL with the error printed */
static PROCESS_INFORMATION start(const char *cmd, DWORD flags, void *env, const char *cwd, STARTUPINFOW *si_in) {
    static WCHAR wcmd[512], wcwd[260];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi = { 0 };
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    widen(cmd, wcmd);
    if (cwd) widen(cwd, wcwd);
    fflush(stdout);
    BOOL ok = CreateProcessW(NULL, wcmd, NULL, NULL, TRUE_ARG, flags, env, cwd ? wcwd : NULL, si_in ? si_in : &si, &pi);
    if (!ok) { DWORD e = GetLastError(); printf("  CreateProcess failed, error %u\n", e); }
    return pi;
}

static DWORD finish(PROCESS_INFORMATION pi) {
    DWORD code = 0xDEAD;
    WaitForSingleObject(pi.process, INFINITE);
    GetExitCodeProcess(pi.process, &code);
    CloseHandle(pi.thread);
    CloseHandle(pi.process);
    return code;
}

static int child(int argc, char **argv) {
    const char *what = argv[1];
    if (!strcmp(what, "child")) {
        char line[512];
        narrow(GetCommandLineW(), line, sizeof line);
        printf("  child: [%s], %d arguments:", line, argc);
        for (int i = 2; i < argc; i++) printf(" [%s]", argv[i]);
        printf("\n");
        fflush(stdout);
        ExitProcess(argc > 2 ? hexval(argv[2]) : 0);
    }
    if (!strcmp(what, "echo")) {                /* the standard input, then a line on each output */
        char buf[256];
        DWORD n = 0, total = 0, got;
        while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), buf + total, sizeof buf - 1 - total, &got, NULL) && got) total += got;
        DWORD e = GetLastError();
        buf[total] = 0;
        for (DWORD i = 0; i < total; i++) if (buf[i] >= 'a' && buf[i] <= 'z') buf[i] -= 32;
        char line[400];
        int k = snprintf(line, sizeof line, "out: %u bytes [%s] end error %u\n", total, buf, e);
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, (DWORD)k, &n, NULL);
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), "err: a line on standard error\n", 30, &n, NULL);
        return 3;
    }
    if (!strcmp(what, "env")) {
        char v[512], p[2048];
        DWORD n = GetEnvironmentVariableA("SPAWNTEST", v, sizeof v);
        DWORD m = GetEnvironmentVariableA("PATH", p, sizeof p);
        printf("  env: SPAWNTEST %s, PATH %s\n", n ? v : "(none)", m ? p : "(none)");
        return 0;
    }
    if (!strcmp(what, "cwd")) {
        char d[512];
        DWORD n = GetCurrentDirectoryA(sizeof d, d);
        printf("  cwd: ends with \\sub %d\n", n > 4 && !strcmp(d + n - 4, "\\sub"));
        return 0;
    }
    if (!strcmp(what, "sleep")) { Sleep(30000); return 9; }
    if (!strcmp(what, "inherit") && argc > 2) {   /* writes through the handle its parent named; nothing to the standard output (no race with the parent's) */
        HANDLE h = (HANDLE)(unsigned long long)hexval(argv[2]);
        DWORD flags = 7, n = 0;
        BOOL g = GetHandleInformation(h, &flags);
        char line[100];
        int k = snprintf(line, sizeof line, "written through the inherited handle (information %d, flags %u)", g, flags);
        return WriteFile(h, line, (DWORD)k, &n, NULL) && n == (DWORD)k ? 4 : 1;
    }
    return 100;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "native")) return child(argc, argv);
    DWORD code;
    PROCESS_INFORMATION pi;
    static char path0[4096];
    GetEnvironmentVariableA("PATH", path0, sizeof path0);

    printf("command lines:\n");
    pi = start("spawn child 2a \"two words\" a\\\\\\\"b \"x\"\"y\" tail\\\\ \"q\\\\\"", 0, NULL, NULL, NULL);
    printf("  exit code %x\n", finish(pi));
    pi = start("spawn.exe child 12345678", 0, NULL, NULL, NULL);
    printf("  exit code %x\n", finish(pi));

    printf("pipes:\n");
    {
        SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, 1 };
        HANDLE in_r, in_w, out_r, out_w;
        BOOL a = CreatePipe(&in_r, &in_w, &sa, 0), b = CreatePipe(&out_r, &out_w, &sa, 0);
        SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOW si;
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        si.flags = STARTF_USESTDHANDLES;
        si.in = in_r; si.out = out_w; si.err = out_w;
        pi = start("spawn echo", 0, NULL, NULL, &si);
        CloseHandle(in_r);
        CloseHandle(out_w);
        DWORD n;
        WriteFile(in_w, "hello pipe", 10, &n, NULL);
        CloseHandle(in_w);
        char buf[512];
        DWORD total = 0, got;
        while (ReadFile(out_r, buf + total, sizeof buf - 1 - total, &got, NULL) && got) total += got;
        DWORD e = GetLastError();
        buf[total] = 0;
        printf("  created %d %d; read until error %u:\n%s", a, b, e, buf);
        CloseHandle(out_r);
        printf("  exit code %x\n", finish(pi));
    }

    printf("environment:\n");
    {
        WCHAR block[64];
        const char *parts[] = { "SPAWNTEST=from the block", "PATH=C:\\Windows" };
        WCHAR *w = block;
        for (int i = 0; i < 2; i++) { widen(parts[i], w); while (*w) w++; w++; }
        *w = 0;
        pi = start("spawn env", CREATE_UNICODE_ENVIRONMENT, block, NULL, NULL);
        finish(pi);
        SetEnvironmentVariableA("SPAWNTEST", "inherited");
        char p[2048];
        DWORD m = GetEnvironmentVariableA("PATH", p, sizeof p);
        int windows_form = m > 3 && p[1] == ':' && p[2] == '\\';
        for (DWORD i = 0; i < m; i++) if (p[i] == '/') windows_form = 0;
        printf("  this PATH in Windows form %d\n", windows_form);
        SetEnvironmentVariableA("PATH", "C:\\Windows;C:\\Program Files");
        pi = start("spawn env", 0, NULL, NULL, NULL);
        finish(pi);
    }

    printf("current directory:\n");
    CreateDirectoryA("sub", NULL);
    pi = start("spawn cwd", 0, NULL, "sub", NULL);
    finish(pi);
    RemoveDirectoryA("sub");

    printf("suspended:\n");
    pi = start("spawn child 0 late", CREATE_SUSPENDED, NULL, NULL, NULL);
    DWORD w1 = WaitForSingleObject(pi.process, 300);
    printf("  waited %u, resumed %u\n", w1, ResumeThread(pi.thread));
    printf("  exit code %x\n", finish(pi));

    printf("terminate:\n");
    pi = start("spawn sleep", 0, NULL, NULL, NULL);
    GetExitCodeProcess(pi.process, &code);
    printf("  running: %u\n", code);
    BOOL t = TerminateProcess(pi.process, 77);
    printf("  terminated %d, exit code %u\n", t, finish(pi));

    printf("job:\n");
    {
        HANDLE job = CreateJobObjectW(NULL, NULL);
        pi = start("spawn sleep", 0, NULL, NULL, NULL);
        BOOL a = AssignProcessToJobObject(job, pi.process);
        BOOL b = TerminateJobObject(job, 5);
        printf("  assigned %d, terminated %d, exit code %u\n", a, b, finish(pi));
        CloseHandle(job);
    }

    printf("two at once:\n");
    {
        PROCESS_INFORMATION p1 = start("spawn child 11 first", 0, NULL, NULL, NULL);
        WaitForSingleObject(p1.process, INFINITE);
        PROCESS_INFORMATION p2 = start("spawn child 22 second", 0, NULL, NULL, NULL);
        HANDLE hs[2] = { p1.process, p2.process };
        DWORD w = WaitForMultipleObjects(2, hs, 1, INFINITE);
        DWORD c1, c2;
        GetExitCodeProcess(p1.process, &c1);
        GetExitCodeProcess(p2.process, &c2);
        printf("  wait all %u, exit codes %x %x\n", w, c1, c2);
        finish(p1);
        finish(p2);
    }

    printf("not there:\n");
    pi = start("no-such-program-here arg", 0, NULL, NULL, NULL);

    printf("inherited handles:\n");
    {
        SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, 1 };
        HANDLE r1, w1, r2, w2;
        CreatePipe(&r1, &w1, &sa, 0);           /* the write end is inherited, the read end is made not inheritable */
        SetHandleInformation(r1, HANDLE_FLAG_INHERIT, 0);
        CreatePipe(&r2, &w2, NULL, 0);          /* neither end is inheritable */
        DWORD f1 = 7, f2 = 7, f3 = 7;
        GetHandleInformation(w1, &f1);
        GetHandleInformation(r1, &f2);
        GetHandleInformation(w2, &f3);
        printf("  flags %u %u %u\n", f1, f2, f3);
        char cmd[64];
        snprintf(cmd, sizeof cmd, "spawn inherit %x", (unsigned)(unsigned long long)w1);
        pi = start(cmd, 0, NULL, NULL, NULL);
        CloseHandle(w1);
        CloseHandle(w2);
        char buf[256];
        DWORD got = 0;
        SetLastError(0);
        BOOL ok = ReadFile(r2, buf, sizeof buf, &got, NULL);
        printf("  the pipe the child did not get: read %d, %u bytes, error %u\n", ok, got, GetLastError());
        DWORD total = 0;
        while (ReadFile(r1, buf + total, sizeof buf - 1 - total, &got, NULL) && got) total += got;
        buf[total] = 0;
        printf("  the pipe the child got: [%s]\n", buf);
        printf("  exit code %x\n", finish(pi));
        CloseHandle(r1);
        CloseHandle(r2);

        /* a handle list: of two inheritable pipe ends only the listed one reaches the child */
        HANDLE r3, w3, r4, w4;
        CreatePipe(&r3, &w3, &sa, 0);
        SetHandleInformation(r3, HANDLE_FLAG_INHERIT, 0);
        CreatePipe(&r4, &w4, &sa, 0);
        SetHandleInformation(r4, HANDLE_FLAG_INHERIT, 0);
        static unsigned long long attrs[64];
        unsigned long long size = 0;
        BOOL i0 = InitializeProcThreadAttributeList(NULL, 1, 0, &size);
        BOOL i1 = size <= sizeof attrs && InitializeProcThreadAttributeList(attrs, 1, 0, &size);
        HANDLE only[1] = { w3 };
        BOOL u = UpdateProcThreadAttribute(attrs, 0, 0x20002, only, sizeof only, NULL, NULL);      /* PROC_THREAD_ATTRIBUTE_HANDLE_LIST */
        struct { STARTUPINFOW si; void *list; } six;
        memset(&six, 0, sizeof six);
        six.si.cb = sizeof six;
        six.list = attrs;
        static WCHAR wcmd2[64];
        snprintf(cmd, sizeof cmd, "spawn inherit %x", (unsigned)(unsigned long long)w3);
        widen(cmd, wcmd2);
        fflush(stdout);
        BOOL c = CreateProcessW(NULL, wcmd2, NULL, NULL, TRUE_ARG, 0x80000, NULL, NULL, &six.si, &pi);       /* EXTENDED_STARTUPINFO_PRESENT */
        CloseHandle(w3);
        CloseHandle(w4);
        printf("  a handle list: %d %d %d, created %d\n", i0, i1, u, c);
        SetLastError(0);
        ok = ReadFile(r4, buf, sizeof buf, &got, NULL);
        printf("  the pipe that was not listed: read %d, %u bytes, error %u\n", ok, got, GetLastError());
        total = 0;
        while (ReadFile(r3, buf + total, sizeof buf - 1 - total, &got, NULL) && got) total += got;
        buf[total] = 0;
        printf("  the listed pipe: [%s]\n", buf);
        printf("  exit code %x\n", finish(pi));
        DeleteProcThreadAttributeList(attrs);
        CloseHandle(r3);
        CloseHandle(r4);
    }

    if (argc > 1) {                             /* "native": a native program of TouhouOS, its output through a pipe */
        printf("native:\n");
        SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, 1 };
        HANDLE out_r, out_w;
        CreatePipe(&out_r, &out_w, &sa, 0);
        STARTUPINFOW si;
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        si.flags = STARTF_USESTDHANDLES;
        si.in = GetStdHandle(STD_INPUT_HANDLE); si.out = out_w; si.err = out_w;
        SetEnvironmentVariableA("SPAWNTEST", "C:\\Users");
        SetEnvironmentVariableA("PATH", path0);
        pi = start("printenv SPAWNTEST PATH", 0, NULL, NULL, &si);
        CloseHandle(out_w);
        char buf[2048];
        DWORD total = 0, got;
        while (ReadFile(out_r, buf + total, sizeof buf - 1 - total, &got, NULL) && got) total += got;
        buf[total] = 0;
        printf("%s", buf);
        printf("  exit code %x\n", finish(pi));
    }
    printf("done\n");
    return 0;
}
