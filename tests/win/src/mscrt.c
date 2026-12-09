/* windows-proc: the C runtime that MinGW programs are linked against, msvcrt.dll, called the way such a program calls it (no C runtime of our own: every
 * function is imported from msvcrt.dll through tests/win/msvcrt.def). On Windows 11 this is the system's msvcrt.dll, the oracle; under winrun it is the
 * built-in one (user/bin/winrun/msvcrt.c). printf's conversions with Microsoft's length modifiers (l is 32 bits, I64, I32, I), strings, pointers and
 * floating point; _snprintf's truncation; sscanf; strtol and friends at their limits with errno; strerror; text and binary mode through stdio and the
 * low-level calls; qsort and bsearch with a comparator; ctype in the "C" locale; the environment; gmtime and strftime; __getmainargs; atexit at exit;
 * _spawnl and _spawnlp (the program is its own child: with the argument "child" it lists its arguments and ends with 40 + their number) and _cwait. */
typedef unsigned long long size_t;
typedef long long intptr_t;
typedef struct FILE FILE;
typedef unsigned short wchar_t;
struct tm { int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst; };
struct lconv { char *decimal_point, *thousands_sep, *grouping; };
#define IMPORT __declspec(dllimport)

IMPORT int printf(const char *fmt, ...);
IMPORT int sprintf(char *b, const char *fmt, ...);
IMPORT int _snprintf(char *b, size_t n, const char *fmt, ...);
IMPORT int _scprintf(const char *fmt, ...);
IMPORT int sscanf(const char *s, const char *fmt, ...);
IMPORT int fprintf(FILE *f, const char *fmt, ...);
IMPORT FILE *__iob_func(void);
IMPORT FILE *fopen(const char *name, const char *mode);
IMPORT size_t fwrite(const void *p, size_t size, size_t n, FILE *f);
IMPORT size_t fread(void *p, size_t size, size_t n, FILE *f);
IMPORT int fclose(FILE *f);
IMPORT int fseek(FILE *f, long off, int whence);
IMPORT long ftell(FILE *f);
IMPORT char *fgets(char *b, int n, FILE *f);
IMPORT int fputs(const char *s, FILE *f);
IMPORT int fgetc(FILE *f);
IMPORT int ungetc(int c, FILE *f);
IMPORT int feof(FILE *f);
IMPORT int fflush(FILE *f);
IMPORT int remove(const char *name);
IMPORT int *_errno(void);
IMPORT char *strerror(int e);
IMPORT long strtol(const char *s, char **end, int base);
IMPORT unsigned long strtoul(const char *s, char **end, int base);
IMPORT long long _strtoi64(const char *s, char **end, int base);
IMPORT double strtod(const char *s, char **end);
IMPORT int atoi(const char *s);
IMPORT void qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *));
IMPORT void *bsearch(const void *key, const void *base, size_t n, size_t size, int (*cmp)(const void *, const void *));
IMPORT int _setmode(int fd, int mode);
IMPORT int _fileno(FILE *f);
IMPORT int _open(const char *name, int flags, ...);
IMPORT int _write(int fd, const void *p, unsigned n);
IMPORT int _read(int fd, void *p, unsigned n);
IMPORT int _close(int fd);
IMPORT int __getmainargs(int *argc, char ***argv, char ***envp, int glob, int *startinfo);
IMPORT int atexit(void (*fn)(void));
IMPORT void exit(int code);
IMPORT char *getenv(const char *name);
IMPORT int _putenv(const char *s);
IMPORT int isalpha(int c);
IMPORT int isspace(int c);
IMPORT int ispunct(int c);
IMPORT int isxdigit(int c);
IMPORT int toupper(int c);
IMPORT int _stricmp(const char *a, const char *b);
IMPORT size_t strlen(const char *s);
IMPORT int strcmp(const char *a, const char *b);
IMPORT struct tm *_gmtime64(const long long *t);
IMPORT size_t strftime(char *b, size_t n, const char *fmt, const struct tm *tm);
IMPORT char *setlocale(int cat, const char *name);
IMPORT struct lconv *localeconv(void);
IMPORT size_t wcslen(const wchar_t *s);
IMPORT int _snwprintf(wchar_t *b, size_t n, const wchar_t *fmt, ...);
IMPORT intptr_t _spawnl(int mode, const char *file, const char *arg0, ...);
IMPORT intptr_t _spawnlp(int mode, const char *file, const char *arg0, ...);
IMPORT intptr_t _cwait(int *status, intptr_t h, int action);

#define stdout ((FILE *)&((char *)__iob_func())[48])
#define stderr ((FILE *)&((char *)__iob_func())[96])

int _fltused = 1;                               /* what a program that uses floating point refers to; a C runtime defines it */
static int cmp_int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
static void at_exit(void) { printf("atexit ran\n"); }

void start(void) {
    int argc;
    char **argv, **envp;
    int si = 0;
    __getmainargs(&argc, &argv, &envp, 0, &si);
    if (argc > 1 && !strcmp(argv[1], "child")) {
        printf("  child: %d arguments:", argc);
        for (int i = 2; i < argc; i++) printf(" [%s]", argv[i]);
        printf("\n");
        exit(40 + argc);
    }
    printf("args: %d [%s]\n", argc, argc > 1 ? argv[1] : "-");
    atexit(at_exit);

    printf("ints: [%d] [%5d] [%-5d|] [%05d] [%+d] [% d] [%x] [%X] [%#x] [%o] [%#o] [%u]\n", 42, 42, 42, 42, 42, 42, 255, 255, 255, 8, 8, -1);
    printf("lengths: [%ld] [%lu] [%lx] [%I64d] [%lld] [%hd] [%I32d] [%Id] [%hhd]\n", 0x123456789LL, -1LL, 0xFEDCBA9876543210ULL, -5LL, 1LL << 40,
           0x12345, 0x100000001LL, 1LL << 33, 0x1FF);
    printf("strings: [%s] [%10s] [%-10s|] [%.3s] [%c] [%5c] [%S] [%ls] [%s]\n", "abc", "abc", "abc", "abcdef", 'x', 'y', L"wide", L"too", (char *)0);
    printf("pointer: [%p] percent: [%%]\n", (void *)0x1234);
    volatile double zero = 0.0, big = 1e308;
    printf("floats: [%f] [%e] [%E] [%g] [%G] [%.3f] [%10.4f] [%-10.2e|] [%+.1f] [% .2f]\n", 3.14159, 1234.5, 0.0001234, 100000.0, 1e-5, 2.0 / 3, 3.14159,
           12345.678, 2.25, 2.5);
    printf("rounding: [%.0f] [%.0f] [%.0f] [%.1f] [%#.0f] [%g] [%g] [%.15g] [%g]\n", 0.5, 1.5, 2.5, 0.25, 3.0, 1000000.0, 1e16, 0.1, -0.0);
    printf("special: [%f] [%f] [%e] [%g]\n", big * 10, -big * 10, zero / zero, -(zero / zero));
    int n1 = 0;
    printf("count%n: [%d]\n", &n1, n1);

    char b[64];
    int r = sprintf(b, "%d-%s", 7, "x");
    printf("sprintf: %d [%s]\n", r, b);
    b[0] = b[1] = b[2] = b[3] = b[4] = '#'; b[5] = 0;
    r = _snprintf(b, 4, "%s", "abcdef");
    printf("_snprintf: %d [%s]\n", r, b);
    r = _snprintf(b, 10, "%s", "abc");
    printf("_snprintf: %d [%s], _scprintf %d\n", r, b, _scprintf("%d", 12345));
    {
        wchar_t w[32];
        int k = _snwprintf(w, 32, L"%d %s", 5, L"wide");
        printf("_snwprintf: %d %d\n", k, (int)wcslen(w));
    }

    int i1 = 0, x1 = 0;
    char s1[16] = { 0 };
    double d1 = 0;
    r = sscanf("42 hello 0x1f 3.5 rest", "%d %15s %x %lf", &i1, s1, &x1, &d1);
    printf("sscanf: %d %d [%s] %d %.2f\n", r, i1, s1, x1, d1);

    *_errno() = 0;
    long l1 = strtol("99999999999", 0, 10);
    int e1 = *_errno();
    *_errno() = 0;
    unsigned long u1 = strtoul("-1", 0, 10);
    int e2 = *_errno();
    *_errno() = 0;
    long long ll1 = _strtoi64("-9223372036854775809", 0, 10);
    int e3 = *_errno();
    char *end;
    double dd = strtod("  12.5e1xyz", &end);
    printf("strtol: %ld %d, strtoul %lu %d, _strtoi64 %I64d %d, strtod %g [%s], atoi %d\n", l1, e1, u1, e2, ll1, e3, dd, end, atoi(" -17z"));

    printf("strerror:");                        /* one call per printf: strerror's buffer is the same every time (and arguments go in any order) */
    static const int errs[] = { 0, 2, 9, 12, 13, 17, 22, 28, 32, 34, 99 };
    for (int i = 0; i < 11; i++) printf(" [%s]", strerror(errs[i]));
    printf("\n");

    FILE *f = fopen("mscrt.tmp", "w");
    fputs("a\nb\n", f);
    fclose(f);
    f = fopen("mscrt.tmp", "rb");
    size_t got = fread(b, 1, sizeof b, f);
    fclose(f);
    printf("text mode wrote %u bytes:", (unsigned)got);
    for (size_t i = 0; i < got; i++) printf(" %02x", (unsigned char)b[i]);
    printf("\n");
    f = fopen("mscrt.tmp", "r");
    char *line = fgets(b, sizeof b, f);
    long pos = ftell(f);
    int c = fgetc(f);
    ungetc(c, f);
    int c2 = fgetc(f);
    printf("text read: [%s] len %d, ftell %ld, next %c again %c\n", line ? "a\\n" : "-", (int)strlen(b), pos, c, c2);
    fgetc(f); fgetc(f);
    printf("  at the end: %d feof %d\n", fgetc(f), feof(f) != 0);
    fclose(f);
    int fd = _open("mscrt.tmp", 0x0301 | 0x4000);           /* _O_WRONLY | _O_CREAT | _O_TRUNC | _O_TEXT */
    int w = _write(fd, "x\ny\n", 4);
    _close(fd);
    fd = _open("mscrt.tmp", 0x8000);                        /* _O_RDONLY | _O_BINARY */
    int rd = _read(fd, b, sizeof b);
    _close(fd);
    printf("_write text: %d, read binary %d\n", w, rd);
    int rm1 = remove("mscrt.tmp");
    int rm2 = remove("mscrt.tmp");
    printf("remove: %d, again %d errno %d\n", rm1, rm2, *_errno());
    *_errno() = 0;
    f = fopen("no-such-file.txt", "r");
    printf("fopen missing: %d errno %d\n", f == 0, *_errno());
    fflush(stdout);
    int old = _setmode(_fileno(stdout), 0x8000);
    int back = _setmode(_fileno(stdout), old);
    printf("_setmode: %x %x\n", old, back);

    int v[6] = { 5, 3, 9, 1, 7, 3 };
    qsort(v, 6, sizeof v[0], cmp_int);
    int key = 7;
    int *at = bsearch(&key, v, 6, sizeof v[0], cmp_int);
    printf("qsort: %d %d %d %d %d %d, bsearch %d\n", v[0], v[1], v[2], v[3], v[4], v[5], at ? (int)(at - v) : -1);

    printf("ctype: %d %d %d %d %d %c, _stricmp %d\n", isalpha('a') != 0, isalpha(0xE9) != 0, isspace('\v') != 0, ispunct('!') != 0, isxdigit('G') != 0,
           toupper('q'), _stricmp("Hello", "hELLO"));
    char *g0 = getenv("MSCRT_X");
    _putenv("MSCRT_X=yes");
    char *g1 = getenv("MSCRT_X");
    printf("environment: %d [%s], PATH set %d\n", g0 == 0, g1 ? g1 : "-", getenv("PATH") != 0);

    long long t = 1000000000;
    struct tm *tm = _gmtime64(&t);
    char tb[128];
    strftime(tb, sizeof tb, "%Y-%m-%d %H:%M:%S %a %A %b %B %j %w %y %p %I %%", tm);
    printf("time: %s yday %d\n", tb, tm->tm_yday);
    printf("locale: [%s] [%s]\n", setlocale(0, 0), localeconv()->decimal_point);
    fflush(stdout);
    intptr_t w1 = _spawnl(0, "mscrt.exe", "mscrt.exe", "child", "two words", "x\"y", (char *)0);      /* _P_WAIT: the exit code */
    printf("_spawnl: %d\n", (int)w1);
    fflush(stdout);
    intptr_t h = _spawnlp(1, "mscrt", "mscrt", "child", (char *)0);                                    /* _P_NOWAIT: a handle for _cwait */
    int st = -1;
    intptr_t w2 = _cwait(&st, h, 0);
    printf("_spawnlp: a handle %d, _cwait %d, status %d\n", h != -1, w2 == h, st);
    *_errno() = 0;
    intptr_t w3 = _spawnl(0, "no-such-program.exe", "no-such-program.exe", (char *)0);
    printf("_spawnl of nothing: %d errno %d\n", (int)w3, *_errno());
    fprintf(stderr, "to stderr\n");
    exit(3);
}
