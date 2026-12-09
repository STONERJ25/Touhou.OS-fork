/* The Windows view of the one tree (docs/UNIFIED_ROOT.md, phase 2; docs/WINDOWS.md, "Phase 2: the Windows view"). Drive C: is the system's own "/", with a
 * small table of redirections at its top: C:\Users is /HumanVillage, C:\Windows is /ScarletDevilMansion/windows, C:\ProgramData is its ProgramData, and
 * C:\Program Files and C:\Program Files (x86) are /opt/program-files and /opt/program-files-x86. Everything else is the native path with backslashes
 * (C:\tmp\x is /tmp/x), so a native path handed to a Windows program (/HumanVillage/reimu/x.txt) still names the same file through it.
 *
 * Written from Microsoft Learn's "Naming Files, Paths, and Namespaces" and "File path formats on Windows systems" (drive-absolute, drive-relative, rooted and
 * relative paths, "." and "..", separators, the device namespace \\.\ and \\?\, the reserved names, trailing periods and spaces), the reference pages of
 * GetFullPathName, SHGetKnownFolderPath (KNOWNFOLDERID), SHGetFolderPath (CSIDL), GetWindowsDirectory and GetSystemDirectory, "Recognized environment
 * variables", and what Windows 11 prints for tests/win/crtsrc/paths.c on this PC: only a bare reserved name is a device there (`nul` is \\.\nul, `NUL.txt`
 * and `C:\dir\aux` are ordinary names), a drive letter keeps its case, the system directory is spelt `system32`. No other implementation was looked at.
 *
 * A name Windows cannot write (one with a control character or one of " * : < > ? \ |, or with a trailing dot or space), which a Linux or a native program
 * may well have made, is shown with each such character moved into the private-use area at U+F000 plus the character, and a name with such a character
 * is turned back on the way in. Names that begin with a dot are hidden. Contents are never translated (rule 6). */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include "winrun.h"

#define WINAPI_ __attribute__((ms_abi))
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_INVALID_PARAMETER 87
#define ERROR_INVALID_NAME 123
#define ERROR_FILENAME_EXCED_RANGE 206
#define WPATH 1024                              /* winrun's limit for one path, Windows or native */

static const struct { const char *win, *native; } g_redirect[] = {
    { "Users", "/HumanVillage" },
    { "Windows", "/ScarletDevilMansion/windows" },
    { "ProgramData", "/ScarletDevilMansion/windows/ProgramData" },
    { "Program Files", "/opt/program-files" },
    { "Program Files (x86)", "/opt/program-files-x86" },
};
#define NREDIRECT ((int)(sizeof g_redirect / sizeof g_redirect[0]))
int win_redirects(void) { return NREDIRECT; }
const char *win_redirect(int i, const char **native) { *native = g_redirect[i].native; return g_redirect[i].win; }

/* ------------------------------------------------------------------ names: the private-use mapping */

static int unwritable(unsigned char c) { return (c >= 1 && c < 0x20) || (c && strchr("\"*:<>?\\|", c)); }
static int trailing_kind(unsigned char c) { return c == '.' || c == ' '; }

/* one native name as a Windows program sees it (UTF-8); 1 when it is hidden (it begins with a dot) */
int win_name_of(const char *name, char *out, size_t n) {
    size_t o = 0, len = strlen(name);
    int special = !strcmp(name, ".") || !strcmp(name, "..");
    for (size_t i = 0; i < len && o + 4 < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!special && (unwritable(c) || (i == len - 1 && trailing_kind(c)))) {         /* U+F000 + c, in UTF-8 */
            out[o++] = (char)0xEF;
            out[o++] = (char)(0x80 | c >> 6);
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else out[o++] = (char)c;
    }
    out[o] = 0;
    return name[0] == '.' && !special;
}

/* one Windows name back to the native one: U+F000 + c of the mapped characters becomes c */
static void native_name_of(const char *w, char *out, size_t n) {
    size_t o = 0;
    for (size_t i = 0; w[i] && o + 1 < n;) {
        unsigned char a = (unsigned char)w[i], b = (unsigned char)w[i + 1];
        if (a == 0xEF && (b == 0x80 || b == 0x81) && ((unsigned char)w[i + 2] & 0xC0) == 0x80) {
            unsigned c = (unsigned)(b & 1) << 6 | ((unsigned char)w[i + 2] & 0x3F);
            if (unwritable((unsigned char)c) || trailing_kind((unsigned char)c)) { out[o++] = (char)c; i += 3; continue; }
        }
        out[o++] = w[i++];
    }
    out[o] = 0;
}

/* ------------------------------------------------------------------ devices */

/* a reserved device name (compared without case): CON, PRN, AUX, NUL, COM1-9, LPT1-9, CONIN$, CONOUT$ */
static int device_of(const char *s) {
    if (!strcasecmp(s, "NUL")) return WDEV_NUL;
    if (!strcasecmp(s, "CON")) return WDEV_CON;
    if (!strcasecmp(s, "CONIN$")) return WDEV_CONIN;
    if (!strcasecmp(s, "CONOUT$")) return WDEV_CONOUT;
    if (!strcasecmp(s, "PRN") || !strcasecmp(s, "AUX")) return WDEV_OTHER;
    if ((!strncasecmp(s, "COM", 3) || !strncasecmp(s, "LPT", 3)) && s[3] >= '1' && s[3] <= '9' && !s[4]) return WDEV_OTHER;
    return WDEV_NONE;
}

/* ------------------------------------------------------------------ the current directory */

/* the native current directory as a Windows path */
static void win_cwd(char *out, size_t n) {
    char c[WPATH];
    if (!getcwd(c, sizeof c)) snprintf(c, sizeof c, "/");
    native_to_win(c, out, n);
}

/* ------------------------------------------------------------------ GetFullPathName's rules */

/* The Windows full path of a Windows path (no file is looked at): 0 and out (with *part at its last component, or NULL when it ends with a separator or
 * is a device), or a Windows error. *dev says when the path is a device (\\.\NAME). The path is made absolute against the current directory (a rooted path
 * against the drive, C: or a drive-relative C:name against the current directory, another drive's against that drive's root), slashes become backslashes,
 * runs of separators fold, "." goes, ".." takes the component before it (never past the root), a component that ends in one period loses it, and the last
 * component loses its trailing periods and spaces unless the path ends with a separator. */
uint32_t win_full_path(const char *in, char *out, size_t n, char **part, int *dev) {
    char s[WPATH], cwd[WPATH];
    *dev = WDEV_NONE;
    if (part) *part = NULL;
    if (!in || !*in) return ERROR_INVALID_NAME;
    if (strlen(in) >= sizeof s) return ERROR_FILENAME_EXCED_RANGE;
    for (size_t i = 0;; i++) { s[i] = in[i] == '/' ? '\\' : in[i]; if (!in[i]) break; }
    const char *p = s;
    if (p[0] == '\\' && p[1] == '\\' && (p[2] == '.' || p[2] == '?') && p[3] == '\\') {        /* \\.\NAME, \\?\C:\... */
        p += 4;
        if ((*dev = device_of(p))) { snprintf(out, n, "\\\\.\\%s", p); return 0; }
        if (!(p[0] && p[1] == ':')) return ERROR_PATH_NOT_FOUND;
    } else if (p[0] == '\\' && p[1] == '\\') return ERROR_PATH_NOT_FOUND;                      /* \\server\share: no network names */
    else if (!strchr(p, '\\') && !(p[0] && p[1] == ':') && (*dev = device_of(p))) {          /* a bare reserved name is the device */
        snprintf(out, n, "\\\\.\\%s", p);
        return 0;
    }
    char whole[2 * WPATH];
    char drive = 'C';
    if (((p[0] | 32) >= 'a' && (p[0] | 32) <= 'z') && p[1] == ':') {
        drive = p[0];
        if (p[2] == '\\') snprintf(whole, sizeof whole, "%s", p);
        else if ((p[0] | 32) == 'c') { win_cwd(cwd, sizeof cwd); snprintf(whole, sizeof whole, "%s%s%s", cwd, p[2] ? "\\" : "", p + 2); }   /* C: alone is the current directory */
        else snprintf(whole, sizeof whole, "%c:\\%s", p[0], p + 2);
    } else if (p[0] == '\\') snprintf(whole, sizeof whole, "C:%s", p);
    else { win_cwd(cwd, sizeof cwd); snprintf(whole, sizeof whole, "%s\\%s", cwd, p); }
    if (whole[1] == ':' && whole[0] != drive && (whole[0] | 32) == (drive | 32)) whole[0] = drive;       /* the letter as the caller wrote it */
    size_t wl = strlen(whole);
    int trailing_sep = wl > 3 && whole[wl - 1] == '\\';

    /* the components after "X:\" */
    char *seg[256];
    int ns = 0;
    for (char *q = whole + 3; *q;) {
        while (*q == '\\') q++;
        if (!*q) break;
        char *e = q;
        while (*e && *e != '\\') e++;
        char save = *e;
        *e = 0;
        if (!strcmp(q, ".")) {}
        else if (!strcmp(q, "..")) { if (ns) ns--; }
        else {
            size_t l = strlen(q);
            if (l > 1 && q[l - 1] == '.' && q[l - 2] != '.') q[l - 1] = 0;                   /* one period at the end goes */
            if (ns == 256) return ERROR_FILENAME_EXCED_RANGE;
            seg[ns++] = q;
        }
        if (!save) break;
        q = e + 1;
    }
    if (ns && !trailing_sep) {                                                                     /* the last one's trailing periods and spaces */
        char *l = seg[ns - 1];
        size_t k = strlen(l);
        while (k && (l[k - 1] == '.' || l[k - 1] == ' ')) l[--k] = 0;
        if (!k) ns--;
    }
    char res[2 * WPATH];
    size_t o = (size_t)snprintf(res, sizeof res, "%c:\\", whole[0]);
    for (int i = 0; i < ns && o < sizeof res; i++) o += (size_t)snprintf(res + o, sizeof res - o, "%s%s", i ? "\\" : "", seg[i]);
    if (ns && trailing_sep && o + 1 < sizeof res) { res[o++] = '\\'; res[o] = 0; }
    if (o >= sizeof res || o >= WPATH) return ERROR_FILENAME_EXCED_RANGE;
    snprintf(out, n, "%s", res);
    if (part && ns && !trailing_sep && strlen(res) < n) {
        char *b = strrchr(out, '\\');
        *part = b ? b + 1 : NULL;
    }
    return 0;
}

/* ------------------------------------------------------------------ Windows path <-> native path */

/* A Windows path (UTF-8) to the native path it names: 0, or a Windows error. *dev says that it is a device instead (out is then the device's name). */
uint32_t win_to_native(const char *win, char *out, size_t n, int *dev) {
    char full[WPATH];
    uint32_t e = win_full_path(win, full, sizeof full, NULL, dev);
    if (e) return e;
    if (*dev) { snprintf(out, n, "%s", full + 4); return 0; }
    if ((full[0] | 32) != 'c') return ERROR_PATH_NOT_FOUND;                                        /* the one drive there is */
    char res[WPATH], name[WPATH];
    size_t o = 0;
    res[0] = 0;
    char *q = full + 3;
    int first = 1;
    while (*q) {
        char *e2 = strchr(q, '\\');
        if (e2) *e2 = 0;
        const char *native = NULL;
        if (first)
            for (int i = 0; i < NREDIRECT && !native; i++) if (!strcasecmp(q, g_redirect[i].win)) native = g_redirect[i].native;
        if (native) o += (size_t)snprintf(res + o, sizeof res - o, "%s", native);
        else {
            native_name_of(q, name, sizeof name);
            o += (size_t)snprintf(res + o, sizeof res - o, "/%s", name);
        }
        if (o >= sizeof res) return ERROR_FILENAME_EXCED_RANGE;
        first = 0;
        if (!e2) break;
        q = e2 + 1;
    }
    if (!o) snprintf(res, sizeof res, "/");
    if (strlen(res) >= n) return ERROR_FILENAME_EXCED_RANGE;
    snprintf(out, n, "%s", res);
    return 0;
}

/* A native path as a Windows full path: a relative one against the current directory, the redirections read backwards (the longest native prefix wins), every
 * name through the private-use mapping. */
void native_to_win(const char *native, char *out, size_t n) {
    char abs[WPATH];
    if (native[0] == '/') snprintf(abs, sizeof abs, "%s", native);
    else {
        char c[WPATH];
        if (!getcwd(c, sizeof c)) snprintf(c, sizeof c, "/");
        snprintf(abs, sizeof abs, "%s%s%s", c, strcmp(c, "/") ? "/" : "", native);
    }
    const char *rest = abs;
    const char *prefix = "";
    size_t best = 0;
    for (int i = 0; i < NREDIRECT; i++) {
        size_t l = strlen(g_redirect[i].native);
        if (l > best && !strncmp(abs, g_redirect[i].native, l) && (abs[l] == '/' || !abs[l])) { best = l; prefix = g_redirect[i].win; rest = abs + l; }
    }
    size_t o = (size_t)snprintf(out, n, "C:\\%s", prefix);
    char name[WPATH];
    for (const char *q = rest; *q && o < n;) {
        while (*q == '/') q++;
        if (!*q) break;
        const char *e = strchr(q, '/');
        size_t l = e ? (size_t)(e - q) : strlen(q);
        char one[WPATH];
        snprintf(one, sizeof one, "%.*s", (int)l, q);
        win_name_of(one, name, sizeof name);
        o += (size_t)snprintf(out + o, o < n ? n - o : 0, "%s%s", o > 3 ? "\\" : "", name);
        q += l;
    }
}

/* ENOENT from a native call on path: the directory part is missing (ERROR_PATH_NOT_FOUND) or only the last name (ERROR_FILE_NOT_FOUND), as Windows tells them apart */
uint32_t win_enoent(const char *native) {
    char d[WPATH];
    snprintf(d, sizeof d, "%s", native);
    char *s = strrchr(d, '/');
    if (!s) return ERROR_FILE_NOT_FOUND;
    if (s == d) s[1] = 0; else *s = 0;
    struct stat st;
    return stat(d, &st) == 0 && S_ISDIR(st.st_mode) ? ERROR_FILE_NOT_FOUND : ERROR_PATH_NOT_FOUND;
}

/* ------------------------------------------------------------------ the profile, its variables and the known folders */

static char g_profile[WPATH] = "C:\\";               /* C:\Users\NAME for a home in /HumanVillage */
static char g_user[128] = "user";
const char *win_profile(void) { return g_profile; }

static void mkdirs(const char *native) {
    char p[WPATH];
    snprintf(p, sizeof p, "%s", native);
    for (char *q = p + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(p, 0755); *q = '/'; }
    mkdir(p, 0755);
}

/* windows-proc: the environment in Windows form. A list variable (a name that ends in PATH: PATH, MANPATH, PYTHONPATH..., but not HOMEPATH) whose elements
 * are absolute native paths becomes their Windows forms joined by ';'; any other variable whose value is the absolute native path of something that exists
 * becomes that path's Windows form (HOME, PWD, SHELL...). Both return a malloc'd new value, or NULL to keep the old one. native_env_value goes back, for a
 * native program that a Windows program starts (proc.c): a list name with ';' or a drive letter in it, or a value that is a Windows absolute path. */
static int list_name(const char *name, size_t len) {
    return len >= 4 && !strncasecmp(name + len - 4, "PATH", 4) && !(len == 8 && !strncasecmp(name, "HOMEPATH", 8));
}
static int win_abs(const char *v) {
    return (((v[0] | 32) >= 'a' && (v[0] | 32) <= 'z' && v[1] == ':' && (v[2] == '\\' || v[2] == '/'))) || (v[0] == '\\' && v[1] != '\\');
}
char *win_env_value(const char *name, size_t nlen, const char *value) {
    char w[WPATH];
    struct stat st;
    if (list_name(name, nlen) && value[0] == '/') {
        size_t cap = strlen(value) * 4 + 64, o = 0;
        char *out = malloc(cap);
        if (!out) return NULL;
        out[0] = 0;
        for (const char *p = value; ; ) {
            const char *e = strchr(p, ':');
            size_t l = e ? (size_t)(e - p) : strlen(p);
            char one[WPATH];
            snprintf(one, sizeof one, "%.*s", (int)(l < sizeof one ? l : sizeof one - 1), p);
            if (one[0] == '/') native_to_win(one, w, sizeof w);
            else snprintf(w, sizeof w, "%s", one);
            if (o + strlen(w) + 2 > cap) break;
            o += (size_t)snprintf(out + o, cap - o, "%s%s", o ? ";" : "", w);
            if (!e) break;
            p = e + 1;
        }
        return out;
    }
    if (value[0] == '/' && !strchr(value, ':') && stat(value, &st) == 0) {
        native_to_win(value, w, sizeof w);
        return strdup(w);
    }
    return NULL;
}
char *native_env_value(const char *name, size_t nlen, const char *value) {
    char n1[WPATH];
    int dev = 0;
    if (list_name(name, nlen) && (strchr(value, ';') || win_abs(value))) {
        size_t cap = strlen(value) * 2 + WPATH, o = 0;
        char *out = malloc(cap);
        if (!out) return NULL;
        out[0] = 0;
        for (const char *p = value; ; ) {
            const char *e = strchr(p, ';');
            size_t l = e ? (size_t)(e - p) : strlen(p);
            char one[WPATH];
            snprintf(one, sizeof one, "%.*s", (int)(l < sizeof one ? l : sizeof one - 1), p);
            const char *keep = one;
            if (one[0] && win_abs(one) && !win_to_native(one, n1, sizeof n1, &dev) && !dev) keep = n1;
            if (o + strlen(keep) + 2 > cap) break;
            if (one[0]) o += (size_t)snprintf(out + o, cap - o, "%s%s", o ? ":" : "", keep);
            if (!e) break;
            p = e + 1;
        }
        return out;
    }
    if (win_abs(value) && !strchr(value, ';') && !win_to_native(value, n1, sizeof n1, &dev) && !dev) return strdup(n1);
    return NULL;
}
static void env_to_windows(void) {
    size_t n = 0;
    for (char **e = environ; *e; e++) n++;
    char **copy = calloc(n + 1, sizeof(char *));
    if (!copy) return;
    for (size_t i = 0; i < n; i++) copy[i] = strdup(environ[i]);         /* setenv changes environ: walk a copy */
    for (size_t i = 0; i < n; i++) {
        char *eq = copy[i] ? strchr(copy[i] + 1, '=') : NULL;
        if (!eq) { free(copy[i]); continue; }
        *eq = 0;
        char *v = win_env_value(copy[i], strlen(copy[i]), eq + 1);
        if (v) { setenv(copy[i], v, 1); free(v); }
        free(copy[i]);
    }
    free(copy);
}

/* A program that CreateProcess started (winrun --cmdline, proc.c) keeps the variables its parent gave it; the first winrun sets them. */
int winrun_child;
static void put(const char *name, const char *value) {
    if (winrun_child && getenv(name)) return;
    setenv(name, value, 1);
}

/* The variables a Windows program expects, set in winrun's own environment (GetEnvironmentVariable and GetEnvironmentStrings read it), and the profile's
 * AppData folders, made when the home is there and ours to write. windows-proc: then the native paths in the others in Windows form. */
void winrun_paths_init(void) {
    const char *home = getenv("HOME");
    struct passwd *pw = getpwuid(getuid());
    if ((!home || home[0] != '/') && pw && pw->pw_dir) home = pw->pw_dir;
    if (!home || home[0] != '/') home = "/";
    const char *user = getenv("USER");
    if (!user || !*user) user = getenv("LOGNAME");
    if ((!user || !*user) && pw) user = pw->pw_name;
    if (user && *user) snprintf(g_user, sizeof g_user, "%s", user);
    native_to_win(home, g_profile, sizeof g_profile);
    struct stat st;
    if (strcmp(home, "/") && stat(home, &st) == 0 && S_ISDIR(st.st_mode) && access(home, W_OK) == 0) {
        char p[WPATH];
        snprintf(p, sizeof p, "%s/AppData/Roaming", home);
        mkdirs(p);
        snprintf(p, sizeof p, "%s/AppData/Local/Temp", home);
        mkdirs(p);
    }
    char v[2 * WPATH], host[64] = "GENSOKYO";
    int fd = open("/etc/hostname", O_RDONLY);
    if (fd >= 0) {
        long r = read(fd, host, sizeof host - 1);
        close(fd);
        host[r > 0 ? r : 0] = 0;
        for (char *q = host; *q; q++) { if (*q == '\n') { *q = 0; break; } if (*q >= 'a' && *q <= 'z') *q -= 32; }
        if (!host[0]) snprintf(host, sizeof host, "GENSOKYO");
    }
    put("USERPROFILE", g_profile);
    snprintf(v, sizeof v, "%s\\AppData\\Roaming", g_profile); put("APPDATA", v);
    snprintf(v, sizeof v, "%s\\AppData\\Local", g_profile); put("LOCALAPPDATA", v);
    snprintf(v, sizeof v, "%s\\AppData\\Local\\Temp", g_profile); put("TEMP", v); put("TMP", v);
    put("HOMEDRIVE", "C:");
    put("HOMEPATH", g_profile + 2);
    put("USERNAME", g_user);
    put("PROGRAMDATA", "C:\\ProgramData");
    put("ALLUSERSPROFILE", "C:\\ProgramData");
    put("PUBLIC", "C:\\Users\\Public");
    put("SystemDrive", "C:");
    put("SystemRoot", "C:\\Windows");
    put("windir", "C:\\Windows");
    put("ProgramFiles", "C:\\Program Files");
    put("ProgramFiles(x86)", "C:\\Program Files (x86)");
    put("ProgramW6432", "C:\\Program Files");
    put("CommonProgramFiles", "C:\\Program Files\\Common Files");
    put("OS", "Windows_NT");
    put("PATHEXT", ".COM;.EXE;.BAT;.CMD");
    put("COMPUTERNAME", host);
    put("PROCESSOR_ARCHITECTURE", "AMD64");
    put("NUMBER_OF_PROCESSORS", "1");
    env_to_windows();
}

/* The known folders (KNOWNFOLDERID, from KnownFolders.h's values as Microsoft Learn lists them) and their CSIDL numbers (-1: none): rel is a folder of the
 * profile, or an absolute Windows path. */
typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } Guid;
static const struct { Guid id; int csidl; const char *where; int in_profile; } g_known[] = {
    { { 0x5E6C858F, 0x0E22, 0x4760, { 0x9A, 0xFE, 0xEA, 0x33, 0x17, 0xB6, 0x71, 0x73 } }, 0x28, "", 1 },                  /* Profile */
    { { 0x3EB685DB, 0x65F9, 0x4CF6, { 0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D } }, 0x1A, "AppData\\Roaming", 1 },   /* RoamingAppData */
    { { 0xF1B32785, 0x6FBA, 0x4FCF, { 0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91 } }, 0x1C, "AppData\\Local", 1 },     /* LocalAppData */
    { { 0xA520A1A4, 0x1780, 0x4FF6, { 0xBD, 0x18, 0x16, 0x73, 0x43, 0xC5, 0xAF, 0x16 } }, -1, "AppData\\LocalLow", 1 },    /* LocalAppDataLow */
    { { 0xB4BFCC3A, 0xDB2C, 0x424C, { 0xB0, 0x29, 0x7F, 0xE9, 0x9A, 0x87, 0xC6, 0x41 } }, 0x10, "Desktop", 1 },            /* Desktop */
    { { 0xFDD39AD0, 0x238F, 0x46AF, { 0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7 } }, 0x05, "Documents", 1 },          /* Documents */
    { { 0x374DE290, 0x123F, 0x4565, { 0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B } }, -1, "Downloads", 1 },           /* Downloads */
    { { 0x33E28130, 0x4E1E, 0x4676, { 0x83, 0x5A, 0x98, 0x39, 0x5C, 0x3B, 0xC3, 0xBB } }, 0x27, "Pictures", 1 },           /* Pictures */
    { { 0x4BD8D571, 0x6D19, 0x48D3, { 0xBE, 0x97, 0x42, 0x22, 0x20, 0x08, 0x0E, 0x43 } }, 0x0D, "Music", 1 },              /* Music */
    { { 0x18989B1D, 0x99B5, 0x455B, { 0x84, 0x1C, 0xAB, 0x7C, 0x74, 0xE4, 0xDD, 0xFC } }, 0x0E, "Videos", 1 },             /* Videos */
    { { 0x62AB5D82, 0xFDC1, 0x4DC3, { 0xA9, 0xDD, 0x07, 0x0D, 0x1D, 0x49, 0x5D, 0x97 } }, 0x23, "C:\\ProgramData", 0 },    /* ProgramData */
    { { 0xF38BF404, 0x1D43, 0x42F2, { 0x93, 0x05, 0x67, 0xDE, 0x0B, 0x28, 0xFC, 0x23 } }, 0x24, "C:\\Windows", 0 },        /* Windows */
    { { 0x1AC14E77, 0x02E7, 0x4E5D, { 0xB7, 0x44, 0x2E, 0xB1, 0xAE, 0x51, 0x98, 0xB7 } }, 0x25, "C:\\Windows\\system32", 0 }, /* System */
    { { 0x905E63B6, 0xC1BF, 0x494E, { 0xB2, 0x9C, 0x65, 0xB7, 0x32, 0xD3, 0xD2, 0x1A } }, 0x26, "C:\\Program Files", 0 },  /* ProgramFiles */
    { { 0x7C5A40EF, 0xA0FB, 0x4BFC, { 0x87, 0x4A, 0xC0, 0xF2, 0xE0, 0xB9, 0xFA, 0x8E } }, 0x2A, "C:\\Program Files (x86)", 0 }, /* ProgramFilesX86 */
    { { 0x0762D272, 0xC50A, 0x4BB0, { 0xA3, 0x82, 0x69, 0x7D, 0xCD, 0x72, 0x9B, 0x80 } }, -1, "C:\\Users", 0 },            /* UserProfiles */
    { { 0xDFDF76A2, 0xC82A, 0x4D63, { 0x90, 0x6A, 0x56, 0x44, 0xAC, 0x45, 0x73, 0x85 } }, -1, "C:\\Users\\Public", 0 },    /* Public */
};
#define NKNOWN ((int)(sizeof g_known / sizeof g_known[0]))

/* the Windows path of known folder i; with create, its native directory is made (KF_FLAG_CREATE, CSIDL_FLAG_CREATE) */
static void known_path(int i, char *out, size_t n, int create) {
    if (g_known[i].in_profile) snprintf(out, n, "%s%s%s", g_profile, *g_known[i].where ? "\\" : "", g_known[i].where);
    else snprintf(out, n, "%s", g_known[i].where);
    if (create) {
        char native[WPATH];
        int dev;
        if (!win_to_native(out, native, sizeof native, &dev) && !dev) mkdirs(native);
    }
}

#define E_INVALIDARG 0x80070057u
#define HR_FILE_NOT_FOUND 0x80070002u           /* HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND): what Windows 11 says for a folder id it does not know */
#define KF_FLAG_CREATE 0x8000
#define CSIDL_FLAG_CREATE 0x8000

static WINAPI_ void *CoTaskMemAlloc(size_t n) { return malloc(n ? n : 1); }
static WINAPI_ void CoTaskMemFree(void *p) { free(p); }

static WINAPI_ uint32_t SHGetKnownFolderPath(const Guid *id, uint32_t flags, void *token, uint16_t **path) {
    if (!path) return E_INVALIDARG;
    *path = NULL;
    for (int i = 0; id && i < NKNOWN; i++) {
        if (memcmp(id, &g_known[i].id, sizeof *id)) continue;
        char w[WPATH];
        known_path(i, w, sizeof w, (flags & KF_FLAG_CREATE) != 0);
        size_t l = strlen(w);
        uint16_t *p = malloc((2 * l + 1) * sizeof *p);
        if (!p) return 0x8007000Eu;                                     /* E_OUTOFMEMORY */
        size_t o = 0;
        for (size_t k = 0; k < l;) {                                     /* UTF-8 to UTF-16 (BMP is enough for these paths and names) */
            unsigned c = (unsigned char)w[k];
            if (c >= 0xE0 && k + 2 < l) { c = (c & 0x0F) << 12 | ((unsigned char)w[k + 1] & 0x3F) << 6 | ((unsigned char)w[k + 2] & 0x3F); k += 3; }
            else if (c >= 0xC0 && k + 1 < l) { c = (c & 0x1F) << 6 | ((unsigned char)w[k + 1] & 0x3F); k += 2; }
            else k++;
            p[o++] = (uint16_t)c;
        }
        p[o] = 0;
        *path = p;
        return 0;
    }
    return HR_FILE_NOT_FOUND;
}

static uint32_t folder_path(int csidl, char *out) {
    int id = csidl & 0xFF;
    if (id == 0x00) id = 0x10;                                          /* CSIDL_DESKTOP: the file system's desktop folder */
    for (int i = 0; i < NKNOWN; i++)
        if (g_known[i].csidl == id) { known_path(i, out, 260, (csidl & CSIDL_FLAG_CREATE) != 0); return 0; }
    return E_INVALIDARG;
}
static WINAPI_ uint32_t SHGetFolderPathA(void *hwnd, int csidl, void *token, uint32_t flags, char *path) {
    char w[WPATH];
    uint32_t hr = folder_path(csidl, w);
    if (hr) return hr;
    size_t l = strlen(w);                               /* MAX_PATH characters, the size the caller's buffer has */
    if (l > 259) l = 259;
    memcpy(path, w, l);
    path[l] = 0;
    return 0;
}
static WINAPI_ uint32_t SHGetFolderPathW(void *hwnd, int csidl, void *token, uint32_t flags, uint16_t *path) {
    char w[WPATH];
    uint32_t hr = folder_path(csidl, w);
    if (hr) return hr;
    size_t o = 0;
    for (size_t k = 0; w[k] && o + 1 < 260;) {
        unsigned c = (unsigned char)w[k];
        if (c >= 0xE0 && w[k + 1] && w[k + 2]) { c = (c & 0x0F) << 12 | ((unsigned char)w[k + 1] & 0x3F) << 6 | ((unsigned char)w[k + 2] & 0x3F); k += 3; }
        else if (c >= 0xC0 && w[k + 1]) { c = (c & 0x1F) << 6 | ((unsigned char)w[k + 1] & 0x3F); k += 2; }
        else k++;
        path[o++] = (uint16_t)c;
    }
    path[o] = 0;
    return 0;
}

#define X(f) { #f, (void *)f }
const Win32Export shell32_exports[] = { X(SHGetKnownFolderPath), X(SHGetFolderPathA), X(SHGetFolderPathW), { NULL, NULL } };
const Win32Export ole32_exports[] = { X(CoTaskMemAlloc), X(CoTaskMemFree), { NULL, NULL } };
