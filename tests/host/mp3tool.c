/*
 * Host build of the MP3 decoder (user/lib/audio/src/mp3.c) for tests/host/test_mp3.py and tests/host/mp3_reference_check.py. The very same
 * source runs in the guest; here it is linked against a FILE or a block of memory and built with AddressSanitizer and UBSan, so that a
 * mutation fuzz can show that a damaged stream costs an error code and nothing worse.
 *
 *   mp3tool info FILE                       the stream's parameters and tags as key=value lines
 *   mp3tool decode [--float] FILE OUT       every frame to OUT (int16, or float32 with --float, little endian, interleaved); one "error ..." line
 *                                           per damaged spot, then "frames= errors= concealed= tell="
 *   mp3tool seek FILE SAMPLE COUNT OUT      seek, then read COUNT frames (int16) to OUT; prints "tell=" before and after
 *   mp3tool seektest FILE SEED COUNT        COUNT random seeks in one open stream, each read checked against a full decode made first
 *   mp3tool scan FILE                       mp3_scan: the exact frame count and length
 *   mp3tool fuzz SEED COUNT FILE...         COUNT random mutations of the given streams, each opened, read to the end and seeked in;
 *                                           the sanitizers abort on a fault, alarm(120) on a hang
 *   mp3tool stats FILE...                   decodes the files and prints which paths of the decoder and which Huffman code words they used
 *                                           (the counters of mp3.c's MP3_STATS build)
 */
#define _FILE_OFFSET_BITS 64
#include <mp3.h>
#include "../../user/lib/audio/src/mp3stats.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint64_t g_rng = 88172645463325252ull;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 11);
}

typedef struct { FILE *f; unsigned long long bytes; } FileIO;

static ssize_t file_read(void *ctx, void *buf, size_t n) {
    FileIO *io = ctx;
    size_t got = fread(buf, 1, n, io->f);
    io->bytes += got;
    if (got == 0 && ferror(io->f)) return -1;
    return (ssize_t)got;
}

static int file_seek(void *ctx, uint64_t off) {
    FileIO *io = ctx;
    return fseeko(io->f, (off_t)off, SEEK_SET) ? -1 : 0;
}

typedef struct { const uint8_t *p; size_t n, pos; } MemIO;

static ssize_t mem_read(void *ctx, void *buf, size_t n) {
    MemIO *io = ctx;
    size_t left = io->n - io->pos;
    if (n > left) n = left;
    memcpy(buf, io->p + io->pos, n);
    io->pos += n;
    return (ssize_t)n;
}

static int mem_seek(void *ctx, uint64_t off) {
    MemIO *io = ctx;
    if (off > io->n) return -1;
    io->pos = (size_t)off;
    return 0;
}

static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc(size > 0 ? (size_t)size : 1);
    if (size > 0 && fread(p, 1, (size_t)size, f) != (size_t)size) { perror(path); exit(2); }
    fclose(f);
    *n = (size_t)size;
    return p;
}

static int open_file(const char *path, FileIO *io, Mp3IO *mio) {
    io->f = fopen(path, "rb");
    io->bytes = 0;
    if (!io->f) { perror(path); return 2; }
    fseeko(io->f, 0, SEEK_END);
    mio->size = (uint64_t)ftello(io->f);
    fseeko(io->f, 0, SEEK_SET);
    mio->ctx = io;
    mio->read = file_read;
    mio->seek = file_seek;
    return 0;
}

static void print_info(const Mp3Info *in) {
    printf("rate=%u\nchannels=%u\nversion=%u\nlayer=%u\nsamples_per_frame=%u\nbitrate=%u\nvbr=%d\nmode=%s\ntotal_samples=%llu\nlength_exact=%d\nframes=%u\n",
           in->rate, in->channels, in->version, in->layer, in->samples_per_frame, in->bitrate, in->vbr, in->mode, (unsigned long long)in->total_samples,
           in->length_exact, in->frames);
    printf("enc_delay=%u\nenc_padding=%u\nencoder=%s\ncrc=%d\nfirst_frame_offset=%llu\naudio_end=%llu\nid3v2_bytes=%u\n", in->enc_delay, in->enc_padding,
           in->encoder, in->crc, (unsigned long long)in->first_frame_offset, (unsigned long long)in->audio_end, in->id3v2_bytes);
    const Mp3Tags *t = &in->tags;
    printf("title=%s\nartist=%s\nalbum=%s\ndate=%s\ngenre=%s\ntrack=%s\npicture_offset=%llu\npicture_size=%u\npicture_mime=%s\npicture_type=%u\nid3v1=%u\nid3v2=%u\n",
           t->title, t->artist, t->album, t->date, t->genre, t->track, (unsigned long long)t->picture_offset, t->picture_size, t->picture_mime, t->picture_type,
           t->id3v1, t->id3v2);
}

static int cmd_info(const char *path) {
    FileIO io;
    Mp3IO mio;
    if (open_file(path, &io, &mio)) return 2;
    int err;
    Mp3 *m = mp3_open(&mio, &err);
    if (!m) { printf("error=%d\nmessage=%s\n", err, mp3_strerror(err)); fclose(io.f); return 1; }
    printf("open_bytes=%llu\n", io.bytes);                                            /* what mp3_open read: a playlist opens hundreds of files */
    print_info(mp3_info(m));
    mp3_close(m);
    fclose(io.f);
    return 0;
}

static int cmd_scan(const char *path) {
    FileIO io;
    Mp3IO mio;
    if (open_file(path, &io, &mio)) return 2;
    int err;
    Mp3 *m = mp3_open(&mio, &err);
    if (!m) { printf("error=%d\nmessage=%s\n", err, mp3_strerror(err)); fclose(io.f); return 1; }
    int rc = mp3_scan(m);
    const Mp3Info *in = mp3_info(m);
    printf("scan=%d frames=%u total_samples=%llu length_exact=%d\n", rc, in->frames, (unsigned long long)in->total_samples, in->length_exact);
    mp3_close(m);
    fclose(io.f);
    return 0;
}

static int cmd_decode(int argc, char **argv) {
    int fl = 0, i = 0;
    if (argc > 0 && !strcmp(argv[0], "--float")) { fl = 1; i = 1; }
    if (argc - i < 2) { fprintf(stderr, "usage: mp3tool decode [--float] FILE OUT\n"); return 2; }
    FileIO io;
    Mp3IO mio;
    if (open_file(argv[i], &io, &mio)) return 2;
    int err;
    Mp3 *m = mp3_open(&mio, &err);
    if (!m) { printf("open error=%d %s\n", err, mp3_strerror(err)); fclose(io.f); return 1; }
    FILE *out = fopen(argv[i + 1], "wb");
    if (!out) { perror(argv[i + 1]); return 2; }
    const Mp3Info *in = mp3_info(m);
    enum { CHUNK = 1000 };                                                     /* not a frame size: frames are cut anywhere */
    void *pcm = malloc((size_t)CHUNK * in->channels * sizeof(float));
    uint64_t frames = 0;
    for (;;) {
        uint64_t before = mp3_tell(m);
        ssize_t n = fl ? mp3_read_float(m, pcm, CHUNK) : mp3_read(m, pcm, CHUNK);
        if (n == 0) break;
        if (n < 0) {
            printf("error at=%llu code=%d message=%s\n", (unsigned long long)before, (int)n, mp3_strerror((int)n));
            if (n == MP3_E_IO || n == MP3_E_NOMEM) break;
            continue;
        }
        fwrite(pcm, fl ? 4 : 2, (size_t)n * in->channels, out);
        frames += (uint64_t)n;
    }
    printf("frames=%llu errors=%u concealed=%llu tell=%llu\n", (unsigned long long)frames, mp3_errors(m), (unsigned long long)mp3_concealed(m),
           (unsigned long long)mp3_tell(m));
    free(pcm);
    fclose(out);
    mp3_close(m);
    fclose(io.f);
    return 0;
}

/* Seeks around in one open stream and checks every read against a full decode made first. */
static int cmd_seektest(const char *path, uint64_t seed, long count) {
    FileIO io;
    Mp3IO mio;
    if (open_file(path, &io, &mio)) return 2;
    int err;
    Mp3 *m = mp3_open(&mio, &err);
    if (!m) { printf("open error=%d %s\n", err, mp3_strerror(err)); return 1; }
    const Mp3Info *in = mp3_info(m);
    const uint32_t ch = in->channels;
    size_t cap = 1 << 16, total = 0;
    int16_t *all = malloc(cap * ch * sizeof(int16_t));
    for (;;) {
        if (total == cap) { cap *= 2; all = realloc(all, cap * ch * sizeof(int16_t)); }
        ssize_t n = mp3_read(m, all + total * ch, cap - total);
        if (n == 0) break;
        if (n < 0) { printf("seektest: the stream is damaged (%s)\n", mp3_strerror((int)n)); return 1; }
        total += (size_t)n;
    }
    g_rng ^= seed * 0x9E3779B97F4A7C15ull;
    int16_t *buf = malloc(5000 * ch * sizeof(int16_t));
    long bad = 0;
    const unsigned spf = in->samples_per_frame;
    for (long i = 0; i < count; i++) {
        uint64_t t;
        switch (rnd() % 5) {
        case 0: t = total ? rnd() % total : 0; break;
        case 1: t = (uint64_t)(rnd() % 40) * spf + (rnd() % 3) - 1; break;                                  /* around frame boundaries */
        case 2: t = total - (rnd() % 10 < total ? rnd() % 10 : 0); break;                                   /* near the end */
        case 3: t = rnd() % 4; break;
        default: t = total + rnd() % 3; break;                                                              /* at and past the end */
        }
        if (t > total) t = total;
        int rc = mp3_seek(m, t);
        size_t want = 1 + rnd() % 4000, got = 0;
        while (got < want) {
            ssize_t n = mp3_read(m, buf + got * ch, want - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        size_t expect = t >= total ? 0 : (total - t < want ? total - t : want);
        if (rc != 0 || got != expect || memcmp(buf, all + t * ch, got * ch * sizeof(int16_t)) || mp3_tell(m) != t + got) {
            size_t first = 0;
            while (first < got && first < expect && !memcmp(buf + first * ch, all + (t + first) * ch, ch * sizeof(int16_t))) first++;
            printf("seektest: seek %llu (read %zu): rc=%d got=%zu expected=%zu tell=%llu first_difference=%zu\n", (unsigned long long)t, want, rc, got, expect,
                   (unsigned long long)mp3_tell(m), first);
            bad++;
        }
    }
    printf("seektest seeks=%ld bad=%ld samples=%zu\n", count, bad, total);
    free(buf);
    free(all);
    mp3_close(m);
    fclose(io.f);
    return bad ? 1 : 0;
}

static int cmd_seek(char **argv) {
    FileIO io;
    Mp3IO mio;
    if (open_file(argv[0], &io, &mio)) return 2;
    int err;
    Mp3 *m = mp3_open(&mio, &err);
    if (!m) { printf("open error=%d %s\n", err, mp3_strerror(err)); return 1; }
    uint64_t target = strtoull(argv[1], NULL, 10);
    size_t count = (size_t)strtoull(argv[2], NULL, 10);
    int rc = mp3_seek(m, target);
    printf("seek=%d tell=%llu\n", rc, (unsigned long long)mp3_tell(m));
    const Mp3Info *in = mp3_info(m);
    FILE *out = fopen(argv[3], "wb");
    int16_t *pcm = malloc((count ? count : 1) * in->channels * sizeof(int16_t));
    size_t got = 0;
    while (got < count) {
        ssize_t n = mp3_read(m, pcm + got * in->channels, count - got);
        if (n == 0) break;
        if (n < 0) { printf("error code=%d\n", (int)n); continue; }
        got += (size_t)n;
    }
    fwrite(pcm, 2, got * in->channels, out);
    printf("read=%zu tell=%llu\n", got, (unsigned long long)mp3_tell(m));
    free(pcm);
    fclose(out);
    mp3_close(m);
    fclose(io.f);
    return 0;
}

static void on_alarm(int sig) { (void)sig; fputs("mp3tool fuzz: HANG (alarm)\n", stderr); abort(); }

/* One full pass over a (possibly damaged) stream: open, read everything, seek around. Returns 0 if it opened. */
static int exercise(const uint8_t *data, size_t n, uint64_t *frames, uint32_t *errors) {
    MemIO mm = { data, n, 0 };
    Mp3IO mio = { &mm, mem_read, mem_seek, n };
    int err;
    Mp3 *m = mp3_open(&mio, &err);
    if (!m) return 1;
    const Mp3Info *in = mp3_info(m);
    size_t chunk = 777;
    float *pcm = malloc(chunk * in->channels * sizeof(float));
    uint64_t total = 0;
    for (;;) {
        ssize_t r = (rnd() & 3) == 0 ? mp3_read_float(m, pcm, chunk) : mp3_read(m, (int16_t *)pcm, chunk);
        if (r == 0) break;
        if (r < 0) { (*errors)++; if (r == MP3_E_IO || r == MP3_E_NOMEM) break; continue; }
        total += (uint64_t)r;
        if (total > (1ull << 28)) break;
    }
    *frames += total;
    for (int k = 0; k < 4; k++) {                                              /* seeking in a damaged file must be safe too */
        uint64_t t = (uint64_t)rnd() % (total + 3000);
        if (mp3_seek(m, t) == 0) {
            ssize_t r = mp3_read(m, (int16_t *)pcm, chunk);
            (void)r;
        }
    }
    if (rnd() & 1) mp3_scan(m);
    free(pcm);
    mp3_close(m);
    return 0;
}

static int cmd_fuzz(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: mp3tool fuzz SEED COUNT FILE...\n"); return 2; }
    g_rng ^= strtoull(argv[0], NULL, 10) * 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 8; i++) rnd();
    long count = strtol(argv[1], NULL, 10);
    int nfiles = argc - 2;
    uint8_t **corpus = malloc(sizeof(uint8_t *) * (size_t)nfiles);
    size_t *sizes = malloc(sizeof(size_t) * (size_t)nfiles);
    for (int i = 0; i < nfiles; i++) corpus[i] = slurp(argv[2 + i], &sizes[i]);
    signal(SIGALRM, on_alarm);
    long opened = 0, refused = 0, with_errors = 0;
    uint64_t frames = 0;
    for (long it = 0; it < count; it++) {
        alarm(120);
        int which = (int)(rnd() % (uint32_t)nfiles);
        size_t n = sizes[which];
        size_t cap = n * 2 + 64;
        uint8_t *buf = malloc(cap);
        memcpy(buf, corpus[which], n);
        int muts = 1 + (int)(rnd() % 6);
        for (int k = 0; k < muts && n > 0; k++) {
            uint32_t kind = rnd() % 9;
            size_t at = (rnd() & 1) ? rnd() % (n < 600 ? n : 600) : rnd() % n;       /* half of them in the first 600 bytes: tags, the first frames */
            switch (kind) {
            case 0: case 1: buf[at] ^= (uint8_t)(1u << (rnd() & 7)); break;
            case 2: buf[at] = (uint8_t)rnd(); break;
            case 3: buf[at] = (rnd() & 1) ? 0xFF : 0x00; break;
            case 4: n = at ? at : 1; break;                                          /* truncate */
            case 5: {                                                                /* delete a chunk */
                size_t len = 1 + rnd() % 40;
                if (at + len > n) len = n - at;
                memmove(buf + at, buf + at + len, n - at - len);
                n -= len;
                break;
            }
            case 6: {                                                                /* duplicate a chunk */
                size_t len = 1 + rnd() % 40;
                if (at + len > n) len = n - at;
                if (n + len <= cap) {
                    memmove(buf + at + len, buf + at, n - at);
                    n += len;
                }
                break;
            }
            case 7: {                                                                /* an extreme value over up to four bytes */
                static const uint32_t ex[] = { 0, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x80000000u, 0x0000FFFFu, 0x00010000u, 0x01000000u };
                uint32_t v = ex[rnd() % 7];
                for (int b = 0; b < 4 && at + (size_t)b < n; b++) buf[at + (size_t)b] = (uint8_t)(v >> (8 * b));
                break;
            }
            default: {                                                               /* swap two bytes */
                size_t other = rnd() % n;
                uint8_t t = buf[at];
                buf[at] = buf[other];
                buf[other] = t;
                break;
            }
            }
        }
        uint32_t errors = 0;
        if (exercise(buf, n, &frames, &errors)) refused++;
        else { opened++; if (errors) with_errors++; }
        free(buf);
    }
    alarm(0);
    printf("fuzz iterations=%ld opened=%ld refused=%ld with_errors=%ld frames=%llu\n", count, opened, refused, with_errors, (unsigned long long)frames);
    for (int i = 0; i < nfiles; i++) free(corpus[i]);
    free(corpus);
    free(sizes);
    return 0;
}

static int cmd_stats(int argc, char **argv) {
    int trace = mp3_stats.trace;
    memset(&mp3_stats, 0, sizeof mp3_stats);
    mp3_stats.trace = trace;
    for (int i = 0; i < argc; i++) {
        FileIO io;
        Mp3IO mio;
        if (open_file(argv[i], &io, &mio)) return 2;
        int err;
        Mp3 *m = mp3_open(&mio, &err);
        if (!m) { printf("open error=%d %s: %s\n", err, mp3_strerror(err), argv[i]); fclose(io.f); continue; }
        float pcm[1152 * 2];
        for (;;) {
            ssize_t n = mp3_read_float(m, pcm, 1152);
            if (n == 0 || n == MP3_E_IO || n == MP3_E_NOMEM) break;
        }
        mp3_close(m);
        fclose(io.f);
    }
    const Mp3Stats *st = &mp3_stats;
    printf("frames=%llu granules=%llu lsf=%llu crc=%llu reservoir=%llu ms_frames=%llu is_frames=%llu is_lines=%llu\n", (unsigned long long)st->frames,
           (unsigned long long)st->granules, (unsigned long long)st->lsf, (unsigned long long)st->crc, (unsigned long long)st->reservoir,
           (unsigned long long)st->ms_frames, (unsigned long long)st->is_frames, (unsigned long long)st->is_lines);
    printf("block0=%llu block1=%llu block2=%llu block3=%llu mixed=%llu preflag=%llu sfscale=%llu subgain=%llu scfsi=%llu escapes=%llu quadsA=%llu quadsB=%llu\n",
           (unsigned long long)st->block_types[0], (unsigned long long)st->block_types[1], (unsigned long long)st->block_types[2],
           (unsigned long long)st->block_types[3], (unsigned long long)st->mixed, (unsigned long long)st->preflag, (unsigned long long)st->sfscale,
           (unsigned long long)st->subgain, (unsigned long long)st->scfsi, (unsigned long long)st->escapes, (unsigned long long)st->quads[0],
           (unsigned long long)st->quads[1]);
    printf("tables");
    for (int t = 0; t < 32; t++) if (st->pairs[t]) printf(" %d:%llu", t, (unsigned long long)st->pairs[t]);
    printf("\nwords");
    static const int sets[] = { 1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 15, 16, 24, 32 };
    static const int sizes[] = { 4, 9, 9, 16, 16, 36, 36, 36, 64, 64, 64, 256, 256, 256, 256, 16 };
    for (int k = 0; k < 16; k++) {
        int used = 0;
        for (int i = 0; i < sizes[k]; i++) used += st->words[sets[k]][i] != 0;
        printf(" %d:%d/%d", sets[k], used, sizes[k]);
    }
    printf("\n");
    return 0;
}

int main(int argc, char **argv) {
    mp3_stats.trace = getenv("MP3_TRACE") != NULL;
    if (argc < 3) { fprintf(stderr, "usage: mp3tool info|decode|seek|seektest|scan|fuzz ...\n"); return 2; }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "info")) return cmd_info(argv[2]);
    if (!strcmp(cmd, "scan")) return cmd_scan(argv[2]);
    if (!strcmp(cmd, "decode")) return cmd_decode(argc - 2, argv + 2);
    if (!strcmp(cmd, "seek") && argc >= 6) return cmd_seek(argv + 2);
    if (!strcmp(cmd, "fuzz")) return cmd_fuzz(argc - 2, argv + 2);
    if (!strcmp(cmd, "stats")) return cmd_stats(argc - 2, argv + 2);
    if (!strcmp(cmd, "seektest") && argc >= 5) return cmd_seektest(argv[2], strtoull(argv[3], NULL, 10), strtol(argv[4], NULL, 10));
    fprintf(stderr, "mp3tool: unknown command %s\n", cmd);
    return 2;
}
