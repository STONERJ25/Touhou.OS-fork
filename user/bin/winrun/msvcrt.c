/* The built-in msvcrt.dll (docs/WINDOWS.md, "MinGW programs", windows-proc, 2026-12-08): the C runtime that programs built with MinGW-w64 import, as
 * functions over the native libc and winrun's own kernel32. Written from the C standard's descriptions of the functions, Microsoft Learn's reference of the
 * C runtime for what is Microsoft's own (_open's flags and _setmode's modes, _snprintf's truncation, the I64, I32 and I length modifiers and a 32-bit long,
 * the layouts of _stat64 and of msvcrt's 48-byte FILE as mingw-w64's stdio.h uses it, __getmainargs), and what Windows 11's own msvcrt.dll does in
 * tests/win/src/mscrt.c, the oracle: exponents of three digits, rounding half away from zero, "1.#INF00", %n refused, CR LF in text mode, errno numbers and
 * messages. No other implementation was looked at.
 *
 * Every function is ms_abi and named ms_*: the native libc has functions of the same names in the System V convention. Streams are winrun's own (a table
 * of FILE structures the program holds pointers into, beside the state that matters: descriptor, buffer, the last direction, end and error); text mode
 * (the default, as _fmode 0 says) writes CR LF for LF and reads CR LF as LF, per descriptor as _setmode leaves it. Paths are Windows paths (paths.c).
 * The locale is the "C" locale only. */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>
#include <gensokyo.h>
#include <sys/stat.h>
#include "winrun.h"

typedef __builtin_ms_va_list ms_va_list;
#define MS_START(ap, last) __builtin_ms_va_start(ap, last)
#define MS_END(ap) __builtin_ms_va_end(ap)
#define MS_ARG(ap, t) __builtin_va_arg(ap, t)
typedef uint16_t wch;                   /* wchar_t of Windows: 16 bits */
typedef void (WINAPI *Vfn)(void);
typedef int (WINAPI *Ifn)(void);
typedef int (WINAPI *Cmp)(const void *, const void *);

static void *k32(const char *name) { return win32_builtin(&win32_dlls[0], name); }

/* ---------------------------------------------------------------- errno: msvcrt's numbers, per thread */

#define MS_EINVAL 22
#define MS_ERANGE 34
#define MS_EILSEQ 42
static int *ms_errno_ptr(void) { return win32_crt_errno(); }
static int ms_errno_of(int e) {
    if (e >= 0 && e <= 34 && e != 26) return e;             /* the classic numbers are the same */
    switch (e) {
    case 26: return 13;                                     /* ETXTBSY: EACCES is the nearest */
    case EDEADLK: return 36;
    case ENAMETOOLONG: return 38;
    case ENOLCK: return 39;
    case ENOSYS: return 40;
    case ENOTEMPTY: return 41;
    case ELOOP: return 2;
    case ENOTUNIQ: return 2;
    }
    return MS_EINVAL;
}
static void seterr(void) { *ms_errno_ptr() = ms_errno_of(errno); }
static WINAPI int *ms__errno(void) { return ms_errno_ptr(); }
static WINAPI uint32_t *ms___doserrno(void) { return win32_crt_doserrno(); }
static WINAPI int ms__get_errno(int *v) { if (v) *v = *ms_errno_ptr(); return 0; }
static WINAPI int ms__set_errno(int v) { *ms_errno_ptr() = v; return 0; }

/* strerror's messages (what Windows 11's msvcrt.dll says; tests/win/src/mscrt.c) */
static const char *g_errmsg[] = {
    "No error", "Operation not permitted", "No such file or directory", "No such process", "Interrupted function call", "Input/output error",
    "No such device or address", "Arg list too long", "Exec format error", "Bad file descriptor", "No child processes", "Resource temporarily unavailable",
    "Not enough space", "Permission denied", "Bad address", "Unknown error", "Resource device", "File exists", "Improper link", "No such device",
    "Not a directory", "Is a directory", "Invalid argument", "Too many open files in system", "Too many open files", "Inappropriate I/O control operation",
    "Unknown error", "File too large", "No space left on device", "Invalid seek", "Read-only file system", "Too many links", "Broken pipe",
    "Domain error", "Result too large", "Unknown error", "Resource deadlock avoided", "Unknown error", "Filename too long", "No locks available",
    "Function not implemented", "Directory not empty", "Illegal byte sequence",
};
static WINAPI char *ms_strerror(int e) {
    static char buf[64];
    snprintf(buf, sizeof buf, "%s", e >= 0 && e < (int)(sizeof g_errmsg / sizeof g_errmsg[0]) ? g_errmsg[e] : "Unknown error");
    return buf;
}

/* ---------------------------------------------------------------- the "C" locale's character classes (_pctype) */

#define C_UPPER 0x1
#define C_LOWER 0x2
#define C_DIGIT 0x4
#define C_SPACE 0x8
#define C_PUNCT 0x10
#define C_CONTROL 0x20
#define C_BLANK 0x40
#define C_HEX 0x80
#define C_ALPHA 0x103
static unsigned short g_ctype[257];             /* [0] is EOF; _pctype points at [1] */
static unsigned short *g_pctype = g_ctype + 1;
static void ctype_init(void) {
    for (int c = 0; c < 256; c++) {
        unsigned short t = 0;
        if (c < 0x20 || c == 0x7F) t |= C_CONTROL;
        if ((c >= 9 && c <= 13) || c == ' ') t |= C_SPACE;
        if (c == ' ' || c == '\t') t |= C_BLANK;
        if (c >= '0' && c <= '9') t |= C_DIGIT | C_HEX;
        if (c >= 'A' && c <= 'Z') t |= C_UPPER | 0x100;
        if (c >= 'a' && c <= 'z') t |= C_LOWER | 0x100;
        if ((c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')) t |= C_HEX;
        if (c > 0x20 && c < 0x7F && !(t & (C_DIGIT | C_UPPER | C_LOWER))) t |= C_PUNCT;
        g_ctype[c + 1] = t;
    }
}
static int cls(int c, int mask) { return c >= -1 && c < 256 ? g_ctype[c + 1] & mask : 0; }
#define CTYPE(name, mask) static WINAPI int ms_##name(int c) { return cls(c, mask); }
CTYPE(isalpha, C_ALPHA) CTYPE(isupper, C_UPPER) CTYPE(islower, C_LOWER) CTYPE(isdigit, C_DIGIT) CTYPE(isxdigit, C_HEX) CTYPE(isspace, C_SPACE)
CTYPE(ispunct, C_PUNCT) CTYPE(isalnum, C_ALPHA | C_DIGIT) CTYPE(isgraph, C_ALPHA | C_DIGIT | C_PUNCT)
CTYPE(iscntrl, C_CONTROL)
static WINAPI int ms_isprint2(int c) { return c == ' ' || cls(c, C_ALPHA | C_DIGIT | C_PUNCT); }
static WINAPI int ms__isctype(int c, int mask) { return cls(c, mask); }
static WINAPI int ms_isleadbyte(int c) { return 0; }
static WINAPI int ms___isascii(int c) { return (unsigned)c < 0x80; }
static WINAPI int ms_toupper(int c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }
static WINAPI int ms_tolower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static WINAPI int ms__toupper(int c) { return c - 32; }
static WINAPI int ms__tolower(int c) { return c + 32; }
static WINAPI unsigned short *ms___pctype_func(void) { return g_pctype; }
static WINAPI int ms___mb_cur_max_func(void) { return 1; }
static WINAPI unsigned ms____lc_codepage_func(void) { return 0; }
static unsigned g_lc_handle[6];
static WINAPI unsigned *ms____lc_handle_func(void) { return g_lc_handle; }
static WINAPI wch ms_towupper(wch c) { return c >= 'a' && c <= 'z' ? (wch)(c - 32) : c; }
static WINAPI wch ms_towlower(wch c) { return c >= 'A' && c <= 'Z' ? (wch)(c + 32) : c; }
static WINAPI int ms_iswctype(wch c, unsigned short mask) { return c < 256 ? g_ctype[c + 1] & mask : 0; }
#define WCTYPE(name, mask) static WINAPI int ms_##name(wch c) { return ms_iswctype(c, mask); }
WCTYPE(iswalpha, C_ALPHA) WCTYPE(iswdigit, C_DIGIT) WCTYPE(iswspace, C_SPACE) WCTYPE(iswupper, C_UPPER) WCTYPE(iswlower, C_LOWER)
WCTYPE(iswalnum, C_ALPHA | C_DIGIT) WCTYPE(iswpunct, C_PUNCT) WCTYPE(iswxdigit, C_HEX) WCTYPE(iswcntrl, C_CONTROL) WCTYPE(iswprint, C_ALPHA | C_DIGIT | C_PUNCT | C_BLANK)

/* the "C" locale: setlocale answers "C" and changes nothing; localeconv's struct lconv has the C values (CHAR_MAX for the numbers) */
static WINAPI char *ms_setlocale(int cat, const char *name) {
    if (!name || !*name || !strcmp(name, "C") || !strcmp(name, "POSIX")) return "C";
    return NULL;
}
static struct { char *dp, *ts, *gr, *ics, *cs, *mdp, *mts, *mgr, *ps, *ns; char ifd, fd, pcs, psbs, ncs, nsbs, psp, nsp; } g_lconv = {
    ".", "", "", "", "", "", "", "", "", "", 127, 127, 127, 127, 127, 127, 127, 127 };
static WINAPI void *ms_localeconv(void) { return &g_lconv; }
static WINAPI int ms__configthreadlocale(int how) { return 2; }    /* _DISABLE_PER_THREAD_LOCALE */

/* ---------------------------------------------------------------- the low-level files: descriptors, text mode per descriptor */

#define O_MS_RDONLY 0x0
#define O_MS_WRONLY 0x1
#define O_MS_RDWR 0x2
#define O_MS_APPEND 0x8
#define O_MS_TEMPORARY 0x40
#define O_MS_CREAT 0x100
#define O_MS_TRUNC 0x200
#define O_MS_EXCL 0x400
#define O_MS_TEXT 0x4000
#define O_MS_BINARY 0x8000
#define NFD 4096
static unsigned char g_text[NFD];              /* 1: the descriptor is in text mode */
static int g_fmode, g_commode;                  /* _fmode: 0 or _O_TEXT is text, _O_BINARY binary */
static int fmode_text(void) { return !(g_fmode & O_MS_BINARY); }

/* a Windows path as a native one; -1 with errno ENOENT when it is not one (a device name: NUL is /dev/null, the console names the terminal) */
static int native_path(const char *win, char *out, size_t n) {
    int dev = 0;
    if (!win) { *ms_errno_ptr() = MS_EINVAL; return -1; }
    if (win_to_native(win, out, n, &dev)) { *ms_errno_ptr() = 2; return -1; }
    if (dev) snprintf(out, n, "%s", dev == WDEV_NUL ? "/dev/null" : "/dev/tty");
    return 0;
}
static char *u8_of(const wch *w) {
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
/* UTF-8 to UTF-16 into out (n units with the NUL); the units without the NUL */
static size_t u16_of(const char *s, wch *out, size_t n) {
    const unsigned char *u = (const unsigned char *)s;
    size_t o = 0;
    while (*u && o + 1 < n) {
        uint32_t c = *u, need = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 9;
        uint32_t k = 1;
        if (need == 9) { out[o++] = 0xFFFD; u++; continue; }
        c &= need ? 0x3F >> need : 0x7F;
        for (; k <= need && (u[k] & 0xC0) == 0x80; k++) c = c << 6 | (u[k] & 0x3F);
        if (k <= need) { out[o++] = 0xFFFD; u++; continue; }
        u += need + 1;
        if (c >= 0x10000) { if (o + 2 >= n) break; c -= 0x10000; out[o++] = (wch)(0xD800 | c >> 10); out[o++] = (wch)(0xDC00 | (c & 0x3FF)); }
        else out[o++] = (wch)c;
    }
    if (n) out[o] = 0;
    return o;
}

static int lowio_open(const char *win, int oflag, int pmode) {
    char p[1024];
    if (native_path(win, p, sizeof p)) return -1;
    int fl = (oflag & 3) == O_MS_WRONLY ? O_WRONLY : (oflag & 3) == O_MS_RDWR ? O_RDWR : O_RDONLY;
    if (oflag & O_MS_APPEND) fl |= O_APPEND;
    if (oflag & O_MS_CREAT) fl |= O_CREAT;
    if (oflag & O_MS_TRUNC) fl |= O_TRUNC;
    if (oflag & O_MS_EXCL) fl |= O_EXCL;
    /* A file created without _S_IWRITE is read-only, but the descriptor that creates it may still write, as on Windows (Git makes its object files so:
     * mode 0444, O_RDWR): it is made writable and then read-only (chmod after the open), since this kernel refuses an open for writing of a file it creates read-only. */
    int ro = (oflag & O_MS_CREAT) && !(pmode & 0x80);
    int existed = ro && !(oflag & O_MS_EXCL) && access(p, F_OK) == 0;
    int fd = open(p, fl, 0644);
    if (fd < 0) { seterr(); return -1; }
    if (ro && !existed) chmod(p, 0444);
    if (fd >= NFD) { close(fd); *ms_errno_ptr() = 24; return -1; }
    g_text[fd] = (oflag & O_MS_BINARY) ? 0 : (oflag & O_MS_TEXT) ? 1 : fmode_text();
    if (oflag & O_MS_TEMPORARY) unlink(p);           /* deleted when the last descriptor closes */
    return fd;
}
static WINAPI int ms__open(const char *name, int oflag, ...) {
    ms_va_list ap;
    MS_START(ap, oflag);
    int pmode = (oflag & O_MS_CREAT) ? MS_ARG(ap, int) : 0;
    MS_END(ap);
    return lowio_open(name, oflag, pmode);
}
static WINAPI int ms__sopen(const char *name, int oflag, int share, ...) {
    ms_va_list ap;
    MS_START(ap, share);
    int pmode = (oflag & O_MS_CREAT) ? MS_ARG(ap, int) : 0;
    MS_END(ap);
    return lowio_open(name, oflag, pmode);
}
static WINAPI int ms__wopen(const wch *name, int oflag, ...) {
    ms_va_list ap;
    MS_START(ap, oflag);
    int pmode = (oflag & O_MS_CREAT) ? MS_ARG(ap, int) : 0;
    MS_END(ap);
    char *s = u8_of(name);
    int r = s ? lowio_open(s, oflag, pmode) : (*ms_errno_ptr() = 12, -1);
    free(s);
    return r;
}
static int raw_write(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        long r = write(fd, c, n);
        if (r < 0) { if (errno == EINTR) continue; seterr(); return -1; }
        c += r;
        n -= (size_t)r;
    }
    return 0;
}
/* _write: in text mode LF goes out as CR LF; the count is of the caller's bytes */
static WINAPI int ms__write(int fd, const void *buf, unsigned n) {
    if (fd < 0 || fd >= NFD) { *ms_errno_ptr() = 9; return -1; }
    if (!g_text[fd]) {
        if (raw_write(fd, buf, n)) return -1;
        return (int)n;
    }
    const char *s = buf;
    char tmp[1024];
    size_t k = 0;
    for (unsigned i = 0; i < n; i++) {
        if (s[i] == '\n') tmp[k++] = '\r';
        tmp[k++] = s[i];
        if (k >= sizeof tmp - 2) { if (raw_write(fd, tmp, k)) return -1; k = 0; }
    }
    if (k && raw_write(fd, tmp, k)) return -1;
    return (int)n;
}
/* _read: in text mode CR LF comes in as LF */
static WINAPI int ms__read(int fd, void *buf, unsigned n) {
    if (fd < 0 || fd >= NFD) { *ms_errno_ptr() = 9; return -1; }
    long r;
    do r = read(fd, buf, n); while (r < 0 && errno == EINTR);
    if (r < 0) { seterr(); return -1; }
    if (!g_text[fd] || r == 0) return (int)r;
    char *c = buf;
    long o = 0;
    for (long i = 0; i < r; i++) {
        if (c[i] == '\r' && i + 1 < r && c[i + 1] == '\n') continue;
        if (c[i] == '\r' && i + 1 == r) {                       /* a CR at the end: look at the next byte */
            char nx;
            long k = read(fd, &nx, 1);
            if (k == 1 && nx == '\n') { c[o++] = '\n'; break; }
            if (k == 1) lseek(fd, -1, SEEK_CUR);
        }
        c[o++] = c[i];
    }
    return (int)o;
}
static void *g_osf[NFD];                       /* _get_osfhandle's handle of a descriptor (below); it goes with the descriptor */
static void forget_osf(int fd) { if (fd >= 0 && fd < NFD && g_osf[fd]) { win32_close(g_osf[fd]); g_osf[fd] = NULL; } }
static WINAPI int ms__close(int fd) {
    forget_osf(fd);
    if (close(fd) < 0) { seterr(); return -1; }
    return 0;
}
static WINAPI long long ms__lseeki64(int fd, long long off, int whence) {
    long r = lseek(fd, (long)off, whence);
    if (r < 0) { seterr(); return -1; }
    return r;
}
static WINAPI int ms__lseek(int fd, int off, int whence) {
    long long r = ms__lseeki64(fd, off, whence);
    if (r > 0x7FFFFFFF) { *ms_errno_ptr() = MS_EINVAL; return -1; }
    return (int)r;
}
static WINAPI long long ms__telli64(int fd) { return ms__lseeki64(fd, 0, SEEK_CUR); }
static WINAPI int ms__tell(int fd) { return ms__lseek(fd, 0, SEEK_CUR); }
static WINAPI int ms__setmode(int fd, int mode) {
    if (fd < 0 || fd >= NFD) { *ms_errno_ptr() = 9; return -1; }
    int old = g_text[fd] ? O_MS_TEXT : O_MS_BINARY;
    if (mode & O_MS_BINARY) g_text[fd] = 0;
    else if (mode & (O_MS_TEXT | 0x10000 | 0x20000 | 0x40000)) g_text[fd] = 1;
    else { *ms_errno_ptr() = MS_EINVAL; return -1; }
    return old;
}
static WINAPI int ms__isatty(int fd) { return isatty(fd) ? 0x40 : 0; }
static WINAPI int ms__dup(int fd) {
    int n = dup(fd);
    if (n < 0) { seterr(); return -1; }
    if (n < NFD && fd < NFD) g_text[n] = g_text[fd];
    return n;
}
static WINAPI int ms__dup2(int fd, int to) {
    forget_osf(to);
    if (dup2(fd, to) < 0) { seterr(); return -1; }
    if (to < NFD && fd < NFD) g_text[to] = g_text[fd];
    return 0;
}
static WINAPI int ms__commit(int fd) { return 0; }
static WINAPI long long ms__filelengthi64(int fd) {
    struct stat st;
    if (fstat(fd, &st)) { seterr(); return -1; }
    return st.st_size;
}
static WINAPI int ms__filelength(int fd) { return (int)ms__filelengthi64(fd); }
static WINAPI int ms__chsize(int fd, int size) { if (ftruncate(fd, size)) { seterr(); return -1; } return 0; }
static WINAPI int ms__chsize_s(int fd, long long size) { if (ftruncate(fd, (long)size)) { seterr(); return *ms_errno_ptr(); } return 0; }
static WINAPI int ms__eof(int fd) {
    long cur = lseek(fd, 0, SEEK_CUR), end = lseek(fd, 0, SEEK_END);
    if (cur < 0 || end < 0) { seterr(); return -1; }
    lseek(fd, cur, SEEK_SET);
    return cur >= end;
}
static WINAPI int ms__pipe(int *fds, unsigned size, int mode) {
    if (pipe(fds)) { seterr(); return -1; }
    for (int i = 0; i < 2; i++) if (fds[i] < NFD) g_text[fds[i]] = (mode & O_MS_BINARY) ? 0 : (mode & O_MS_TEXT) ? 1 : fmode_text();
    return 0;
}
static WINAPI int ms__umask(int m) { return 0; }
/* _get_osfhandle: the Win32 handle of a descriptor (the standard ones are the standard handles; another gets a handle of its own, made once) */
static WINAPI intptr_t ms__get_osfhandle(int fd) {
    if (fd < 0 || fd >= NFD || fcntl(fd, F_GETFD) < 0) { *ms_errno_ptr() = 9; return -1; }
    if (fd <= 2) {
        typedef void *(WINAPI *Gsh)(uint32_t);
        return (intptr_t)((Gsh)k32("GetStdHandle"))((uint32_t)(-10 - fd));
    }
    if (!g_osf[fd]) {
        int d = dup(fd);
        if (d >= 0) g_osf[fd] = win32_file_handle(d);
    }
    return g_osf[fd] ? (intptr_t)g_osf[fd] : -1;
}
/* _open_osfhandle: the descriptor takes the handle over (Microsoft Learn: "the file is closed by _close; don't call CloseHandle on the original handle"):
 * _get_osfhandle of it gives the handle back, and _close closes both, so that a pipe's end made by CreatePipe ends when the program closes its
 * descriptor (Git's pipes to its children: the child sees the end of its input). */
static WINAPI int ms__open_osfhandle(intptr_t h, int flags) {
    int fd = win32_fd((void *)h);
    if (fd < 0) { *ms_errno_ptr() = 9; return -1; }
    int n = dup(fd);
    if (n < 0) { seterr(); return -1; }
    if (n < NFD) {
        g_text[n] = (flags & O_MS_BINARY) ? 0 : (flags & O_MS_TEXT) ? 1 : fmode_text();
        forget_osf(n);
        g_osf[n] = (void *)h;
    }
    return n;
}

/* ---------------------------------------------------------------- streams */

typedef struct WFILE {                  /* msvcrt's FILE on x64 (48 bytes); the program sees _file and _flag, the rest is ours */
    char *ptr;
    int cnt;
    char *base;
    int flag, file, charbuf, bufsiz;
    char *tmpfname;
} WFILE;
_Static_assert(sizeof(WFILE) == 48, "msvcrt's FILE is 48 bytes on x64");
#define IOREAD 0x1
#define IOWRT 0x2
#define IONBF 0x4
#define IOEOF 0x10
#define IOERR 0x20
#define IORW 0x80
#define NSTREAM 512
static WFILE g_iob[NSTREAM];
typedef struct {
    int used, fd, unget, last, nbf, lbf;        /* last: 1 reading, 2 writing */
    unsigned char *buf;
    size_t size, pos, len;                      /* reading: buf[pos..len) not yet taken; writing: buf[0..pos) not yet written */
} Stream;
static Stream g_st[NSTREAM];
static pthread_mutex_t g_io = PTHREAD_MUTEX_INITIALIZER;
static void io_lock(void) { pthread_mutex_lock(&g_io); }
static void io_unlock(void) { pthread_mutex_unlock(&g_io); }
static Stream *st_of(WFILE *f) {
    long i = f - g_iob;
    return f && i >= 0 && i < NSTREAM && g_st[i].used ? &g_st[i] : NULL;
}
static WFILE *new_stream(int fd, int flag) {
    for (int i = 3; i < NSTREAM; i++)
        if (!g_st[i].used) {
            memset(&g_st[i], 0, sizeof g_st[i]);
            g_st[i].used = 1; g_st[i].fd = fd; g_st[i].unget = -1;
            memset(&g_iob[i], 0, sizeof g_iob[i]);
            g_iob[i].file = fd; g_iob[i].flag = flag;
            return &g_iob[i];
        }
    *ms_errno_ptr() = 24;
    return NULL;
}
static int st_flush(Stream *s, WFILE *f) {
    if (s->last == 2 && s->pos) {
        size_t n = s->pos;
        s->pos = 0;
        if (raw_write(s->fd, s->buf, n)) { f->flag |= IOERR; return -1; }
    }
    return 0;
}
static int st_alloc(Stream *s) {
    if (s->buf) return 0;
    s->size = 4096;
    s->buf = malloc(s->size);
    return s->buf ? 0 : -1;
}
static void st_to_write(Stream *s) {
    if (s->last == 1) {                         /* what was read ahead goes back, so that the file position is the program's */
        if (s->len > s->pos) lseek(s->fd, -(long)(s->len - s->pos), SEEK_CUR);
        s->pos = s->len = 0;
        s->unget = -1;
    }
    s->last = 2;
}
static int st_write(Stream *s, WFILE *f, const char *p, size_t n) {
    st_to_write(s);
    int text = s->fd < NFD && g_text[s->fd];
    if (s->nbf || st_alloc(s)) {
        if (!text) { if (raw_write(s->fd, p, n)) { f->flag |= IOERR; return -1; } return 0; }
        char tmp[1024];
        size_t k = 0;
        for (size_t i = 0; i < n; i++) {
            if (p[i] == '\n') tmp[k++] = '\r';
            tmp[k++] = p[i];
            if (k >= sizeof tmp - 2) { if (raw_write(s->fd, tmp, k)) { f->flag |= IOERR; return -1; } k = 0; }
        }
        if (k && raw_write(s->fd, tmp, k)) { f->flag |= IOERR; return -1; }
        return 0;
    }
    int nl = 0;
    for (size_t i = 0; i < n; i++) {
        if (s->pos + 2 > s->size && st_flush(s, f)) return -1;
        if (text && p[i] == '\n') s->buf[s->pos++] = '\r';
        s->buf[s->pos++] = (unsigned char)p[i];
        if (p[i] == '\n') nl = 1;
    }
    if (s->lbf && nl) return st_flush(s, f);
    return 0;
}
static long st_fill(Stream *s, WFILE *f) {
    if (s->last == 2 && st_flush(s, f)) return -1;
    s->last = 1;
    if (st_alloc(s)) return -1;
    if (s->fd == 0) for (int i = 1; i <= 2; i++) if (g_st[i].used && g_st[i].pos) st_flush(&g_st[i], &g_iob[i]);   /* the prompt before the answer */
    long r;
    do r = read(s->fd, s->buf, s->size); while (r < 0 && errno == EINTR);
    s->pos = 0;
    s->len = r > 0 ? (size_t)r : 0;
    if (r < 0) { f->flag |= IOERR; seterr(); }
    if (r == 0) f->flag |= IOEOF;
    return r;
}
static int st_getc(Stream *s, WFILE *f) {
    if (s->last == 2 && st_flush(s, f)) return -1;
    if (s->unget >= 0) { int c = s->unget; s->unget = -1; s->last = 1; return c; }
    if (s->pos >= s->len && st_fill(s, f) <= 0) return -1;
    s->last = 1;
    int c = s->buf[s->pos++];
    if (c == '\r' && s->fd < NFD && g_text[s->fd]) {
        if (s->pos >= s->len && st_fill(s, f) <= 0) { f->flag &= ~IOEOF; return '\r'; }
        if (s->buf[s->pos] == '\n') { s->pos++; return '\n'; }
    }
    return c;
}
static long long st_tell(Stream *s) {
    long cur = lseek(s->fd, 0, SEEK_CUR);
    if (cur < 0) { seterr(); return -1; }
    if (s->last == 1) cur -= (long)(s->len - s->pos) + (s->unget >= 0);
    if (s->last == 2) cur += (long)s->pos;
    return cur;
}
static int st_seek(Stream *s, WFILE *f, long long off, int whence) {
    if (s->last == 2 && st_flush(s, f)) return -1;
    if (whence == SEEK_CUR && s->last == 1) off -= (long long)(s->len - s->pos) + (s->unget >= 0);
    s->pos = s->len = 0;
    s->unget = -1;
    s->last = 0;
    if (lseek(s->fd, (long)off, whence) < 0) { seterr(); return -1; }
    f->flag &= ~IOEOF;
    return 0;
}
static void std_init(void) {
    for (int i = 0; i < 3; i++) {
        memset(&g_st[i], 0, sizeof g_st[i]);
        g_st[i].used = 1; g_st[i].fd = i; g_st[i].unget = -1;
        g_iob[i].file = i;
        g_iob[i].flag = i ? IOWRT : IOREAD;
        g_text[i] = 1;
    }
    g_st[2].nbf = 1;                            /* standard error: not buffered */
    if (isatty(1)) g_st[1].nbf = 1;             /* standard output: a terminal sees every write at once, a file or a pipe gets blocks */
}
static void flush_all(void) {
    io_lock();
    for (int i = 0; i < NSTREAM; i++) if (g_st[i].used && g_st[i].last == 2) st_flush(&g_st[i], &g_iob[i]);
    io_unlock();
}

/* fopen's mode: r, w, a, + and b or t (the rest of Microsoft's letters are accepted and do nothing) */
static int mode_flags(const char *m, int *oflag, int *flag) {
    switch (*m) {
    case 'r': *oflag = O_MS_RDONLY; *flag = IOREAD; break;
    case 'w': *oflag = O_MS_WRONLY | O_MS_CREAT | O_MS_TRUNC; *flag = IOWRT; break;
    case 'a': *oflag = O_MS_WRONLY | O_MS_CREAT | O_MS_APPEND; *flag = IOWRT; break;
    default: *ms_errno_ptr() = MS_EINVAL; return -1;
    }
    for (const char *p = m + 1; *p && *p != ','; p++) {
        if (*p == '+') { *oflag = (*oflag & ~3) | O_MS_RDWR; *flag = IORW; }
        else if (*p == 'b') *oflag |= O_MS_BINARY;
        else if (*p == 't') *oflag |= O_MS_TEXT;
        else if (*p == 'x') *oflag |= O_MS_EXCL;
    }
    return 0;
}
static WFILE *open_stream(const char *name, const char *mode) {
    int oflag, flag;
    if (!name || !mode || mode_flags(mode, &oflag, &flag)) { *ms_errno_ptr() = MS_EINVAL; return NULL; }
    int fd = lowio_open(name, oflag, 0x180);
    if (fd < 0) return NULL;
    io_lock();
    WFILE *f = new_stream(fd, flag);
    io_unlock();
    if (!f) close(fd);
    return f;
}
static WINAPI WFILE *ms_fopen(const char *name, const char *mode) { return open_stream(name, mode); }
static WINAPI WFILE *ms__fsopen(const char *name, const char *mode, int share) { return open_stream(name, mode); }
static WINAPI WFILE *ms__wfopen(const wch *name, const wch *mode) {
    char *n = u8_of(name), *m = u8_of(mode);
    WFILE *f = n && m ? open_stream(n, m) : NULL;
    free(n); free(m);
    return f;
}
static WINAPI WFILE *ms__fdopen(int fd, const char *mode) {
    int oflag, flag;
    if (!mode || mode_flags(mode, &oflag, &flag)) return NULL;
    if (fd >= 0 && fd < NFD && (oflag & (O_MS_BINARY | O_MS_TEXT))) g_text[fd] = !(oflag & O_MS_BINARY);
    io_lock();
    WFILE *f = new_stream(fd, flag);
    io_unlock();
    return f;
}
static WINAPI WFILE *ms__wfdopen(int fd, const wch *mode) { char *m = u8_of(mode); WFILE *f = m ? ms__fdopen(fd, m) : NULL; free(m); return f; }
static WINAPI WFILE *ms_freopen(const char *name, const char *mode, WFILE *f) {
    Stream *s = st_of(f);
    if (!s) { *ms_errno_ptr() = MS_EINVAL; return NULL; }
    int oflag, flag;
    if (mode_flags(mode, &oflag, &flag)) return NULL;
    io_lock();
    st_flush(s, f);
    int fd = name ? lowio_open(name, oflag, 0x180) : -1;
    if (name && fd < 0) { io_unlock(); return NULL; }
    if (fd >= 0 && fd != s->fd) { dup2(fd, s->fd); if (s->fd < NFD) g_text[s->fd] = g_text[fd]; close(fd); }
    s->pos = s->len = 0; s->unget = -1; s->last = 0;
    f->flag = flag;
    io_unlock();
    return f;
}
static WINAPI int ms_fclose(WFILE *f) {
    Stream *s = st_of(f);
    if (!s) { *ms_errno_ptr() = MS_EINVAL; return -1; }
    io_lock();
    int r = st_flush(s, f);
    forget_osf(s->fd);
    if (close(s->fd) < 0) r = -1;
    free(s->buf);
    s->used = 0;
    f->flag = 0;
    io_unlock();
    return r ? -1 : 0;
}
static WINAPI int ms__fcloseall(void) {
    int n = 0;
    for (int i = 3; i < NSTREAM; i++) if (g_st[i].used) { ms_fclose(&g_iob[i]); n++; }
    return n;
}
static WINAPI int ms_fflush(WFILE *f) {
    if (!f) { flush_all(); return 0; }
    Stream *s = st_of(f);
    if (!s) return 0;
    io_lock();
    int r = s->last == 2 ? st_flush(s, f) : 0;
    io_unlock();
    return r ? -1 : 0;
}
static WINAPI int ms__flushall(void) { flush_all(); return 0; }
static WINAPI size_t ms_fwrite(const void *p, size_t size, size_t n, WFILE *f) {
    Stream *s = st_of(f);
    if (!s || !size || !n) return 0;
    io_lock();
    int r = st_write(s, f, p, size * n);
    io_unlock();
    return r ? 0 : n;
}
static WINAPI size_t ms_fread(void *p, size_t size, size_t n, WFILE *f) {
    Stream *s = st_of(f);
    if (!s || !size || !n) return 0;
    size_t want = size * n, got = 0;
    unsigned char *o = p;
    io_lock();
    int text = s->fd < NFD && g_text[s->fd];
    while (got < want) {
        if (!text && s->unget < 0 && s->pos < s->len) {          /* binary: whole pieces of the buffer */
            size_t k = s->len - s->pos < want - got ? s->len - s->pos : want - got;
            memcpy(o + got, s->buf + s->pos, k);
            s->pos += k;
            got += k;
            continue;
        }
        int c = st_getc(s, f);
        if (c < 0) break;
        o[got++] = (unsigned char)c;
    }
    io_unlock();
    return got / size;
}
static WINAPI int ms_fgetc(WFILE *f) {
    Stream *s = st_of(f);
    if (!s) return -1;
    io_lock();
    int c = st_getc(s, f);
    io_unlock();
    return c;
}
static WINAPI int ms_getchar(void) { return ms_fgetc(&g_iob[0]); }
static WINAPI int ms__filbuf(WFILE *f) { f->cnt = 0; return ms_fgetc(f); }
static WINAPI int ms_fputc(int c, WFILE *f) {
    Stream *s = st_of(f);
    char ch = (char)c;
    if (!s) return -1;
    io_lock();
    int r = st_write(s, f, &ch, 1);
    io_unlock();
    return r ? -1 : (unsigned char)c;
}
static WINAPI int ms__flsbuf(int c, WFILE *f) { f->cnt = 0; return ms_fputc(c, f); }
static WINAPI int ms_putchar(int c) { return ms_fputc(c, &g_iob[1]); }
static WINAPI int ms_ungetc(int c, WFILE *f) {
    Stream *s = st_of(f);
    if (!s || c == -1) return -1;
    io_lock();
    if (s->last == 2) st_flush(s, f);
    s->last = 1;
    s->unget = (unsigned char)c;
    f->flag &= ~IOEOF;
    io_unlock();
    return (unsigned char)c;
}
static WINAPI char *ms_fgets(char *buf, int n, WFILE *f) {
    Stream *s = st_of(f);
    if (!s || n <= 0) return NULL;
    int i = 0;
    io_lock();
    while (i < n - 1) {
        int c = st_getc(s, f);
        if (c < 0) break;
        buf[i++] = (char)c;
        if (c == '\n') break;
    }
    io_unlock();
    if (!i) return NULL;
    buf[i] = 0;
    return buf;
}
static WINAPI int ms_fputs(const char *str, WFILE *f) {
    Stream *s = st_of(f);
    if (!s) return -1;
    io_lock();
    int r = st_write(s, f, str, strlen(str));
    io_unlock();
    return r ? -1 : 0;
}
static WINAPI int ms_puts(const char *str) {
    Stream *s = &g_st[1];
    io_lock();
    int r = st_write(s, &g_iob[1], str, strlen(str));
    if (!r) r = st_write(s, &g_iob[1], "\n", 1);
    io_unlock();
    return r ? -1 : 0;
}
static WINAPI int ms_feof(WFILE *f) { return f && (f->flag & IOEOF) ? IOEOF : 0; }
static WINAPI int ms_ferror(WFILE *f) { return f && (f->flag & IOERR) ? IOERR : 0; }
static WINAPI void ms_clearerr(WFILE *f) { if (f) f->flag &= ~(IOEOF | IOERR); }
static WINAPI int ms__fileno(WFILE *f) { Stream *s = st_of(f); if (!s) { *ms_errno_ptr() = MS_EINVAL; return -1; } return s->fd; }
static WINAPI long long ms__ftelli64(WFILE *f) {
    Stream *s = st_of(f);
    if (!s) { *ms_errno_ptr() = MS_EINVAL; return -1; }
    io_lock();
    long long r = st_tell(s);
    io_unlock();
    return r;
}
static WINAPI int ms_ftell(WFILE *f) { long long r = ms__ftelli64(f); return r > 0x7FFFFFFF ? -1 : (int)r; }
static WINAPI int ms__fseeki64(WFILE *f, long long off, int whence) {
    Stream *s = st_of(f);
    if (!s || whence < 0 || whence > 2) { *ms_errno_ptr() = MS_EINVAL; return -1; }
    io_lock();
    int r = st_seek(s, f, off, whence);
    io_unlock();
    return r;
}
static WINAPI int ms_fseek(WFILE *f, int off, int whence) { return ms__fseeki64(f, off, whence); }
static WINAPI void ms_rewind(WFILE *f) { ms__fseeki64(f, 0, SEEK_SET); if (f) f->flag &= ~IOERR; }
static WINAPI int ms_fgetpos(WFILE *f, long long *pos) { long long r = ms__ftelli64(f); if (r < 0) return -1; *pos = r; return 0; }
static WINAPI int ms_fsetpos(WFILE *f, const long long *pos) { return ms__fseeki64(f, *pos, SEEK_SET); }
static WINAPI int ms_setvbuf(WFILE *f, char *buf, int mode, size_t size) {
    Stream *s = st_of(f);
    if (!s) return -1;
    io_lock();
    st_flush(s, f);
    s->nbf = mode == 4;                         /* _IONBF; _IOLBF (0x40) is full buffering in msvcrt as well */
    s->lbf = 0;
    io_unlock();
    return 0;
}
static WINAPI void ms_setbuf(WFILE *f, char *buf) { ms_setvbuf(f, buf, buf ? 0 : 4, 512); }
static WINAPI WFILE *ms_tmpfile(void) {
    const char *t = getenv("TEMP");
    char tmpl[1100], native[1024];
    for (int i = 0; i < 1000; i++) {
        snprintf(tmpl, sizeof tmpl, "%s\\t%x%x.tmp", t ? t : "C:\\tmp", (unsigned)getpid() & 0xFFFF, (unsigned)i);
        if (native_path(tmpl, native, sizeof native)) return NULL;
        int fd = open(native, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0) continue;
        unlink(native);                          /* gone when it is closed */
        g_text[fd] = 0;
        io_lock();
        WFILE *f = new_stream(fd, IORW);
        io_unlock();
        if (!f) close(fd);
        return f;
    }
    *ms_errno_ptr() = 17;
    return NULL;
}
static WINAPI WFILE *ms___iob_func(void) { return g_iob; }

/* ---------------------------------------------------------------- printf */

typedef struct { char *b; size_t n, cap; int bad; } Sb;
static void sb_put(Sb *s, const char *p, size_t n) {
    if (s->n + n + 1 > s->cap) {
        size_t cap = (s->n + n + 1) * 2 + 64;
        char *b = realloc(s->b, cap);
        if (!b) { s->bad = 1; return; }
        s->b = b;
        s->cap = cap;
    }
    memcpy(s->b + s->n, p, n);
    s->n += n;
    s->b[s->n] = 0;
}
static void sb_pad(Sb *s, char c, int n) { for (int i = 0; i < n; i++) sb_put(s, &c, 1); }

#define F_LEFT 1
#define F_PLUS 2
#define F_SPACE 4
#define F_ALT 8
#define F_ZERO 16

/* the body (digits), its prefix (sign, 0x) and the width: zero padding goes between prefix and body */
static void emit(Sb *o, const char *prefix, const char *body, size_t blen, int flags, int width, int zero_ok) {
    int len = (int)(strlen(prefix) + blen);
    int pad = width > len ? width - len : 0;
    if (!(flags & F_LEFT) && !((flags & F_ZERO) && zero_ok)) sb_pad(o, ' ', pad);
    sb_put(o, prefix, strlen(prefix));
    if (!(flags & F_LEFT) && (flags & F_ZERO) && zero_ok) sb_pad(o, '0', pad);
    sb_put(o, body, blen);
    if (flags & F_LEFT) sb_pad(o, ' ', pad);
}
static void fmt_int(Sb *o, uint64_t mag, int neg, int base, int upper, int flags, int width, int prec, char conv) {
    char d[80];
    int n = 0;
    const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    while (mag) { d[n++] = dig[mag % (unsigned)base]; mag /= (unsigned)base; }
    char body[100];
    int k = 0;
    int minimum = prec < 0 ? 1 : prec;
    if (conv == 'o' && (flags & F_ALT) && n >= minimum) minimum = n + 1;
    for (int i = n; i < minimum; i++) body[k++] = '0';
    while (n) body[k++] = d[--n];
    char prefix[4] = "";
    if (neg) strcpy(prefix, "-");
    else if ((conv == 'd' || conv == 'i') && (flags & F_PLUS)) strcpy(prefix, "+");
    else if ((conv == 'd' || conv == 'i') && (flags & F_SPACE)) strcpy(prefix, " ");
    if ((conv == 'x' || conv == 'X') && (flags & F_ALT) && k && !(k == 1 && body[0] == '0')) strcpy(prefix, conv == 'x' ? "0x" : "0X");
    emit(o, prefix, body, (size_t)k, flags, width, prec < 0);
}

/* Exact decimal digits of a double: the integer part, and the fraction one digit at a time, with a big number of 32-bit limbs (enough for 2^1074). */
typedef struct { uint32_t d[40]; int n; } Big;
static void big_set(Big *b, uint64_t v) { b->n = 0; while (v) { b->d[b->n++] = (uint32_t)v; v >>= 32; } }
static void big_shl(Big *b, int bits) {
    int words = bits / 32, r = bits % 32;
    if (!b->n) return;
    for (int i = b->n - 1; i >= 0; i--) b->d[i + words] = b->d[i];
    for (int i = 0; i < words; i++) b->d[i] = 0;
    b->n += words;
    if (r) {
        uint32_t carry = 0;
        for (int i = 0; i < b->n; i++) { uint32_t v = b->d[i]; b->d[i] = v << r | carry; carry = v >> (32 - r); }
        if (carry) b->d[b->n++] = carry;
    }
}
static uint32_t big_div(Big *b, uint32_t m) {
    uint64_t r = 0;
    for (int i = b->n - 1; i >= 0; i--) { uint64_t v = r << 32 | b->d[i]; b->d[i] = (uint32_t)(v / m); r = v % m; }
    while (b->n && !b->d[b->n - 1]) b->n--;
    return (uint32_t)r;
}
static void big_mul(Big *b, uint32_t m) {
    uint64_t carry = 0;
    for (int i = 0; i < b->n; i++) { uint64_t v = (uint64_t)b->d[i] * m + carry; b->d[i] = (uint32_t)v; carry = v >> 32; }
    if (carry) b->d[b->n++] = (uint32_t)carry;
}
/* the bits from position s up (the integer part of F / 2^s, at most 4 bits here), taken out of b */
static uint32_t big_take_above(Big *b, int s) {
    int w = s / 32, r = s % 32;
    uint64_t v = 0;
    if (w < b->n) v = b->d[w] >> r;
    if (w + 1 < b->n && r) v |= (uint64_t)b->d[w + 1] << (32 - r);
    if (w < b->n) b->d[w] &= r ? (1u << r) - 1 : 0;
    for (int i = w + 1; i < b->n; i++) b->d[i] = 0;
    while (b->n && !b->d[b->n - 1]) b->n--;
    return (uint32_t)v;
}
/* digits of |v|: the integer digits (*dp of them, none for 0) then nfrac digits of the fraction, as characters, in out */
static int exact_digits(double v, char *out, int cap, int nfrac, int *dp) {
    uint64_t bits;
    memcpy(&bits, &v, 8);
    int ex = (int)(bits >> 52 & 0x7FF);
    uint64_t m = bits & ((1ull << 52) - 1);
    int e;
    if (ex) { m |= 1ull << 52; e = ex - 1075; } else e = -1074;
    Big ip, fr;
    int s = 0;
    if (e >= 0) { big_set(&ip, m); big_shl(&ip, e); big_set(&fr, 0); }
    else {
        s = -e;
        big_set(&ip, s < 64 ? m >> s : 0);
        big_set(&fr, s < 64 ? m & ((1ull << s) - 1) : m);
    }
    char tmp[400];
    int t = 0;
    while (ip.n && t < (int)sizeof tmp) tmp[t++] = (char)('0' + big_div(&ip, 10));
    int k = 0;
    while (t && k < cap) out[k++] = tmp[--t];
    *dp = k;
    for (int i = 0; i < nfrac && k < cap; i++) {
        if (!fr.n) { out[k++] = '0'; continue; }
        big_mul(&fr, 10);
        out[k++] = (char)('0' + big_take_above(&fr, s));
    }
    return k;
}
/* rounds the digit string at position pos (the digits from pos on go): half away from zero; returns 1 when a carry made a new leading digit */
static int round_at(char *d, int len, int pos) {
    if (pos < 0 || pos >= len) return 0;
    int up = d[pos] >= '5';
    for (int i = pos; i < len; i++) d[i] = '0';
    if (!up) return 0;
    for (int i = pos - 1; i >= 0; i--) {
        if (d[i] == '9') { d[i] = '0'; continue; }
        d[i]++;
        return 0;
    }
    memmove(d + 1, d, (size_t)len - 1);
    d[0] = '1';
    return 1;
}
/* msvcrt's digits keep 17 significant ones; the rest are zeros (tests/win/src/mscrt.c) */
static void cap17(char *d, int len) {
    int f = 0;
    while (f < len && d[f] == '0') f++;
    if (f + 17 < len) {
        int c = round_at(d, len, f + 17);
        (void)c;
    }
}
static void fmt_float(Sb *o, double v, char conv, int flags, int width, int prec) {
    int upper = conv == 'E' || conv == 'G' || conv == 'F' || conv == 'A';
    char lc = (char)(conv | 32);
    int neg = signbit(v) != 0;
    char prefix[3] = "";
    if (neg) strcpy(prefix, "-");
    else if (flags & F_PLUS) strcpy(prefix, "+");
    else if (flags & F_SPACE) strcpy(prefix, " ");
    if (prec < 0) prec = lc == 'a' ? 13 : 6;
    char body[1200];
    int k = 0;
    if (isinf(v) || isnan(v)) {                 /* msvcrt's 1.#INF, 1.#IND (the indefinite NaN), 1.#QNAN, 1.#SNAN */
        uint64_t bits;
        memcpy(&bits, &v, 8);
        const char *w = isinf(v) ? "#INF" : (bits & 0x000FFFFFFFFFFFFFull) == 0x0008000000000000ull && neg ? "#IND"
                      : (bits & 0x0008000000000000ull) ? "#QNAN" : "#SNAN";
        if (lc == 'g') { k = snprintf(body, sizeof body, "1.%s", w); }
        else {
            k = snprintf(body, sizeof body, "1.%.*s", prec, w);
            while (k < 2 + prec) body[k++] = '0';
            if (lc == 'e') k += snprintf(body + k, sizeof body - (size_t)k, "%c+000", upper ? 'E' : 'e');
        }
        emit(o, prefix, body, (size_t)k, flags & ~F_ZERO, width, 0);
        return;
    }
    if (lc == 'a') {                            /* hexadecimal: 0x1.hhhhp+e */
        uint64_t bits;
        memcpy(&bits, &v, 8);
        int ex = (int)(bits >> 52 & 0x7FF);
        uint64_t m = bits & ((1ull << 52) - 1);
        int e2 = ex ? ex - 1023 : (m ? -1022 : 0);
        k = snprintf(body, sizeof body, upper ? "%c.%.*llXP%+d" : "%c.%.*llxp%+d", ex ? '1' : '0', prec > 13 ? 13 : prec,
                     (unsigned long long)(prec >= 13 ? m : m >> (4 * (13 - prec))), e2);
        char px[5];
        snprintf(px, sizeof px, "%s%s", prefix, upper ? "0X" : "0x");
        emit(o, px, body, (size_t)k, flags, width, 1);
        return;
    }
    double a = fabs(v);
    char d[1200];
    int dp, len;
    if (lc == 'f') {
        len = exact_digits(a, d, (int)sizeof d - 2, prec + 2, &dp);
        cap17(d, len);
        if (round_at(d, len, dp + prec)) { dp++; len++; }
        if (dp == 0) body[k++] = '0';
        for (int i = 0; i < dp; i++) body[k++] = d[i];
        if (prec || (flags & F_ALT)) body[k++] = '.';
        for (int i = 0; i < prec; i++) body[k++] = d[dp + i];
        emit(o, prefix, body, (size_t)k, flags, width, 1);
        return;
    }
    /* e and g: the first significant digit, the exponent, rounding at P significant digits */
    int P = lc == 'g' ? (prec ? prec : 1) : prec + 1;
    int f0 = 0, E = 0;
    int zero = a == 0;
    if (!zero) {
        len = exact_digits(a, d, (int)sizeof d - 2, 1100, &dp);
        while (f0 < len && d[f0] == '0') f0++;
        len = f0 + P + 20 < len ? f0 + P + 20 : len;
        cap17(d, len);
        if (round_at(d, len, f0 + P) && f0 > 0) f0--;
        else if (d[0] != '0' && f0 > 0) f0 = 0;
        while (f0 < len && d[f0] == '0') f0++;
        if (dp == 0 && f0 == 0) dp = 1;          /* (a carry into a new leading digit) */
        E = dp - f0 - 1;
    } else {
        len = P + 2;
        memset(d, '0', (size_t)len);
    }
    int use_e = lc == 'e' || (lc == 'g' && !zero && (E < -4 || E >= P));
    if (lc == 'g' && !use_e) {                  /* %f with P - 1 - E digits after the point */
        int fp = P - 1 - (zero ? 0 : E);
        len = exact_digits(a, d, (int)sizeof d - 2, fp + 2, &dp);
        cap17(d, len);
        if (round_at(d, len, dp + fp)) { dp++; len++; }
        if (dp == 0) body[k++] = '0';
        for (int i = 0; i < dp; i++) body[k++] = d[i];
        int point = k;
        body[k++] = '.';
        for (int i = 0; i < fp; i++) body[k++] = d[dp + i];
        if (!(flags & F_ALT)) { while (k > point + 1 && body[k - 1] == '0') k--; if (k == point + 1) k = point; }
        emit(o, prefix, body, (size_t)k, flags, width, 1);
        return;
    }
    int digits = lc == 'g' ? P : prec + 1;
    body[k++] = zero ? '0' : d[f0];
    int point = k;
    if (digits > 1 || (flags & F_ALT)) body[k++] = '.';
    for (int i = 1; i < digits; i++) body[k++] = zero ? '0' : d[f0 + i];
    if (lc == 'g' && !(flags & F_ALT)) { while (k > point + 1 && body[k - 1] == '0') k--; if (k == point + 1) k = point; }
    k += snprintf(body + k, sizeof body - (size_t)k, "%c%c%03d", upper ? 'E' : 'e', E < 0 ? '-' : '+', E < 0 ? -E : E);
    emit(o, prefix, body, (size_t)k, flags, width, 1);
}
static void put_wide(Sb *o, const wch *w, int prec, int flags, int width) {
    char *s = u8_of(w ? w : (const wch *)u"(null)");
    size_t n = s ? strlen(s) : 0;
    if (prec >= 0 && (size_t)prec < n) n = (size_t)prec;
    emit(o, "", s ? s : "", n, flags & ~F_ZERO, width, 0);
    free(s);
}
/* The conversions of msvcrt's printf family. Lengths: h (hh too), l (32 bits for integers, wide for c and s), ll, I64, I32, I (64), L (double), z, j and t
 * (64); w is wide. In the wide functions %s and %c are wide and %S, %C narrow, the other way round in the narrow ones. %n is refused, as Windows 11's
 * msvcrt.dll refuses it: the output stops there and the call fails (-1). */
static int format(Sb *o, const char *fmt, ms_va_list *ap, int wide) {
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { sb_put(o, p, 1); continue; }
        const char *start = p;
        p++;
        int flags = 0, width = -1, prec = -1;
        for (;; p++) {
            if (*p == '-') flags |= F_LEFT;
            else if (*p == '+') flags |= F_PLUS;
            else if (*p == ' ') flags |= F_SPACE;
            else if (*p == '#') flags |= F_ALT;
            else if (*p == '0') flags |= F_ZERO;
            else break;
        }
        if (*p == '*') { width = MS_ARG(*ap, int); if (width < 0) { flags |= F_LEFT; width = -width; } p++; }
        else { width = 0; while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0'); }
        if (*p == '.') {
            p++;
            if (*p == '*') { prec = MS_ARG(*ap, int); if (prec < 0) prec = -1; p++; }
            else { prec = 0; while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0'); }
        }
        int size = 0;                           /* 0 int, 1 short, 2 64 bits, 4 wide (for c and s), 3 narrow (h for c and s) */
        for (;;) {
            if (*p == 'h') { size = 1; p++; if (*p == 'h') p++; }
            else if (*p == 'l') { p++; if (*p == 'l') { size = 2; p++; } else size = 4; }
            else if (*p == 'I' && p[1] == '6' && p[2] == '4') { size = 2; p += 3; }
            else if (*p == 'I' && p[1] == '3' && p[2] == '2') { size = 0; p += 3; }
            else if (*p == 'I') { size = 2; p++; }
            else if (*p == 'L' || *p == 'q') { size = 2; p++; }
            else if (*p == 'z' || *p == 'j' || *p == 't') { size = 2; p++; }
            else if (*p == 'w') { size = 4; p++; }
            else break;
        }
        char c = *p;
        if (!c) { sb_put(o, start, strlen(start)); break; }
        switch (c) {
        case 'd': case 'i': {
            int64_t v = size == 2 ? MS_ARG(*ap, long long) : MS_ARG(*ap, int);
            if (size == 1) v = (short)v;
            fmt_int(o, v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v, v < 0, 10, 0, flags, width, prec, c);
            break;
        }
        case 'u': case 'o': case 'x': case 'X': {
            uint64_t v = size == 2 ? MS_ARG(*ap, unsigned long long) : MS_ARG(*ap, unsigned);
            if (size == 1) v = (unsigned short)v;
            fmt_int(o, v, 0, c == 'u' ? 10 : c == 'o' ? 8 : 16, c == 'X', flags, width, prec, c);
            break;
        }
        case 'p': {
            char b[20];
            int n = snprintf(b, sizeof b, "%016llX", (unsigned long long)(uintptr_t)MS_ARG(*ap, void *));
            emit(o, "", b, (size_t)n, flags & ~F_ZERO, width, 0);
            break;
        }
        case 'c': case 'C': {
            int w = (c == 'C') != (wide != 0);
            if (size == 4) w = 1;
            if (size == 1) w = 0;
            int ch = MS_ARG(*ap, int);
            if (w) { wch two[2] = { (wch)ch, 0 }; put_wide(o, two, -1, flags, width); }
            else { char one = (char)ch; emit(o, "", &one, 1, flags & ~F_ZERO, width, 0); }
            break;
        }
        case 's': case 'S': {
            int w = (c == 'S') != (wide != 0);
            if (size == 4) w = 1;
            if (size == 1) w = 0;
            if (w) put_wide(o, MS_ARG(*ap, const wch *), prec, flags, width);
            else {
                const char *s = MS_ARG(*ap, const char *);
                if (!s) s = "(null)";
                size_t n = strlen(s);
                if (prec >= 0 && (size_t)prec < n) n = (size_t)prec;
                emit(o, "", s, n, flags & ~F_ZERO, width, 0);
            }
            break;
        }
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A':
            fmt_float(o, MS_ARG(*ap, double), c, flags, width, prec);
            break;
        case 'n':
            (void)MS_ARG(*ap, void *);
            return -1;
        case '%':
            sb_put(o, "%", 1);
            break;
        default:                                /* an unknown conversion: the characters as they are */
            sb_put(o, start, (size_t)(p - start + 1));
        }
    }
    return o->bad ? -1 : 0;
}
static char *wfmt_u8(const wch *fmt) { return u8_of(fmt); }
/* the narrow family writes bytes; the wide one formats in UTF-8 and hands back UTF-16 */
static int vprint_stream(WFILE *f, const char *fmt, ms_va_list ap, int wide) {
    Stream *s = st_of(f);
    if (!s || !fmt) { *ms_errno_ptr() = MS_EINVAL; return -1; }
    Sb o = { 0 };
    int r = format(&o, fmt, &ap, wide);
    io_lock();
    if (o.n && st_write(s, f, o.b, o.n)) r = -1;
    io_unlock();
    int n = r < 0 ? -1 : (int)o.n;
    if (wide && n >= 0) { wch *w = malloc((o.n + 1) * 2); n = w ? (int)u16_of(o.b, w, o.n + 1) : -1; free(w); }
    free(o.b);
    return n;
}
static WINAPI int ms_vfprintf(WFILE *f, const char *fmt, ms_va_list ap) { return vprint_stream(f, fmt, ap, 0); }
static WINAPI int ms_vprintf(const char *fmt, ms_va_list ap) { return vprint_stream(&g_iob[1], fmt, ap, 0); }
static WINAPI int ms_fprintf(WFILE *f, const char *fmt, ...) { ms_va_list ap; MS_START(ap, fmt); int r = vprint_stream(f, fmt, ap, 0); MS_END(ap); return r; }
static WINAPI int ms_printf(const char *fmt, ...) { ms_va_list ap; MS_START(ap, fmt); int r = vprint_stream(&g_iob[1], fmt, ap, 0); MS_END(ap); return r; }
static int vwprint_stream(WFILE *f, const wch *fmt, ms_va_list ap) {
    char *f8 = wfmt_u8(fmt);
    int r = f8 ? vprint_stream(f, f8, ap, 1) : -1;
    free(f8);
    return r;
}
static WINAPI int ms_vfwprintf(WFILE *f, const wch *fmt, ms_va_list ap) { return vwprint_stream(f, fmt, ap); }
static WINAPI int ms_vwprintf(const wch *fmt, ms_va_list ap) { return vwprint_stream(&g_iob[1], fmt, ap); }
static WINAPI int ms_fwprintf(WFILE *f, const wch *fmt, ...) { ms_va_list ap; MS_START(ap, fmt); int r = vwprint_stream(f, fmt, ap); MS_END(ap); return r; }
static WINAPI int ms_wprintf(const wch *fmt, ...) { ms_va_list ap; MS_START(ap, fmt); int r = vwprint_stream(&g_iob[1], fmt, ap); MS_END(ap); return r; }
/* into a buffer: n < 0 is "no limit" (sprintf); c99: snprintf's rules (the length it needed, the buffer always ends in a NUL), else _snprintf's (-1 when it
 * does not fit, and then no NUL) */
static int vprint_buf(char *buf, long n, const char *fmt, ms_va_list ap, int c99) {
    Sb o = { 0 };
    if (format(&o, fmt, &ap, 0) < 0) { if (buf && n > 0) { size_t k = o.n < (size_t)n ? o.n : (size_t)n - 1; memcpy(buf, o.b, k); buf[k] = 0; } free(o.b); return -1; }
    int len = (int)o.n;
    if (n < 0) { memcpy(buf, o.b ? o.b : "", o.n + 1); }
    else if (c99) { if (n > 0) { size_t k = o.n < (size_t)n ? o.n : (size_t)n - 1; if (k) memcpy(buf, o.b, k); buf[k] = 0; } }
    else {
        if (o.n > (size_t)n) { if (n) memcpy(buf, o.b, (size_t)n); len = -1; }
        else { if (o.n) memcpy(buf, o.b, o.n); if (o.n < (size_t)n) buf[o.n] = 0; }
    }
    free(o.b);
    return len;
}
static WINAPI int ms_vsprintf(char *b, const char *fmt, ms_va_list ap) { return vprint_buf(b, -1, fmt, ap, 0); }
static WINAPI int ms__vsnprintf(char *b, size_t n, const char *fmt, ms_va_list ap) { return vprint_buf(b, (long)n, fmt, ap, 0); }
static WINAPI int ms_vsnprintf(char *b, size_t n, const char *fmt, ms_va_list ap) { return vprint_buf(b, (long)n, fmt, ap, 1); }
static WINAPI int ms__vscprintf(const char *fmt, ms_va_list ap) { Sb o = { 0 }; int r = format(&o, fmt, &ap, 0); free(o.b); return r < 0 ? -1 : (int)o.n; }
static WINAPI int ms_sprintf(char *b, const char *fmt, ...) { ms_va_list ap; MS_START(ap, fmt); int r = vprint_buf(b, -1, fmt, ap, 0); MS_END(ap); return r; }
static WINAPI int ms__snprintf(char *b, size_t n, const char *fmt, ...) { ms_va_list ap; MS_START(ap, fmt); int r = vprint_buf(b, (long)n, fmt, ap, 0); MS_END(ap); return r; }
static WINAPI int ms_snprintf(char *b, size_t n, const char *fmt, ...) { ms_va_list ap; MS_START(ap, fmt); int r = vprint_buf(b, (long)n, fmt, ap, 1); MS_END(ap); return r; }
static WINAPI int ms__scprintf(const char *fmt, ...) { ms_va_list ap; MS_START(ap, fmt); int r = ms__vscprintf(fmt, ap); MS_END(ap); return r; }
static int vwprint_buf(wch *buf, long n, const wch *fmt, ms_va_list ap, int c99) {
    char *f8 = wfmt_u8(fmt);
    Sb o = { 0 };
    int r = f8 ? format(&o, f8, &ap, 1) : -1;
    free(f8);
    if (r < 0) { free(o.b); return -1; }
    size_t cap = o.n + 1;
    wch *w = malloc(cap * 2);
    size_t units = w ? u16_of(o.b ? o.b : "", w, cap) : 0;
    free(o.b);
    if (!w) return -1;
    int len = (int)units;
    if (n < 0) memcpy(buf, w, (units + 1) * 2);
    else if (c99) { if (n > 0) { size_t k = units < (size_t)n ? units : (size_t)n - 1; memcpy(buf, w, k * 2); buf[k] = 0; } }
    else {
        if (units > (size_t)n) { memcpy(buf, w, (size_t)n * 2); len = -1; }
        else { memcpy(buf, w, units * 2); if (units < (size_t)n) buf[units] = 0; }
    }
    free(w);
    return len;
}
static WINAPI int ms__vsnwprintf(wch *b, size_t n, const wch *fmt, ms_va_list ap) { return vwprint_buf(b, (long)n, fmt, ap, 0); }
static WINAPI int ms__snwprintf(wch *b, size_t n, const wch *fmt, ...) { ms_va_list ap; MS_START(ap, fmt); int r = vwprint_buf(b, (long)n, fmt, ap, 0); MS_END(ap); return r; }
static WINAPI int ms_swprintf(wch *b, const wch *fmt, ...) { ms_va_list ap; MS_START(ap, fmt); int r = vwprint_buf(b, -1, fmt, ap, 0); MS_END(ap); return r; }
static WINAPI int ms_vswprintf(wch *b, const wch *fmt, ms_va_list ap) { return vwprint_buf(b, -1, fmt, ap, 0); }
static WINAPI int ms__vscwprintf(const wch *fmt, ms_va_list ap) { wch big[1]; (void)big; char *f8 = wfmt_u8(fmt); Sb o = { 0 }; int r = f8 ? format(&o, f8, &ap, 1) : -1; free(f8); free(o.b); return r < 0 ? -1 : (int)o.n; }

static WINAPI wch ms_fputwc(wch c, WFILE *f) {
    char b[4];
    int n;
    if (c < 0x80) { b[0] = (char)c; n = 1; }
    else if (c < 0x800) { b[0] = (char)(0xC0 | c >> 6); b[1] = (char)(0x80 | (c & 0x3F)); n = 2; }
    else { b[0] = (char)(0xE0 | c >> 12); b[1] = (char)(0x80 | (c >> 6 & 0x3F)); b[2] = (char)(0x80 | (c & 0x3F)); n = 3; }
    return ms_fwrite(b, 1, (size_t)n, f) ? c : 0xFFFF;
}
static WINAPI int ms_fputws(const wch *s, WFILE *f) { char *u = u8_of(s); int r = u ? ms_fputs(u, f) : -1; free(u); return r; }
static WINAPI int ms__putws(const wch *s) { char *u = u8_of(s); int r = u ? ms_puts(u) : -1; free(u); return r; }
static WINAPI wch ms_fgetwc(WFILE *f) { int c = ms_fgetc(f); return c < 0 ? 0xFFFF : (wch)c; }
static WINAPI void ms_perror(const char *s) {
    char line[300];
    int n = snprintf(line, sizeof line, "%s%s%s\n", s && *s ? s : "", s && *s ? ": " : "", ms_strerror(*ms_errno_ptr()));
    ms_fflush(&g_iob[1]);
    io_lock();
    st_write(&g_st[2], &g_iob[2], line, (size_t)n);
    io_unlock();
}

/* ---------------------------------------------------------------- scanf */

typedef struct { const char *s; WFILE *f; int count; int peeked; } Src;
static int src_get(Src *in) {
    int c;
    if (in->peeked != -2) { c = in->peeked; in->peeked = -2; }
    else if (in->s) c = *in->s ? (unsigned char)*in->s++ : -1;
    else c = ms_fgetc(in->f);
    if (c >= 0) in->count++;
    return c;
}
static void src_unget(Src *in, int c) { if (c >= 0) { in->peeked = c; in->count--; } }
/* the conversions of scanf: d i u o x X n c s [set] e f g a E G p, * suppression, a width, the lengths of printf */
static int scan(Src *in, const char *fmt, ms_va_list *ap) {
    int assigned = 0, any_input = 0;
    for (const char *p = fmt; *p; p++) {
        if (*p == ' ' || (*p >= 9 && *p <= 13)) {
            int c;
            while ((c = src_get(in)) >= 0 && cls(c, C_SPACE)) {}
            src_unget(in, c);
            continue;
        }
        if (*p != '%' || p[1] == '%') {
            if (*p == '%') p++;
            int c = src_get(in);
            if (c != (unsigned char)*p) { src_unget(in, c); return c < 0 && !any_input ? -1 : assigned; }
            any_input = 1;
            continue;
        }
        p++;
        int skip = 0, width = 0, size = 0;
        if (*p == '*') { skip = 1; p++; }
        while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0');
        for (;;) {
            if (*p == 'h') { size = 1; p++; if (*p == 'h') { size = 5; p++; } }
            else if (*p == 'l') { p++; if (*p == 'l') { size = 2; p++; } else size = 4; }
            else if (*p == 'I' && p[1] == '6' && p[2] == '4') { size = 2; p += 3; }
            else if (*p == 'I' && p[1] == '3' && p[2] == '2') { size = 0; p += 3; }
            else if (*p == 'L' || *p == 'q' || *p == 'z' || *p == 'j' || *p == 't') { size = 2; p++; }
            else break;
        }
        char conv = *p;
        if (!conv) break;
        if (conv == 'n') { if (!skip) *MS_ARG(*ap, int *) = in->count; continue; }
        if (conv != 'c' && conv != '[') {
            int c;
            while ((c = src_get(in)) >= 0 && cls(c, C_SPACE)) {}
            src_unget(in, c);
        }
        if (!width) width = conv == 'c' ? 1 : 0x7FFFFFFF;
        char buf[512];
        int n = 0;
        if (conv == 'c') {
            char *dst = skip ? NULL : MS_ARG(*ap, char *);
            int got = 0;
            for (; got < width; got++) { int c = src_get(in); if (c < 0) break; if (dst) dst[got] = (char)c; }
            if (!got) return any_input || assigned ? assigned : -1;
            any_input = 1;
            if (dst) assigned++;
            continue;
        }
        if (conv == 's' || conv == '[') {
            unsigned char set[256];
            int negate = 0;
            memset(set, 0, sizeof set);
            if (conv == '[') {
                p++;
                if (*p == '^') { negate = 1; p++; }
                if (*p == ']') { set[']'] = 1; p++; }
                for (; *p && *p != ']'; p++) {
                    if (p[1] == '-' && p[2] && p[2] != ']') { for (int c = (unsigned char)p[0]; c <= (unsigned char)p[2]; c++) set[c] = 1; p += 2; }
                    else set[(unsigned char)*p] = 1;
                }
            }
            char *dst = skip ? NULL : MS_ARG(*ap, char *);
            int got = 0;
            for (; got < width; got++) {
                int c = src_get(in);
                if (c < 0) break;
                int ok = conv == 's' ? !cls(c, C_SPACE) : (set[c] != 0) != negate;
                if (!ok) { src_unget(in, c); break; }
                if (dst) dst[got] = (char)c;
            }
            if (!got) return any_input || assigned ? assigned : -1;
            any_input = 1;
            if (dst) { dst[got] = 0; assigned++; }
            continue;
        }
        /* numbers: the characters that can belong to one, then the native conversion */
        int isfloat = conv == 'e' || conv == 'f' || conv == 'g' || conv == 'a' || conv == 'E' || conv == 'G';
        for (; n < width && n < (int)sizeof buf - 1; n++) {
            int c = src_get(in);
            int ok = c >= 0 && ((c >= '0' && c <= '9') || ((c == '+' || c == '-') && (n == 0 || (isfloat && (buf[n - 1] | 32) == 'e'))) ||
                                ((c | 32) >= 'a' && (c | 32) <= 'f' && (conv == 'x' || conv == 'X' || conv == 'i' || conv == 'p' || (isfloat && (c | 32) == 'e'))) ||
                                ((c | 32) == 'x' && (conv == 'x' || conv == 'X' || conv == 'i' || conv == 'p')) || (isfloat && c == '.'));
            if (!ok) { src_unget(in, c); break; }
            buf[n] = (char)c;
        }
        buf[n] = 0;
        if (!n) return any_input || assigned ? assigned : -1;
        any_input = 1;
        char *end;
        if (isfloat) {
            double v = strtod(buf, &end);
            if (end == buf) return assigned;
            if (!skip) { if (size == 4 || size == 2) *MS_ARG(*ap, double *) = v; else *MS_ARG(*ap, float *) = (float)v; assigned++; }
            continue;
        }
        int base = conv == 'd' || conv == 'u' ? 10 : conv == 'o' ? 8 : conv == 'i' ? 0 : 16;
        unsigned long long v = (conv == 'd' || conv == 'i') ? (unsigned long long)strtoll(buf, &end, base) : strtoull(buf, &end, base);
        if (end == buf) return assigned;
        if (skip) continue;
        if (conv == 'p') *MS_ARG(*ap, void **) = (void *)(uintptr_t)v;
        else if (size == 2) *MS_ARG(*ap, long long *) = (long long)v;
        else if (size == 1) *MS_ARG(*ap, short *) = (short)v;
        else if (size == 5) *MS_ARG(*ap, char *) = (char)v;
        else *MS_ARG(*ap, int *) = (int)v;
        assigned++;
    }
    return assigned;
}
static WINAPI int ms_sscanf(const char *s, const char *fmt, ...) {
    ms_va_list ap;
    MS_START(ap, fmt);
    Src in = { s, NULL, 0, -2 };
    int r = scan(&in, fmt, &ap);
    MS_END(ap);
    return r;
}
static WINAPI int ms_vsscanf(const char *s, const char *fmt, ms_va_list ap) { Src in = { s, NULL, 0, -2 }; return scan(&in, fmt, &ap); }
static WINAPI int ms_fscanf(WFILE *f, const char *fmt, ...) {
    ms_va_list ap;
    MS_START(ap, fmt);
    Src in = { NULL, f, 0, -2 };
    int r = scan(&in, fmt, &ap);
    if (in.peeked >= 0) ms_ungetc(in.peeked, f);
    MS_END(ap);
    return r;
}
static WINAPI int ms_scanf(const char *fmt, ...) {
    ms_va_list ap;
    MS_START(ap, fmt);
    Src in = { NULL, &g_iob[0], 0, -2 };
    int r = scan(&in, fmt, &ap);
    if (in.peeked >= 0) ms_ungetc(in.peeked, &g_iob[0]);
    MS_END(ap);
    return r;
}

/* ---------------------------------------------------------------- strings and memory */

static WINAPI void *ms_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
static WINAPI void *ms_memmove(void *d, const void *s, size_t n) { return memmove(d, s, n); }
static WINAPI void *ms_memset(void *d, int c, size_t n) { return memset(d, c, n); }
static WINAPI int ms_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
static WINAPI void *ms_memchr(const void *s, int c, size_t n) { return memchr(s, c, n); }
static WINAPI int ms__memicmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = a, *y = b;
    for (size_t i = 0; i < n; i++) { int d = ms_tolower(x[i]) - ms_tolower(y[i]); if (d) return d; }
    return 0;
}
static WINAPI size_t ms_strlen(const char *s) { return strlen(s); }
static WINAPI size_t ms_strnlen(const char *s, size_t n) { size_t i = 0; while (i < n && s[i]) i++; return i; }
static WINAPI int ms_strcmp(const char *a, const char *b) { return strcmp(a, b); }
static WINAPI int ms_strncmp(const char *a, const char *b, size_t n) { return strncmp(a, b, n); }
static WINAPI int ms_strcoll(const char *a, const char *b) { return strcmp(a, b); }
static WINAPI char *ms_strcpy(char *d, const char *s) { return strcpy(d, s); }
static WINAPI char *ms_strncpy(char *d, const char *s, size_t n) { return strncpy(d, s, n); }
static WINAPI char *ms_strcat(char *d, const char *s) { return strcat(d, s); }
static WINAPI char *ms_strncat(char *d, const char *s, size_t n) { return strncat(d, s, n); }
static WINAPI char *ms_strchr(const char *s, int c) { return strchr(s, c); }
static WINAPI char *ms_strrchr(const char *s, int c) { return strrchr(s, c); }
static WINAPI char *ms_strstr(const char *h, const char *n) { return strstr(h, n); }
static WINAPI char *ms_strpbrk(const char *s, const char *a) { return strpbrk(s, a); }
static WINAPI size_t ms_strspn(const char *s, const char *a) { return strspn(s, a); }
static WINAPI size_t ms_strcspn(const char *s, const char *a) { return strcspn(s, a); }
static WINAPI size_t ms_strxfrm(char *d, const char *s, size_t n) { size_t l = strlen(s); if (n) { size_t k = l < n ? l : n - 1; memcpy(d, s, k); d[k] = 0; } return l; }
static WINAPI char *ms_strtok(char *s, const char *delim) {
    static char *save;
    if (!s) s = save;
    if (!s) return NULL;
    s += strspn(s, delim);
    if (!*s) { save = NULL; return NULL; }
    char *e = s + strcspn(s, delim);
    if (*e) { *e = 0; save = e + 1; } else save = NULL;
    return s;
}
static WINAPI char *ms__strdup(const char *s) { if (!s) return NULL; char *d = malloc(strlen(s) + 1); if (d) strcpy(d, s); else *ms_errno_ptr() = 12; return d; }
static WINAPI int ms__stricmp(const char *a, const char *b) {
    for (;; a++, b++) { int d = ms_tolower((unsigned char)*a) - ms_tolower((unsigned char)*b); if (d || !*a) return d; }
}
static WINAPI int ms__strnicmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) { int d = ms_tolower((unsigned char)a[i]) - ms_tolower((unsigned char)b[i]); if (d || !a[i]) return d; }
    return 0;
}
static WINAPI char *ms__strlwr(char *s) { for (char *p = s; *p; p++) *p = (char)ms_tolower((unsigned char)*p); return s; }
static WINAPI char *ms__strupr(char *s) { for (char *p = s; *p; p++) *p = (char)ms_toupper((unsigned char)*p); return s; }
static WINAPI char *ms__strrev(char *s) { size_t n = strlen(s); for (size_t i = 0; i < n / 2; i++) { char t = s[i]; s[i] = s[n - 1 - i]; s[n - 1 - i] = t; } return s; }

static size_t wlen(const wch *s) { size_t n = 0; while (s[n]) n++; return n; }
static WINAPI size_t ms_wcslen(const wch *s) { return wlen(s); }
static WINAPI size_t ms_wcsnlen(const wch *s, size_t n) { size_t i = 0; while (i < n && s[i]) i++; return i; }
static WINAPI int ms_wcscmp(const wch *a, const wch *b) { for (;; a++, b++) { if (*a != *b) return *a < *b ? -1 : 1; if (!*a) return 0; } }
static WINAPI int ms_wcsncmp(const wch *a, const wch *b, size_t n) {
    for (size_t i = 0; i < n; i++) { if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1; if (!a[i]) return 0; }
    return 0;
}
static WINAPI int ms__wcsicmp(const wch *a, const wch *b) {
    for (;; a++, b++) { int d = ms_towlower(*a) - ms_towlower(*b); if (d || !*a) return d; }
}
static WINAPI int ms__wcsnicmp(const wch *a, const wch *b, size_t n) {
    for (size_t i = 0; i < n; i++) { int d = ms_towlower(a[i]) - ms_towlower(b[i]); if (d || !a[i]) return d; }
    return 0;
}
static WINAPI wch *ms_wcscpy(wch *d, const wch *s) { size_t n = wlen(s); memcpy(d, s, (n + 1) * 2); return d; }
static WINAPI wch *ms_wcsncpy(wch *d, const wch *s, size_t n) { size_t i = 0; for (; i < n && s[i]; i++) d[i] = s[i]; for (; i < n; i++) d[i] = 0; return d; }
static WINAPI wch *ms_wcscat(wch *d, const wch *s) { ms_wcscpy(d + wlen(d), s); return d; }
static WINAPI wch *ms_wcschr(const wch *s, wch c) { for (;; s++) { if (*s == c) return (wch *)s; if (!*s) return NULL; } }
static WINAPI wch *ms_wcsrchr(const wch *s, wch c) { const wch *r = NULL; for (;; s++) { if (*s == c) r = s; if (!*s) return (wch *)r; } }
static WINAPI wch *ms_wcsstr(const wch *h, const wch *n) {
    size_t k = wlen(n);
    if (!k) return (wch *)h;
    for (; *h; h++) if (!memcmp(h, n, k * 2)) return (wch *)h;
    return NULL;
}
static WINAPI wch *ms_wcspbrk(const wch *s, const wch *a) { for (; *s; s++) for (const wch *q = a; *q; q++) if (*s == *q) return (wch *)s; return NULL; }
static WINAPI size_t ms_wcsspn(const wch *s, const wch *a) {
    size_t i = 0;
    for (; s[i]; i++) { const wch *q = a; while (*q && *q != s[i]) q++; if (!*q) break; }
    return i;
}
static WINAPI size_t ms_wcscspn(const wch *s, const wch *a) {
    size_t i = 0;
    for (; s[i]; i++) { const wch *q = a; while (*q && *q != s[i]) q++; if (*q) break; }
    return i;
}
static WINAPI wch *ms__wcsdup(const wch *s) { if (!s) return NULL; size_t n = wlen(s); wch *d = malloc((n + 1) * 2); if (d) memcpy(d, s, (n + 1) * 2); return d; }
static WINAPI wch *ms__wcslwr(wch *s) { for (wch *p = s; *p; p++) *p = ms_towlower(*p); return s; }
static WINAPI wch *ms__wcsupr(wch *s) { for (wch *p = s; *p; p++) *p = ms_towupper(*p); return s; }
/* the "C" locale's multibyte characters: one byte each, the same value */
static WINAPI size_t ms_mbstowcs(wch *d, const char *s, size_t n) {
    size_t k = strlen(s);
    if (!d) return k;
    size_t i = 0;
    for (; i < n && i < k; i++) d[i] = (unsigned char)s[i];
    if (i < n) d[i] = 0;
    return i;
}
static WINAPI size_t ms_wcstombs(char *d, const wch *s, size_t n) {
    size_t k = wlen(s), i = 0;
    for (size_t j = 0; j < k; j++) if (s[j] > 0xFF) { *ms_errno_ptr() = MS_EILSEQ; return (size_t)-1; }
    if (!d) return k;
    for (; i < n && i < k; i++) d[i] = (char)s[i];
    if (i < n) d[i] = 0;
    return i;
}
static WINAPI int ms_mbtowc(wch *d, const char *s, size_t n) { if (!s) return 0; if (!n) return -1; if (d) *d = (unsigned char)*s; return *s ? 1 : 0; }
static WINAPI int ms_wctomb(char *d, wch c) { if (!d) return 0; if (c > 0xFF) { *ms_errno_ptr() = MS_EILSEQ; return -1; } *d = (char)c; return 1; }
static WINAPI int ms_mblen(const char *s, size_t n) { return !s ? 0 : !n ? -1 : *s ? 1 : 0; }
static WINAPI wch ms_btowc(int c) { return c < 0 || c > 255 ? 0xFFFF : (wch)c; }

/* ---------------------------------------------------------------- numbers (long is 32 bits) */

static const char *skip_space(const char *s) { while (cls((unsigned char)*s, C_SPACE)) s++; return s; }
static WINAPI int ms_strtol(const char *s, char **end, int base) {
    errno = 0;
    long long v = strtoll(s, end, base);
    if (errno == ERANGE || v > 0x7FFFFFFFLL || v < -0x80000000LL) { *ms_errno_ptr() = MS_ERANGE; return v < 0 ? (int)0x80000000 : 0x7FFFFFFF; }
    return (int)v;
}
static WINAPI unsigned ms_strtoul(const char *s, char **end, int base) {
    const char *p = skip_space(s);
    int neg = *p == '-';
    if (*p == '-' || *p == '+') p++;
    errno = 0;
    char *e;
    unsigned long long m = strtoull(p, &e, base);
    if (e == p) { if (end) *end = (char *)s; return 0; }
    if (end) *end = e;
    if (errno == ERANGE || m > 0xFFFFFFFFull) { *ms_errno_ptr() = MS_ERANGE; return 0xFFFFFFFFu; }
    return neg ? (unsigned)(0u - (unsigned)m) : (unsigned)m;
}
static WINAPI long long ms__strtoi64(const char *s, char **end, int base) { errno = 0; long long v = strtoll(s, end, base); if (errno == ERANGE) *ms_errno_ptr() = MS_ERANGE; return v; }
static WINAPI unsigned long long ms__strtoui64(const char *s, char **end, int base) { errno = 0; unsigned long long v = strtoull(s, end, base); if (errno == ERANGE) *ms_errno_ptr() = MS_ERANGE; return v; }
static WINAPI double ms_strtod(const char *s, char **end) { errno = 0; double v = strtod(s, end); if (errno == ERANGE) *ms_errno_ptr() = MS_ERANGE; return v; }
static WINAPI float ms_strtof(const char *s, char **end) { return (float)ms_strtod(s, end); }
static WINAPI int ms_atoi(const char *s) { return (int)strtoll(s, NULL, 10); }
static WINAPI long long ms__atoi64(const char *s) { return strtoll(s, NULL, 10); }
static WINAPI double ms_atof(const char *s) { return strtod(s, NULL); }
static WINAPI int ms_abs(int v) { return v < 0 ? -v : v; }
static WINAPI long long ms__abs64(long long v) { return v < 0 ? -v : v; }
static WINAPI long long ms_div(int a, int b) { int q = a / b, r = a % b; return (long long)(uint32_t)q | (long long)r << 32; }
static char *to_base(unsigned long long v, int neg, char *buf, int radix) {
    char t[72];
    int n = 0;
    do { t[n++] = "0123456789abcdefghijklmnopqrstuvwxyz"[v % (unsigned)radix]; v /= (unsigned)radix; } while (v);
    char *o = buf;
    if (neg) *o++ = '-';
    while (n) *o++ = t[--n];
    *o = 0;
    return buf;
}
static WINAPI char *ms__itoa(int v, char *b, int r) { return to_base(v < 0 && r == 10 ? (unsigned)-(long long)v : (unsigned)v, v < 0 && r == 10, b, r); }
static WINAPI char *ms__ltoa(int v, char *b, int r) { return ms__itoa(v, b, r); }
static WINAPI char *ms__ultoa(unsigned v, char *b, int r) { return to_base(v, 0, b, r); }
static WINAPI char *ms__i64toa(long long v, char *b, int r) { return to_base(v < 0 && r == 10 ? (unsigned long long)0 - (unsigned long long)v : (unsigned long long)v, v < 0 && r == 10, b, r); }
static WINAPI char *ms__ui64toa(unsigned long long v, char *b, int r) { return to_base(v, 0, b, r); }
static WINAPI int ms_wcstol(const wch *s, wch **end, int base) {
    char *u = u8_of(s), *e;
    int v = u ? ms_strtol(u, &e, base) : 0;
    if (end) *end = (wch *)s + (u ? e - u : 0);
    free(u);
    return v;
}
static WINAPI unsigned ms_wcstoul(const wch *s, wch **end, int base) {
    char *u = u8_of(s), *e;
    unsigned v = u ? ms_strtoul(u, &e, base) : 0;
    if (end) *end = (wch *)s + (u ? e - u : 0);
    free(u);
    return v;
}
static WINAPI int ms__wtoi(const wch *s) { return ms_wcstol(s, NULL, 10); }
/* rand: msvcrt's generator, so that a seeded program draws the numbers it draws on Windows */
static uint32_t g_seed = 1;
static WINAPI void ms_srand(unsigned s) { g_seed = s; }
static WINAPI int ms_rand(void) { g_seed = g_seed * 214013u + 2531011u; return (int)(g_seed >> 16 & 0x7FFF); }

/* qsort and bsearch with the program's ms_abi comparator: a merge sort of our own (the native qsort calls System V functions) */
static void msort(char *a, char *tmp, size_t n, size_t w, Cmp cmp) {
    if (n < 2) return;
    size_t h = n / 2;
    msort(a, tmp, h, w, cmp);
    msort(a + h * w, tmp, n - h, w, cmp);
    size_t i = 0, j = h, k = 0;
    while (i < h && j < n) {
        if (cmp(a + j * w, a + i * w) < 0) memcpy(tmp + k++ * w, a + j++ * w, w);
        else memcpy(tmp + k++ * w, a + i++ * w, w);
    }
    while (i < h) memcpy(tmp + k++ * w, a + i++ * w, w);
    while (j < n) memcpy(tmp + k++ * w, a + j++ * w, w);
    memcpy(a, tmp, n * w);
}
static WINAPI void ms_qsort(void *base, size_t n, size_t w, Cmp cmp) {
    if (n < 2 || !w) return;
    char *tmp = malloc(n * w);
    if (!tmp) {                                 /* no memory: an insertion sort in place */
        char *a = base, t[256];
        for (size_t i = 1; i < n && w <= sizeof t; i++)
            for (size_t j = i; j > 0 && cmp(a + (j - 1) * w, a + j * w) > 0; j--) { memcpy(t, a + j * w, w); memcpy(a + j * w, a + (j - 1) * w, w); memcpy(a + (j - 1) * w, t, w); }
        return;
    }
    msort(base, tmp, n, w, cmp);
    free(tmp);
}
static WINAPI void *ms_bsearch(const void *key, const void *base, size_t n, size_t w, Cmp cmp) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const char *e = (const char *)base + mid * w;
        int c = cmp(key, e);
        if (!c) return (void *)e;
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return NULL;
}

static WINAPI void *ms_malloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) *ms_errno_ptr() = 12; return p; }
static WINAPI void ms_free(void *p) { free(p); }
static WINAPI void *ms_calloc(size_t n, size_t s) { void *p = calloc(n ? n : 1, s ? s : 1); if (!p) *ms_errno_ptr() = 12; return p; }
static WINAPI void *ms_realloc(void *p, size_t n) { if (!n && p) { free(p); return NULL; } void *q = realloc(p, n ? n : 1); if (!q) *ms_errno_ptr() = 12; return q; }
static WINAPI void *ms__aligned_malloc(size_t n, size_t a) { void *p = NULL; if (a < 16) a = 16; p = aligned_alloc(a, (n + a - 1) / a * a); if (!p) *ms_errno_ptr() = 12; return p; }
static WINAPI void ms__aligned_free(void *p) { free(p); }

/* ---------------------------------------------------------------- the environment */

static char **g_environ;
static wch **g_wenviron;
/* getenv: names without case, as Windows compares them */
static WINAPI char *ms_getenv(const char *name) {
    if (!name) return NULL;
    char *v = getenv(name);
    if (v) return v;
    size_t n = strlen(name);
    for (char **e = environ; *e; e++) if (!strncasecmp(*e, name, n) && (*e)[n] == '=') return *e + n + 1;
    return NULL;
}
static WINAPI int ms__putenv(const char *s) {
    typedef int (WINAPI *Sev)(const char *, const char *);
    const char *eq = s ? strchr(s, '=') : NULL;
    if (!eq || eq == s) { *ms_errno_ptr() = MS_EINVAL; return -1; }
    char name[512];
    snprintf(name, sizeof name, "%.*s", (int)(eq - s), s);
    ((Sev)k32("SetEnvironmentVariableA"))(name, eq[1] ? eq + 1 : NULL);
    g_environ = environ;
    return 0;
}
static WINAPI int ms__putenv_s(const char *name, const char *value) {
    typedef int (WINAPI *Sev)(const char *, const char *);
    ((Sev)k32("SetEnvironmentVariableA"))(name, value && *value ? value : NULL);
    g_environ = environ;
    return 0;
}
static WINAPI wch *ms__wgetenv(const wch *name) {
    static wch buf[4][4096];
    static int turn;
    char *n = u8_of(name);
    char *v = n ? ms_getenv(n) : NULL;
    free(n);
    if (!v) return NULL;
    wch *b = buf[turn++ & 3];
    u16_of(v, b, 4096);
    return b;
}
static WINAPI int ms__wputenv(const wch *s) { char *u = u8_of(s); int r = u ? ms__putenv(u) : -1; free(u); return r; }

/* ---------------------------------------------------------------- start and end */

static int g_argc;
static char **g_argv, *g_acmdln;
static wch **g_wargv, *g_wcmdln;
static int g_mb_cur_max = 1;
static Vfn g_atexit[1024];
static int g_natexit;
static pthread_mutex_t g_exitlock = PTHREAD_MUTEX_INITIALIZER;

/* __getmainargs: argc, argv and envp as the program's main receives them (the command line split by the Windows rules; no wildcards are expanded) */
static WINAPI int ms___getmainargs(int *argc, char ***argv, char ***envp, int glob, int *startinfo) {
    typedef char *(WINAPI *Gcl)(void);
    if (!g_argv) {
        g_acmdln = ((Gcl)k32("GetCommandLineA"))();
        g_argc = win_split_cmdline(g_acmdln, &g_argv);
        if (g_argc < 0) { g_argc = 0; g_argv = calloc(1, sizeof(char *)); }
    }
    g_environ = environ;
    *argc = g_argc;
    *argv = g_argv;
    *envp = g_environ;
    return 0;
}
static WINAPI int ms___wgetmainargs(int *argc, wch ***argv, wch ***envp, int glob, int *startinfo) {
    int ac;
    char **av, **ev;
    ms___getmainargs(&ac, &av, &ev, glob, startinfo);
    if (!g_wargv) {
        g_wargv = calloc((size_t)ac + 1, sizeof(wch *));
        for (int i = 0; g_wargv && i < ac; i++) { size_t n = strlen(av[i]) + 1; g_wargv[i] = malloc(n * 2); if (g_wargv[i]) u16_of(av[i], g_wargv[i], n); }
        typedef wch *(WINAPI *Gclw)(void);
        g_wcmdln = ((Gclw)k32("GetCommandLineW"))();
    }
    size_t n = 0;
    for (char **e = environ; *e; e++) n++;
    wch **we = calloc(n + 1, sizeof(wch *));
    for (size_t i = 0; we && i < n; i++) { size_t l = strlen(environ[i]) + 1; we[i] = malloc(l * 2); if (we[i]) u16_of(environ[i], we[i], l); }
    g_wenviron = we;
    *argc = ac;
    *argv = g_wargv;
    *envp = we;
    return 0;
}
static WINAPI void ms___set_app_type(int t) {}
static void *g_matherr;
static WINAPI void ms___setusermatherr(void *f) { g_matherr = f; }
static WINAPI void ms__initterm(Vfn *b, Vfn *e) { for (; b < e; b++) if (*b) (*b)(); }
static WINAPI int ms__initterm_e(Ifn *b, Ifn *e) { for (; b < e; b++) if (*b) { int r = (*b)(); if (r) return r; } return 0; }
static WINAPI Vfn ms__onexit(Vfn f) {
    pthread_mutex_lock(&g_exitlock);
    int ok = g_natexit < 1024;
    if (ok) g_atexit[g_natexit++] = f;
    pthread_mutex_unlock(&g_exitlock);
    return ok ? f : NULL;
}
static WINAPI int ms_atexit(Vfn f) { return ms__onexit(f) ? 0 : -1; }
static WINAPI Vfn ms___dllonexit(Vfn f, Vfn **begin, Vfn **end) { return ms__onexit(f); }
static void run_atexit(void) {
    for (;;) {
        pthread_mutex_lock(&g_exitlock);
        Vfn f = g_natexit ? g_atexit[--g_natexit] : NULL;
        pthread_mutex_unlock(&g_exitlock);
        if (!f) break;
        f();
    }
}
static WINAPI void ms__cexit(void) { run_atexit(); flush_all(); }
static WINAPI void ms__c_exit(void) { flush_all(); }
static WINAPI void ms_exit(int code) {
    typedef void (WINAPI *Ep)(uint32_t);
    run_atexit();
    flush_all();
    ((Ep)k32("ExitProcess"))((uint32_t)code);
    winrun_exit((uint32_t)code);
}
static WINAPI void ms__exit(int code) { winrun_exit((uint32_t)code); }
static WINAPI void ms__amsg_exit(int n) {
    char m[64];
    int k = snprintf(m, sizeof m, "runtime error R60%02d\n", n);
    flush_all();
    raw_write(2, m, (size_t)k);
    winrun_exit(255);
}
/* signal and raise: the handlers are the program's (ms_abi); the defaults end the process with 3, as msvcrt's do, after abort's message */
typedef void (WINAPI *Sigh)(int);
static Sigh g_sig[32];
static WINAPI Sigh ms_signal(int sig, Sigh h) {
    if (sig < 0 || sig >= 32) { *ms_errno_ptr() = MS_EINVAL; return (Sigh)(intptr_t)-1; }
    Sigh old = g_sig[sig];
    g_sig[sig] = h;
    return old;
}
static WINAPI int ms_raise(int sig) {
    if (sig < 0 || sig >= 32) return -1;
    Sigh h = g_sig[sig];
    if (h == (Sigh)(intptr_t)1) return 0;       /* SIG_IGN */
    if (h) { g_sig[sig] = NULL; h(sig); return 0; }
    if (sig == 22) {                            /* SIGABRT */
        const char *m = "\nThis application has requested the Runtime to terminate it in an unusual way.\nPlease contact the application's support team for more information.\n";
        flush_all();
        raw_write(2, m, strlen(m));
    }
    winrun_exit(3);
}
static WINAPI void ms_abort(void) { ms_raise(22); winrun_exit(3); }
static WINAPI void ms__assert(const char *expr, const char *file, unsigned line) {
    char m[1200];
    int k = snprintf(m, sizeof m, "Assertion failed: %s, file %s, line %u\n", expr, file, line);
    flush_all();
    raw_write(2, m, (size_t)k);
    ms_abort();
}
static WINAPI void ms__wassert(const wch *expr, const wch *file, unsigned line) {
    char *e = u8_of(expr), *f = u8_of(file);
    ms__assert(e ? e : "?", f ? f : "?", line);
}
static WINAPI int ms__XcptFilter(unsigned code, void *ep) { return 0; }       /* EXCEPTION_CONTINUE_SEARCH: the program's own handlers decide */
static pthread_mutex_t g_locks[40];
static pthread_once_t g_locks_once = PTHREAD_ONCE_INIT;
static void locks_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    for (int i = 0; i < 40; i++) pthread_mutex_init(&g_locks[i], &a);
}
static WINAPI void ms__lock(int n) { pthread_once(&g_locks_once, locks_init); if (n >= 0 && n < 40) pthread_mutex_lock(&g_locks[n]); }
static WINAPI void ms__unlock(int n) { if (n >= 0 && n < 40) pthread_mutex_unlock(&g_locks[n]); }
static WINAPI int *ms___p__fmode(void) { return &g_fmode; }
static WINAPI int *ms___p__commode(void) { return &g_commode; }
static WINAPI int *ms___p___argc(void) { return &g_argc; }
static WINAPI char ***ms___p___argv(void) { return &g_argv; }
static WINAPI wch ***ms___p___wargv(void) { return &g_wargv; }
static WINAPI char ***ms___p__environ(void) { g_environ = environ; return &g_environ; }
static WINAPI wch ***ms___p__wenviron(void) { return &g_wenviron; }
static WINAPI char **ms___p__acmdln(void) { return &g_acmdln; }
static WINAPI wch **ms___p__wcmdln(void) { return &g_wcmdln; }
static WINAPI int ms__set_error_mode(int m) { return 0; }
static WINAPI unsigned ms__set_abort_behavior(unsigned f, unsigned m) { return 1; }
static void *g_invalid_parameter;
static WINAPI void *ms__set_invalid_parameter_handler(void *h) { void *o = g_invalid_parameter; g_invalid_parameter = h; return o; }
static WINAPI void *ms__get_invalid_parameter_handler(void) { return g_invalid_parameter; }
static WINAPI int ms___lconv_init(void) { return 0; }
static WINAPI unsigned ms__controlfp(unsigned v, unsigned mask) { return 0x0009001F; }       /* the default: every exception masked, round to nearest, 53 bits */
static WINAPI unsigned ms__control87(unsigned v, unsigned mask) { return 0x0009001F; }
static WINAPI unsigned ms__clearfp(void) { return 0; }
static WINAPI unsigned ms__statusfp(void) { return 0; }
static WINAPI void ms__fpreset(void) {}
static WINAPI int ms__getpid(void) { return getpid(); }
static WINAPI int ms_system(const char *cmd) { if (!cmd) return 0; *ms_errno_ptr() = 2; return -1; }      /* no command interpreter */
/* threads: _beginthreadex is CreateThread (the start routine has the same signature), _beginthread the same with a routine that returns nothing */
static WINAPI uintptr_t ms__beginthreadex(void *sec, unsigned stack, void *start, void *arg, unsigned flags, unsigned *tid) {
    typedef void *(WINAPI *Ct)(void *, size_t, void *, void *, uint32_t, uint32_t *);
    return (uintptr_t)((Ct)k32("CreateThread"))(sec, stack, start, arg, flags, tid);
}
static WINAPI uintptr_t ms__beginthread(void *start, unsigned stack, void *arg) {
    typedef void *(WINAPI *Ct)(void *, size_t, void *, void *, uint32_t, uint32_t *);
    void *h = ((Ct)k32("CreateThread"))(NULL, stack, start, arg, 0, NULL);
    return h ? (uintptr_t)h : (uintptr_t)-1;
}
static WINAPI void ms__endthreadex(unsigned code) { typedef void (WINAPI *Et)(uint32_t); ((Et)k32("ExitThread"))(code); }
static WINAPI void ms__endthread(void) { ms__endthreadex(0); }

/* ---------------------------------------------------------------- files and directories by name */

static WINAPI int ms__access(const char *name, int mode) {
    char p[1024];
    if (native_path(name, p, sizeof p)) return -1;
    if (access(p, (mode & 2 ? W_OK : 0) | (mode & 4 ? R_OK : 0) | F_OK)) { seterr(); return -1; }
    return 0;
}
static WINAPI int ms__waccess(const wch *name, int mode) { char *u = u8_of(name); int r = u ? ms__access(u, mode) : -1; free(u); return r; }
static WINAPI int ms__chmod(const char *name, int mode) {
    char p[1024];
    struct stat st;
    if (native_path(name, p, sizeof p)) return -1;
    if (stat(p, &st) || chmod(p, (mode & 0x80) ? (st.st_mode | 0200) : (st.st_mode & ~0222))) { seterr(); return -1; }
    return 0;
}
static WINAPI int ms__wchmod(const wch *name, int mode) { char *u = u8_of(name); int r = u ? ms__chmod(u, mode) : -1; free(u); return r; }
static WINAPI int ms__mkdir(const char *name) { char p[1024]; if (native_path(name, p, sizeof p)) return -1; if (mkdir(p, 0755)) { seterr(); return -1; } return 0; }
static WINAPI int ms__wmkdir(const wch *name) { char *u = u8_of(name); int r = u ? ms__mkdir(u) : -1; free(u); return r; }
static WINAPI int ms__rmdir(const char *name) { char p[1024]; if (native_path(name, p, sizeof p)) return -1; if (rmdir(p)) { seterr(); return -1; } return 0; }
static WINAPI int ms__wrmdir(const wch *name) { char *u = u8_of(name); int r = u ? ms__rmdir(u) : -1; free(u); return r; }
static WINAPI int ms__unlink(const char *name) { char p[1024]; if (native_path(name, p, sizeof p)) return -1; if (unlink(p)) { seterr(); return -1; } return 0; }
static WINAPI int ms__wunlink(const wch *name) { char *u = u8_of(name); int r = u ? ms__unlink(u) : -1; free(u); return r; }
static WINAPI int ms_rename(const char *from, const char *to) {
    char a[1024], b[1024];
    struct stat st;
    if (native_path(from, a, sizeof a) || native_path(to, b, sizeof b)) return -1;
    if (stat(b, &st) == 0) { *ms_errno_ptr() = 13; return -1; }       /* msvcrt's rename does not replace a file */
    if (rename(a, b)) { seterr(); return -1; }
    return 0;
}
static WINAPI int ms__wrename(const wch *from, const wch *to) { char *a = u8_of(from), *b = u8_of(to); int r = a && b ? ms_rename(a, b) : -1; free(a); free(b); return r; }
static WINAPI int ms__chdir(const char *name) {
    typedef int (WINAPI *Scd)(const char *);
    if (!((Scd)k32("SetCurrentDirectoryA"))(name)) { *ms_errno_ptr() = 2; return -1; }
    return 0;
}
static WINAPI int ms__wchdir(const wch *name) { char *u = u8_of(name); int r = u ? ms__chdir(u) : -1; free(u); return r; }
static WINAPI char *ms__getcwd(char *buf, int n) {
    typedef uint32_t (WINAPI *Gcd)(uint32_t, char *);
    char tmp[1024];
    uint32_t k = ((Gcd)k32("GetCurrentDirectoryA"))(sizeof tmp, tmp);
    if (!k || k >= sizeof tmp) { *ms_errno_ptr() = MS_ERANGE; return NULL; }
    if (!buf) { size_t sz = n > (int)k ? (size_t)n : k + 1; buf = malloc(sz); if (!buf) { *ms_errno_ptr() = 12; return NULL; } }
    else if ((uint32_t)n <= k) { *ms_errno_ptr() = MS_ERANGE; return NULL; }
    memcpy(buf, tmp, k + 1);
    return buf;
}
static WINAPI wch *ms__wgetcwd(wch *buf, int n) {
    char tmp[1024];
    if (!ms__getcwd(tmp, sizeof tmp)) return NULL;
    size_t need = strlen(tmp) + 1;
    if (!buf) { buf = malloc((n > (int)need ? (size_t)n : need) * 2); if (!buf) return NULL; n = (int)need; }
    if ((size_t)n < need) { *ms_errno_ptr() = MS_ERANGE; return NULL; }
    u16_of(tmp, buf, (size_t)n);
    return buf;
}
static WINAPI char *ms__fullpath(char *buf, const char *rel, size_t n) {
    typedef uint32_t (WINAPI *Gfp)(const char *, uint32_t, char *, char **);
    char tmp[1100];
    uint32_t k = ((Gfp)k32("GetFullPathNameA"))(rel ? rel : ".", sizeof tmp, tmp, NULL);
    if (!k || k >= sizeof tmp) { *ms_errno_ptr() = MS_ERANGE; return NULL; }
    if (!buf) { buf = malloc(k + 1); if (!buf) return NULL; n = k + 1; }
    if (n <= k) { *ms_errno_ptr() = MS_ERANGE; return NULL; }
    memcpy(buf, tmp, k + 1);
    return buf;
}

/* _stat and friends: msvcrt.dll's layouts on x64. _stat64 and _stati64: dev 0, ino 4, mode 6, nlink 8, uid 10, gid 12, rdev 16, size 24 (64 bits),
 * atime 32, mtime 40, ctime 48 (56 bytes); _stat (_stat64i32): size 20 (32 bits), times at 24, 32, 40 (48 bytes). The mode is _S_IFDIR, _S_IFREG or
 * _S_IFCHR with _S_IREAD, _S_IWRITE (unless read-only) and _S_IEXEC for directories and .exe, .com, .bat, .cmd, copied to the group and other bits;
 * the device is drive C: (2). */
static int stat_mode(const struct stat *st, const char *name) {
    int m = S_ISDIR(st->st_mode) ? 0x4000 : S_ISCHR(st->st_mode) ? 0x2000 : S_ISFIFO(st->st_mode) ? 0x1000 : 0x8000;
    m |= 0x100;
    if (st->st_mode & 0200) m |= 0x80;
    const char *dot = name ? strrchr(name, '.') : NULL;
    if (S_ISDIR(st->st_mode) || (dot && (!strcasecmp(dot, ".exe") || !strcasecmp(dot, ".com") || !strcasecmp(dot, ".bat") || !strcasecmp(dot, ".cmd")))) m |= 0x40;
    return m | (m & 0x1C0) >> 3 | (m & 0x1C0) >> 6;
}
static void fill_stat(uint8_t *out, const struct stat *st, const char *name, int big) {
    memset(out, 0, big ? 56 : 48);
    int chr = S_ISCHR(st->st_mode) || S_ISFIFO(st->st_mode);
    *(uint32_t *)out = chr ? 0 : 2;
    *(uint16_t *)(out + 6) = (uint16_t)stat_mode(st, name);
    *(int16_t *)(out + 8) = 1;
    *(uint32_t *)(out + 16) = chr ? 0 : 2;
    if (big) {
        *(int64_t *)(out + 24) = chr ? 0 : st->st_size;
        *(int64_t *)(out + 32) = st->st_atime; *(int64_t *)(out + 40) = st->st_mtime; *(int64_t *)(out + 48) = st->st_mtime;
    } else {
        *(int32_t *)(out + 20) = chr ? 0 : (int32_t)st->st_size;
        *(int64_t *)(out + 24) = st->st_atime; *(int64_t *)(out + 32) = st->st_mtime; *(int64_t *)(out + 40) = st->st_mtime;
    }
}
static int stat_by_name(const char *name, uint8_t *out, int big) {
    char p[1024];
    struct stat st;
    if (native_path(name, p, sizeof p)) return -1;
    size_t l = strlen(name);
    if (l > 1 && (name[l - 1] == '\\' || name[l - 1] == '/') && !(l == 3 && name[1] == ':')) {
        if (stat(p, &st) || !S_ISDIR(st.st_mode)) { *ms_errno_ptr() = 2; return -1; }      /* a trailing slash names a directory only */
    } else if (stat(p, &st)) { seterr(); return -1; }
    fill_stat(out, &st, name, big);
    return 0;
}
static WINAPI int ms__stat64(const char *name, uint8_t *out) { return stat_by_name(name, out, 1); }
static WINAPI int ms__stat(const char *name, uint8_t *out) { return stat_by_name(name, out, 0); }
static WINAPI int ms__wstat64(const wch *name, uint8_t *out) { char *u = u8_of(name); int r = u ? stat_by_name(u, out, 1) : -1; free(u); return r; }
static WINAPI int ms__wstat(const wch *name, uint8_t *out) { char *u = u8_of(name); int r = u ? stat_by_name(u, out, 0) : -1; free(u); return r; }
static WINAPI int ms__fstat64(int fd, uint8_t *out) {
    struct stat st;
    if (fstat(fd, &st)) { seterr(); return -1; }
    fill_stat(out, &st, NULL, 1);
    return 0;
}
static WINAPI int ms__fstat(int fd, uint8_t *out) {
    struct stat st;
    if (fstat(fd, &st)) { seterr(); return -1; }
    fill_stat(out, &st, NULL, 0);
    return 0;
}
static WINAPI int ms__utime64(const char *name, const int64_t *t) {
    char p[1024];
    if (native_path(name, p, sizeof p)) return -1;
    struct utimbuf ub;
    if (t) { ub.actime = (time_t)t[0]; ub.modtime = (time_t)t[1]; }
    if (utime(p, t ? &ub : NULL)) { seterr(); return -1; }
    return 0;
}
static WINAPI int ms__futime64(int fd, const int64_t *t) {
    void *h = (void *)ms__get_osfhandle(fd);
    typedef int (WINAPI *Sft)(void *, const uint64_t *, const uint64_t *, const uint64_t *);
    uint64_t ft[2];
    time_t now = time(NULL);
    for (int i = 0; i < 2; i++) ft[i] = ((uint64_t)(t ? t[i] : now) + 11644473600ull) * 10000000ull;
    if (!((Sft)k32("SetFileTime"))(h, NULL, &ft[0], &ft[1])) { *ms_errno_ptr() = 9; return -1; }
    return 0;
}

/* ---------------------------------------------------------------- time (time_t is 64 bits; the clock's own zone is UTC here) */

struct mstm { int sec, min, hour, mday, mon, year, wday, yday, isdst; };
static struct mstm g_tm;
static struct mstm *to_mstm(const struct tm *t) {
    g_tm.sec = t->tm_sec; g_tm.min = t->tm_min; g_tm.hour = t->tm_hour; g_tm.mday = t->tm_mday; g_tm.mon = t->tm_mon; g_tm.year = t->tm_year;
    g_tm.wday = t->tm_wday; g_tm.yday = t->tm_yday; g_tm.isdst = t->tm_isdst > 0;
    return &g_tm;
}
static void from_mstm(const struct mstm *m, struct tm *t) {
    memset(t, 0, sizeof *t);
    t->tm_sec = m->sec; t->tm_min = m->min; t->tm_hour = m->hour; t->tm_mday = m->mday; t->tm_mon = m->mon; t->tm_year = m->year;
    t->tm_wday = m->wday; t->tm_yday = m->yday; t->tm_isdst = m->isdst;
}
static WINAPI long long ms__time64(long long *t) { long long v = time(NULL); if (t) *t = v; return v; }
static WINAPI struct mstm *ms__gmtime64(const long long *t) { struct tm r; time_t v = (time_t)*t; if (*t < 0 || !gmtime_r(&v, &r)) return NULL; return to_mstm(&r); }
static WINAPI struct mstm *ms__localtime64(const long long *t) { struct tm r; time_t v = (time_t)*t; if (*t < 0 || !localtime_r(&v, &r)) return NULL; return to_mstm(&r); }
/* the "secure" forms fill the caller's struct tm (0, or EINVAL) */
static WINAPI int ms__gmtime64_s(struct mstm *out, const long long *t) { struct mstm *m = out && t ? ms__gmtime64(t) : NULL; if (!m) return MS_EINVAL; *out = *m; return 0; }
static WINAPI int ms__localtime64_s(struct mstm *out, const long long *t) { struct mstm *m = out && t ? ms__localtime64(t) : NULL; if (!m) return MS_EINVAL; *out = *m; return 0; }
static WINAPI long long ms__mktime64(struct mstm *m) { struct tm t; from_mstm(m, &t); time_t v = mktime(&t); to_mstm(&t); *m = g_tm; return v; }
static WINAPI long long ms__mkgmtime64(struct mstm *m) { struct tm t; from_mstm(m, &t); time_t v = timegm(&t); to_mstm(&t); *m = g_tm; return v; }
static WINAPI double ms__difftime64(long long a, long long b) { return (double)(a - b); }
static struct timespec g_start;
static WINAPI int ms_clock(void) {                    /* milliseconds since the start: CLOCKS_PER_SEC is 1000 in msvcrt */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int)((ts.tv_sec - g_start.tv_sec) * 1000 + (ts.tv_nsec - g_start.tv_nsec) / 1000000);
}
static WINAPI char *ms_asctime(const struct mstm *m) {
    static const char *wd[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char *mo[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    static char buf[32];
    snprintf(buf, sizeof buf, "%s %s %02d %02d:%02d:%02d %d\n", wd[(m->wday % 7 + 7) % 7], mo[(m->mon % 12 + 12) % 12], m->mday, m->hour, m->min, m->sec,
             m->year + 1900);
    return buf;
}
static WINAPI char *ms__ctime64(const long long *t) { struct mstm *m = ms__localtime64(t); return m ? ms_asctime(m) : NULL; }
/* strftime in the "C" locale, every conversion msvcrt has: %a %A %b %B %c %d %H %I %j %m %M %p %S %U %w %W %x %X %y %Y %z %Z %%; %c, %x and %X are
 * 09/09/01 01:46:40, 09/09/01 and 01:46:40; the # flag drops leading zeros (and makes %c and %x long). The time zone is UTC here. */
static const char *g_wd[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *g_mo[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
static WINAPI size_t ms_strftime(char *buf, size_t n, const char *fmt, const struct mstm *m) {
    size_t o = 0;
    int wd = (m->wday % 7 + 7) % 7, mo = (m->mon % 12 + 12) % 12, h12 = m->hour % 12 ? m->hour % 12 : 12;
    for (const char *p = fmt; *p; p++) {
        char piece[128];
        int k = 0;
        if (*p != '%') { piece[0] = *p; k = 1; }
        else {
            p++;
            int alt = *p == '#';
            if (alt) p++;
            const char *z = alt ? "%d" : "%02d";
            switch (*p) {
            case 'a': k = snprintf(piece, sizeof piece, "%.3s", g_wd[wd]); break;
            case 'A': k = snprintf(piece, sizeof piece, "%s", g_wd[wd]); break;
            case 'b': k = snprintf(piece, sizeof piece, "%.3s", g_mo[mo]); break;
            case 'B': k = snprintf(piece, sizeof piece, "%s", g_mo[mo]); break;
            case 'c':
                k = alt ? snprintf(piece, sizeof piece, "%s, %s %d, %d %02d:%02d:%02d", g_wd[wd], g_mo[mo], m->mday, m->year + 1900, m->hour, m->min, m->sec)
                        : snprintf(piece, sizeof piece, "%02d/%02d/%02d %02d:%02d:%02d", m->mon + 1, m->mday, (m->year + 1900) % 100, m->hour, m->min, m->sec);
                break;
            case 'd': k = snprintf(piece, sizeof piece, z, m->mday); break;
            case 'H': k = snprintf(piece, sizeof piece, z, m->hour); break;
            case 'I': k = snprintf(piece, sizeof piece, z, h12); break;
            case 'j': k = snprintf(piece, sizeof piece, alt ? "%d" : "%03d", m->yday + 1); break;
            case 'm': k = snprintf(piece, sizeof piece, z, m->mon + 1); break;
            case 'M': k = snprintf(piece, sizeof piece, z, m->min); break;
            case 'p': k = snprintf(piece, sizeof piece, "%s", m->hour < 12 ? "AM" : "PM"); break;
            case 'S': k = snprintf(piece, sizeof piece, z, m->sec); break;
            case 'U': k = snprintf(piece, sizeof piece, z, (m->yday + 7 - wd) / 7); break;
            case 'W': k = snprintf(piece, sizeof piece, z, (m->yday + 7 - (wd + 6) % 7) / 7); break;
            case 'w': k = snprintf(piece, sizeof piece, "%d", wd); break;
            case 'x':
                k = alt ? snprintf(piece, sizeof piece, "%s, %s %d, %d", g_wd[wd], g_mo[mo], m->mday, m->year + 1900)
                        : snprintf(piece, sizeof piece, "%02d/%02d/%02d", m->mon + 1, m->mday, (m->year + 1900) % 100);
                break;
            case 'X': k = snprintf(piece, sizeof piece, "%02d:%02d:%02d", m->hour, m->min, m->sec); break;
            case 'y': k = snprintf(piece, sizeof piece, z, (m->year + 1900) % 100); break;
            case 'Y': k = snprintf(piece, sizeof piece, "%d", m->year + 1900); break;
            case 'z': k = snprintf(piece, sizeof piece, "+0000"); break;
            case 'Z': k = snprintf(piece, sizeof piece, "Coordinated Universal Time"); break;
            case '%': piece[0] = '%'; k = 1; break;
            case 0: p--; break;
            default: k = 0; break;              /* (msvcrt calls an invalid conversion an error; it is left out here) */
            }
        }
        if (o + (size_t)k >= n) return 0;
        memcpy(buf + o, piece, (size_t)k);
        o += (size_t)k;
    }
    if (o >= n) return 0;
    buf[o] = 0;
    return o;
}
static WINAPI void ms__tzset(void) {}
static long g_timezone;
static int g_daylight;
static char *g_tzname[2] = { "UTC", "UTC" };
static WINAPI void ms__ftime64(int64_t *tb) {     /* struct __timeb64: time (8), millitm (2), timezone (2), dstflag (2) */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    tb[0] = ts.tv_sec;
    uint16_t *w = (uint16_t *)(tb + 1);
    w[0] = (uint16_t)(ts.tv_nsec / 1000000); w[1] = 0; w[2] = 0;
}

/* ---------------------------------------------------------------- math: the native functions (doubles travel in the same registers in both conventions) */

#define M1(f) static WINAPI double ms_##f(double x) { return f(x); }
#define M2(f) static WINAPI double ms_##f(double x, double y) { return f(x, y); }
#define F1(f) static WINAPI float ms_##f(float x) { return f(x); }
#define F2(f) static WINAPI float ms_##f(float x, float y) { return f(x, y); }
M1(sqrt) M1(sin) M1(cos) M1(tan) M1(asin) M1(acos) M1(atan) M1(sinh) M1(cosh) M1(tanh) M1(exp) M1(log) M1(log10) M1(floor) M1(ceil) M1(fabs)
M2(pow) M2(atan2) M2(fmod) M2(hypot)
F1(sqrtf) F1(sinf) F1(cosf) F1(tanf) F1(asinf) F1(acosf) F1(atanf) F1(sinhf) F1(coshf) F1(tanhf) F1(expf) F1(logf) F1(log10f) F1(floorf) F1(ceilf)
F2(powf) F2(atan2f) F2(fmodf)
static WINAPI double ms_ldexp(double x, int e) { return ldexp(x, e); }
static WINAPI double ms_frexp(double x, int *e) { return frexp(x, e); }
static WINAPI double ms_modf(double x, double *ip) { return modf(x, ip); }
static WINAPI float ms_modff(float x, float *ip) { return modff(x, ip); }
static WINAPI int ms__isnan(double x) { return isnan(x) != 0; }
static WINAPI int ms__finite(double x) { return !isnan(x) && !isinf(x); }
static WINAPI double ms__copysign(double x, double y) { return copysign(x, y); }
static WINAPI double ms__chgsign(double x) { return -x; }
static WINAPI double ms__hypot(double x, double y) { return hypot(x, y); }
static WINAPI double ms__logb(double x) { return logb(x); }
static double g_huge = __builtin_inf();


/* ---------------------------------------------------------------- the "secure" functions programs look up (rand_s, getenv_s and a few more) */

static WINAPI int ms_rand_s(unsigned *r) {
    if (!r) return MS_EINVAL;
    if (gap_getrandom(r, sizeof *r) != (long)sizeof *r) *r = (unsigned)ms_rand() << 16 ^ (unsigned)ms_rand();
    return 0;
}
static WINAPI int ms_getenv_s(size_t *len, char *buf, size_t n, const char *name) {
    const char *v = ms_getenv(name);
    if (!v) { if (len) *len = 0; if (buf && n) buf[0] = 0; return 0; }
    size_t need = strlen(v) + 1;
    if (len) *len = need;
    if (!buf || n < need) return buf ? MS_ERANGE : 0;
    memcpy(buf, v, need);
    return 0;
}
static WINAPI int ms__dupenv_s(char **out, size_t *len, const char *name) {
    const char *v = ms_getenv(name);
    *out = NULL;
    if (len) *len = 0;
    if (!v) return 0;
    *out = ms__strdup(v);
    if (len && *out) *len = strlen(v) + 1;
    return *out ? 0 : 12;
}
static WINAPI int ms_strcpy_s(char *d, size_t n, const char *s) {
    if (!d || !s || !n) return MS_EINVAL;
    size_t k = strlen(s);
    if (k >= n) { d[0] = 0; return MS_ERANGE; }
    memcpy(d, s, k + 1);
    return 0;
}
static WINAPI int ms_strcat_s(char *d, size_t n, const char *s) {
    if (!d || !s || !n) return MS_EINVAL;
    size_t a = strnlen(d, n), b = strlen(s);
    if (a + b >= n) { d[0] = 0; return MS_ERANGE; }
    memcpy(d + a, s, b + 1);
    return 0;
}
static WINAPI int ms_memcpy_s(void *d, size_t n, const void *s, size_t k) {
    if (!k) return 0;
    if (!d || !s) return MS_EINVAL;
    if (k > n) { memset(d, 0, n); return MS_ERANGE; }
    memcpy(d, s, k);
    return 0;
}
static WINAPI int ms_memmove_s(void *d, size_t n, const void *s, size_t k) {
    if (!k) return 0;
    if (!d || !s) return MS_EINVAL;
    if (k > n) return MS_ERANGE;
    memmove(d, s, k);
    return 0;
}
static WINAPI int ms_sprintf_s(char *b, size_t n, const char *fmt, ...) {
    ms_va_list ap;
    MS_START(ap, fmt);
    int r = vprint_buf(b, (long)n, fmt, ap, 1);
    MS_END(ap);
    return r < 0 || (size_t)r >= n ? (b && n ? (b[0] = 0, -1) : -1) : r;
}
static WINAPI int ms_vsprintf_s(char *b, size_t n, const char *fmt, ms_va_list ap) {
    int r = vprint_buf(b, (long)n, fmt, ap, 1);
    return r < 0 || (size_t)r >= n ? (b && n ? (b[0] = 0, -1) : -1) : r;
}
static WINAPI WFILE *ms__wfreopen(const wch *name, const wch *mode, WFILE *f) {
    char *n = u8_of(name), *m = u8_of(mode);
    WFILE *r = m ? ms_freopen(n, m, f) : NULL;
    free(n); free(m);
    return r;
}
static WINAPI int ms_fopen_s(WFILE **pf, const char *name, const char *mode) {
    if (!pf || !name || !mode) return MS_EINVAL;
    *pf = ms_fopen(name, mode);
    return *pf ? 0 : *ms_errno_ptr();
}
static WINAPI int ms__wfopen_s(WFILE **pf, const wch *name, const wch *mode) {
    if (!pf || !name || !mode) return MS_EINVAL;
    *pf = ms__wfopen(name, mode);
    return *pf ? 0 : *ms_errno_ptr();
}
static WINAPI int ms__kbhit(void) { return 0; }     /* no key waiting: the console's input is not looked at */

/* _spawn and _cwait (proc.c does the work: winrun_spawn) */
static intptr_t spawn_v(int mode, const char *file, const char *const *argv, const char *const *envp, int search) {
    fflush(NULL);
    int e = 0;
    intptr_t r = winrun_spawn(mode, file, argv, envp, search, &e);
    if (r == -1) *ms_errno_ptr() = e;
    return r;
}
/* the l forms: the arguments up to a NULL (then, for the le forms, the environment) */
static intptr_t spawn_l(int mode, const char *file, const char *a0, ms_va_list ap, int with_env, int search) {
    const char *args[256];
    int n = 0;
    args[n++] = a0;
    while (a0 && n < 255 && (args[n] = __builtin_va_arg(ap, const char *))) n++;
    args[n] = NULL;
    const char *const *envp = with_env ? __builtin_va_arg(ap, const char *const *) : NULL;
    return spawn_v(mode, file, args, envp, search);
}
static WINAPI intptr_t ms__spawnv(int mode, const char *f, const char *const *argv) { return spawn_v(mode, f, argv, NULL, 0); }
static WINAPI intptr_t ms__spawnve(int mode, const char *f, const char *const *argv, const char *const *env) { return spawn_v(mode, f, argv, env, 0); }
static WINAPI intptr_t ms__spawnvp(int mode, const char *f, const char *const *argv) { return spawn_v(mode, f, argv, NULL, 1); }
static WINAPI intptr_t ms__spawnvpe(int mode, const char *f, const char *const *argv, const char *const *env) { return spawn_v(mode, f, argv, env, 1); }
#define SPAWN_L(name, env, search) \
    static WINAPI intptr_t ms_##name(int mode, const char *f, const char *a0, ...) { \
        ms_va_list ap; MS_START(ap, a0); intptr_t r = spawn_l(mode, f, a0, ap, env, search); MS_END(ap); return r; }
SPAWN_L(_spawnl, 0, 0)
SPAWN_L(_spawnle, 1, 0)
SPAWN_L(_spawnlp, 0, 1)
SPAWN_L(_spawnlpe, 1, 1)
/* _cwait: the process's end; its exit code in *status, the handle back (the handle is closed: it came from _spawn) */
static WINAPI intptr_t ms__cwait(int *status, intptr_t h, int action) {
    uint32_t code = 0;
    if (win32_wait_process((void *)h, &code)) { *ms_errno_ptr() = 10; return -1; }      /* ECHILD */
    if (status) *status = (int)code;
    win32_close((void *)h);
    return h;
}
static char *g_pgmptr;
static wch *g_wpgmptr;
static void pgm_init(void) {
    typedef uint32_t (WINAPI *Gmf)(void *, char *, uint32_t);
    static char path[1024];
    static wch wpath[1024];
    ((Gmf)k32("GetModuleFileNameA"))(NULL, path, sizeof path);
    u16_of(path, wpath, 1024);
    g_pgmptr = path;
    g_wpgmptr = wpath;
}

/* ---------------------------------------------------------------- set-up, and the export table */

void winrun_msvcrt_init(void) {
    ctype_init();
    std_init();
    pgm_init();
    clock_gettime(CLOCK_MONOTONIC, &g_start);
}

#define X(n) { #n, (void *)ms_##n }
#define D(n, v) { n, (void *)(v) }
const Win32Export msvcrt_exports[] = {
    /* start and end */
    X(__getmainargs), X(__wgetmainargs), X(__set_app_type), X(__setusermatherr), X(_initterm), X(_initterm_e), X(_onexit), X(atexit), X(__dllonexit),
    X(_cexit), X(_c_exit), X(exit), X(_exit), X(_amsg_exit), X(abort), X(_assert), X(_wassert), X(signal), X(raise), X(_XcptFilter), X(_lock), X(_unlock),
    X(__p__fmode), X(__p__commode), X(__p___argc), X(__p___argv), X(__p___wargv), X(__p__environ), X(__p__wenviron), X(__p__acmdln), X(__p__wcmdln),
    X(_set_error_mode), X(_set_abort_behavior), X(_set_invalid_parameter_handler), X(_get_invalid_parameter_handler), X(__lconv_init),
    X(_controlfp), X(_control87), X(_clearfp), X(_statusfp), X(_fpreset), X(_getpid), X(system), X(_beginthreadex), X(_beginthread), X(_endthreadex),
    X(_endthread), X(_configthreadlocale),
    { "__C_specific_handler", NULL },           /* filled in below (seh.c's) */
    D("__argc", &g_argc), D("__argv", &g_argv), D("__wargv", &g_wargv), D("_environ", &g_environ), D("__initenv", &g_environ), D("_wenviron", &g_wenviron),
    D("__winitenv", &g_wenviron), D("_acmdln", &g_acmdln), D("_wcmdln", &g_wcmdln), D("_fmode", &g_fmode), D("_commode", &g_commode),
    D("__mb_cur_max", &g_mb_cur_max), D("_pctype", &g_pctype), D("_ctype", g_ctype), D("_iob", g_iob), D("_timezone", &g_timezone),
    D("_daylight", &g_daylight), D("_tzname", g_tzname), D("_HUGE", &g_huge), D("_pgmptr", &g_pgmptr), D("_wpgmptr", &g_wpgmptr),
    X(_gmtime64_s), X(_localtime64_s), { "gmtime_s", (void *)ms__gmtime64_s }, { "localtime_s", (void *)ms__localtime64_s },
    X(rand_s), X(getenv_s), X(_dupenv_s), X(strcpy_s), X(strcat_s), X(memcpy_s), X(memmove_s), X(sprintf_s), X(vsprintf_s), X(_wfreopen),
    X(fopen_s), X(_wfopen_s), X(_kbhit), X(_spawnv), X(_spawnve), X(_spawnvp), X(_spawnvpe), X(_spawnl), X(_spawnle), X(_spawnlp), X(_spawnlpe),
    X(_cwait),
    /* errno */
    X(_errno), X(__doserrno), X(_get_errno), X(_set_errno), X(strerror), X(perror),
    /* stdio */
    X(__iob_func), X(fopen), X(_fsopen), X(_wfopen), X(_fdopen), X(_wfdopen), X(freopen), X(fclose), X(_fcloseall), X(fflush), X(_flushall), X(fwrite),
    X(fread), X(fgetc), { "getc", (void *)ms_fgetc }, { "_fgetchar", (void *)ms_getchar }, X(getchar), X(_filbuf), X(fputc), { "putc", (void *)ms_fputc },
    X(_flsbuf), X(putchar), { "_fputchar", (void *)ms_putchar }, X(ungetc), X(fgets), X(fputs), X(puts), X(feof), X(ferror), X(clearerr), X(_fileno),
    { "fileno", (void *)ms__fileno }, X(ftell), X(_ftelli64), X(fseek), X(_fseeki64), X(rewind), X(fgetpos), X(fsetpos), X(setvbuf), X(setbuf), X(tmpfile),
    X(printf), X(fprintf), X(vprintf), X(vfprintf), X(sprintf), X(vsprintf), X(_snprintf), X(_vsnprintf), X(snprintf), X(vsnprintf), X(_scprintf),
    X(_vscprintf), X(wprintf), X(fwprintf), X(vwprintf), X(vfwprintf), X(swprintf), X(vswprintf), X(_snwprintf), X(_vsnwprintf), X(_vscwprintf),
    X(fputwc), { "putwc", (void *)ms_fputwc }, X(fputws), X(_putws), X(fgetwc), { "getwc", (void *)ms_fgetwc },
    X(sscanf), X(vsscanf), X(fscanf), X(scanf),
    /* low-level files */
    X(_open), X(_sopen), X(_wopen), X(_read), X(_write), X(_close), X(_lseek), X(_lseeki64), X(_tell), X(_telli64), X(_setmode), X(_isatty), X(_dup),
    X(_dup2), X(_commit), X(_filelength), X(_filelengthi64), X(_chsize), X(_chsize_s), X(_eof), X(_pipe), X(_umask), X(_get_osfhandle), X(_open_osfhandle),
    /* names */
    X(_access), X(_waccess), X(_chmod), X(_wchmod), X(_mkdir), X(_wmkdir), X(_rmdir), X(_wrmdir), X(_unlink), X(_wunlink), { "remove", (void *)ms__unlink },
    { "_wremove", (void *)ms__wunlink }, X(rename), X(_wrename), X(_chdir), X(_wchdir), X(_getcwd), X(_wgetcwd), X(_fullpath), X(_stat64), { "_stati64", (void *)ms__stat64 },
    X(_stat), X(_wstat64), { "_wstati64", (void *)ms__wstat64 }, X(_wstat), X(_fstat64), { "_fstati64", (void *)ms__fstat64 }, X(_fstat), X(_utime64), { "_utime", (void *)ms__utime64 }, X(_futime64),
    { "_futime", (void *)ms__futime64 },
    /* strings */
    X(memcpy), X(memmove), X(memset), X(memcmp), X(memchr), X(_memicmp), X(strlen), X(strnlen), X(strcmp), X(strncmp), X(strcoll), X(strcpy), X(strncpy),
    X(strcat), X(strncat), X(strchr), X(strrchr), X(strstr), X(strpbrk), X(strspn), X(strcspn), X(strxfrm), X(strtok), X(_strdup), { "strdup", (void *)ms__strdup },
    X(_stricmp), { "_strcmpi", (void *)ms__stricmp }, { "stricmp", (void *)ms__stricmp }, X(_strnicmp), { "strnicmp", (void *)ms__strnicmp }, X(_strlwr),
    X(_strupr), X(_strrev), X(wcslen), X(wcsnlen), X(wcscmp), X(wcsncmp), X(_wcsicmp), X(_wcsnicmp), X(wcscpy), X(wcsncpy), X(wcscat), X(wcschr), X(wcsrchr),
    X(wcsstr), X(wcspbrk), X(wcsspn), X(wcscspn), X(_wcsdup), X(_wcslwr), X(_wcsupr), X(mbstowcs), X(wcstombs), X(mbtowc), X(wctomb), X(mblen), X(btowc),
    /* character classes */
    X(isalpha), X(isupper), X(islower), X(isdigit), X(isxdigit), X(isspace), X(ispunct), X(isalnum), { "isprint", (void *)ms_isprint2 }, X(isgraph),
    X(iscntrl), X(_isctype), X(isleadbyte), X(__isascii), X(toupper), X(tolower), X(_toupper), X(_tolower), X(__pctype_func), { "___mb_cur_max_func", (void *)ms___mb_cur_max_func },
    X(___lc_codepage_func), X(___lc_handle_func), X(towupper), X(towlower), X(iswctype), X(iswalpha), X(iswdigit), X(iswspace), X(iswupper), X(iswlower),
    X(iswalnum), X(iswpunct), X(iswxdigit), X(iswcntrl), X(iswprint), X(setlocale), X(localeconv),
    /* numbers and memory */
    X(strtol), X(strtoul), X(_strtoi64), X(_strtoui64), { "strtoll", (void *)ms__strtoi64 }, { "strtoull", (void *)ms__strtoui64 }, X(strtod), X(strtof),
    X(atoi), { "atol", (void *)ms_atoi }, X(_atoi64), X(atof), X(abs), { "labs", (void *)ms_abs }, X(_abs64), { "llabs", (void *)ms__abs64 }, X(div),
    { "ldiv", (void *)ms_div }, X(_itoa), X(_ltoa), X(_ultoa), X(_i64toa), X(_ui64toa), X(wcstol), X(wcstoul), X(_wtoi), X(srand), X(rand), X(qsort),
    X(bsearch), X(malloc), X(free), X(calloc), X(realloc), X(_aligned_malloc), X(_aligned_free),
    /* the environment */
    X(getenv), X(_putenv), X(_putenv_s), X(_wgetenv), X(_wputenv),
    /* time */
    X(_time64), { "time", (void *)ms__time64 }, X(_gmtime64), { "gmtime", (void *)ms__gmtime64 }, X(_localtime64), { "localtime", (void *)ms__localtime64 },
    X(_mktime64), { "mktime", (void *)ms__mktime64 }, X(_mkgmtime64), { "_mkgmtime", (void *)ms__mkgmtime64 }, X(_difftime64),
    { "difftime", (void *)ms__difftime64 }, X(clock), X(asctime), X(_ctime64), { "ctime", (void *)ms__ctime64 }, X(strftime), X(_tzset), X(_ftime64),
    { "_ftime", (void *)ms__ftime64 },
    /* math */
    X(sqrt), X(sin), X(cos), X(tan), X(asin), X(acos), X(atan), X(sinh), X(cosh), X(tanh), X(exp), X(log), X(log10), X(floor), X(ceil), X(fabs), X(pow),
    X(atan2), X(fmod), X(hypot), X(sqrtf), X(sinf), X(cosf), X(tanf), X(asinf), X(acosf), X(atanf), X(sinhf), X(coshf), X(tanhf), X(expf), X(logf),
    X(log10f), X(floorf), X(ceilf), X(powf), X(atan2f), X(fmodf), X(ldexp), X(frexp), X(modf), X(modff), X(_isnan), X(_finite), X(_copysign), X(_chgsign),
    X(_hypot), X(_logb),
    { NULL, NULL },
};
/* the one export that lives in seh.c: looked up by name, before the table above is searched (win32.c's win32_builtin) */
void *winrun_msvcrt_special(const char *name) { return !strcmp(name, "__C_specific_handler") ? winrun_c_specific_handler() : NULL; }
