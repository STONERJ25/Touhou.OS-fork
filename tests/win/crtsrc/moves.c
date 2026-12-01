/* Phase 2 of docs/UNIFIED_ROOT.md: MoveFile and MoveFileEx, renames that change only the case of a name, and names in another case, compared with Windows 11.
 * Run in an empty directory of its own (argv[1]); it prints what it finds through FindFirstFile after each step. The expected output is what this program
 * prints on Windows 11. */
#include "crt.h"

typedef unsigned int DWORD;
typedef void *HANDLE;
typedef int BOOL;
#define IMPORT __declspec(dllimport)
IMPORT HANDLE CreateFileA(const char *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD attrs, HANDLE tmpl);
IMPORT BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *overlapped);
IMPORT BOOL ReadFile(HANDLE h, void *buf, DWORD n, DWORD *got, void *overlapped);
IMPORT BOOL CloseHandle(HANDLE h);
IMPORT BOOL MoveFileA(const char *from, const char *to);
IMPORT BOOL MoveFileExA(const char *from, const char *to, DWORD flags);
IMPORT BOOL MoveFileW(const unsigned short *from, const unsigned short *to);
IMPORT BOOL CreateDirectoryA(const char *name, void *sa);
IMPORT BOOL SetCurrentDirectoryA(const char *path);
IMPORT DWORD GetLastError(void);
IMPORT void SetLastError(DWORD e);
IMPORT HANDLE FindFirstFileA(const char *pattern, void *data);
IMPORT BOOL FindNextFileA(HANDLE h, void *data);
IMPORT BOOL FindClose(HANDLE h);

#define INVALID_HANDLE ((HANDLE)(long long)-1)
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define CREATE_NEW 1
#define OPEN_EXISTING 3

static void make(const char *name, const char *text) {
    HANDLE h = CreateFileA(name, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
    DWORD w;
    if (h != INVALID_HANDLE) { WriteFile(h, text, (DWORD)strlen(text), &w, NULL); CloseHandle(h); }
}

static const char *content(const char *name) {
    static char b[64];
    HANDLE h = CreateFileA(name, GENERIC_READ, 1, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE) return "(none)";
    DWORD got = 0;
    ReadFile(h, b, sizeof b - 1, &got, NULL);
    CloseHandle(h);
    b[got] = 0;
    return b;
}

/* the names of the current directory, sorted, with the first file's content */
static void listing(const char *what) {
    unsigned char fd[320];
    char names[16][64];
    int n = 0;
    HANDLE h = FindFirstFileA("*", fd);
    if (h != INVALID_HANDLE) {
        do {
            const char *nm = (const char *)fd + 44;
            if (strcmp(nm, ".") && strcmp(nm, "..") && n < 16) { snprintf(names[n], 64, "%s%s", nm, (*(DWORD *)fd & 0x10) ? "/" : ""); n++; }
        } while (FindNextFileA(h, fd));
        FindClose(h);
    }
    for (int i = 0; i < n; i++)
        for (int k = i + 1; k < n; k++)
            if (strcmp(names[k], names[i]) < 0) { char t[64]; strcpy(t, names[i]); strcpy(names[i], names[k]); strcpy(names[k], t); }
    printf("%s:", what);
    for (int i = 0; i < n; i++) printf(" %s", names[i]);
    printf("\n");
}

static void step(const char *what, BOOL ok) {
    DWORD e = GetLastError();
    printf("%s: %d", what, ok);
    if (!ok) printf(" error %u", e);
    printf("\n");
}

int main(int argc, char **argv) {
    if (argc < 2 || !SetCurrentDirectoryA(argv[1])) { printf("usage: moves EMPTY-DIRECTORY\n"); return 2; }
    make("a.txt", "first");
    make("b.txt", "second");
    CreateDirectoryA("sub", NULL);
    listing("start");
    SetLastError(0);
    step("MoveFile a.txt to c.txt", MoveFileA("a.txt", "c.txt"));
    step("MoveFile c.txt onto b.txt", MoveFileA("c.txt", "b.txt"));
    step("MoveFileEx c.txt onto b.txt, replacing", MoveFileExA("c.txt", "b.txt", 1));
    printf("b.txt holds: %s\n", content("b.txt"));
    step("MoveFile b.txt to B.TXT (only the case)", MoveFileA("b.txt", "B.TXT"));
    listing("after the case change");
    step("MoveFile b.txt (another case) into sub as Inner.txt", MoveFileA("b.txt", "SUB\\Inner.txt"));
    listing("top");
    printf("sub\\inner.txt holds: %s\n", content("sub\\inner.txt"));
    step("MoveFile a missing file", MoveFileA("missing.txt", "x.txt"));
    step("MoveFile into a missing directory", MoveFileA("sub\\Inner.txt", "nowhere\\x.txt"));
    step("MoveFile the directory sub to Dir2", MoveFileA("sub", "Dir2"));
    step("MoveFile Dir2 to dir2 (only the case)", MoveFileA("Dir2", "dir2"));
    const unsigned short wfrom[] = { 'd', 'i', 'r', '2', '\\', 'i', 'n', 'n', 'e', 'r', '.', 't', 'x', 't', 0 };
    const unsigned short wto[] = { 'w', 'i', 'd', 'e', '.', 't', 'x', 't', 0 };
    step("MoveFileW dir2\\inner.txt to wide.txt", MoveFileW(wfrom, wto));
    listing("end");
    return 0;
}
