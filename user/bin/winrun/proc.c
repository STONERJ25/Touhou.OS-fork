/* Processes for the programs winrun runs (docs/WINDOWS.md, "Starting other programs", windows-proc, 2026-12-08): CreateProcess, pipes, job objects, and the
 * Windows rules for a command line. Written from Microsoft Learn's reference pages of CreateProcessW (how the program is found: the application name, or
 * the first token of the command line with ".exe" added and the documented search order; STARTUPINFO and STARTF_USESTDHANDLES; the creation flags;
 * CREATE_UNICODE_ENVIRONMENT; PROCESS_INFORMATION), GetExitCodeProcess, TerminateProcess, CreatePipe, the job-object calls, and "Parsing C++ command-line
 * arguments" for the quoting rules. No other implementation was looked at.
 *
 * A child is a native fork that execs: a Windows program (MZ) through winrun itself, with the command line exactly as the parent wrote it (winrun
 * --cmdline) and a pipe on which the child's winrun leaves its 32-bit exit code (--exit-fd: the native status keeps 8 bits); any other file (a native or a
 * Linux program, a script) directly, with the command line split by the Windows rules and the environment's paths turned back into native form. The
 * child gets the standard handles of STARTUPINFO (or the parent's) as descriptors 0, 1 and 2; other inheritable handles are not passed on (a child's winrun
 * would not know their numbers). The process handle is a winrun object that a native thread signals when waitpid says the child is gone (win32.c). */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include "winrun.h"

typedef int BOOL;
typedef uint32_t DWORD;
typedef uint16_t WCHAR;
typedef void *HANDLE;
#define TRUE 1
#define FALSE 0
#define LAST_ERROR (*win32_last_error())

#define ERROR_FILE_NOT_FOUND     2
#define ERROR_PATH_NOT_FOUND     3
#define ERROR_ACCESS_DENIED      5
#define ERROR_INVALID_HANDLE     6
#define ERROR_NOT_ENOUGH_MEMORY  8
#define ERROR_INVALID_PARAMETER  87
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_BAD_EXE_FORMAT     193
#define ERROR_DIRECTORY          267

#define WINRUN_PATH "/ScarletDevilMansion/bin/winrun"
#define CREATE_SUSPENDED            0x00000004
#define CREATE_UNICODE_ENVIRONMENT  0x00000400
#define STARTF_USESTDHANDLES        0x00000100
#define EXTENDED_STARTUPINFO_PRESENT 0x00080000
#define PROC_THREAD_ATTRIBUTE_HANDLE_LIST 0x00020002

/* winrun's attribute list (the program only allocates its bytes and passes it around): the handle list of UpdateProcThreadAttribute, which must stay
 * valid until DeleteProcThreadAttributeList */
typedef struct { uint32_t magic, count; HANDLE *handles; size_t nhandles; } AttrList;
#define ATTR_MAGIC 0x4C415257u

/* ---------------------------------------------------------------- the command line */

/* Splits a Windows command line into arguments by the rules of "Parsing C++ command-line arguments": blanks (space, tab) separate arguments; a double
 * quote starts or ends a quoted part, in which blanks belong to the argument; backslashes are literal unless they come before a double quote: then 2n of
 * them are n backslashes and the quote does its work, 2n+1 are n backslashes and a literal quote; inside a quoted part "" is a literal quote. The first
 * argument, the program's name, ends at the first blank outside quotes and takes no backslash escapes. Returns argc; *argv is one malloc'd block (the
 * pointers, a NULL, then the strings); NULL on no memory. */
int win_split_cmdline(const char *cmd, char ***argv_out) {
    size_t n = strlen(cmd);
    size_t cap = n / 2 + 2;                     /* at most this many arguments */
    char **argv = malloc(cap * sizeof(char *) + n + cap + 1);
    if (!argv) return -1;
    char *out = (char *)(argv + cap), *o = out;
    int argc = 0;
    const char *p = cmd;
    /* the program name */
    while (*p == ' ' || *p == '\t') p++;
    if (*p) {
        argv[argc++] = o;
        int quoted = 0;
        for (; *p; p++) {
            if (*p == '"') { quoted = !quoted; continue; }
            if (!quoted && (*p == ' ' || *p == '\t')) break;
            *o++ = *p;
        }
        *o++ = 0;
    }
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        argv[argc++] = o;
        int quoted = 0;
        for (;;) {
            if (*p == '\\') {
                size_t bs = 0;
                while (*p == '\\') { bs++; p++; }
                if (*p == '"') {
                    for (size_t i = 0; i < bs / 2; i++) *o++ = '\\';
                    if (bs % 2) { *o++ = '"'; p++; }
                    continue;                   /* an even count: the quote is seen on the next turn */
                }
                for (size_t i = 0; i < bs; i++) *o++ = '\\';
                continue;
            }
            if (!*p) break;
            if (*p == '"') {
                if (quoted && p[1] == '"') { *o++ = '"'; p += 2; continue; }
                quoted = !quoted;
                p++;
                continue;
            }
            if (!quoted && (*p == ' ' || *p == '\t')) break;
            *o++ = *p++;
        }
        *o++ = 0;
    }
    argv[argc] = NULL;
    *argv_out = argv;
    return argc;
}

/* UTF-16 to a malloc'd UTF-8 string (NULL in, NULL out) */
static char *u8(const WCHAR *w) {
    if (!w) return NULL;
    size_t n = 0;
    while (w[n]) n++;
    char *s = malloc(3 * n + 1), *o = s;
    if (!s) return NULL;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = w[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && w[i + 1] >= 0xDC00 && w[i + 1] < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (w[i + 1] - 0xDC00); i++; }
        if (c < 0x80) *o++ = (char)c;
        else if (c < 0x800) { *o++ = (char)(0xC0 | c >> 6); *o++ = (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { *o++ = (char)(0xE0 | c >> 12); *o++ = (char)(0x80 | (c >> 6 & 0x3F)); *o++ = (char)(0x80 | (c & 0x3F)); }
        else { *o++ = (char)(0xF0 | c >> 18); *o++ = (char)(0x80 | (c >> 12 & 0x3F)); *o++ = (char)(0x80 | (c >> 6 & 0x3F)); *o++ = (char)(0x80 | (c & 0x3F)); }
    }
    *o = 0;
    return s;
}

/* ---------------------------------------------------------------- finding the program */

static int is_file(const char *native) {
    struct stat st;
    return stat(native, &st) == 0 && S_ISREG(st.st_mode);
}
/* name (a Windows path) as an existing native file, or with ".exe" added when add_exe; 1 when found */
static int try_name(const char *win, int add_exe, char *native, size_t n) {
    char w[1100];
    int dev = 0;
    snprintf(w, sizeof w, "%s%s", win, add_exe ? ".exe" : "");
    if (win_to_native(w, native, n, &dev) || dev) return 0;
    return is_file(native);
}
/* The program of a command line whose application name is NULL: the first token (quoted, or up to a blank; an unquoted token with blanks in it is tried
 * at each blank in turn, shortest first, as Windows does with C:\Program Files\x.exe); ".exe" is added when the name has no extension and no path. A name
 * without a path is looked for in the parent program's directory, the current directory, C:\Windows\System32, C:\Windows\System, C:\Windows, then PATH.
 * 0 or a Windows error. */
static DWORD find_program(const char *cmd, char *native, size_t n) {
    const char *p = cmd;
    while (*p == ' ' || *p == '\t') p++;
    char tok[1100];
    size_t ends[32];
    int nends = 0;
    if (*p == '"') {
        const char *q = strchr(p + 1, '"');
        size_t len = q ? (size_t)(q - p - 1) : strlen(p + 1);
        if (len >= sizeof tok) return ERROR_FILE_NOT_FOUND;
        memcpy(tok, p + 1, len); tok[len] = 0;
        ends[nends++] = len;
    } else {
        size_t len = 0;
        for (; p[len] && p[len] != '\t' && len < sizeof tok - 1; len++) {
            if (p[len] == ' ' && nends < 31) ends[nends++] = len;
            tok[len] = p[len];
        }
        tok[len] = 0;
        ends[nends++] = len;
        while (nends > 1 && ends[nends - 2] == len) nends--;
    }
    for (int k = 0; k < nends; k++) {
        char name[1100];
        memcpy(name, tok, ends[k]); name[ends[k]] = 0;
        if (!name[0]) continue;
        const char *base = name;
        for (const char *s = name; *s; s++) if (*s == '\\' || *s == '/' || *s == ':') base = s + 1;
        int has_path = base != name, has_ext = strchr(base, '.') != NULL;
        int add = !has_ext && !has_path;
        if (has_path) {
            if (try_name(name, 0, native, n) || (!has_ext && try_name(name, 1, native, n))) return 0;
            continue;
        }
        /* the search order of CreateProcess; then, for a name without an extension, the same places without ".exe": native programs have none */
        for (int bare = 0; bare <= add; bare++) {
            char dirs[8192], prog[1100];
            win32_program_dir(prog, sizeof prog);
            const char *path = getenv("PATH");
            snprintf(dirs, sizeof dirs, "%s;.;C:\\Windows\\System32;C:\\Windows\\System;C:\\Windows;%s", prog, path ? path : "");
            for (char *d = dirs, *next; d; d = next) {
                next = strchr(d, ';');
                if (next) *next++ = 0;
                if (!*d) continue;
                char cand[2200];
                snprintf(cand, sizeof cand, "%s\\%s", d, name);
                if (try_name(cand, add && !bare, native, n)) return 0;
            }
        }
    }
    return ERROR_FILE_NOT_FOUND;
}

/* ---------------------------------------------------------------- CreateProcess */

typedef struct {                                /* PROCESS_INFORMATION */
    HANDLE process, thread;
    DWORD pid, tid;
} ProcInfo;

/* the environment for the child: a block (wide when unicode) or the parent's own; for a native child the paths go back to native form */
static char **child_env(const void *block, int unicode, int native) {
    size_t count = 0;
    char **src = NULL;
    if (block) {
        if (unicode) for (const WCHAR *w = block; *w; ) { count++; while (*w) w++; w++; }
        else for (const char *s = block; *s; s += strlen(s) + 1) count++;
    } else for (char **e = environ; *e; e++) count++;
    char **env = calloc(count + 1, sizeof(char *));
    if (!env) return NULL;
    size_t i = 0;
    if (block && unicode) for (const WCHAR *w = block; *w; ) { env[i++] = u8(w); while (*w) w++; w++; }
    else if (block) for (const char *s = block; *s; s += strlen(s) + 1) env[i++] = strdup(s);
    else for (char **e = environ; *e; e++) env[i++] = strdup(*e);
    (void)src;
    for (size_t k = 0; k < i; k++) {
        if (!env[k]) continue;
        char *eq = strchr(env[k] + 1, '=');
        if (!eq || !native) continue;
        char *v = native_env_value(env[k], (size_t)(eq - env[k]), eq + 1);
        if (v) {
            size_t nl = (size_t)(eq - env[k]);
            char *both = malloc(nl + 1 + strlen(v) + 1);
            if (both) { memcpy(both, env[k], nl + 1); strcpy(both + nl + 1, v); free(env[k]); env[k] = both; }
            free(v);
        }
    }
    return env;
}
static void free_env(char **env) { if (!env) return; for (char **e = env; *e; e++) free(*e); free(env); }

static int set_cloexec(int fd) { return fcntl(fd, F_SETFD, FD_CLOEXEC); }

static BOOL create_process(const char *app, const char *cmd, BOOL inherit, DWORD flags, const void *envblock, const char *cwd, const uint8_t *si,
                           ProcInfo *pi) {
    char native[1024];
    if (!pi) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    memset(pi, 0, sizeof *pi);
    if (!cmd || !*cmd) {
        if (!app) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
        cmd = app;
    }
    if (app) {
        int dev = 0;
        DWORD e = win_to_native(app, native, sizeof native, &dev);
        if (e || dev || !is_file(native)) { LAST_ERROR = e ? e : ERROR_FILE_NOT_FOUND; return FALSE; }
    } else {
        DWORD e = find_program(cmd, native, sizeof native);
        if (e) { LAST_ERROR = e; return FALSE; }
    }
    /* what it is: a Windows program goes through winrun, anything with the execute bit is exec'd as it is */
    unsigned char magic[4] = { 0 };
    int fd = open(native, O_RDONLY);
    if (fd < 0) { LAST_ERROR = ERROR_ACCESS_DENIED; return FALSE; }
    long got = read(fd, magic, 4);
    close(fd);
    int is_pe = got >= 2 && magic[0] == 'M' && magic[1] == 'Z';
    if (!is_pe && access(native, X_OK) != 0) { LAST_ERROR = ERROR_BAD_EXE_FORMAT; return FALSE; }
    char ncwd[1024];
    if (cwd) {
        int dev = 0;
        struct stat st;
        if (win_to_native(cwd, ncwd, sizeof ncwd, &dev) || dev || stat(ncwd, &st) || !S_ISDIR(st.st_mode)) { LAST_ERROR = ERROR_DIRECTORY; return FALSE; }
    }
    /* the standard handles */
    int stdfd[3];
    DWORD sflags = si ? *(const DWORD *)(si + 60) : 0;
    for (int i = 0; i < 3; i++) {
        if (si && (sflags & STARTF_USESTDHANDLES)) {
            HANDLE h = *(HANDLE *)(si + 80 + 8 * i);
            stdfd[i] = h && h != (HANDLE)(intptr_t)-1 ? win32_fd(h) : -1;
        } else stdfd[i] = win32_std_fd(i);
    }
    /* the inheritable handles (bInheritHandles): their descriptors stay open in the child, and a Windows child is told where they are */
    uint32_t ihv[64];
    int ifd[64], nih = inherit ? win32_inherit_list(ihv, ifd, 64) : 0;
    if (nih && si && (flags & EXTENDED_STARTUPINFO_PRESENT) && *(const DWORD *)si >= 112) {
        const AttrList *al = *(AttrList *const *)(si + 104);          /* STARTUPINFOEX: lpAttributeList after the 104 bytes of STARTUPINFO */
        if (al && al->magic == ATTR_MAGIC && al->handles) {             /* a handle list: only those of the inheritable handles */
            int k = 0;
            for (int i = 0; i < nih; i++)
                for (size_t j = 0; j < al->nhandles; j++)
                    if ((uint32_t)(uintptr_t)al->handles[j] == ihv[i]) { ihv[k] = ihv[i]; ifd[k] = ifd[i]; k++; break; }
            nih = k;
        }
    }
    unsigned char keep[4096 / 8];                   /* a bit per descriptor */
    memset(keep, 0, sizeof keep);
    for (int i = 0; i < nih; i++) if (ifd[i] >= 0 && ifd[i] < 4096) keep[ifd[i] / 8] |= (unsigned char)(1u << (ifd[i] % 8));
    /* argv and the environment, made before fork: the child only calls what a forked child of a threaded program may */
    char **env = child_env(envblock, (flags & CREATE_UNICODE_ENVIRONMENT) != 0, !is_pe);
    if (env && is_pe && nih) {
        size_t ne = 0;
        while (env[ne]) ne++;
        char **more = realloc(env, (ne + 2) * sizeof(char *));
        char *spec = malloc(32 * (size_t)nih + 16);
        if (more && spec) {
            env = more;
            size_t o = (size_t)sprintf(spec, "WINRUN_HANDLES=");
            for (int i = 0; i < nih; i++) o += (size_t)sprintf(spec + o, "%s%x:%d", i ? "," : "", (unsigned)ihv[i], ifd[i]);
            env[ne] = spec;
            env[ne + 1] = NULL;
        } else { if (more) env = more; free(spec); }
    }
    char **argv = NULL, **split = NULL;
    int exitp[2] = { -1, -1 }, resp[2] = { -1, -1 };
    char exitarg[16];
    if (!env) goto nomem;
    if (is_pe) {
        if (pipe(exitp)) goto nomem;
        set_cloexec(exitp[0]);
        snprintf(exitarg, sizeof exitarg, "%d", exitp[1]);
        argv = calloc(8, sizeof(char *));
        if (!argv) goto nomem;
        argv[0] = "winrun"; argv[1] = "--cmdline"; argv[2] = (char *)cmd; argv[3] = "--exit-fd"; argv[4] = exitarg; argv[5] = native; argv[6] = NULL;
    } else {
        if (win_split_cmdline(cmd, &split) < 0) goto nomem;
        argv = split;
    }
    if ((flags & CREATE_SUSPENDED) && (pipe(resp) || set_cloexec(resp[1]))) goto nomem;
    struct rlimit rl;
    int maxfd = getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 4096 ? (int)rl.rlim_cur : 4096;
    fflush(NULL);
    int pid = fork();
    if (pid < 0) { LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY; goto fail; }
    if (pid == 0) {
        /* the child: the standard descriptors in place (through high copies, so that one cannot overwrite another), everything else closed */
        int tmp[3];
        for (int i = 0; i < 3; i++) tmp[i] = stdfd[i] >= 0 ? fcntl(stdfd[i], F_DUPFD, 200) : -1;
        for (int i = 0; i < 3; i++) {
            if (tmp[i] >= 0) dup2(tmp[i], i);
            else { int nul = open("/dev/null", i ? O_WRONLY : O_RDONLY); if (nul >= 0 && nul != i) { dup2(nul, i); close(nul); } }
        }
        for (int f = 3; f < maxfd; f++) {
            if (keep[f / 8] & (1u << (f % 8))) fcntl(f, F_SETFD, 0);    /* an inherited handle's descriptor survives the exec */
            else if (f != exitp[1] && f != resp[0]) close(f);
        }
        signal(SIGPIPE, SIG_DFL);
        if (cwd && chdir(ncwd)) _exit(127);
        if (resp[0] >= 0) { char c; long r = read(resp[0], &c, 1); (void)r; close(resp[0]); }
        execve(is_pe ? WINRUN_PATH : native, argv, env);
        _exit(127);
    }
    if (exitp[1] >= 0) close(exitp[1]);
    if (resp[0] >= 0) close(resp[0]);
    free(is_pe ? argv : NULL);
    free(split);
    free_env(env);
    HANDLE hp, ht;
    if (!win32_process_new(pid, exitp[0], resp[1], &hp, &ht)) return FALSE;
    pi->process = hp;
    pi->thread = ht;
    pi->pid = pi->tid = (DWORD)pid;
    if (winrun_verbose) fprintf(stderr, "winrun: CreateProcess: pid %d, %s [%s]\n", pid, native, cmd);
    return TRUE;
nomem:
    LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY;
fail:
    for (int i = 0; i < 2; i++) { if (exitp[i] >= 0) close(exitp[i]); if (resp[i] >= 0) close(resp[i]); }
    free(is_pe ? argv : NULL);
    free(split);
    free_env(env);
    return FALSE;
}

/* msvcrt's _spawn family (msvcrt.c has the entries; Microsoft Learn, "_spawn, _wspawn functions"). The arguments are joined with single blanks as they
 * are: msvcrt does not quote them ("hi there" arrives as two arguments). The program is file as given, with .com and .exe tried when it has no extension
 * (then the bare name, for a native program); without a path it is looked for in the current directory, and with search (the p forms) then in PATH.
 * _P_WAIT returns the exit code, _P_NOWAIT and _P_NOWAITO the process handle (for _cwait), _P_DETACH 0. The handles that are inheritable reach the child
 * (bInheritHandles). -1 with errno ENOENT when the program is not there; *err gets the msvcrt errno. */
static int spawn_find(const char *file, int search, char *win, size_t n) {
    char native[1024];
    const char *base = file;
    for (const char *s = file; *s; s++) if (*s == '\\' || *s == '/' || *s == ':') base = s + 1;
    static const char *const exts[] = { "", ".com", ".exe" };
    int has_ext = strchr(base, '.') != NULL;
    char dirs[8192];
    const char *path = search && base == file ? getenv("PATH") : NULL;
    snprintf(dirs, sizeof dirs, "%s%s%s", base == file ? ".;" : ";", path ? path : "", "");
    for (char *d = dirs, *next; d; d = next) {
        next = strchr(d, ';');
        if (next) *next++ = 0;
        if (base == file && !*d) continue;
        for (int e = has_ext ? 0 : 1; e < (has_ext ? 1 : 4); e++) {
            const char *x = e == 3 ? "" : exts[e];
            if (*d) snprintf(win, n, "%s\\%s%s", d, file, x);
            else snprintf(win, n, "%s%s", file, x);
            if (try_name(win, 0, native, sizeof native)) return 1;
        }
    }
    return 0;
}
intptr_t winrun_spawn(int mode, const char *file, const char *const *argv, const char *const *envp, int search, int *err) {
    char app[1100];
    if (!file || !argv || !argv[0] || mode < 0 || mode > 4 || mode == 2) { *err = 22; return -1; }       /* EINVAL; _P_OVERLAY is _exec's */
    if (!spawn_find(file, search, app, sizeof app)) { *err = 2; return -1; }                            /* ENOENT */
    size_t len = 1;
    for (int i = 0; argv[i]; i++) len += strlen(argv[i]) + 1;
    char *cmd = malloc(len), *env = NULL;
    if (!cmd) { *err = 12; return -1; }
    cmd[0] = 0;
    for (int i = 0; argv[i]; i++) { if (i) strcat(cmd, " "); strcat(cmd, argv[i]); }
    if (envp) {                                     /* an ANSI environment block: NAME=value\0 ... \0 */
        size_t el = 1;
        for (int i = 0; envp[i]; i++) el += strlen(envp[i]) + 1;
        env = malloc(el);
        if (!env) { free(cmd); *err = 12; return -1; }
        char *o = env;
        for (int i = 0; envp[i]; i++) { size_t k = strlen(envp[i]) + 1; memcpy(o, envp[i], k); o += k; }
        *o = 0;
    }
    ProcInfo pi;
    BOOL ok = create_process(app, cmd, TRUE, 0, env, NULL, NULL, &pi);
    free(cmd);
    free(env);
    if (!ok) { *err = LAST_ERROR == ERROR_NOT_ENOUGH_MEMORY ? 12 : 2; return -1; }
    win32_close(pi.thread);
    if (mode == 1 || mode == 3) return (intptr_t)pi.process;         /* _P_NOWAIT, _P_NOWAITO */
    if (mode == 4) { win32_close(pi.process); return 0; }             /* _P_DETACH */
    uint32_t code = 0;
    win32_wait_process(pi.process, &code);
    win32_close(pi.process);
    return (intptr_t)code;
}

/* STARTUPINFOA and STARTUPINFOW have the same layout for what is read here (cb, dwFlags at +60, the three handles at +80) */
static WINAPI BOOL CreateProcessA(const char *app, char *cmd, void *psa, void *tsa, BOOL inherit, DWORD flags, void *env, const char *cwd, const uint8_t *si,
                                  ProcInfo *pi) {
    return create_process(app, cmd, inherit, flags, env, cwd, si, pi);
}
static WINAPI BOOL CreateProcessW(const WCHAR *app, WCHAR *cmd, void *psa, void *tsa, BOOL inherit, DWORD flags, void *env, const WCHAR *cwd,
                                  const uint8_t *si, ProcInfo *pi) {
    char *a = u8(app), *c = u8(cmd), *d = u8(cwd);
    BOOL r = (app && !a) || (cmd && !c) || (cwd && !d) ? (LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY, FALSE)
                                                        : create_process(a, c, inherit, flags, env, d, si, pi);
    free(a); free(c); free(d);
    return r;
}

/* ---------------------------------------------------------------- pipes */

/* CreatePipe: an anonymous pipe as two file handles (the read end first); the size hint is the kernel's to choose */
static WINAPI BOOL CreatePipe(HANDLE *r, HANDLE *w, void *sa, DWORD size) {
    int fds[2];
    if (!r || !w) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    if (pipe(fds)) { LAST_ERROR = ERROR_NOT_ENOUGH_MEMORY; return FALSE; }
    *r = win32_file_handle(fds[0]);
    *w = *r ? win32_file_handle(fds[1]) : (close(fds[1]), NULL);
    if (!*w) { if (*r) win32_close(*r); *r = NULL; return FALSE; }
    int inh = sa && *(const uint32_t *)((const char *)sa + 16);       /* SECURITY_ATTRIBUTES.bInheritHandle */
    win32_set_inherit(*r, inh);
    win32_set_inherit(*w, inh);
    return TRUE;
}
/* PeekNamedPipe: what can be said without taking anything: 1 byte available when the pipe has data (poll), the end of the writer as ERROR_BROKEN_PIPE */
static WINAPI BOOL PeekNamedPipe(HANDLE h, void *buf, DWORD n, DWORD *got, DWORD *avail, DWORD *left) {
    int fd = win32_fd(h);
    if (fd < 0) { LAST_ERROR = ERROR_INVALID_HANDLE; return FALSE; }
    struct pollfd p = { fd, POLLIN, 0 };
    int r = poll(&p, 1, 0);
    if (got) *got = 0;
    if (left) *left = 0;
    if (avail) *avail = r > 0 && (p.revents & POLLIN) ? 1 : 0;
    if (r > 0 && !(p.revents & POLLIN) && (p.revents & POLLHUP)) { LAST_ERROR = 109; return FALSE; }       /* ERROR_BROKEN_PIPE */
    return TRUE;
}
/* SetHandleInformation and GetHandleInformation: win32.c (the inherit flag is kept per handle) */

/* ---------------------------------------------------------------- job objects: a list of processes TerminateJobObject ends */

#define NJOBS 16
static struct { HANDLE job; HANDLE procs[64]; int n; } g_jobs[NJOBS];
static int job_index(HANDLE job) { for (int i = 0; i < NJOBS; i++) if (g_jobs[i].job && g_jobs[i].job == job) return i; return -1; }
static WINAPI HANDLE CreateJobObjectW(void *sa, const WCHAR *name) {
    HANDLE h = win32_new_dummy();
    if (!h) return NULL;
    for (int i = 0; i < NJOBS; i++) if (!g_jobs[i].job) { g_jobs[i].job = h; g_jobs[i].n = 0; return h; }
    return h;                                   /* past sixteen jobs: a job that ends nothing */
}
static WINAPI HANDLE CreateJobObjectA(void *sa, const char *name) { return CreateJobObjectW(sa, NULL); }
static WINAPI BOOL AssignProcessToJobObject(HANDLE job, HANDLE proc) {
    int j = job_index(job);
    if (j >= 0 && g_jobs[j].n < 64) g_jobs[j].procs[g_jobs[j].n++] = proc;
    return TRUE;
}
static WINAPI BOOL TerminateJobObject(HANDLE job, DWORD code) {
    int j = job_index(job);
    if (j < 0) { LAST_ERROR = ERROR_INVALID_HANDLE; return FALSE; }
    for (int i = 0; i < g_jobs[j].n; i++) if (win32_process_pid(g_jobs[j].procs[i])) win32_terminate(g_jobs[j].procs[i], code);
    return TRUE;
}
static WINAPI BOOL IsProcessInJob(HANDLE proc, HANDLE job, BOOL *result) {
    int j = job ? job_index(job) : -1;
    *result = FALSE;
    for (int k = 0; k < NJOBS; k++) {
        if (j >= 0 && k != j) continue;
        for (int i = 0; i < g_jobs[k].n; i++) if (g_jobs[k].procs[i] == proc) *result = TRUE;
    }
    return TRUE;
}
/* the limits (memory, the kill-on-close flag) are accepted and not enforced; a query reads zeros */
static WINAPI BOOL SetInformationJobObject(HANDLE job, int cls, void *info, DWORD len) { return TRUE; }
static WINAPI BOOL QueryInformationJobObject(HANDLE job, int cls, void *info, DWORD len, DWORD *ret) {
    if (info) memset(info, 0, len);
    if (ret) *ret = len;
    return TRUE;
}
/* the attribute lists of STARTUPINFOEX: PROC_THREAD_ATTRIBUTE_HANDLE_LIST restricts the inherited handles to those it names (create_process); the other
 * attributes are accepted and not used */
static WINAPI BOOL InitializeProcThreadAttributeList(void *list, DWORD count, DWORD flags, size_t *size) {
    size_t need = 48 + 32 * (size_t)count;
    if (!size) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    if (!list || *size < need) { *size = need; LAST_ERROR = ERROR_INSUFFICIENT_BUFFER; return FALSE; }
    memset(list, 0, need);
    ((AttrList *)list)->magic = ATTR_MAGIC;
    ((AttrList *)list)->count = count;
    return TRUE;
}
static WINAPI BOOL UpdateProcThreadAttribute(void *list, DWORD flags, uintptr_t attr, void *value, size_t size, void *prev, size_t *retsize) {
    AttrList *al = list;
    if (!al || al->magic != ATTR_MAGIC) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
    if (attr == PROC_THREAD_ATTRIBUTE_HANDLE_LIST) {
        if (!value || !size || size % sizeof(HANDLE)) { LAST_ERROR = ERROR_INVALID_PARAMETER; return FALSE; }
        al->handles = value;
        al->nhandles = size / sizeof(HANDLE);
    }
    return TRUE;
}
static WINAPI void DeleteProcThreadAttributeList(void *list) {}

#define K(f) { #f, (void *)f }
const Win32Export proc_kernel32[] = {
    K(CreateProcessA), K(CreateProcessW), K(CreatePipe), K(PeekNamedPipe),
    K(CreateJobObjectW), K(CreateJobObjectA), K(AssignProcessToJobObject), K(TerminateJobObject), K(IsProcessInJob), K(SetInformationJobObject),
    K(QueryInformationJobObject), K(InitializeProcThreadAttributeList), K(UpdateProcThreadAttribute), K(DeleteProcThreadAttributeList),
    { NULL, NULL },
};
