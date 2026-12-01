/*
 * Positional I/O from threads that share one descriptor, and appends through two descriptors at once.
 *
 * POSIX (pread, pwrite; preadv and pwritev are their vector forms): the call reads or writes at the offset it is given and the file offset is not changed. So
 * threads that share a descriptor each read and write exactly where they asked, and a thread's plain write() goes on from the shared offset as if the
 * positional calls were not there. POSIX (write, O_APPEND): the offset is set to the end of the file before each write, with no change in between, so two
 * writers that append to one file lose nothing.
 *
 * Four threads pwrite (or pwritev) a region of their own again and again and read it back with pread (or preadv) at once; a fifth writes records with plain
 * write() from the shared offset at the same time. Then two threads append records of 1500 bytes, each through a descriptor of its own. Only counts and checks
 * are printed (nothing about timing), so a real Linux prints the same lines (tools/linux-oracle.py); tests/case_vfs_conformance.py compares.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#define DIR      "/tmp/lnx_pio_test"
#define THREADS  4
#define REGION   (256 * 1024)
#define ROUNDS   48
#define RECORDS  200
#define RECSIZE  4096
#define BASE_W   ((off_t)THREADS * REGION)            /* where the plain writer's records begin */
#define APPENDS  300
#define LINE     1500

static int g_fd;
static pthread_barrier_t g_start;
static int g_bad[THREADS], g_short[THREADS];

static int check(const unsigned char *p, size_t n, unsigned char want) {
    for (size_t i = 0; i < n; i++) if (p[i] != want) return 1;
    return 0;
}

static void *positional(void *arg) {
    int t = (int)(intptr_t)arg;
    unsigned char *a = malloc(REGION), *b = malloc(REGION);
    off_t at = (off_t)t * REGION;
    pthread_barrier_wait(&g_start);
    for (int r = 0; r < ROUNDS; r++) {
        unsigned char v = (unsigned char)(t * 64 + r);
        memset(a, v, REGION);
        ssize_t w;
        if (r % 2 == 0) w = pwrite(g_fd, a, REGION, at);
        else {
            struct iovec iov[2] = { { a, REGION / 2 }, { a + REGION / 2, REGION / 2 } };
            w = pwritev(g_fd, iov, 2, at);
        }
        if (w != REGION) g_short[t]++;
        memset(b, 0, REGION);
        ssize_t got;
        if (r % 2 == 0) got = pread(g_fd, b, REGION, at);
        else {
            struct iovec iov[2] = { { b, REGION / 2 }, { b + REGION / 2, REGION / 2 } };
            got = preadv(g_fd, iov, 2, at);
        }
        if (got != REGION) g_short[t]++;
        else g_bad[t] += check(b, REGION, v);
    }
    free(a);
    free(b);
    return NULL;
}

static int g_plain_short;

static void *plain(void *arg) {
    (void)arg;
    unsigned char *rec = malloc(RECSIZE);
    pthread_barrier_wait(&g_start);
    for (int k = 0; k < RECORDS; k++) {
        memset(rec, k % 251, RECSIZE);
        if (write(g_fd, rec, RECSIZE) != RECSIZE) g_plain_short++;
    }
    free(rec);
    return NULL;
}

static int g_afd[2];

static void *appender(void *arg) {
    int t = (int)(intptr_t)arg;
    char line[LINE];
    pthread_barrier_wait(&g_start);
    for (int k = 0; k < APPENDS; k++) {
        int h = snprintf(line, sizeof line, "T%d %05d ", t, k);
        memset(line + h, 'a' + t, LINE - 1 - h);
        line[LINE - 1] = '\n';
        if (write(g_afd[t], line, LINE) != LINE) return (void *)1;
    }
    return NULL;
}

int main(void) {
    char path[128], apath[128];
    snprintf(path, sizeof path, "%s/data", DIR);
    snprintf(apath, sizeof apath, "%s/log", DIR);
    unlink(path);
    unlink(apath);
    rmdir(DIR);
    if (mkdir(DIR, 0755) < 0) { printf("mkdir: errno %d\n", errno); return 1; }

    /* Positional calls from four threads beside a plain writer, all through one descriptor. */
    g_fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    lseek(g_fd, BASE_W, SEEK_SET);
    pthread_t th[THREADS + 1];
    pthread_barrier_init(&g_start, NULL, THREADS + 1);
    for (int t = 0; t < THREADS; t++) pthread_create(&th[t], NULL, positional, (void *)(intptr_t)t);
    pthread_create(&th[THREADS], NULL, plain, NULL);
    for (int t = 0; t <= THREADS; t++) pthread_join(th[t], NULL);
    pthread_barrier_destroy(&g_start);
    int bad = 0, shorts = 0;
    for (int t = 0; t < THREADS; t++) { bad += g_bad[t]; shorts += g_short[t]; }
    printf("pwrite and pwritev, %d threads x %d rounds of %d KiB at offsets of their own: %d short calls, %d read-backs with someone else's bytes\n", THREADS,
           ROUNDS, REGION / 1024, shorts, bad);
    off_t pos = lseek(g_fd, 0, SEEK_CUR);
    printf("plain write() beside them: %d short; the shared offset moved from %lld by %lld (%d records of %d bytes)\n", g_plain_short, (long long)BASE_W,
           (long long)(pos - BASE_W), RECORDS, RECSIZE);
    struct stat st;
    fstat(g_fd, &st);
    unsigned char *all = malloc((size_t)st.st_size);
    ssize_t got = pread(g_fd, all, (size_t)st.st_size, 0);
    int wrong_regions = 0, wrong_records = 0;
    for (int t = 0; t < THREADS && got == st.st_size; t++) wrong_regions += check(all + (size_t)t * REGION, REGION, (unsigned char)(t * 64 + ROUNDS - 1));
    for (int k = 0; k < RECORDS && got == st.st_size; k++) wrong_records += check(all + BASE_W + (size_t)k * RECSIZE, RECSIZE, (unsigned char)(k % 251));
    printf("the file: %lld bytes; regions not holding their thread's last round: %d; records not in their place: %d\n", (long long)st.st_size, wrong_regions,
           wrong_records);
    printf("the offset after a pread of the whole file: %lld\n", (long long)lseek(g_fd, 0, SEEK_CUR));
    free(all);
    close(g_fd);

    /* Two appenders, each with a descriptor of its own. */
    close(open(apath, O_WRONLY | O_CREAT | O_TRUNC, 0644));
    for (int t = 0; t < 2; t++) g_afd[t] = open(apath, O_WRONLY | O_APPEND);
    pthread_barrier_init(&g_start, NULL, 2);
    pthread_t ap[2];
    void *res[2];
    for (int t = 0; t < 2; t++) pthread_create(&ap[t], NULL, appender, (void *)(intptr_t)t);
    for (int t = 0; t < 2; t++) pthread_join(ap[t], &res[t]);
    for (int t = 0; t < 2; t++) close(g_afd[t]);
    int fd = open(apath, O_RDONLY);
    fstat(fd, &st);
    char *text = malloc((size_t)st.st_size + 1);
    got = read(fd, text, (size_t)st.st_size);
    close(fd);
    int whole = 0, broken = 0, next[2] = { 0, 0 }, order = 0;
    for (off_t o = 0; got == st.st_size && o + LINE <= st.st_size; o += LINE) {
        char *l = text + o;
        int t, k, h;
        if (sscanf(l, "T%d %d %n", &t, &k, &h) != 2 || t < 0 || t > 1 || l[LINE - 1] != '\n') { broken++; continue; }
        int ok = 1;
        for (int i = h; i < LINE - 1; i++) if (l[i] != 'a' + t) { ok = 0; break; }
        if (!ok) { broken++; continue; }
        whole++;
        if (k != next[t]++) order++;
    }
    printf("O_APPEND through 2 descriptors at once, %d records of %d bytes each: %lld bytes, %d whole records, %d broken, %d out of order\n", APPENDS, LINE,
           (long long)st.st_size, whole, broken, order);
    free(text);

    unlink(path);
    unlink(apath);
    printf("cleaned: %d\n", rmdir(DIR) == 0);
    return res[0] || res[1];
}
