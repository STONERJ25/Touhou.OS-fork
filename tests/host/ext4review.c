/*
 * The review of the ext4 writer (review-ext4, 2026-12-01; docs/reviews/2026-12-01-ext4.md): tests/host/ext4tool.c with faults injected, for
 * tests/host/test_ext4_review.py. The driver's sources are not changed: this one file is compiled three times and wraps them.
 *
 *   -DRV_PART=1  kernel/fs/ext4_core.c, its allocations (E4_ALLOC, E4_ZALLOC) counted; with -DRV_CACHE_BYTES=N a smaller metadata cache (at least 8 slots: the
 *                reader's floor), so that blocks share slots far more often than with the kernel's 1 MiB
 *   -DRV_PART=2  kernel/fs/ext4_write.c, its allocations counted
 *   -DRV_PART=3  tests/host/ext4tool.c (its main renamed), its device reads and writes counted, the plan read from the environment
 *   -DRV_PART=4  kernel/fs/ext4_journal.c (phase 3b), its allocations counted
 *
 * The plan (environment variables; without them the program is ext4tool):
 *   RV_OP=L          count only during the operation on line L of the `ops` script (1000000: the unmount after the script); unset or 0: the whole run
 *   RV_FAIL_ALLOC=N  the N-th counted allocation of the driver fails (NULL), once: the kernel's kmalloc failing (failalloc=)
 *   RV_FAIL_READ=N   the N-th counted device read fails (-EIO), once: a transient read error of a disk or a stick
 *   RV_FAIL_WRITE=N  the N-th counted device write fails (-EIO), once
 *   RV_COUNT=1       print "rv op L allocs A reads R writes W" after every operation: the points a sweep can fail
 * At a failure it prints "rv: fail KIND N during op L" and the stack (AddressSanitizer's), so that the place in the driver is named.
 *
 * Written for this review; nothing is taken from another project.
 */
#ifndef RV_PART
#error "build with -DRV_PART=1, 2, 3 or 4 (tests/host/test_ext4_review.py does)"
#endif

#if RV_PART == 1 || RV_PART == 2 || RV_PART == 4
#include "ext4_priv.h"
void *rv_alloc(size_t n, int zero);
#undef E4_ALLOC
#undef E4_ZALLOC
#define E4_ALLOC(n)  rv_alloc((n), 0)
#define E4_ZALLOC(n) rv_alloc((n), 1)
#if RV_PART == 1
#ifdef RV_CACHE_BYTES
#undef E4_CACHE_BYTES
#define E4_CACHE_BYTES (RV_CACHE_BYTES)
#endif
#include "ext4_core.c"
#elif RV_PART == 2
#include "ext4_write.c"
#else
#include "ext4_journal.c"
#endif
#endif

#if RV_PART == 3
#include "ext4_priv.h"
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sanitizer/common_interface_defs.h>

enum { RV_ALLOC, RV_READ, RV_WRITE };
static const char *const rv_kind[3] = { "alloc", "read", "write" };
static unsigned long long rv_op, rv_target, rv_fail[3], rv_n[3], rv_op_n[3];
static int rv_count;
static FILE *rv_dev;                                            /* the image: the first file the tool opens */

static unsigned long long rv_env(const char *name) {
    const char *s = getenv(name);
    return s ? strtoull(s, NULL, 0) : 0;
}

static int rv_hit(int kind) {
    rv_op_n[kind]++;
    if (rv_target && rv_op != rv_target) return 0;
    rv_n[kind]++;
    if (!rv_fail[kind] || rv_n[kind] != rv_fail[kind]) return 0;
    printf("rv: fail %s %llu during op %llu\n", rv_kind[kind], rv_n[kind], rv_op);
    fflush(stdout);
    fprintf(stderr, "rv: fail %s %llu during op %llu\n", rv_kind[kind], rv_n[kind], rv_op);
    __sanitizer_print_stack_trace();
    return 1;
}

void *rv_alloc(size_t n, int zero) {
    if (rv_hit(RV_ALLOC)) return NULL;
    return zero ? calloc(1, n) : malloc(n);
}

static FILE *rv_fopen(const char *path, const char *mode) {
    FILE *f = fopen(path, mode);
    if (!rv_dev) rv_dev = f;
    return f;
}

static size_t rv_fread(void *buf, size_t size, size_t n, FILE *f) {
    if (f == rv_dev && rv_hit(RV_READ)) return 0;
    return fread(buf, size, n, f);
}

static size_t rv_fwrite(const void *buf, size_t size, size_t n, FILE *f) {
    if (f == rv_dev && rv_hit(RV_WRITE)) return 0;
    return fwrite(buf, size, n, f);
}

static void rv_op_done(void) {
    if (rv_count && rv_op)
        printf("rv op %llu allocs %llu reads %llu writes %llu\n", rv_op, rv_op_n[RV_ALLOC], rv_op_n[RV_READ], rv_op_n[RV_WRITE]);
    rv_op_n[0] = rv_op_n[1] = rv_op_n[2] = 0;
}

/* cmd_ops reads its script with getline, one call per line, and numbers the lines the same way: the operation that runs is the last line read. After the last line
 * comes the unmount (ext4_rw_end in main), counted as operation 1000000. */
static ssize_t rv_getline(char **line, size_t *cap, FILE *f) {
    ssize_t r = getline(line, cap, f);
    rv_op_done();
    rv_op = r > 0 ? rv_op + 1 : 1000000;
    return r;
}

static void rv_report(void) {
    rv_op_done();
    fprintf(stderr, "rv_totals allocs=%llu reads=%llu writes=%llu\n", rv_n[RV_ALLOC], rv_n[RV_READ], rv_n[RV_WRITE]);
}

#define fopen   rv_fopen
#define fread   rv_fread
#define fwrite  rv_fwrite
#define getline rv_getline
#define main    ext4tool_main
#include "ext4tool.c"
#undef main
#undef fopen
#undef fread
#undef fwrite
#undef getline

/* collide VERSION SEED-WORDS(4, hex) PAIRS: names that share their directory hash (the driver's own ext4_dx_hash, which test_ext4.py checks against debugfs dx_hash),
 * found by the birthday search over the names "c" + a counter: PAIRS lines of two names with one hash. A hash tree whose leaves fill with such pairs splits between
 * two names of one hash about every other time, which is when the continuation bit is set; random names give one such pair in hundreds of millions. */
typedef struct { u32 h, i; } RvHn;
static int rv_hn_cmp(const void *a, const void *b) {
    const RvHn *x = a, *y = b;
    return x->h != y->h ? (x->h < y->h ? -1 : 1) : (x->i < y->i ? -1 : x->i > y->i);
}
static int rv_collide(int argc, char **argv) {
    if (argc < 5) return 2;
    u32 version = (u32)strtoul(argv[2], NULL, 0), seed[4], want = (u32)strtoul(argv[4], NULL, 0);
    if (sscanf(argv[3], "%x,%x,%x,%x", &seed[0], &seed[1], &seed[2], &seed[3]) != 4) return 2;
    u32 n = 1u << 20;
    for (;;) {
        RvHn *t = malloc((size_t)n * sizeof *t);
        if (!t) return 1;
        for (u32 i = 0; i < n; i++) {
            char name[16];
            int l = snprintf(name, sizeof name, "c%07x", i);
            t[i].h = ext4_dx_hash(seed, version, (const u8 *)name, (u32)l, NULL);
            t[i].i = i;
        }
        qsort(t, n, sizeof *t, rv_hn_cmp);
        u32 found = 0;
        for (int pass = 0; pass < 2; pass++) {                 /* count, then (when there are enough, or no more can be tried) print */
            found = 0;
            for (u32 i = 0; i + 1 < n && found < want; i++) {
                if (t[i].h != t[i + 1].h || (i + 2 < n && t[i + 2].h == t[i].h) || (i && t[i - 1].h == t[i].h)) continue;      /* pairs only */
                if (pass) printf("%08x c%07x c%07x\n", t[i].h, t[i].i, t[i + 1].i);
                found++;
            }
            if (found < want && n < (1u << 26)) break;
        }
        free(t);
        if (found >= want || n >= (1u << 26)) return found >= want ? 0 : 1;
        n <<= 1;
    }
}

/* readdir-split IMAGE DIR N: a listing of DIR that is half done when N names are created in DIR (a reader and a writer at once, or one program that lists and
 * creates): how many of the names that were there all along the listing returns twice, and how many it never returns. POSIX leaves names that are added or
 * removed meanwhile unspecified, not the others. */
static int rv_readdir_split(int argc, char **argv) {
    if (argc < 5) return 2;
    Ctx c;
    memset(&c, 0, sizeof c);
    c.src.f = fopen(argv[2], "r+b");
    if (!c.src.f) return 2;
    fseeko(c.src.f, 0, SEEK_END);
    c.src.size = (u64)ftello(c.src.f);
    c.dev = (Ext4Dev){ src_read, &c.src, c.src.size, 512, src_write, src_flush };
    char why[256];
    if (ext4_vol_open(&c.v, &c.dev, 0, why, sizeof why) || ext4_rw_begin(c.v)) { printf("open failed: %s\n", why); return 1; }
    Ext4File *d;
    if (open_path(&c, argv[3], &d)) { printf("no directory %s\n", argv[3]); return 1; }
    u32 n = (u32)strtoul(argv[4], NULL, 0), cap = 1u << 16, before = 0, seen = 0;
    char (*orig)[E4_NAME_MAX + 1] = calloc(cap, sizeof *orig);
    u32 *times = calloc(cap, sizeof *times);
    u64 cookie = 0;
    Ext4DirEnt e;
    while (before < cap && ext4_dir_next(d, &cookie, &e) > 0) memcpy(orig[before++], e.name, e.namelen + 1);
    cookie = 0;
    int rc;
    while ((rc = ext4_dir_next(d, &cookie, &e)) > 0) {
        for (u32 k = 0; k < before; k++) if (!strcmp(orig[k], e.name)) { times[k]++; break; }
        if (++seen == before / 2) {                             /* half way: the writer */
            for (u32 k = 0; k < n; k++) {
                char name[64];
                snprintf(name, sizeof name, "added-%05u-while-listing", k);
                Ext4File *f;
                c.v->now_sec = 1767225600ull + k;
                if (!ext4_create(d, name, E4_S_IFREG | 0644, 0, 0, &f)) ext4_file_close(f);
            }
        }
    }
    u32 twice = 0, never = 0;
    for (u32 k = 0; k < before; k++) {
        if (times[k] > 1) twice++;
        if (times[k] == 0) never++;
    }
    printf("readdir-split: %u names before, %u added half way, %u of the old names returned twice, %u never (rc %d)\n", before, n, twice, never, rc);
    ext4_file_close(d);
    ext4_rw_end(c.v);
    ext4_vol_close(c.v);
    fclose(c.src.f);
    free(orig);
    free(times);
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "collide")) return rv_collide(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "readdir-split")) return rv_readdir_split(argc, argv);
    rv_target = rv_env("RV_OP");
    rv_fail[RV_ALLOC] = rv_env("RV_FAIL_ALLOC");
    rv_fail[RV_READ] = rv_env("RV_FAIL_READ");
    rv_fail[RV_WRITE] = rv_env("RV_FAIL_WRITE");
    rv_count = (int)rv_env("RV_COUNT");
    atexit(rv_report);
    return ext4tool_main(argc, argv);
}
#endif
