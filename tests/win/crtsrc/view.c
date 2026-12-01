/* Phase 2 of docs/UNIFIED_ROOT.md, the part only TouhouOS has: the one tree seen from a Windows program, with files that native programs made. Not compared
 * with Windows (Windows has no such files); the expected lines are the plan's.
 *   view write          writes %USERPROFILE%\x.txt (C:\Users\NAME\x.txt), which the native cat reads as ~/x.txt
 *   view names DIR      lists DIR: names Windows cannot write in the private-use form (U+F000 plus the character, printed as \xNN bytes), dot names hidden;
 *                       then opens each listed name and prints its first line, so the mapped name leads back to the native file
 *   view case DIR       CreateFile("README.TXT") in DIR\one (only readme.TXT), DIR\two (readme.TXT and Readme.txt: no guess) and DIR\three (README.TXT is
 *                       there exactly); attributes, delete and mkdir through a name that differs only in case
 *   view places         C:\Windows, its system32, C:\ProgramData (a file written there), native paths given to Windows calls, the current directory */
#include "crt.h"

typedef unsigned int DWORD;
typedef void *HANDLE;
typedef int BOOL;
#define IMPORT __declspec(dllimport)
IMPORT HANDLE CreateFileA(const char *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD attrs, HANDLE tmpl);
IMPORT BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *overlapped);
IMPORT BOOL ReadFile(HANDLE h, void *buf, DWORD n, DWORD *got, void *overlapped);
IMPORT BOOL CloseHandle(HANDLE h);
IMPORT DWORD GetFileAttributesA(const char *name);
IMPORT BOOL DeleteFileA(const char *name);
IMPORT BOOL CreateDirectoryA(const char *name, void *sa);
IMPORT DWORD GetLastError(void);
IMPORT void SetLastError(DWORD e);
IMPORT HANDLE FindFirstFileA(const char *pattern, void *data);
IMPORT BOOL FindNextFileA(HANDLE h, void *data);
IMPORT BOOL FindClose(HANDLE h);
IMPORT DWORD GetEnvironmentVariableA(const char *name, char *buf, DWORD size);
IMPORT DWORD GetFullPathNameA(const char *name, DWORD size, char *buf, char **filepart);
IMPORT DWORD GetCurrentDirectoryA(DWORD size, char *buf);
IMPORT BOOL SetCurrentDirectoryA(const char *path);
IMPORT DWORD GetModuleFileNameA(HANDLE m, char *buf, DWORD size);

#define INVALID_HANDLE ((HANDLE)(long long)-1)
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define CREATE_ALWAYS 2
#define OPEN_EXISTING 3

/* the first line of a file, or "error N" */
static const char *first_line(const char *name) {
    static char buf[128];
    SetLastError(0);
    HANDLE h = CreateFileA(name, GENERIC_READ, 1, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE) { snprintf(buf, sizeof buf, "error %u", GetLastError()); return buf; }
    DWORD got = 0;
    ReadFile(h, buf, sizeof buf - 1, &got, NULL);
    CloseHandle(h);
    buf[got] = 0;
    for (DWORD i = 0; i < got; i++) if (buf[i] == '\n') { buf[i] = 0; break; }
    return buf;
}

static void put_file(const char *name, const char *text) {
    HANDLE h = CreateFileA(name, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE) { printf("create [%s]: error %u\n", name, GetLastError()); return; }
    DWORD w;
    WriteFile(h, text, (DWORD)strlen(text), &w, NULL);
    CloseHandle(h);
    printf("wrote [%s]\n", name);
}

/* a name with its bytes above 0x7E as \xNN */
static const char *escaped(const char *s) {
    static char out[512];
    size_t o = 0;
    for (; *s && o + 5 < sizeof out; s++) {
        unsigned char c = (unsigned char)*s;
        if (c >= 0x20 && c < 0x7F) out[o++] = (char)c;
        else o += (size_t)snprintf(out + o, sizeof out - o, "\\x%02x", c);
    }
    out[o] = 0;
    return out;
}

static int cmp_names(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int main(int argc, char **argv) {
    char buf[600], path[600];
    if (argc > 1 && !strcmp(argv[1], "write")) {
        GetEnvironmentVariableA("USERPROFILE", buf, sizeof buf);
        snprintf(path, sizeof path, "%s\\x.txt", buf);
        printf("USERPROFILE is under C:\\Users %d\n", !strncmp(buf, "C:\\Users\\", 9));
        put_file(path, "written by a Windows program as C:\\Users\\NAME\\x.txt\n");
        return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "names")) {
        unsigned char fd[320];
        char *names[64];
        DWORD attr[64];
        int n = 0;
        snprintf(path, sizeof path, "%s\\*", argv[2]);
        HANDLE h = FindFirstFileA(path, fd);
        if (h == INVALID_HANDLE) { printf("FindFirstFile: error %u\n", GetLastError()); return 1; }
        do {
            const char *nm = (const char *)fd + 44;
            if (!strcmp(nm, ".") || !strcmp(nm, "..") || n == 64) continue;
            names[n] = malloc(strlen(nm) + 1);
            strcpy(names[n], nm);
            attr[n++] = *(DWORD *)fd;
        } while (FindNextFileA(h, fd));
        FindClose(h);
        for (int i = 0; i < n; i++)                                 /* sorted, with its attributes, for a stable output */
            for (int k = i + 1; k < n; k++)
                if (strcmp(names[k], names[i]) < 0) { char *t = names[i]; names[i] = names[k]; names[k] = t; DWORD a = attr[i]; attr[i] = attr[k]; attr[k] = a; }
        (void)cmp_names;
        for (int i = 0; i < n; i++) {
            snprintf(path, sizeof path, "%s\\%s", argv[2], names[i]);
            printf("[%s] hidden %d, reads [%s]\n", escaped(names[i]), (attr[i] & 2) != 0, first_line(path));
        }
        return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "case")) {
        const char *d = argv[2];
        snprintf(path, sizeof path, "%s\\one\\README.TXT", d);
        printf("one candidate: [%s]\n", first_line(path));
        snprintf(path, sizeof path, "%s\\two\\README.TXT", d);
        printf("two candidates: [%s]\n", first_line(path));
        snprintf(path, sizeof path, "%s\\three\\README.TXT", d);
        printf("an exact one: [%s]\n", first_line(path));
        snprintf(path, sizeof path, "%s\\ONE\\readme.txt", d);
        printf("folded directory and name: [%s]\n", first_line(path));
        snprintf(path, sizeof path, "%s\\two\\Readme.txt", d);
        printf("two candidates, one of them exact: [%s]\n", first_line(path));
        snprintf(path, sizeof path, "%s\\one\\Readme.Txt", d);
        printf("attributes through another case: %x\n", GetFileAttributesA(path));
        snprintf(path, sizeof path, "%s\\Sub-Dir", d);
        SetLastError(0);
        BOOL made = CreateDirectoryA(path, NULL);
        printf("mkdir over sub-dir in another case: %d error %u\n", made, GetLastError());
        snprintf(path, sizeof path, "%s\\one\\README.txt", d);
        BOOL gone = DeleteFileA(path);
        printf("delete through another case: %d, then: [%s]\n", gone, first_line(path));
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "places")) {
        printf("C:\\Windows %x, C:\\Windows\\system32 %x, C:\\WINDOWS\\SYSTEM32 %x, C:\\ProgramData %x\n", GetFileAttributesA("C:\\Windows"),
               GetFileAttributesA("C:\\Windows\\system32"), GetFileAttributesA("C:\\WINDOWS\\SYSTEM32"), GetFileAttributesA("C:\\ProgramData"));
        put_file("C:\\ProgramData\\view-test.txt", "kept in C:\\ProgramData\n");
        GetEnvironmentVariableA("USERPROFILE", buf, sizeof buf);
        char *part;
        GetFullPathNameA("/HumanVillage/reimu/../reimu/./notes.txt", sizeof path, path, &part);
        printf("a native path as a full path: [%s] part [%s]\n", path, part ? part : "(none)");
        snprintf(path, sizeof path, "%s\\AppData", buf);
        BOOL ok = SetCurrentDirectoryA(path);
        DWORD n = GetCurrentDirectoryA(sizeof path, path);
        printf("cd to <profile>\\AppData: %d, current directory [%s] is it %d\n", ok, n ? path + strlen(buf) : "?", n && !strncmp(path, buf, strlen(buf)));
        printf("AppData has Roaming %x and Local\\Temp %x\n", GetFileAttributesA("Roaming"), GetFileAttributesA("Local\\Temp"));
        GetModuleFileNameA(NULL, path, sizeof path);
        printf("the program: [%s]\n", path);
        printf("a native path: [%s]\n", first_line("/ScarletDevilMansion/windows/ProgramData/view-test.txt"));
        return 0;
    }
    printf("usage: view write | names DIR | case DIR | places\n");
    return 2;
}
