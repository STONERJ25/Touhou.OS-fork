/* W3: the rest of the file and process calls. argv[1] is a directory to make: three files are made in it with CreateFileW, FindFirstFileA/FindNextFileA
 * list "*.txt" (sorted here: the order of a directory is the file system's), FindFirstFileW lists "*", the end is ERROR_NO_MORE_FILES and a pattern without
 * a match ERROR_FILE_NOT_FOUND; the wide attribute, delete and directory calls; a private heap; GetFullPathNameA and GetTempPathA (only their shape: the
 * paths differ between systems); GetStartupInfoA, GetEnvironmentStringsW, GetSystemInfo, GlobalMemoryStatusEx, GetSystemTime and GetLocalTime.
 * The expected output is what this program prints on Windows 11. */
#include "crt.h"

typedef unsigned int DWORD;
typedef void *HANDLE;
typedef int BOOL;
typedef unsigned short WCHAR;
#define IMPORT __declspec(dllimport)
IMPORT HANDLE CreateFileW(const WCHAR *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD attrs, HANDLE tmpl);
IMPORT BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *overlapped);
IMPORT BOOL CloseHandle(HANDLE h);
IMPORT DWORD GetLastError(void);
IMPORT BOOL CreateDirectoryW(const WCHAR *name, void *sa);
IMPORT BOOL RemoveDirectoryW(const WCHAR *name);
IMPORT BOOL DeleteFileW(const WCHAR *name);
IMPORT DWORD GetFileAttributesW(const WCHAR *name);
IMPORT HANDLE FindFirstFileA(const char *pattern, void *fd);
IMPORT BOOL FindNextFileA(HANDLE h, void *fd);
IMPORT HANDLE FindFirstFileW(const WCHAR *pattern, void *fd);
IMPORT BOOL FindNextFileW(HANDLE h, void *fd);
IMPORT BOOL FindClose(HANDLE h);
IMPORT HANDLE HeapCreate(DWORD options, size_t initial, size_t max);
IMPORT void *HeapAlloc(HANDLE heap, DWORD flags, size_t n);
IMPORT void *HeapReAlloc(HANDLE heap, DWORD flags, void *p, size_t n);
IMPORT size_t HeapSize(HANDLE heap, DWORD flags, const void *p);
IMPORT BOOL HeapFree(HANDLE heap, DWORD flags, void *p);
IMPORT BOOL HeapDestroy(HANDLE heap);
IMPORT DWORD GetFullPathNameA(const char *name, DWORD size, char *buf, char **filepart);
IMPORT DWORD GetTempPathA(DWORD size, char *buf);
IMPORT void GetStartupInfoA(void *si);
IMPORT WCHAR *GetEnvironmentStringsW(void);
IMPORT BOOL FreeEnvironmentStringsW(WCHAR *b);
IMPORT void GetSystemInfo(void *si);
IMPORT BOOL GlobalMemoryStatusEx(void *ms);
IMPORT void GetSystemTime(unsigned short *st);
IMPORT void GetLocalTime(unsigned short *st);
IMPORT int MultiByteToWideChar(DWORD cp, DWORD flags, const char *src, int srclen, WCHAR *dst, int dstlen);

static WCHAR *W(const char *s) {
    static WCHAR buf[4][300];
    static int k;
    WCHAR *w = buf[k++ & 3];
    MultiByteToWideChar(65001, 0, s, -1, w, 300);
    return w;
}
static int cmp(const void *a, const void *b) { return strcmp(a, b); }

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const char *dir = argv[1];
    char path[300];
    printf("mkdir: %d\n", CreateDirectoryW(W(dir), NULL));
    const char *names[3] = { "alpha.txt", "Beta.TXT", "gamma.log" };
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        HANDLE h = CreateFileW(W(path), 0x40000000u, 0, NULL, 2, 0x80, NULL);
        DWORD n = 0;
        WriteFile(h, "0123456789", (DWORD)(i + 1) * 3, &n, NULL);
        CloseHandle(h);
    }
    unsigned char fd[320];
    char found[8][64];
    int nf = 0;
    snprintf(path, sizeof path, "%s/*.txt", dir);
    HANDLE f = FindFirstFileA(path, fd);
    if (f != (HANDLE)-1) {
        do snprintf(found[nf++], 64, "%s:%u", (char *)fd + 44, *(DWORD *)(fd + 32)); while (nf < 8 && FindNextFileA(f, fd));
        DWORD e = GetLastError();
        FindClose(f);
        qsort(found, (size_t)nf, 64, cmp);
        printf("*.txt:");
        for (int i = 0; i < nf; i++) printf(" %s", found[i]);
        printf(" (end: error %u)\n", e);
    } else printf("*.txt: FindFirstFileA failed %u\n", GetLastError());
    unsigned char fw[592];
    snprintf(path, sizeof path, "%s/*", dir);
    f = FindFirstFileW(W(path), fw);
    int files = 0, dots = 0;
    if (f != (HANDLE)-1) {
        do {
            WCHAR *nm = (WCHAR *)(fw + 44);
            if (nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0))) dots++; else files++;
        } while (FindNextFileW(f, fw));
        FindClose(f);
    }
    printf("*: %d files (dot entries skipped: %d)\n", files, dots <= 2);
    snprintf(path, sizeof path, "%s/*.none", dir);
    f = FindFirstFileA(path, fd);
    printf("no match: %d error %u\n", f == (HANDLE)-1, GetLastError());
    snprintf(path, sizeof path, "%s/missing/*", dir);
    f = FindFirstFileA(path, fd);
    printf("missing directory: %d error %u\n", f == (HANDLE)-1, GetLastError());
    snprintf(path, sizeof path, "%s/alpha.txt", dir);
    printf("attributes: %x, of the directory %x\n", GetFileAttributesW(W(path)) & 0x30, GetFileAttributesW(W(dir)) & 0x30);
    int del = 0;
    for (int i = 0; i < 3; i++) { snprintf(path, sizeof path, "%s/%s", dir, names[i]); del += DeleteFileW(W(path)); }
    BOOL again = DeleteFileW(W(path));
    printf("deleted %d, again %d error %u\n", del, again, GetLastError());
    printf("rmdir: %d\n", RemoveDirectoryW(W(dir)));

    HANDLE heap = HeapCreate(0, 0, 0);
    char *blocks[100];
    for (int i = 0; i < 100; i++) { blocks[i] = HeapAlloc(heap, 8 /* HEAP_ZERO_MEMORY */, (size_t)(i + 1) * 16); blocks[i][i] = (char)i; }
    int ok = 1;
    for (int i = 0; i < 100; i += 2) ok &= HeapFree(heap, 0, blocks[i]);
    blocks[1] = HeapReAlloc(heap, 0, blocks[1], 4000);
    ok &= blocks[1][1] == 1 && HeapSize(heap, 0, blocks[1]) == 4000 && HeapSize(heap, 0, blocks[3]) == 64;
    printf("private heap: %d, destroy %d\n", ok && heap != NULL, HeapDestroy(heap));

    char full[600], *part = NULL;
    DWORD n = GetFullPathNameA("some-file.txt", sizeof full, full, &part);
    printf("full path: length matches %d, file part [%s]\n", n == strlen(full), part ? part : "(none)");
    n = GetTempPathA(sizeof full, full);
    printf("temp path: ends with a separator %d\n", n > 0 && (full[n - 1] == '\\' || full[n - 1] == '/'));
    unsigned char si[104];
    memset(si, 0xAA, sizeof si);
    GetStartupInfoA(si);
    printf("startup info: cb %u\n", *(DWORD *)si);
    WCHAR *env = GetEnvironmentStringsW();
    int entries = 0, has_eq = 1;
    for (WCHAR *p = env; *p;) {
        int eq = 0;
        while (*p) { if (*p == '=') eq = 1; p++; }
        has_eq &= eq;
        entries++;
        p++;
    }
    printf("environment: some entries %d, each with = %d, free %d\n", entries > 0, has_eq, FreeEnvironmentStringsW(env));
    unsigned char sys[48];
    GetSystemInfo(sys);
    printf("system: architecture %u, page %u, granularity %u, processors %d\n", *(unsigned short *)sys, *(DWORD *)(sys + 4), *(DWORD *)(sys + 40),
           *(DWORD *)(sys + 32) >= 1);
    unsigned char ms[64];
    memset(ms, 0, sizeof ms);
    BOOL bad = GlobalMemoryStatusEx(ms);
    DWORD e = GetLastError();
    *(DWORD *)ms = 64;
    BOOL good = GlobalMemoryStatusEx(ms);
    unsigned long long total = *(unsigned long long *)(ms + 8), avail = *(unsigned long long *)(ms + 16);
    printf("memory: without dwLength %d error %u, with %d, total > 0 %d, available <= total %d\n", bad, e, good, total > 0, avail <= total);
    unsigned short st[8], lt[8];
    GetSystemTime(st);
    GetLocalTime(lt);
    printf("time: plausible %d %d\n", st[0] >= 2024 && st[1] >= 1 && st[1] <= 12 && st[2] <= 6 && st[3] >= 1 && st[3] <= 31 && st[4] < 24 && st[7] < 1000,
           lt[0] >= 2024 && lt[1] >= 1 && lt[1] <= 12 && lt[4] < 24);
    return 0;
}
