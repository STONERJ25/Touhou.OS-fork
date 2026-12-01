/* Phase 2 of docs/UNIFIED_ROOT.md, the Windows view, the part that can be compared with Windows 11: GetFullPathName's rules (relative, rooted and drive-relative
 * paths, "." and "..", forward slashes, trailing dots and spaces, the reserved device names), the current directory's form, the devices behind NUL, CON and
 * COM9, the environment variables of the profile and of the system and the folders behind them (SHGetKnownFolderPath, SHGetFolderPath), and what C:\ and
 * C:\Users hold. The user's name and the current directory differ between machines, so the program prints them as <profile> and <cwd>. Run from a
 * directory of its own (the test makes one). The expected output is what this program prints on Windows 11. */
#include "crt.h"

typedef unsigned int DWORD;
typedef unsigned short WORD;
typedef unsigned short WCHAR;
typedef void *HANDLE;
typedef int BOOL;
typedef long HRESULT;
#define IMPORT __declspec(dllimport)
typedef struct { DWORD Data1; WORD Data2, Data3; unsigned char Data4[8]; } GUID;

IMPORT DWORD GetCurrentDirectoryA(DWORD size, char *buf);
IMPORT BOOL SetCurrentDirectoryA(const char *path);
IMPORT DWORD GetFullPathNameA(const char *name, DWORD size, char *buf, char **filepart);
IMPORT DWORD GetFullPathNameW(const WCHAR *name, DWORD size, WCHAR *buf, WCHAR **filepart);
IMPORT DWORD GetEnvironmentVariableA(const char *name, char *buf, DWORD size);
IMPORT DWORD GetEnvironmentVariableW(const WCHAR *name, WCHAR *buf, DWORD size);
IMPORT HANDLE CreateFileA(const char *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD attrs, HANDLE tmpl);
IMPORT BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *overlapped);
IMPORT BOOL ReadFile(HANDLE h, void *buf, DWORD n, DWORD *got, void *overlapped);
IMPORT BOOL CloseHandle(HANDLE h);
IMPORT DWORD GetFileType(HANDLE h);
IMPORT DWORD GetFileAttributesA(const char *name);
IMPORT DWORD GetLastError(void);
IMPORT void SetLastError(DWORD e);
IMPORT HANDLE FindFirstFileA(const char *pattern, void *data);
IMPORT BOOL FindNextFileA(HANDLE h, void *data);
IMPORT BOOL FindClose(HANDLE h);
IMPORT DWORD GetTempPathA(DWORD size, char *buf);
IMPORT DWORD GetWindowsDirectoryA(char *buf, DWORD size);
IMPORT DWORD GetSystemDirectoryA(char *buf, DWORD size);
IMPORT HRESULT SHGetKnownFolderPath(const GUID *id, DWORD flags, HANDLE token, WCHAR **path);
IMPORT HRESULT SHGetFolderPathA(void *hwnd, int csidl, HANDLE token, DWORD flags, char *path);
IMPORT void CoTaskMemFree(void *p);

#define INVALID_HANDLE ((HANDLE)(long long)-1)
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define OPEN_EXISTING 3

static char g_cwd[600], g_profile[600];

/* (the mini C runtime has neither strrchr nor strstr) */
static const char *after_last_backslash(const char *s) {
    const char *b = s;
    for (; *s; s++) if (*s == '\\') b = s + 1;
    return b;
}
static int contains(const char *s, const char *w) {
    size_t n = strlen(w);
    for (; *s; s++) if (!strncmp(s, w, n)) return 1;
    return 0;
}

/* s with the current directory and the profile replaced by <cwd> and <profile>, for printing */
static const char *shown(const char *s) {
    static char out[1200];
    size_t c = strlen(g_cwd), p = strlen(g_profile);
    if (c && !strncmp(s, g_cwd, c)) snprintf(out, sizeof out, "<cwd>%s", s + c);
    else if (p && !strncmp(s, g_profile, p)) snprintf(out, sizeof out, "<profile>%s", s + p);
    else snprintf(out, sizeof out, "%s", s);
    return out;
}

static void full(const char *name) {
    char buf[600], *part = NULL;
    DWORD n = GetFullPathNameA(name, sizeof buf, buf, &part);
    if (!n) { printf("full [%s]: 0 error %u\n", name, GetLastError()); return; }
    printf("full [%s]: [%s] length ok %d, part [%s]\n", name, shown(buf), n == strlen(buf), part ? part : "(none)");
}

static void narrow(const WCHAR *w, char *out, size_t n) {
    size_t i = 0;
    for (; w[i] && i + 1 < n; i++) out[i] = w[i] < 0x80 ? (char)w[i] : '?';
    out[i] = 0;
}

static int env_is(const char *name, const char *want) {
    char buf[600];
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof buf);
    return n > 0 && n < sizeof buf && !strcmp(buf, want);
}
static const char *env(const char *name) {
    static char buf[4][600];
    static int k;
    char *b = buf[k++ & 3];
    DWORD n = GetEnvironmentVariableA(name, b, 600);
    if (!n || n >= 600) b[0] = 0;
    return b;
}

static void known(const char *what, const GUID *id, const char *want) {
    WCHAR *p = NULL;
    HRESULT hr = SHGetKnownFolderPath(id, 0, NULL, &p);
    if (hr) { printf("known folder %s: hr %08lx\n", what, (unsigned long)hr); return; }
    char s[600];
    narrow(p, s, sizeof s);
    CoTaskMemFree(p);
    if (want) printf("known folder %s: same as %s %d\n", what, want[0] == '%' ? want : "expected", want[0] == '%' ? !strcmp(s, env(want + 1)) : !strcmp(s, want));
    else printf("known folder %s: under the profile %d\n", what, !strncmp(s, g_profile, strlen(g_profile)) && s[strlen(g_profile)] == '\\');
}

static const GUID FOLDERID_Profile = { 0x5E6C858F, 0x0E22, 0x4760, { 0x9A, 0xFE, 0xEA, 0x33, 0x17, 0xB6, 0x71, 0x73 } };
static const GUID FOLDERID_RoamingAppData = { 0x3EB685DB, 0x65F9, 0x4CF6, { 0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D } };
static const GUID FOLDERID_LocalAppData = { 0xF1B32785, 0x6FBA, 0x4FCF, { 0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91 } };
static const GUID FOLDERID_Desktop = { 0xB4BFCC3A, 0xDB2C, 0x424C, { 0xB0, 0x29, 0x7F, 0xE9, 0x9A, 0x87, 0xC6, 0x41 } };
static const GUID FOLDERID_Documents = { 0xFDD39AD0, 0x238F, 0x46AF, { 0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7 } };
static const GUID FOLDERID_Downloads = { 0x374DE290, 0x123F, 0x4565, { 0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B } };
static const GUID FOLDERID_Windows = { 0xF38BF404, 0x1D43, 0x42F2, { 0x93, 0x05, 0x67, 0xDE, 0x0B, 0x28, 0xFC, 0x23 } };
static const GUID FOLDERID_System = { 0x1AC14E77, 0x02E7, 0x4E5D, { 0xB7, 0x44, 0x2E, 0xB1, 0xAE, 0x51, 0x98, 0xB7 } };
static const GUID FOLDERID_ProgramData = { 0x62AB5D82, 0xFDC1, 0x4DC3, { 0xA9, 0xDD, 0x07, 0x0D, 0x1D, 0x49, 0x5D, 0x97 } };
static const GUID FOLDERID_ProgramFiles = { 0x905E63B6, 0xC1BF, 0x494E, { 0xB2, 0x9C, 0x65, 0xB7, 0x32, 0xD3, 0xD2, 0x1A } };
static const GUID FOLDERID_ProgramFilesX86 = { 0x7C5A40EF, 0xA0FB, 0x4BFC, { 0x87, 0x4A, 0xC0, 0xF2, 0xE0, 0xB9, 0xFA, 0x8E } };
static const GUID FOLDERID_UserProfiles = { 0x0762D272, 0xC50A, 0x4BB0, { 0xA3, 0x82, 0x69, 0x7D, 0xCD, 0x72, 0x9B, 0x80 } };
static const GUID NOT_A_FOLDER = { 0x12345678, 0x1234, 0x1234, { 1, 2, 3, 4, 5, 6, 7, 8 } };

static void csidl(const char *what, int id, const char *want) {
    char s[600];
    HRESULT hr = SHGetFolderPathA(NULL, id, NULL, 0, s);
    if (hr) { printf("csidl %s: hr %08lx\n", what, (unsigned long)hr); return; }
    if (want) printf("csidl %s: same as %s %d\n", what, want, !strcmp(s, env(want + 1)));
    else printf("csidl %s: [%s]\n", what, shown(s));
}

static int lists(const char *pattern, const char *name) {
    unsigned char fd[320];
    HANDLE h = FindFirstFileA(pattern, fd);
    if (h == INVALID_HANDLE) return 0;
    int found = 0;
    do if (!strcmp((char *)fd + 44, name)) found = 1; while (!found && FindNextFileA(h, fd));
    FindClose(h);
    return found;
}

static void device(const char *name, DWORD access) {
    SetLastError(0);
    HANDLE h = CreateFileA(name, access, 3, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE) { printf("open [%s]: fails, error %u\n", name, GetLastError()); return; }
    DWORD type = GetFileType(h);
    if (access & GENERIC_WRITE) {
        DWORD w = 0;
        BOOL ok = WriteFile(h, "hello", 5, &w, NULL);
        printf("open [%s]: type %u, write %d wrote %u\n", name, type, ok, w);
    } else {
        char b[8];
        DWORD got = 7;
        BOOL ok = ReadFile(h, b, sizeof b, &got, NULL);
        printf("open [%s]: type %u, read %d got %u\n", name, type, ok, got);
    }
    CloseHandle(h);
}

int main(int argc, char **argv) {
    DWORD n = GetCurrentDirectoryA(sizeof g_cwd, g_cwd);
    printf("cwd: a drive path %d, length ok %d\n", n > 3 && g_cwd[1] == ':' && g_cwd[2] == '\\', n == strlen(g_cwd));
    GetEnvironmentVariableA("USERPROFILE", g_profile, sizeof g_profile);
    printf("profile: under C:\\Users %d\n", !strncmp(g_profile, "C:\\Users\\", 9));

    /* GetFullPathName */
    const char *names[] = { "a.txt", "sub/x/../y.txt", ".\\a\\.\\b", "\\top\\f.txt", "C:x.txt", "C:", "C:\\", "/forward/slashes", "name. ", "dir.\\file.",
                            "a..b", "x \\", "three...", "..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..\\..",
                            "nul", "NUL.txt", "con", "C:\\dir\\aux", "COM1", "lpt9.log",
                            "CONIN$", "CONOUT$", "dir\\", "C:\\Windows\\..\\Users\\.", "c:\\lower\\case", NULL };
    for (int i = 0; names[i]; i++) full(names[i]);
    {
        char small[4], *part;
        SetLastError(0);
        DWORD need = GetFullPathNameA("a.txt", sizeof small, small, &part);
        char big[600];
        DWORD have = GetFullPathNameA("a.txt", sizeof big, big, &part);
        printf("full path too small: needs %d more than its length\n", (int)(need - have));
        WCHAR w[600], *wp = NULL;
        const WCHAR wname[] = { 'w', 'i', 'd', 'e', '\\', '.', '.', '\\', 'f', '.', 't', 'x', 't', 0 };
        DWORD wn = GetFullPathNameW(wname, 600, w, &wp);
        char ws[600], wps[600];
        narrow(w, ws, sizeof ws);
        narrow(wp ? wp : (const WCHAR *)L"", wps, sizeof wps);
        printf("full path wide: [%s] length ok %d, part [%s]\n", shown(ws), wn == strlen(ws), wps);
    }

    /* the devices */
    device("nul", GENERIC_WRITE);
    device("NUL", GENERIC_READ);
    device("C:\\no\\such\\dir\\nul", GENERIC_WRITE);
    device("nul.txt", GENERIC_WRITE);
    device("CONOUT$", GENERIC_WRITE | GENERIC_READ);
    device("COM9", GENERIC_READ);
    device("LPT8", GENERIC_WRITE);
    printf("attributes of nul: %x\n", GetFileAttributesA("nul"));

    /* the environment and the folders behind it */
    char p[600];
    snprintf(p, sizeof p, "%s\\AppData\\Roaming", g_profile);
    printf("APPDATA is <profile>\\AppData\\Roaming %d\n", env_is("APPDATA", p));
    snprintf(p, sizeof p, "%s\\AppData\\Local", g_profile);
    printf("LOCALAPPDATA is <profile>\\AppData\\Local %d\n", env_is("LOCALAPPDATA", p));
    snprintf(p, sizeof p, "%s\\Temp", env("LOCALAPPDATA"));
    printf("TEMP is <LOCALAPPDATA>\\Temp %d, TMP the same %d, temp (any case) the same %d\n", env_is("TEMP", p), env_is("TMP", p), env_is("temp", p));
    printf("PROGRAMDATA %s, ALLUSERSPROFILE %s\n", env("PROGRAMDATA"), env("ALLUSERSPROFILE"));
    printf("SystemDrive %s, SystemRoot %s, windir %s\n", env("SystemDrive"), env("SystemRoot"), env("windir"));
    printf("ProgramFiles %s, ProgramFiles(x86) %s, ProgramW6432 %s\n", env("ProgramFiles"), env("ProgramFiles(x86)"), env("ProgramW6432"));
    printf("HOMEDRIVE %s, HOMEPATH is the profile's %d, USERNAME is the profile's %d\n", env("HOMEDRIVE"), !strcmp(env("HOMEPATH"), g_profile + 2),
           !strcmp(env("USERNAME"), after_last_backslash(g_profile)));
    printf("OS %s, PATHEXT has .EXE %d\n", env("OS"), contains(env("PATHEXT"), ".EXE"));
    {
        const WCHAR wn[] = { 'u', 's', 'e', 'r', 'p', 'r', 'o', 'f', 'i', 'l', 'e', 0 };
        WCHAR w[600];
        char s[600];
        DWORD k = GetEnvironmentVariableW(wn, w, 600);
        narrow(w, s, sizeof s);
        printf("GetEnvironmentVariableW(userprofile): same %d, length ok %d\n", !strcmp(s, g_profile), k == strlen(s));
    }
    GetTempPathA(sizeof p, p);
    printf("GetTempPath: [%s] is TEMP with a backslash %d\n", shown(p), !strncmp(p, env("TEMP"), strlen(env("TEMP"))) && p[strlen(env("TEMP"))] == '\\');
    GetWindowsDirectoryA(p, sizeof p);
    printf("GetWindowsDirectory: [%s]\n", p);
    GetSystemDirectoryA(p, sizeof p);
    printf("GetSystemDirectory: [%s]\n", p);

    known("Profile", &FOLDERID_Profile, "%USERPROFILE");
    known("RoamingAppData", &FOLDERID_RoamingAppData, "%APPDATA");
    known("LocalAppData", &FOLDERID_LocalAppData, "%LOCALAPPDATA");
    known("ProgramData", &FOLDERID_ProgramData, "%PROGRAMDATA");
    known("Windows", &FOLDERID_Windows, "%SystemRoot");
    known("System", &FOLDERID_System, "C:\\Windows\\system32");
    known("ProgramFiles", &FOLDERID_ProgramFiles, "%ProgramFiles");
    known("ProgramFilesX86", &FOLDERID_ProgramFilesX86, "%ProgramFiles(x86)");
    known("UserProfiles", &FOLDERID_UserProfiles, "C:\\Users");
    known("Desktop", &FOLDERID_Desktop, NULL);
    known("Documents", &FOLDERID_Documents, NULL);
    known("Downloads", &FOLDERID_Downloads, NULL);
    known("not a folder", &NOT_A_FOLDER, NULL);
    csidl("APPDATA", 0x1A, "%APPDATA");
    csidl("LOCAL_APPDATA", 0x1C, "%LOCALAPPDATA");
    csidl("PROFILE", 0x28, "%USERPROFILE");
    csidl("COMMON_APPDATA", 0x23, "%PROGRAMDATA");
    csidl("WINDOWS", 0x24, "%SystemRoot");
    csidl("PROGRAM_FILES", 0x26, "%ProgramFiles");
    csidl("SYSTEM", 0x25, NULL);
    csidl("not a folder", 0x7F, NULL);

    /* what C:\ and C:\Users hold */
    printf("C:\\ lists Users %d, Windows %d, ProgramData %d, Program Files %d, Program Files (x86) %d\n", lists("C:\\*", "Users"), lists("C:\\*", "Windows"),
           lists("C:\\*", "ProgramData"), lists("C:\\*", "Program Files"), lists("C:\\*", "Program Files (x86)"));
    printf("C:\\Users lists the profile %d\n", lists("C:\\Users\\*", after_last_backslash(g_profile)));
    printf("the profile is a directory %d, C:\\Windows %d, C:\\Users %d\n", (GetFileAttributesA(g_profile) & 0x10) != 0, (GetFileAttributesA("C:\\Windows") & 0x10) != 0,
           (GetFileAttributesA("c:\\users") & 0x10) != 0);
    int ok = SetCurrentDirectoryA(g_profile);
    int same = GetCurrentDirectoryA(sizeof p, p) && !strcmp(p, g_profile);
    printf("SetCurrentDirectory to the profile %d, then GetCurrentDirectory is it %d\n", ok, same);
    ok = SetCurrentDirectoryA("C:\\no\\such\\place");
    printf("SetCurrentDirectory to a missing one: %d error %u\n", ok, GetLastError());
    return 0;
}
